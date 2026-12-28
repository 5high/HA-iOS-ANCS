#include "ancs_client.h"
#include "device_credentials.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ancs_app_resolver.h"
#include "ancs_protocol.h"
#include "ancs_reconnect_policy.h"
#include "ancs_watchdog.h"
#include "ble_enroll.h"
#include "driver/gpio.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gattc_api.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "provisioning_runtime.h"
#include "provision_store.h"
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hid_server.h"
#include "notification_sink.h"
#include "platform_identity.h"
#include "nvs_flash.h"

#define ANCS_AUTH_TIMEOUT_MS INT64_C(30000)
#define ANCS_DISCOVERY_TIMEOUT_MS INT64_C(15000)
#define ANCS_SUBSCRIBE_TIMEOUT_MS INT64_C(10000)
#define ANCS_PREPARE_TIMEOUT_MS INT64_C(90000)
/* Hard ceiling for a live-but-stuck session (no ready, no DISCONNECT event).
 * Comfortably beyond the 6 s Apple supervision timeout so a real link loss
 * always reports itself first. */
#define ANCS_SESSION_CEILING_MS INT64_C(180000)
/* Grace after three failed close attempts before forcing the session shut. */
#define ANCS_FORCED_CLOSE_GRACE_MS INT64_C(15000)
#define ANCS_DISCOVERY_RETRIES 2U
#define ANCS_APP_ID 0
#define INVALID_HANDLE 0
#define ADV_DATA_PENDING (1U << 0)
#define SCAN_RESPONSE_PENDING (1U << 1)
#define CONTROL_REQUEST_MAX (CONFIG_ANCS_APP_ID_MAX + 3U)
/* Advertising retry backoff lives in ancs_reconnect_policy.h so it can be
 * unit-tested on the host with virtual time. */
/* Upstream-port (1bobby-git 881b633): periodic advertising refresh. The
 * controller silently stops legacy advertising on every incoming
 * connection — including one we reject — so the cached "advertising"
 * flag can go stale while the air is quiet. Re-arm on a timer to heal. */
#define ADVERTISING_REFRESH_MS INT64_C(60000)
/* Post-authentication connection parameters per Apple Accessory Design
 * Guidelines: 30-45 ms interval, no latency, 6 s supervision timeout. */
#define CONNECTION_INTERVAL_MIN_UNITS 0x0018U
#define CONNECTION_INTERVAL_MAX_UNITS 0x0024U
#define CONNECTION_SUPERVISION_TIMEOUT_UNITS 600U
#define DISCOVERY_BACKOFF_MAX_MS 5000U
#define AUTH_FAILURE_REPAIR_THRESHOLD 3U
#define AUTH_FAILURE_WINDOW_MS 120000LL
/* The repair lockout used to be permanent (only an explicit enrollment
 * request cleared it). A phone that erased its side of the bond could then
 * never come back on its own. Auto-release the lockout after this long with
 * a single re-entry attempt: if the failures resume inside the window the
 * guard trips again, so a genuinely hostile peer stays locked out. */
#define AUTH_REPAIR_LOCKOUT_MS 600000LL

static const char *const TAG = "ANCS_CLIENT";

static const uint8_t ANCS_SERVICE_UUID[16] = {
    0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4,
    0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79,
};
static const uint8_t NOTIFICATION_SOURCE_UUID[16] = {
    0xBD, 0x1D, 0xA2, 0x99, 0xE6, 0x25, 0x58, 0x8C,
    0xD9, 0x42, 0x01, 0x63, 0x0D, 0x12, 0xBF, 0x9F,
};
static const uint8_t CONTROL_POINT_UUID[16] = {
    0xD9, 0xD9, 0xAA, 0xFD, 0xBD, 0x9B, 0x21, 0x98,
    0xA8, 0x49, 0xE1, 0x45, 0xF3, 0xD8, 0xD1, 0x69,
};
static const uint8_t DATA_SOURCE_UUID[16] = {
    0xFB, 0x7B, 0x7C, 0xCE, 0x6A, 0xB3, 0x44, 0xBE,
    0xB5, 0x4B, 0xD6, 0x24, 0xE9, 0xC6, 0xEA, 0x22,
};
static uint8_t s_hid_service_uuid[16] = {
    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
    0x00, 0x10, 0x00, 0x00, 0x12, 0x18, 0x00, 0x00,
};

typedef enum {
    WORK_NOTIFICATION_EVENT = 0,
    WORK_DATA_FRAGMENT,
    WORK_CONTROL_WRITE_RESULT,
    WORK_SESSION_RESET,
} work_type_t;

typedef enum {
    ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES = 0,
    ACTIVE_REQUEST_APP_ATTRIBUTES,
} active_request_kind_t;

typedef struct {
    uint16_t length;
    uint8_t bytes[];
} data_fragment_t;

typedef struct {
    work_type_t type;
    uint32_t generation;
    union {
        ancs_notification_event_t event;
        data_fragment_t *fragment;
        int write_status;
    } data;
} work_item_t;

typedef struct {
    bool used;
    uint32_t age;
    ancs_notification_t notification;
} cache_entry_t;

typedef struct {
    ancs_client_state_t state;
    bool initialized;
    esp_gatt_if_t gattc_if;
    uint16_t conn_id;
    esp_bd_addr_t remote_bda;
    esp_ble_addr_type_t remote_addr_type;
    char device_name[32];

    bool connected;
    bool bonded; /* Legacy mixed state; never use this to authorize a session. */
    bool session_authenticated;
    bool link_encrypted;
    bool closing;
    uint8_t close_attempts;
    int64_t close_retry_due_ms;
    bool mtu_ready;
    bool discovery_in_progress;
    bool service_found;
    bool data_source_subscribed;
    bool notification_source_subscribed;
    bool ready;

    uint16_t service_start_handle;
    uint16_t service_end_handle;
    uint16_t notification_source_handle;
    uint16_t data_source_handle;
    uint16_t control_point_handle;
    uint16_t data_source_cccd_handle;
    uint16_t notification_source_cccd_handle;

    uint32_t session_id;
    uint32_t generation;
    int auth_error;
    int last_auth_error;
    uint64_t last_auth_error_at_ms;
    uint8_t auth_failure_count;
    int64_t last_auth_failure_ms;
    bool pairing_repair_required;
    esp_err_t bond_store_error;
    int boot_bond_count;
    int last_stage_error;
    int last_disconnect_reason;
    int64_t stage_deadline_ms;
    int64_t prepare_deadline_ms;
    /* Hard ceiling for a live connection: even if every stage deadline is
     * refreshed by progress, a session that never reaches ready and never
     * delivers a DISCONNECT event must self-heal. */
    int64_t session_deadline_ms;
    int64_t forced_close_grace_ms;
    int64_t discovery_retry_due_ms;
    uint32_t discovery_retry_generation;
    uint16_t pending_notify_handle;
    uint32_t pending_notify_generation;

    /* Wall-clock (UTC epoch ms) at which Notification Source was
     * subscribed for this connection, valid only once SNTP has landed
     * (wall_clock_valid). iOS replays every notification that is still
     * sitting in the phone's Notification Center as a fresh Added event the
     * moment we subscribe after a reconnect; those replays carry a Date
     * attribute from when they originally arrived, so anything dated before
     * this instant is a pre-existing notification and must not re-trigger
     * LED/MQTT. Zero means "no valid cutoff". */
    int64_t source_subscribed_at_ms;
    bool wall_clock_valid;
    /* Monotonic timestamp of the subscribe instant. When SNTP lands only
     * after subscribing, this anchor lets us backdate the wall-clock cutoff
     * instead of losing replay suppression for the whole session. */
    int64_t source_subscribed_monotonic_ms;

    /* Reconnect escalation ladder (see ancs_reconnect_policy.h). Touched
     * under s_shared_state_lock; pending actions are executed by the worker
     * task so bond/NVS work never runs on the Bluedroid callback thread. */
    ancs_reconnect_policy_t reconnect;
    /* ANCS silence watchdog (see ancs_watchdog.h): fires when a ready link
     * stops receiving Notification Source events (iOS accessory session
     * went deaf without any disconnect). Touched under s_shared_state_lock;
     * the forced disconnect runs on the worker task. */
    ancs_watchdog_t watchdog;
    bool ready_this_session;
    bool session_failure_counted;
    bool auth_failed_this_session;
    unsigned reconnect_pending_actions;

    bool advertising;
    bool advertising_starting;
    uint8_t discovery_attempt;
    uint8_t adv_config_pending;
    int64_t advertising_refresh_due_ms;

    QueueHandle_t work_queue;
    TaskHandle_t worker_task;
    esp_timer_handle_t advertising_retry_timer;
    esp_timer_handle_t discovery_retry_timer;
    esp_timer_handle_t enroll_timer;
    esp_timer_handle_t button_timer;
    bool replace_pending;
    bool reopen_after_disconnect;
    esp_err_t last_replace_error;
    ancs_client_boot_held_callback_t boot_held_callback;
    void *boot_held_callback_context;
} client_context_t;

typedef struct {
    uint32_t generation;
    ancs_request_queue_t pending;
    bool active;
    bool active_canceled;
    active_request_kind_t active_request_kind;
    uint8_t attempt;
    int64_t deadline_ms;
    ancs_notification_event_t active_event;
    ancs_notification_t active_notification;
    ancs_data_parser_t parser;
    ancs_app_data_parser_t app_parser;
    ancs_app_resolver_t app_resolver;
    bool last_event_valid;
    ancs_notification_event_t last_event;
    int64_t last_event_ms;
    uint32_t cache_age;
    cache_entry_t cache[CONFIG_ANCS_CACHE_CAPACITY];

    /* Wall-clock cutoff captured when Notification Source became ready for
     * this connection. Cached here (worker-task-private, no lock needed) so
     * Added events can be classified as iOS replays *before* we spend a
     * Control Point round-trip on them. Zero means "no valid cutoff". */
    int64_t replay_cutoff_ms;

    /* uid values whose attributes were already fetched and dated before the
     * cutoff in this connection. iOS keeps re-replaying the same Notification
     * Center entries on every reconnect, so remembering which uids are stale
     * lets us drop them without a round-trip even when our cache is small. */
    uint32_t replay_uids[CONFIG_ANCS_REPLAY_UID_CACHE_CAPACITY];
    uint32_t replay_uid_age[CONFIG_ANCS_REPLAY_UID_CACHE_CAPACITY];
    uint32_t replay_uid_next;
    uint32_t replay_uid_clock;
} worker_context_t;

static client_context_t s_client = {
    .state = ANCS_STATE_BOOT,
    .gattc_if = ESP_GATT_IF_NONE,
    .boot_bond_count = -1,
    .bond_store_error = ESP_ERR_INVALID_STATE,
};
static worker_context_t s_worker;
static ble_enroll_state_t s_enroll;
static ble_enroll_button_t s_enroll_button;
static portMUX_TYPE s_shared_state_lock = portMUX_INITIALIZER_UNLOCKED;

static esp_ble_adv_data_t s_adv_data = {
    .set_scan_rsp = false,
    .include_name = true,
    .include_txpower = false,
    .min_interval = 0,
    .max_interval = 0,
    // The HID profile supplies ESP_BLE_APPEARANCE_GENERIC_HID via the GAP service.
    // Keep the primary advertising packet small enough for the full device name.
    .appearance = 0,
    .service_uuid_len = sizeof(s_hid_service_uuid),
    .p_service_uuid = s_hid_service_uuid,
    .flag = ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT,
};
static esp_ble_adv_data_t s_scan_response = {
    .set_scan_rsp = true,
};
static esp_ble_adv_params_t s_adv_params = {
    .adv_int_min = ESP_BLE_GAP_ADV_ITVL_MS(160),
    .adv_int_max = ESP_BLE_GAP_ADV_ITVL_MS(160),
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

static void start_advertising(void);
static void stop_advertising(void);
static void start_discovery(void);
static int sync_existing_ble_bond(void);
static esp_err_t open_replacement_window(void);
static void enroll_timeout_callback(void *argument);
static void check_advertising_liveness(void);
static void check_connection_deadline(void);
static void reset_connection_session(void);
static void schedule_advertising_retry(void);

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static ble_enroll_config_t enroll_config(void)
{
    return (ble_enroll_config_t){
        .window_ms = CONFIG_ANCS_ENROLL_WINDOW_MS,
        .boot_hold_ms = CONFIG_ANCS_ENROLL_BOOT_HOLD_MS,
        .button_debounce_ms = CONFIG_ANCS_ENROLL_BUTTON_DEBOUNCE_MS,
    };
}

static bool enroll_window_active_now(void)
{
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool active = ble_enroll_window_active(&s_enroll, now);
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return active;
}

static bool enroll_should_advertise_now(void)
{
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (s_enroll.window_open &&
        !ble_enroll_window_active(&s_enroll, now)) {
        ble_enroll_close_window(&s_enroll);
    }
    const bool allowed = ble_enroll_should_advertise(&s_enroll, now);
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return allowed;
}

static bool owner_persisted_bonded(void)
{
    bool persisted_owner = false;
    return provision_store_load_owner_bonded(&persisted_owner) == ESP_OK &&
           persisted_owner;
}

static int current_bond_count(void)
{
    /* -1 means unknown/error, never an empty persistent store. */
    return esp_ble_get_bond_device_num();
}

static bool bond_list_contains_peer(const uint8_t peer_addr[ESP_BD_ADDR_LEN])
{
    if (peer_addr == NULL) {
        return false;
    }
    const int bond_count = current_bond_count();
    if (bond_count <= 0) {
        /* No raw-address entry may exist, but ownership is a persistent
         * fact (see load_existing_ble_bond): treat any peer as "already
         * known" so the reconnect path never evicts the owner flag or the
         * fresh bond mid-session. A genuine stranger still fails MITM
         * pairing and never bonds. */
        bool persisted_owner = false;
        return provision_store_load_owner_bonded(&persisted_owner) == ESP_OK &&
               persisted_owner;
    }
    esp_ble_bond_dev_t *bond_list =
        calloc((size_t)bond_count, sizeof(*bond_list));
    if (bond_list == NULL) {
        ESP_LOGE(TAG, "no memory to check BLE bond list");
        return false;
    }
    int list_count = bond_count;
    bool matched = false;
    if (esp_ble_get_bond_device_list(&list_count, bond_list) == ESP_OK) {
        for (int index = 0; index < list_count; ++index) {
            if (memcmp(bond_list[index].bd_addr, peer_addr, ESP_BD_ADDR_LEN) == 0) {
                matched = true;
                break;
            }
        }
    }
    free(bond_list);
    return matched;
}

/* Remove the single stored bond when a reconnecting peer arrives with a
 * different (rotated RPA) address. The bond store holds exactly one owner;
 * its saved address is stale by definition once the phone rotates, and any
 * new pairing will re-bond the current address on success. */
static void forget_stale_owner_bond(void)
{
    /* v0.4.13: remove only bonds that are NOT the live session's peer. The
     * v0.4.11-era version removed EVERY raw bond entry the moment OPEN_EVT
     * saw a rotated RPA, while esp_ble_set_encryption() for that same link
     * was already in flight. Bluedroid's SM lost the LTK mid-handshake: iOS
     * kept its side of the bond, the device fell back to a fresh static-PIN
     * pairing that iOS refused (auth fail 0x66), and re-pairing itself broke
     * — exactly the regression users hit after upgrading. Ownership lives
     * in the NVS flag; stale entries from older addresses are still cleaned
     * so the store cannot grow unbounded. */
    const int bond_count = current_bond_count();
    if (bond_count <= 0) {
        return;
    }
    esp_ble_bond_dev_t *bond_list =
        calloc((size_t)bond_count, sizeof(*bond_list));
    if (bond_list == NULL) {
        return;
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    esp_bd_addr_t live_peer;
    memcpy(live_peer, s_client.remote_bda, sizeof(live_peer));
    const bool have_live_peer = s_client.connected;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    int list_count = bond_count;
    if (esp_ble_get_bond_device_list(&list_count, bond_list) == ESP_OK) {
        for (int index = 0; index < list_count; ++index) {
            if (have_live_peer &&
                memcmp(bond_list[index].bd_addr, live_peer,
                       ESP_BD_ADDR_LEN) == 0) {
                continue; /* Never evict the peer we are pairing with. */
            }
            (void)esp_ble_remove_bond_device(bond_list[index].bd_addr);
        }
    }
    free(bond_list);
}

static bool connection_peer_allowed(
    const uint8_t peer_addr[ESP_BD_ADDR_LEN])
{
    /* A bonded iPhone reconnects with a *rotated* RPA that never matches the
     * address stored at pairing time, so a raw-address bond lookup would
     * reject our own owner ("rejected connection from unauthorized peer").
     * Identity is proven later by the MITM-protected pairing itself (static
     * PIN): any stranger fails there and never gets a bond. Only gate on the
     * permanent repair lockout, which still requires an explicit enrollment
     * request to clear. */
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool locked = s_client.pairing_repair_required;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return !locked;
}

static bool connection_event_matches(
    uint16_t conn_id,
    const uint8_t peer_addr[ESP_BD_ADDR_LEN])
{
    if (peer_addr == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool matched =
        s_client.connected && s_client.conn_id == conn_id &&
        memcmp(s_client.remote_bda, peer_addr, ESP_BD_ADDR_LEN) == 0;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return matched;
}

static bool gatt_connection_matches(uint16_t conn_id)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool matched = s_client.connected && !s_client.closing &&
                         s_client.conn_id == conn_id;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return matched;
}

static bool authentication_event_matches(
    const uint8_t peer_addr[ESP_BD_ADDR_LEN])
{
    if (peer_addr == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool matched =
        s_client.connected && !s_client.closing &&
        !s_client.session_authenticated &&
        memcmp(s_client.remote_bda, peer_addr, ESP_BD_ADDR_LEN) == 0;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return matched;
}

static uint32_t current_generation(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const uint32_t generation = s_client.generation;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return generation;
}

static uint32_t current_session_id(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const uint32_t session_id = s_client.session_id;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return session_id;
}

static ancs_client_state_t current_state(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const ancs_client_state_t state = s_client.state;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return state;
}

static bool client_ready(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool ready = s_client.ready;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return ready;
}

static void publish_state(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const ancs_client_state_t state = s_client.state;
    const uint32_t session_id = s_client.session_id;
    const bool bonded = s_client.bonded;
    const bool data_source_subscribed = s_client.data_source_subscribed;
    const bool notification_source_subscribed =
        s_client.notification_source_subscribed;
    const int auth_error = s_client.auth_error;
    taskEXIT_CRITICAL(&s_shared_state_lock);

    (void)notification_sink_publish_state(
        ancs_client_state_name(state),
        session_id,
        bonded,
        data_source_subscribed,
        notification_source_subscribed,
        auth_error);
}

static void set_state(ancs_client_state_t state)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool changed = s_client.state != state;
    s_client.state = state;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!changed) {
        return;
    }
    ESP_LOGI(TAG, "state=%s", ancs_client_state_name(state));
    publish_state();
}

static void transition(ancs_client_signal_t signal)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const ancs_client_state_t state =
        ancs_client_state_after(s_client.state, signal);
    const bool changed = s_client.state != state;
    s_client.state = state;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!changed) {
        return;
    }
    ESP_LOGI(TAG, "state=%s", ancs_client_state_name(state));
    publish_state();
}

static void clear_auth_failure_guard_locked(void)
{
    s_client.auth_error = 0;
    s_client.auth_failure_count = 0U;
    s_client.last_auth_failure_ms = 0;
    s_client.pairing_repair_required = false;
}

static bool owner_persisted_locked(void)
{
    /* Caller holds the shared-state lock. Ownership is a persistent fact,
     * not an address match: once MITM pairing has ever completed, the next
     * peer that fails authentication is still (re-)connecting as our owner
     * with a rotated RPA, not a hostile scanner. */
    bool persisted_owner = false;
    return provision_store_load_owner_bonded(&persisted_owner) == ESP_OK &&
           persisted_owner;
}

static bool record_auth_failure_locked(int64_t failure_at_ms,
                                       bool missing_local_bond,
                                       bool persisted_owner_locked)
{
    if (s_client.auth_failure_count == 0U ||
        failure_at_ms < s_client.last_auth_failure_ms ||
        failure_at_ms - s_client.last_auth_failure_ms >
            AUTH_FAILURE_WINDOW_MS) {
        s_client.auth_failure_count = 0U;
    }
    s_client.last_auth_failure_ms = failure_at_ms;
    if (s_client.auth_failure_count < UINT8_MAX) {
        ++s_client.auth_failure_count;
    }
    /* A persisted owner is never locked out: the iPhone reconnects with a
     * rotated RPA that our raw-address bond store cannot match, so auth
     * failures from it are expected re-pairing churn, not an attack. The
     * repair lockout only guards against unknown peers hammering us while
     * we have no owner at all. */
    if (missing_local_bond && !persisted_owner_locked &&
        s_client.auth_failure_count >= AUTH_FAILURE_REPAIR_THRESHOLD) {
        s_client.pairing_repair_required = true;
        ble_enroll_close_window(&s_enroll);
    }
    return s_client.pairing_repair_required;
}

static bool uuid_equal(const esp_bt_uuid_t *uuid, const uint8_t expected[16])
{
    return uuid != NULL && uuid->len == ESP_UUID_LEN_128 &&
           memcmp(uuid->uuid.uuid128, expected, 16) == 0;
}

static void invalidate_ancs_handles_locked(void)
{
    s_client.service_found = false;
    s_client.discovery_in_progress = false;
    s_client.ready = false;
    s_client.data_source_subscribed = false;
    s_client.notification_source_subscribed = false;
    s_client.source_subscribed_at_ms = 0;
    s_client.wall_clock_valid = false;
    s_client.source_subscribed_monotonic_ms = 0;
    s_client.service_start_handle = INVALID_HANDLE;
    s_client.service_end_handle = INVALID_HANDLE;
    s_client.notification_source_handle = INVALID_HANDLE;
    s_client.data_source_handle = INVALID_HANDLE;
    s_client.control_point_handle = INVALID_HANDLE;
    s_client.data_source_cccd_handle = INVALID_HANDLE;
    s_client.notification_source_cccd_handle = INVALID_HANDLE;
    s_client.pending_notify_handle = INVALID_HANDLE;
    s_client.pending_notify_generation = 0;
}

static void invalidate_ancs_handles(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    invalidate_ancs_handles_locked();
    taskEXIT_CRITICAL(&s_shared_state_lock);
}

/* Wall-clock replay cutoff for this connection, or 0 when unknown. The
 * subscribe handler snapshots it only if SNTP has already landed; when the
 * clock arrives late (typical right after boot), backdate the cutoff from
 * the monotonic subscribe anchor on first use instead of losing replay
 * suppression for the entire session. */
static int64_t replay_cutoff_ms(void)
{
    bool backdated = false;
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (!s_client.wall_clock_valid &&
        s_client.source_subscribed_monotonic_ms != 0 &&
        provisioning_runtime_time_synced()) {
        const time_t now_epoch = time(NULL);
        if (now_epoch > 1600000000) {
            s_client.wall_clock_valid = true;
            s_client.source_subscribed_at_ms =
                (int64_t)now_epoch * 1000LL -
                (now_ms() - s_client.source_subscribed_monotonic_ms);
            backdated = true;
        }
    }
    const int64_t cutoff =
        s_client.wall_clock_valid ? s_client.source_subscribed_at_ms : 0;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (backdated) {
        /* Log OUTSIDE the critical section: ESP_LOGW/LOGI can spin on a
         * wedged UART console and must never run with interrupts masked. */
        ESP_LOGI(TAG, "replay cutoff backdated after late SNTP sync");
    }
    return cutoff;
}

static void free_work_item(work_item_t *item)
{
    if (item != NULL && item->type == WORK_DATA_FRAGMENT) {
        free(item->data.fragment);
        item->data.fragment = NULL;
    }
}

static bool enqueue_work(const work_item_t *item)
{
    if (s_client.work_queue == NULL || item == NULL) {
        return false;
    }
    if (xQueueSend(s_client.work_queue, item, 0) != pdTRUE) {
        return false;
    }
    return true;
}

static void replay_uid_remember(uint32_t uid)
{
#if CONFIG_ANCS_REPLAY_UID_CACHE_CAPACITY > 0
    for (size_t index = 0;
         index < CONFIG_ANCS_REPLAY_UID_CACHE_CAPACITY; ++index) {
        if (s_worker.replay_uids[index] == uid &&
            s_worker.replay_uid_age[index] != 0U) {
            s_worker.replay_uid_age[index] = ++s_worker.replay_uid_clock;
            return;
        }
    }
    const size_t slot = s_worker.replay_uid_next %
                        CONFIG_ANCS_REPLAY_UID_CACHE_CAPACITY;
    s_worker.replay_uid_next = (uint32_t)(slot + 1U);
    s_worker.replay_uids[slot] = uid;
    s_worker.replay_uid_age[slot] = ++s_worker.replay_uid_clock;
#else
    (void)uid;
#endif
}

static bool replay_uid_known(uint32_t uid)
{
#if CONFIG_ANCS_REPLAY_UID_CACHE_CAPACITY > 0
    for (size_t index = 0;
         index < CONFIG_ANCS_REPLAY_UID_CACHE_CAPACITY; ++index) {
        if (s_worker.replay_uid_age[index] != 0U &&
            s_worker.replay_uids[index] == uid) {
            return true;
        }
    }
#else
    (void)uid;
#endif
    return false;
}

static void replay_uid_forget_all(void)
{
    memset(s_worker.replay_uids, 0, sizeof(s_worker.replay_uids));
    memset(s_worker.replay_uid_age, 0, sizeof(s_worker.replay_uid_age));
    s_worker.replay_uid_next = 0U;
    s_worker.replay_uid_clock = 0U;
}

static void reset_worker_session(uint32_t generation)
{
    s_worker.generation = generation;
    ancs_request_queue_clear(&s_worker.pending);
    s_worker.active = false;
    s_worker.active_canceled = false;
    s_worker.last_event_valid = false;
    memset(&s_worker.active_notification, 0, sizeof(s_worker.active_notification));
    memset(&s_worker.parser, 0, sizeof(s_worker.parser));
    memset(&s_worker.app_parser, 0, sizeof(s_worker.app_parser));
    ancs_app_resolver_init(&s_worker.app_resolver);
    s_worker.cache_age = 0U;
    memset(s_worker.cache, 0, sizeof(s_worker.cache));
    /* A new connection means a fresh Notification Source subscription and a
     * fresh replay window: the old cutoff no longer applies. uids already
     * proven stale stay remembered — iOS replays the same entries again. */
    s_worker.replay_cutoff_ms = 0;
    ESP_LOGI(TAG, "worker session reset generation=%" PRIu32, generation);
}

static cache_entry_t *cache_find(uint32_t session_id, uint32_t uid)
{
    for (size_t index = 0; index < CONFIG_ANCS_CACHE_CAPACITY; ++index) {
        cache_entry_t *entry = &s_worker.cache[index];
        if (entry->used && entry->notification.session_id == session_id &&
            entry->notification.uid == uid) {
            return entry;
        }
    }
    return NULL;
}

static void cache_store(const ancs_notification_t *notification)
{
    cache_entry_t *target =
        cache_find(notification->session_id, notification->uid);
    if (target == NULL) {
        for (size_t index = 0; index < CONFIG_ANCS_CACHE_CAPACITY; ++index) {
            if (!s_worker.cache[index].used) {
                target = &s_worker.cache[index];
                break;
            }
        }
    }
    if (target == NULL) {
        target = &s_worker.cache[0];
        for (size_t index = 1; index < CONFIG_ANCS_CACHE_CAPACITY; ++index) {
            if (s_worker.cache[index].age < target->age) {
                target = &s_worker.cache[index];
            }
        }
    }
    target->used = true;
    target->age = ++s_worker.cache_age;
    target->notification = *notification;
}

static void publish_removed(const ancs_notification_event_t *event)
{
    ancs_notification_t removed;
    const uint32_t session_id = current_session_id();
    cache_entry_t *cached = cache_find(session_id, event->uid);
    if (cached != NULL) {
        removed = cached->notification;
        cached->used = false;
        removed.event_id = event->event_id;
        removed.event_flags = event->event_flags;
        removed.category_id = event->category_id;
        removed.category_count = event->category_count;
        removed.received_at_ms = now_ms();
        removed.complete = true;
        removed.error_code = 0;
    } else {
        ancs_notification_init(
            &removed, session_id, event, now_ms());
        removed.complete = true;
    }
    (void)notification_sink_publish(&removed, s_client.device_name);
}

static void fail_active_request(int error_code)
{
    s_worker.active_notification.complete = false;
    s_worker.active_notification.error_code = error_code;
    (void)notification_sink_publish(
        &s_worker.active_notification, s_client.device_name);
    s_worker.active = false;
    s_worker.active_canceled = false;
}

/* iOS Date attribute as observed on real devices is compact UTC:
 * "YYYYMMDDTHHMMSS" (e.g. "20261107T000213"). We never need the exact
 * instant — only whether the notification predates our Notification Source
 * subscription, i.e. it was already sitting in Notification Center when we
 * connected and iOS replayed it as a fresh Added event. A malformed or
 * missing Date is treated as new so a real notification is never silently
 * dropped. */
static bool date_predates_subscription(const char *date_raw, int64_t cutoff_ms)
{
    int year = -1;
    int month = -1;
    int day = -1;
    int hour = -1;
    int minute = -1;
    int second = -1;
    if (date_raw == NULL || cutoff_ms <= 0) {
        return false;
    }
    /* Strict canonical form: exactly "YYYYMMDDTHHMMSS" (15 chars). */
    if (strlen(date_raw) != 15 || date_raw[8] != 'T') {
        return false;
    }
    /* Fixed-width manual parse: strictly digits at every field position of
     * "YYYYMMDDTHHMMSS" (year 0-3, month 4-5, day 6-7, hour 9-10,
     * minute 11-12, second 13-14). */
    int value = 0;
    for (int offset = 0; offset < 4; ++offset) {
        const char c = date_raw[offset];
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + (c - '0');
    }
    year = value;
    int parsed[5];
    const int starts[5] = { 4, 6, 9, 11, 13 };
    for (int field = 0; field < 5; ++field) {
        value = 0;
        for (int offset = 0; offset < 2; ++offset) {
            const char c = date_raw[starts[field] + offset];
            if (c < '0' || c > '9') {
                return false;
            }
            value = value * 10 + (c - '0');
        }
        parsed[field] = value;
    }
    month = parsed[0];
    day = parsed[1];
    hour = parsed[2];
    minute = parsed[3];
    second = parsed[4];
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 ||
        second > 61 || day < 1 || day > 31 || month < 1 || month > 12 ||
        year < 2020 || year > 2099) {
        return false;
    }

    /* Days since civil epoch 1970-01-01 (Howard Hinnant's algorithm). */
    const int64_t y = year - (month <= 2 ? 1 : 0);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const uint64_t yoe = (uint64_t)(y - era * 400);
    const uint64_t doy = (153U * (uint64_t)(month + (month > 2 ? -3 : 9)) + 2U) / 5U +
                         (uint64_t)(day - 1);
    const uint64_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    const int64_t days = era * 146097LL + (int64_t)doe - 719468LL;

    /* Both sides are UTC epoch ms: the Date attribute is phone UTC and the
     * cutoff is the SNTP-synced wall clock captured at subscription time
     * (callers guarantee a synced clock before invoking this comparison).
     * A one-minute allowance absorbs small phone/device skew for
     * notifications that arrive right at connect time. */

#define ANCS_DATE_SKEW_ALLOWANCE_MS (60LL * 1000LL)
    const int64_t epoch_ms =
        (days * 86400LL + hour * 3600LL + minute * 60LL + second) * 1000LL;
    return epoch_ms < cutoff_ms - ANCS_DATE_SKEW_ALLOWANCE_MS;
#undef ANCS_DATE_SKEW_ALLOWANCE_MS
}

static void finalize_active_notification(void)
{
    const int64_t cutoff = replay_cutoff_ms();
    if (s_worker.active_notification.event_id <= 1U &&
        cutoff > 0 &&
        date_predates_subscription(s_worker.active_notification.date_raw,
                                   cutoff)) {
        s_worker.active_notification.event_flags |= ANCS_EVENT_FLAG_PRE_EXISTING;
        /* Remember the cutoff and this uid so the next reconnect's replay of
         * the same entry is dropped before we spend a Control Point request
         * on it. */
        replay_uid_remember(s_worker.active_notification.uid);
        s_worker.replay_cutoff_ms = cutoff;
        ESP_LOGI(TAG,
                 "replay suppressed uid=%" PRIu32 " date=\"%s\"",
                 s_worker.active_notification.uid,
                 s_worker.active_notification.date_raw);
    }
    (void)notification_sink_publish(
        &s_worker.active_notification, s_client.device_name);
    cache_store(&s_worker.active_notification);
    s_worker.active = false;
    s_worker.active_canceled = false;
}

static void abandon_active_request(void)
{
    s_worker.active = false;
    s_worker.active_canceled = false;
}

static void recover_data_stream(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.ready = false;
    /* The link is about to be torn down (or has already died): the session
     * it belongs to is over, so any escalation queued for it is stale. */
    s_client.reconnect_pending_actions = 0U;
    const bool connected = s_client.connected;
    esp_bd_addr_t remote_bda;
    memcpy(remote_bda, s_client.remote_bda, sizeof(remote_bda));
    taskEXIT_CRITICAL(&s_shared_state_lock);

    set_state(ANCS_STATE_RECOVERING);
    if (connected) {
        (void)esp_ble_gap_disconnect(remote_bda);
    }
}

static esp_err_t write_active_control_request(void)
{
    uint8_t request[CONTROL_REQUEST_MAX];
    size_t request_length = 0;
    const ancs_protocol_error_t protocol_error =
        s_worker.active_request_kind == ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES
            ? ancs_build_get_notification_attributes(s_worker.active_event.uid,
                                                     request,
                                                     sizeof(request),
                                                     &request_length)
            : ancs_build_get_app_attributes(s_worker.active_notification.app_id,
                                            request,
                                            sizeof(request),
                                            &request_length);
    if (protocol_error != ANCS_PROTOCOL_OK) {
        return ESP_ERR_INVALID_SIZE;
    }

    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool connection_valid =
        s_client.ready && s_client.connected &&
        s_client.generation == s_worker.generation &&
        s_client.gattc_if != ESP_GATT_IF_NONE &&
        s_client.control_point_handle != INVALID_HANDLE;
    const uint32_t session_id = s_client.session_id;
    const esp_gatt_if_t gattc_if = s_client.gattc_if;
    const uint16_t conn_id = s_client.conn_id;
    const uint16_t control_point_handle = s_client.control_point_handle;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!connection_valid) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_worker.active_request_kind ==
        ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES) {
        ancs_notification_init(&s_worker.active_notification,
                               session_id,
                               &s_worker.active_event,
                               now_ms());
        ancs_data_parser_init(&s_worker.parser,
                              &s_worker.active_notification,
                              s_worker.active_event.uid,
                              ANCS_ATTR_MASK_REQUIRED);
    } else {
        ancs_app_data_parser_init(&s_worker.app_parser,
                                  &s_worker.active_notification);
    }
    const esp_err_t error = esp_ble_gattc_write_char(
        gattc_if,
        conn_id,
        control_point_handle,
        (uint16_t)request_length,
        request,
        ESP_GATT_WRITE_TYPE_RSP,
        ESP_GATT_AUTH_REQ_NO_MITM);
    if (error == ESP_OK) {
        s_worker.deadline_ms = now_ms() + CONFIG_ANCS_REQUEST_TIMEOUT_MS;
        ESP_LOGI(TAG,
                 "requested kind=%s uid=%" PRIu32 " attempt=%u",
                 s_worker.active_request_kind ==
                         ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES
                     ? "notification"
                     : "app",
                 s_worker.active_event.uid,
                 (unsigned int)(s_worker.attempt + 1U));
    }
    return error;
}

static void finish_canceled_request(void)
{
    s_worker.active = false;
    s_worker.active_canceled = false;
}

static void retry_or_finish_active(int error_code, bool recover_stream)
{
    if (!s_worker.active) {
        return;
    }
    if (!client_ready()) {
        abandon_active_request();
        return;
    }
    if (s_worker.attempt < 1U) {
        s_worker.attempt++;
        const esp_err_t retry_error = write_active_control_request();
        if (retry_error == ESP_OK) {
            return;
        }
        if (retry_error == ESP_ERR_INVALID_STATE) {
            abandon_active_request();
            return;
        }
    }
    if (s_worker.active_request_kind == ACTIVE_REQUEST_APP_ATTRIBUTES) {
        (void)ancs_app_resolver_fail(s_worker.active_notification.app_name,
                                     sizeof(s_worker.active_notification.app_name));
        if (s_worker.active_canceled) {
            finish_canceled_request();
        } else {
            finalize_active_notification();
        }
        if (recover_stream) {
            recover_data_stream();
        }
        return;
    }

    fail_active_request(error_code);
    /* A timed-out attribute request is not a broken link: iOS simply did not
     * answer for this one uid (typically because it is mid-replay and busy).
     * Only a malformed Data Source stream justifies dropping the connection —
     * tearing it down re-triggers the full Notification Center replay, which
     * overflows our queues again and loops forever. Callers pass
     * recover_stream=true only from the parser-error path; timeouts pass it
     * too but are excluded here. */
    if (recover_stream && error_code != ANCS_PROTOCOL_ERR_TIMEOUT) {
        recover_data_stream();
    }
}

static void begin_app_name_resolution(void)
{
    const ancs_app_resolution_t resolution = ancs_app_resolver_begin(
        &s_worker.app_resolver,
        s_worker.active_notification.app_id,
        s_worker.active_notification.app_name,
        sizeof(s_worker.active_notification.app_name));
    if (resolution != ANCS_APP_RESOLUTION_REQUEST_NATIVE) {
        finalize_active_notification();
        return;
    }

    s_worker.active_request_kind = ACTIVE_REQUEST_APP_ATTRIBUTES;
    s_worker.attempt = 0U;
    const esp_err_t error = write_active_control_request();
    if (error == ESP_ERR_INVALID_STATE) {
        abandon_active_request();
    } else if (error != ESP_OK) {
        retry_or_finish_active(ANCS_PROTOCOL_ERR_SEQUENCE, false);
    }
}

static void complete_app_name_resolution(void)
{
    if (s_worker.active_notification.app_name_truncated) {
        finalize_active_notification();
        return;
    }

    char display_name[CONFIG_ANCS_APP_NAME_MAX + 1U];
    memcpy(display_name,
           s_worker.active_notification.app_name,
           sizeof(display_name));
    (void)ancs_app_resolver_complete(
        &s_worker.app_resolver,
        s_worker.active_notification.app_id,
        display_name,
        s_worker.active_notification.app_name,
        sizeof(s_worker.active_notification.app_name));
    finalize_active_notification();
}

static void start_next_request(void)
{
    if (s_worker.active || !client_ready()) {
        return;
    }
    if (!ancs_request_queue_pop(&s_worker.pending, &s_worker.active_event)) {
        return;
    }
    s_worker.active = true;
    s_worker.active_canceled = false;
    s_worker.active_request_kind = ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES;
    s_worker.attempt = 0U;
    const esp_err_t error = write_active_control_request();
    if (error == ESP_ERR_INVALID_STATE) {
        abandon_active_request();
    } else if (error != ESP_OK) {
        retry_or_finish_active(ANCS_PROTOCOL_ERR_SEQUENCE, false);
    }
}

static bool duplicate_event(const ancs_notification_event_t *event, int64_t timestamp)
{
    const bool duplicate =
        s_worker.last_event_valid &&
        s_worker.last_event.event_id == event->event_id &&
        s_worker.last_event.uid == event->uid &&
        s_worker.last_event.event_flags == event->event_flags &&
        s_worker.last_event.category_count == event->category_count &&
        timestamp - s_worker.last_event_ms <= CONFIG_ANCS_DUPLICATE_WINDOW_MS;
    s_worker.last_event = *event;
    s_worker.last_event_ms = timestamp;
    s_worker.last_event_valid = true;
    return duplicate;
}

static void process_notification_event(const ancs_notification_event_t *event)
{
    const int64_t timestamp = now_ms();
    /* Any Notification Source event (even a duplicate or a replay we drop)
     * proves iOS is still pushing to this accessory: refresh the silence
     * watchdog deadline. */
    taskENTER_CRITICAL(&s_shared_state_lock);
    ancs_watchdog_note_event(&s_client.watchdog, (uint64_t)timestamp);
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (duplicate_event(event, timestamp)) {
        ESP_LOGI(TAG,
                 "duplicate suppressed event=%u uid=%" PRIu32,
                 (unsigned int)event->event_id,
                 event->uid);
        return;
    }
    if (event->event_id == 2U) {
        (void)ancs_request_queue_cancel_uid(&s_worker.pending, event->uid);
        if (s_worker.active && s_worker.active_event.uid == event->uid) {
            ESP_LOGI(TAG,
                     "active request canceled; draining response uid=%" PRIu32,
                     event->uid);
            s_worker.active_canceled = true;
        }
        publish_removed(event);
        return;
    }

    /* iOS replays its whole Notification Center as fresh Added events every
     * time we subscribe to Notification Source after a reconnect. Fetching
     * attributes for all of them overflows the request/work queues, and one
     * timed-out Control Point request tears the link down via
     * recover_data_stream() — which triggers another replay, forever. Once we
     * have seen (and dated) a replayed entry in this connection, drop its
     * repeats before queueing them: no Control Point round-trip, no overflow.
     * A brand-new notification carries a uid we have never seen, so it is
     * never dropped here. */
    if (event->event_id <= 1U && replay_uid_known(event->uid)) {
        ESP_LOGI(TAG, "replay pre-filtered uid=%" PRIu32, event->uid);
        return;
    }

    /* Backpressure: while the pending queue is saturated we are already
     * behind on attribute fetches. Replays arrive as one huge burst at
     * subscribe time, so shedding new work here (instead of failing it later
     * with a timeout that drops the whole link) keeps the Control Point
     * pipeline drained at its own pace. */
    if (event->event_id <= 1U &&
        s_worker.pending.count >= CONFIG_ANCS_REQUEST_QUEUE_CAPACITY) {
        ESP_LOGI(TAG, "replay shed (queue full) uid=%" PRIu32, event->uid);
        return;
    }

    if (!ancs_request_queue_push(&s_worker.pending, event)) {
        ancs_notification_t failed;
        ancs_notification_init(
            &failed, current_session_id(), event, timestamp);
        failed.error_code = ANCS_PROTOCOL_ERR_OVERFLOW;
        (void)notification_sink_publish(&failed, s_client.device_name);
        ESP_LOGE(TAG, "request queue full uid=%" PRIu32, event->uid);
    }
}

static void process_data_fragment(data_fragment_t *fragment)
{
    if (fragment == NULL || !s_worker.active) {
        return;
    }
    const ancs_parser_result_t result =
        s_worker.active_request_kind == ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES
            ? ancs_data_parser_feed(
                  &s_worker.parser, fragment->bytes, fragment->length)
            : ancs_app_data_parser_feed(
                  &s_worker.app_parser, fragment->bytes, fragment->length);
    if (result == ANCS_PARSER_COMPLETE) {
        if (s_worker.active_canceled) {
            finish_canceled_request();
        } else if (s_worker.active_request_kind ==
                   ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES) {
            begin_app_name_resolution();
        } else {
            complete_app_name_resolution();
        }
    } else if (result == ANCS_PARSER_ERROR) {
        const int error_code =
            s_worker.active_request_kind ==
                    ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES
                ? s_worker.parser.error_code
                : s_worker.app_parser.error_code;
        if (error_code == ANCS_PROTOCOL_ERR_UID_MISMATCH &&
            s_worker.active_request_kind ==
                ACTIVE_REQUEST_NOTIFICATION_ATTRIBUTES) {
            /* Late-but-valid response to an earlier request that already
             * timed out (typical while iOS is busy mid-replay). ATT answers
             * in order, so this orphan belongs to a uid we no longer care
             * about: drop it and re-arm the parser for the CURRENT request.
             * Treating it as link corruption here would disconnect and
             * re-trigger the full Notification Center replay storm this
             * whole path exists to avoid. */
            if (s_worker.active_canceled) {
                finish_canceled_request();
            } else {
                ESP_LOGW(TAG,
                         "dropped orphan data-source response uid=%" PRIu32
                         " expected=%" PRIu32 "; keeping link",
                         s_worker.parser.response_uid,
                         s_worker.active_event.uid);
                ancs_data_parser_init(&s_worker.parser,
                                      &s_worker.active_notification,
                                      s_worker.active_event.uid,
                                      ANCS_ATTR_MASK_REQUIRED);
            }
            return;
        }
        if (s_worker.active_canceled) {
            finish_canceled_request();
        } else {
            retry_or_finish_active(error_code, true);
        }
    }
}

/* Execute reconnect-ladder escalations decided under the state lock. Runs on
 * the worker task only: bond repair touches NVS and must never run on the
 * Bluedroid callback thread. */
static void execute_reconnect_escalations(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const unsigned actions = s_client.reconnect_pending_actions;
    s_client.reconnect_pending_actions = 0U;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (actions == 0U) {
        return;
    }
    if (actions & ANCS_RECONNECT_ESCALATE_BOND_REPAIR) {
        ESP_LOGW(TAG,
                 "reconnect ladder: repeated auth/encryption failures; "
                 "deleting local bonds and opening the enrollment window");
        const esp_err_t error = ancs_client_replace_enrollment(true);
        if (error != ESP_OK) {
            ESP_LOGE(TAG, "bond repair failed: %s", esp_err_to_name(error));
        }
    }
    if (actions & ANCS_RECONNECT_ESCALATE_STACK_RESET) {
        /* One-shot per failure streak (policy-gated), so a hardware fault
         * cannot reboot-loop. Last resort for wedged controller state that
         * no amount of advertising retries heals. EARLY log bypasses the
         * possibly-stuck buffered console before we pull the plug. */
        ESP_EARLY_LOGE(TAG,
                       "reconnect ladder: %u consecutive failed sessions; "
                       "restarting to rebuild the BLE subsystem",
                       (unsigned int)s_client.reconnect.session_failures);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    }
}

/* Record one failed connection session (a link that never reached ready) and
 * queue whatever escalation the ladder decides. At most once per session:
 * stage timeout, forced reset and the late DISCONNECT event all describe the
 * same dead session. */
static void note_session_failure(ancs_reconnect_failure_t failure)
{
    unsigned actions = 0U;
    unsigned streak = 0U;
    unsigned hard_streak = 0U;
    /* v0.4.23: NVS read outside the critical section (nvs_open_from_partition
     * takes a pthread lock; inside taskENTER_CRITICAL it aborts). */
    const bool owner = owner_persisted_bonded();
    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.reconnect.owner_persisted = owner;
    if (!s_client.session_failure_counted && !s_client.ready_this_session) {
        s_client.session_failure_counted = true;
        actions = ancs_reconnect_note_session_failure(
            &s_client.reconnect, failure, (uint64_t)now_ms());
        streak = s_client.reconnect.session_failures;
        hard_streak = s_client.reconnect.hard_failures;
        s_client.reconnect_pending_actions |= actions;
    }
    const bool counted = actions != 0U || streak != 0U;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (counted) {
        ESP_LOGW(TAG,
                 "session failure class=%u streak=%u hard_streak=%u owner=%u "
                 "escalations=0x%x",
                 (unsigned int)failure, streak, hard_streak,
                 (unsigned int)owner, actions);
    }
}

static void worker_task(void *argument)
{
    (void)argument;
    ancs_request_queue_init(&s_worker.pending);
    ancs_app_resolver_init(&s_worker.app_resolver);
    s_worker.generation = current_generation();

    /* Watchdog: this task drives every recovery deadline. If it ever wedges
     * (e.g. blocked console I/O), TWDT surfaces it in the log instead of a
     * silently deaf device. The loop period is ~50 ms, so the 5 s global
     * timeout only fires on genuine stalls. */
    const esp_err_t wdt_error = esp_task_wdt_add(NULL);
    const bool wdt_subscribed = wdt_error == ESP_OK;
    if (wdt_error != ESP_OK && wdt_error != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "worker watchdog subscription failed: %s",
                 esp_err_to_name(wdt_error));
    }

    for (;;) {
        if (wdt_subscribed) {
            esp_task_wdt_reset();
        }
        check_connection_deadline();
        enroll_timeout_callback(NULL); /* Also covers lost/old timer wakeups. */
        check_advertising_liveness();
        execute_reconnect_escalations();
        const uint32_t generation = current_generation();
        if (s_worker.generation != generation) {
            reset_worker_session(generation);
        }

        work_item_t item = {0};
        if (xQueueReceive(s_client.work_queue, &item, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (item.generation != current_generation()) {
                free_work_item(&item);
                continue;
            }
            switch (item.type) {
            case WORK_NOTIFICATION_EVENT:
                process_notification_event(&item.data.event);
                break;
            case WORK_DATA_FRAGMENT:
                process_data_fragment(item.data.fragment);
                break;
            case WORK_CONTROL_WRITE_RESULT:
                if (item.data.write_status != ESP_GATT_OK) {
                    if (s_worker.active_canceled) {
                        finish_canceled_request();
                    } else {
                        retry_or_finish_active(item.data.write_status, false);
                    }
                }
                break;
            case WORK_SESSION_RESET:
                reset_worker_session(item.generation);
                break;
            default:
                break;
            }
            free_work_item(&item);
        }

        if (s_worker.active && now_ms() >= s_worker.deadline_ms) {
            if (s_worker.active_canceled) {
                /* The notification was Removed mid-fetch (user swiped it
                 * away — routine). iOS legitimately stops answering for a
                 * dead uid; that is NOT a broken link. Ending the request
                 * without teardown avoids a full replay over a tap on the
                 * phone screen. */
                finish_canceled_request();
            } else {
                retry_or_finish_active(ANCS_PROTOCOL_ERR_TIMEOUT, true);
            }
        }
        start_next_request();
    }
}

static void advertising_retry_callback(void *argument)
{
    (void)argument;
    start_advertising();
}

static void enroll_timeout_callback(void *argument)
{
    (void)argument;
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool expired = s_enroll.window_open &&
                         !ble_enroll_window_active(&s_enroll, now);
    if (expired) {
        ble_enroll_close_window(&s_enroll);
    }
    const bool has_bond = ble_enroll_has_bond(&s_enroll);
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (expired && !has_bond) {
        stop_advertising();
        ESP_LOGI(TAG, "enrollment window expired");
    }
}

static void check_advertising_liveness(void)
{
    /* Safety net: advertising is only re-armed from GAP callbacks and a few
     * explicit call sites. If any path ever leaves us disconnected with the
     * controller having stopped (or never started) advertising — e.g. an adv
     * start-complete failure whose retry timer was lost, or a stop that raced
     * a connect attempt — the bonded phone could never see us again after it
     * wandered out of BLE range and came back. Re-arm every worker tick when
     * we should be advertising but are not. */
    taskENTER_CRITICAL(&s_shared_state_lock);
    bool lockout_expired = false;
    if (s_client.pairing_repair_required && !s_client.connected &&
        s_client.last_auth_failure_ms != 0 &&
        now_ms() - s_client.last_auth_failure_ms >= AUTH_REPAIR_LOCKOUT_MS) {
        /* Time-based auto-release: re-open the pairing path once after a long
         * quiet period. Clearing the failure counter means three fresh auth
         * failures inside AUTH_FAILURE_WINDOW_MS are needed to lock us out
         * again, so a hostile peer cannot keep cycling the guard. */
        clear_auth_failure_guard_locked();
        lockout_expired = true;
    }
    const bool stalled = !s_client.connected && !s_client.closing &&
                         !s_client.advertising &&
                         !s_client.advertising_starting &&
                         s_client.adv_config_pending == 0U &&
                         ble_enroll_should_advertise(&s_enroll, now_ms());
    /* Refresh path (upstream-port): advertising looks healthy but the
     * controller may have silently dropped it when a peer connected and
     * was rejected. Periodically stop+restart so the air actually carries
     * advertisements again. */
    const bool refresh_due = !s_client.connected && !s_client.closing &&
                             s_client.advertising &&
                             s_client.adv_config_pending == 0U &&
                             ble_enroll_should_advertise(&s_enroll, now_ms()) &&
                             s_client.advertising_refresh_due_ms != 0 &&
                             now_ms() >= s_client.advertising_refresh_due_ms;
    if (refresh_due) {
        s_client.advertising_refresh_due_ms = 0;
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (lockout_expired) {
        ESP_LOGI(TAG, "pairing repair lockout expired; advertising re-armed");
        publish_state();
    }
    if (stalled) {
        start_advertising();
    }
    if (refresh_due) {
        ESP_LOGI(TAG, "advertising refresh window elapsed; re-arming");
        stop_advertising();
        start_advertising();
    }
}

static void check_connection_deadline(void)
{
    const int64_t now = now_ms();
    esp_bd_addr_t peer;
    uint32_t generation = 0;
    bool watchdog_fire = false;
    taskENTER_CRITICAL(&s_shared_state_lock);
    /* ANCS silence watchdog: a ready link that stops hearing Notification
     * Source events is an iOS accessory session gone deaf (link healthy,
     * zero pushes, no disconnect ever arrives). Only forcing our side of
     * the disconnect makes iOS rebuild the accessory session. Budgeted per
     * streak so a hardware fault cannot disconnect-loop forever. */
    if (s_client.ready && !s_client.closing &&
        ancs_watchdog_due(&s_client.watchdog, (uint64_t)now)) {
        s_client.closing = true;
        watchdog_fire = true;
        memcpy(peer, s_client.remote_bda, sizeof(peer));
    }
    const bool expired = s_client.connected && !s_client.ready &&
        !s_client.closing &&
        ((s_client.stage_deadline_ms != 0 && now >= s_client.stage_deadline_ms) ||
         (s_client.prepare_deadline_ms != 0 && now >= s_client.prepare_deadline_ms));
    const ancs_client_state_t stage = s_client.state;
    if (expired) {
        s_client.closing = true;
        s_client.ready = false;
        s_client.last_stage_error = ESP_ERR_TIMEOUT;
        s_client.discovery_retry_due_ms = 0;
    }
    const bool request_close = s_client.connected && s_client.closing &&
        (watchdog_fire ||
         (s_client.close_attempts < 3U && now >= s_client.close_retry_due_ms));
    if (request_close) {
        ++s_client.close_attempts;
        s_client.close_retry_due_ms = now + 3000;
        generation = s_client.generation;
        memcpy(peer, s_client.remote_bda, sizeof(peer));
    }
    /* Last-resort self-heal: if the link is gone but no DISCONNECT event
     * ever arrived (or it was filtered as stale), connected=true would
     * block advertising forever. After three close attempts plus a full
     * supervision timeout without any disconnect callback, force the local
     * session closed so the advertising watchdog can re-arm. */
    bool force_reset = false;
    esp_gatt_if_t stale_gattc_if = ESP_GATT_IF_NONE;
    uint16_t stale_conn_id = 0;
    if (s_client.connected && !s_client.closing &&
        s_client.session_deadline_ms != 0 &&
        now >= s_client.session_deadline_ms) {
        force_reset = true;
        s_client.session_deadline_ms = 0;
        stale_gattc_if = s_client.gattc_if;
        stale_conn_id = s_client.conn_id;
    } else if (s_client.connected && s_client.closing &&
               s_client.close_attempts >= 3U &&
               s_client.forced_close_grace_ms == 0) {
        s_client.forced_close_grace_ms =
            now + ANCS_FORCED_CLOSE_GRACE_MS;
    } else if (s_client.connected && s_client.closing &&
               s_client.close_attempts >= 3U &&
               s_client.forced_close_grace_ms != 0 &&
               now >= s_client.forced_close_grace_ms) {
        force_reset = true;
        s_client.forced_close_grace_ms = 0;
        s_client.session_deadline_ms = 0;
        stale_gattc_if = s_client.gattc_if;
        stale_conn_id = s_client.conn_id;
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (force_reset) {
        ESP_LOGW(TAG, "forcing stale session closed (no disconnect event)");
        /* The GATT virtual channel of a link whose DISCONNECT event never
         * arrived stays open inside Bluedroid; close it explicitly or every
         * such incident leaks a tcb/conn_id slot forever. */
        if (stale_gattc_if != ESP_GATT_IF_NONE) {
            (void)esp_ble_gattc_close(stale_gattc_if, stale_conn_id);
        }
        note_session_failure(ANCS_RECONNECT_FAIL_TRANSIENT);
        reset_connection_session();
        set_state(ANCS_STATE_RECOVERING);
        schedule_advertising_retry();
    }
    if (expired) {
        ESP_LOGW(TAG, "connection stage timeout stage=%s", ancs_client_state_name(stage));
        note_session_failure(ANCS_RECONNECT_FAIL_TRANSIENT);
        set_state(ANCS_STATE_RECOVERING);
    }
    if (request_close) {
        /* Keep bond and session identity until the actual DISCONNECT callback. */
        if (watchdog_fire) {
            ESP_LOGW(TAG,
                     "ANCS silence watchdog: %u s without any Notification "
                     "Source event; forcing disconnect so iOS rebuilds the "
                     "accessory session (round %u/%u)",
                     (unsigned int)(ANCS_WATCHDOG_SILENCE_MS / 1000),
                     (unsigned int)s_client.watchdog.rounds,
                     (unsigned int)ANCS_WATCHDOG_MAX_ROUNDS);
        }
        const esp_err_t error = esp_ble_gap_disconnect(peer);
        if (error != ESP_OK) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            if (s_client.generation == generation) {
                s_client.last_stage_error = error;
            }
            taskEXIT_CRITICAL(&s_shared_state_lock);
            ESP_LOGW(TAG, "link close command failed code=%d", (int)error);
        }
    }
}

static void enroll_button_callback(void *argument)
{
    (void)argument;
    const bool pressed = gpio_get_level(CONFIG_ANCS_ENROLL_BOOT_GPIO) == 0;
    bool should_open = false;
    ancs_client_boot_held_callback_t boot_held_callback = NULL;
    void *boot_held_callback_context = NULL;
    taskENTER_CRITICAL(&s_shared_state_lock);
    should_open = ble_enroll_button_update(&s_enroll_button, pressed, now_ms());
    if (should_open) {
        boot_held_callback = s_client.boot_held_callback;
        boot_held_callback_context = s_client.boot_held_callback_context;
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (should_open) {
        if (boot_held_callback != NULL) {
            boot_held_callback(boot_held_callback_context);
        }
        (void)ancs_client_request_enroll();
    }
}

static void discovery_retry_callback(void *argument)
{
    (void)argument;
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool current = s_client.connected && !s_client.closing &&
        s_client.discovery_retry_generation == s_client.generation &&
        s_client.discovery_retry_due_ms != 0 &&
        now >= s_client.discovery_retry_due_ms;
    if (current) {
        s_client.discovery_retry_due_ms = 0;
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (current) {
        start_discovery();
    }
}

static void schedule_advertising_retry(void)
{
    const uint32_t random_value = esp_random();
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (s_client.connected || s_client.advertising ||
        s_client.advertising_starting ||
        !ble_enroll_should_advertise(&s_enroll, now_ms())) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    const uint32_t delay_ms = ancs_reconnect_advertise_delay_ms(
        &s_client.reconnect, random_value);
    taskEXIT_CRITICAL(&s_shared_state_lock);
    ESP_LOGI(TAG, "advertising retry scheduled in %u ms", (unsigned int)delay_ms);
    (void)esp_timer_stop(s_client.advertising_retry_timer);
    (void)esp_timer_start_once(
        s_client.advertising_retry_timer, (uint64_t)delay_ms * 1000U);
}

static void schedule_discovery_retry(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (!s_client.connected || s_client.closing ||
        !s_client.session_authenticated || s_client.discovery_in_progress ||
        s_client.discovery_retry_due_ms != 0) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    s_client.last_stage_error = ESP_FAIL;
    if (s_client.discovery_attempt >= ANCS_DISCOVERY_RETRIES) {
        s_client.stage_deadline_ms = now_ms(); /* Worker safely closes the link. */
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    const uint32_t delay_ms = s_client.discovery_attempt++ == 0 ? 2000 : 5000;
    s_client.discovery_retry_generation = s_client.generation;
    s_client.discovery_retry_due_ms = now_ms() + delay_ms;
    s_client.stage_deadline_ms = s_client.discovery_retry_due_ms + ANCS_DISCOVERY_TIMEOUT_MS;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    (void)esp_timer_stop(s_client.discovery_retry_timer);
    (void)esp_timer_start_once(s_client.discovery_retry_timer,
                              (uint64_t)delay_ms * 1000U);
}

static void start_advertising(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (s_client.connected || s_client.advertising ||
        s_client.advertising_starting || s_client.adv_config_pending != 0U ||
        !ble_enroll_should_advertise(&s_enroll, now_ms())) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    if (!hid_server_is_ready()) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        schedule_advertising_retry();
        return;
    }
    s_client.advertising_starting = true;
    /* Arm the periodic refresh so a controller-side silent stop (any
     * incoming connection, even a rejected one) heals within one window. */
    s_client.advertising_refresh_due_ms = now_ms() + ADVERTISING_REFRESH_MS;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    const esp_err_t error = esp_ble_gap_start_advertising(&s_adv_params);
    if (error != ESP_OK) {
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.advertising_starting = false;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        ESP_LOGE(TAG, "advertising start call failed: %s", esp_err_to_name(error));
        schedule_advertising_retry();
    }
}

static void stop_advertising(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool active = s_client.advertising || s_client.advertising_starting;
    s_client.advertising = false;
    s_client.advertising_starting = false;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (active) {
        (void)esp_ble_gap_stop_advertising();
    }
}

static void maybe_start_discovery(void)
{
    start_discovery();
}

static void start_discovery(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (!s_client.connected || s_client.closing ||
        !s_client.session_authenticated || !s_client.link_encrypted || !s_client.mtu_ready ||
        s_client.ready || s_client.gattc_if == ESP_GATT_IF_NONE ||
        s_client.discovery_in_progress) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    const esp_gatt_if_t gattc_if = s_client.gattc_if;
    const uint16_t conn_id = s_client.conn_id;
    s_client.ready = false;
    s_client.data_source_subscribed = false;
    s_client.notification_source_subscribed = false;
    s_client.notification_source_handle = INVALID_HANDLE;
    s_client.source_subscribed_at_ms = 0;
    s_client.wall_clock_valid = false;
    s_client.source_subscribed_monotonic_ms = 0;
    s_client.data_source_handle = INVALID_HANDLE;
    s_client.control_point_handle = INVALID_HANDLE;
    s_client.data_source_cccd_handle = INVALID_HANDLE;
    s_client.notification_source_cccd_handle = INVALID_HANDLE;
    s_client.service_found = false;
    s_client.discovery_in_progress = true;
    s_client.discovery_retry_due_ms = 0;
    s_client.stage_deadline_ms = now_ms() + ANCS_DISCOVERY_TIMEOUT_MS;
    taskEXIT_CRITICAL(&s_shared_state_lock);

    esp_bt_uuid_t uuid = {
        .len = ESP_UUID_LEN_128,
    };
    memcpy(uuid.uuid.uuid128, ANCS_SERVICE_UUID, sizeof(ANCS_SERVICE_UUID));
    transition(ANCS_SIGNAL_DISCOVERY_STARTED);
    const esp_err_t error =
        esp_ble_gattc_search_service(gattc_if, conn_id, &uuid);
    if (error != ESP_OK) {
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.discovery_in_progress = false;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        ESP_LOGE(TAG, "ANCS search start failed: %s", esp_err_to_name(error));
        set_state(ANCS_STATE_RECOVERING);
        schedule_discovery_retry();
    }
}

static esp_err_t write_cccd(uint16_t characteristic_handle, uint16_t *saved_handle)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const esp_gatt_if_t gattc_if = s_client.gattc_if;
    const uint16_t conn_id = s_client.conn_id;
    const uint16_t service_start_handle = s_client.service_start_handle;
    const uint16_t service_end_handle = s_client.service_end_handle;
    taskEXIT_CRITICAL(&s_shared_state_lock);

    uint16_t count = 0;
    esp_gatt_status_t status = esp_ble_gattc_get_attr_count(
        gattc_if,
        conn_id,
        ESP_GATT_DB_DESCRIPTOR,
        service_start_handle,
        service_end_handle,
        characteristic_handle,
        &count);
    if (status != ESP_GATT_OK || count == 0U) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_gattc_descr_elem_t *descriptors =
        calloc(count, sizeof(esp_gattc_descr_elem_t));
    if (descriptors == NULL) {
        return ESP_ERR_NO_MEM;
    }
    status = esp_ble_gattc_get_all_descr(gattc_if,
                                         conn_id,
                                         characteristic_handle,
                                         descriptors,
                                         &count,
                                         0);
    uint16_t cccd_handle = INVALID_HANDLE;
    if (status == ESP_GATT_OK) {
        for (uint16_t index = 0; index < count; ++index) {
            if (descriptors[index].uuid.len == ESP_UUID_LEN_16 &&
                descriptors[index].uuid.uuid.uuid16 ==
                    ESP_GATT_UUID_CHAR_CLIENT_CONFIG) {
                cccd_handle = descriptors[index].handle;
                break;
            }
        }
    }
    free(descriptors);
    if (cccd_handle == INVALID_HANDLE) {
        return ESP_ERR_NOT_FOUND;
    }

    const uint8_t enable_notification[2] = {0x01, 0x00};
    *saved_handle = cccd_handle;
    return esp_ble_gattc_write_char_descr(gattc_if,
                                          conn_id,
                                          cccd_handle,
                                          sizeof(enable_notification),
                                          (uint8_t *)enable_notification,
                                          ESP_GATT_WRITE_TYPE_RSP,
                                          ESP_GATT_AUTH_REQ_NO_MITM);
}

static void begin_data_source_subscription(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (!s_client.connected || s_client.closing || !s_client.session_authenticated) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    s_client.stage_deadline_ms = now_ms() + ANCS_SUBSCRIBE_TIMEOUT_MS;
    s_client.pending_notify_handle = s_client.data_source_handle;
    s_client.pending_notify_generation = s_client.generation;
    const esp_gatt_if_t gattc_if = s_client.gattc_if;
    const uint16_t data_source_handle = s_client.data_source_handle;
    esp_bd_addr_t remote_bda;
    memcpy(remote_bda, s_client.remote_bda, sizeof(remote_bda));
    taskEXIT_CRITICAL(&s_shared_state_lock);

    transition(ANCS_SIGNAL_DATA_SUBSCRIBE_STARTED);
    const esp_err_t error = esp_ble_gattc_register_for_notify(
        gattc_if, remote_bda, data_source_handle);
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "Data Source register failed: %s", esp_err_to_name(error));
        set_state(ANCS_STATE_RECOVERING);
        schedule_discovery_retry();
    }
}

static void begin_notification_source_subscription(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (!s_client.connected || s_client.closing || !s_client.session_authenticated) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    s_client.stage_deadline_ms = now_ms() + ANCS_SUBSCRIBE_TIMEOUT_MS;
    s_client.pending_notify_handle = s_client.notification_source_handle;
    s_client.pending_notify_generation = s_client.generation;
    const esp_gatt_if_t gattc_if = s_client.gattc_if;
    const uint16_t notification_source_handle =
        s_client.notification_source_handle;
    esp_bd_addr_t remote_bda;
    memcpy(remote_bda, s_client.remote_bda, sizeof(remote_bda));
    taskEXIT_CRITICAL(&s_shared_state_lock);

    const esp_err_t error = esp_ble_gattc_register_for_notify(
        gattc_if,
        remote_bda,
        notification_source_handle);
    if (error != ESP_OK) {
        ESP_LOGE(TAG,
                 "Notification Source register failed: %s",
                 esp_err_to_name(error));
        set_state(ANCS_STATE_RECOVERING);
        schedule_discovery_retry();
    }
}

static void discover_characteristics(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool discovery_valid =
        s_client.connected && !s_client.closing && s_client.session_authenticated &&
        s_client.service_found &&
        s_client.gattc_if != ESP_GATT_IF_NONE;
    const uint32_t generation = s_client.generation;
    const esp_gatt_if_t gattc_if = s_client.gattc_if;
    const uint16_t conn_id = s_client.conn_id;
    const uint16_t service_start_handle = s_client.service_start_handle;
    const uint16_t service_end_handle = s_client.service_end_handle;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!discovery_valid) {
        return;
    }

    uint16_t count = 0;
    esp_gatt_status_t status = esp_ble_gattc_get_attr_count(
        gattc_if,
        conn_id,
        ESP_GATT_DB_CHARACTERISTIC,
        service_start_handle,
        service_end_handle,
        INVALID_HANDLE,
        &count);
    if (status != ESP_GATT_OK || count == 0U) {
        set_state(ANCS_STATE_RECOVERING);
        schedule_discovery_retry();
        return;
    }

    esp_gattc_char_elem_t *characteristics =
        calloc(count, sizeof(esp_gattc_char_elem_t));
    if (characteristics == NULL) {
        set_state(ANCS_STATE_RECOVERING);
        schedule_discovery_retry();
        return;
    }
    status = esp_ble_gattc_get_all_char(gattc_if,
                                        conn_id,
                                        service_start_handle,
                                        service_end_handle,
                                        characteristics,
                                        &count,
                                        0);
    uint16_t notification_source_handle = INVALID_HANDLE;
    uint16_t data_source_handle = INVALID_HANDLE;
    uint16_t control_point_handle = INVALID_HANDLE;
    if (status == ESP_GATT_OK) {
        for (uint16_t index = 0; index < count; ++index) {
            const esp_gattc_char_elem_t *characteristic = &characteristics[index];
            if (uuid_equal(&characteristic->uuid, NOTIFICATION_SOURCE_UUID) &&
                (characteristic->properties & ESP_GATT_CHAR_PROP_BIT_NOTIFY) != 0U) {
                notification_source_handle = characteristic->char_handle;
            } else if (uuid_equal(&characteristic->uuid, DATA_SOURCE_UUID) &&
                       (characteristic->properties &
                        ESP_GATT_CHAR_PROP_BIT_NOTIFY) != 0U) {
                data_source_handle = characteristic->char_handle;
            } else if (uuid_equal(&characteristic->uuid, CONTROL_POINT_UUID) &&
                       (characteristic->properties &
                        ESP_GATT_CHAR_PROP_BIT_WRITE) != 0U) {
                control_point_handle = characteristic->char_handle;
            }
        }
    }
    free(characteristics);

    if (notification_source_handle == INVALID_HANDLE ||
        data_source_handle == INVALID_HANDLE ||
        control_point_handle == INVALID_HANDLE) {
        ESP_LOGW(TAG, "ANCS service is missing required characteristics");
        invalidate_ancs_handles();
        set_state(ANCS_STATE_RECOVERING);
        schedule_discovery_retry();
        return;
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool still_valid =
        s_client.connected && s_client.generation == generation &&
        s_client.service_start_handle == service_start_handle &&
        s_client.service_end_handle == service_end_handle;
    if (still_valid) {
        s_client.notification_source_handle = notification_source_handle;
        s_client.data_source_handle = data_source_handle;
        s_client.control_point_handle = control_point_handle;
        s_client.discovery_attempt = 0U;
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!still_valid) {
        return;
    }
    begin_data_source_subscription();
}

static void reset_connection_session(void)
{
    /* Ownership survives a disconnect: if we ever completed MITM pairing,
     * keep the enroll state's has_bond set so advertising stays alive and
     * the owner's automatic reconnect is admitted after the link drops.
     * (ble_enroll_clear_bond may have run mid-session when a rotated RPA
     * failed to match the raw-address bond list; re-assert from the NVS
     * flag here.) */
    bool persisted_owner = false;
    const bool owner =
        provision_store_load_owner_bonded(&persisted_owner) == ESP_OK &&
        persisted_owner;
    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.connected = false;
    s_client.bonded = false;
    /* The session is over: disarm the silence watchdog but keep its round
     * counter — a deaf accessory session spans reconnects, and the streak
     * only clears when a session actually reaches ready again. */
    ancs_watchdog_disarm(&s_client.watchdog);
    /* A fresh session invalidates any escalation queued for the old one:
     * if a new link already succeeded while the worker tick was pending,
     * executing a stale bond-wipe/restart would punish a healthy session. */
    s_client.reconnect_pending_actions = 0U;
    if (owner && !ble_enroll_has_bond(&s_enroll)) {
        const uint8_t owner_addr[ESP_BD_ADDR_LEN] = {0};
        ble_enroll_note_bonded(&s_enroll, owner_addr);
    }
    s_client.session_authenticated = false;
    s_client.link_encrypted = false;
    s_client.closing = false;
    s_client.close_attempts = 0;
    s_client.close_retry_due_ms = 0;
    s_client.mtu_ready = false;
    s_client.stage_deadline_ms = 0;
    s_client.prepare_deadline_ms = 0;
    s_client.session_deadline_ms = 0;
    s_client.forced_close_grace_ms = 0;
    s_client.discovery_retry_due_ms = 0;
    s_client.discovery_attempt = 0;
    const uint32_t generation = ++s_client.generation;
    invalidate_ancs_handles_locked();
    taskEXIT_CRITICAL(&s_shared_state_lock);
    work_item_t reset = {
        .type = WORK_SESSION_RESET,
        .generation = generation,
    };
    (void)enqueue_work(&reset);
}

static void handle_service_changed(void)
{
    ESP_LOGW(TAG, "GATT Service Changed received; invalidating ANCS handles");
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (!s_client.connected || s_client.closing) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return;
    }
    s_client.prepare_deadline_ms = now_ms() + ANCS_PREPARE_TIMEOUT_MS;
    s_client.discovery_retry_due_ms = 0;
    s_client.discovery_attempt = 0;
    const uint32_t generation = ++s_client.generation;
    invalidate_ancs_handles_locked();
    taskEXIT_CRITICAL(&s_shared_state_lock);
    work_item_t reset = {
        .type = WORK_SESSION_RESET,
        .generation = generation,
    };
    (void)enqueue_work(&reset);
    transition(ANCS_SIGNAL_SERVICE_CHANGED);
    start_discovery();
}

static void gap_event_handler(esp_gap_ble_cb_event_t event,
                              esp_ble_gap_cb_param_t *parameter)
{
    switch (event) {
    case ESP_GAP_BLE_SET_LOCAL_PRIVACY_COMPLETE_EVT:
        if (parameter->local_privacy_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGE(TAG,
                     "local privacy configuration failed status=0x%x",
                     parameter->local_privacy_cmpl.status);
            s_adv_params.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.adv_config_pending = ADV_DATA_PENDING | SCAN_RESPONSE_PENDING;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (esp_ble_gap_config_adv_data(&s_adv_data) != ESP_OK) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.adv_config_pending &= (uint8_t)~ADV_DATA_PENDING;
            taskEXIT_CRITICAL(&s_shared_state_lock);
        }
        if (esp_ble_gap_config_adv_data(&s_scan_response) != ESP_OK) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.adv_config_pending &= (uint8_t)~SCAN_RESPONSE_PENDING;
            taskEXIT_CRITICAL(&s_shared_state_lock);
        }
        start_advertising();
        break;

    case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.adv_config_pending &= (uint8_t)~ADV_DATA_PENDING;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        start_advertising();
        break;

    case ESP_GAP_BLE_SCAN_RSP_DATA_SET_COMPLETE_EVT:
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.adv_config_pending &= (uint8_t)~SCAN_RESPONSE_PENDING;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        start_advertising();
        break;

    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT: {
        const bool start_succeeded =
            parameter->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS;
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.advertising_starting = false;
        const bool connected = s_client.connected;
        const bool allowed =
            ble_enroll_should_advertise(&s_enroll, now_ms());
        const bool stop_disallowed = start_succeeded && !connected && !allowed;
        if (start_succeeded && !connected && allowed) {
            s_client.advertising = true;
            ancs_reconnect_advertise_ok(&s_client.reconnect);
        } else {
            s_client.advertising = false;
        }
        taskEXIT_CRITICAL(&s_shared_state_lock);

        if (start_succeeded) {
            if (connected || stop_disallowed) {
                (void)esp_ble_gap_stop_advertising();
            } else if (current_state() == ANCS_STATE_BOOT) {
                transition(ANCS_SIGNAL_BOOT_COMPLETE);
            } else {
                set_state(ANCS_STATE_ADVERTISING);
            }
        } else {
            ESP_LOGE(TAG,
                     "advertising failed status=0x%x",
                     parameter->adv_start_cmpl.status);
            schedule_advertising_retry();
        }
        break;
    }

    case ESP_GAP_BLE_SEC_REQ_EVT:
    {
        /* The bonded iPhone's LE Secure Connections request arrives with a
         * rotated RPA that never matches the address captured at pairing
         * time, so answering it from a raw-address bond lookup rejected our
         * own owner. Accept the request whenever we are not in the permanent
         * repair lockout: identity is proven by the MITM-protected pairing
         * itself (static PIN), and a stranger fails there without bonding. */
        taskENTER_CRITICAL(&s_shared_state_lock);
        const bool locked = s_client.pairing_repair_required;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        const bool allowed = !locked;
        (void)esp_ble_gap_security_rsp(
            parameter->ble_security.ble_req.bd_addr, allowed);
        if (!allowed) {
            ESP_LOGW(TAG, "rejected security request during pairing repair lockout");
            (void)esp_ble_gap_disconnect(parameter->ble_security.ble_req.bd_addr);
        }
        break;
    }

    case ESP_GAP_BLE_AUTH_CMPL_EVT:
        /* v0.4.22: the AUTH_CMPL event can arrive before the GATT OPEN_EVT
         * fires, so s_client.remote_bda may not yet match the peer. Accept
         * the authentication if the peer is the owner (has a bond or the
         * persisted owner flag), and update remote_bda from the auth event.
         * This fixes the "ignored authentication event from stale peer" loop
         * that caused the encrypting stage to timeout on every reconnect. */
        if (!authentication_event_matches(
                parameter->ble_security.auth_cmpl.bd_addr)) {
            const bool owner = owner_persisted_bonded();
            const bool has_bond = current_bond_count() > 0;
            taskENTER_CRITICAL(&s_shared_state_lock);
            const bool can_accept = !s_client.closing &&
                !s_client.session_authenticated &&
                (owner || has_bond);
            if (can_accept) {
                memcpy(s_client.remote_bda,
                       parameter->ble_security.auth_cmpl.bd_addr,
                       sizeof(esp_bd_addr_t));
                s_client.connected = true;
            }
            taskEXIT_CRITICAL(&s_shared_state_lock);
            if (!can_accept) {
                ESP_LOGW(TAG, "ignored authentication event from stale peer");
                break;
            }
            ESP_LOGI(TAG, "accepted authentication from owner peer (remote_bda updated)");
        }
        if (parameter->ble_security.auth_cmpl.success) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.bonded = true;
            s_client.session_authenticated = true;
            s_client.link_encrypted = true; /* Successful requested MITM encryption. */
            s_client.stage_deadline_ms = now_ms() + ANCS_DISCOVERY_TIMEOUT_MS;
            clear_auth_failure_guard_locked();
            ble_enroll_note_bonded(
                &s_enroll, parameter->ble_security.auth_cmpl.bd_addr);
            taskEXIT_CRITICAL(&s_shared_state_lock);
            /* Persist ownership: the Bluedroid bond entry is keyed by this
             * (soon-to-be-rotated) RPA and will not resolve on the next
             * reconnect or reboot. Without this flag every power cycle read
             * as "no owner" and demanded a manual re-pairing. */
            (void)provision_store_save_owner_bonded(true);
            (void)esp_timer_stop(s_client.enroll_timer);
            stop_advertising();
            /* Upstream-port: ask the owner for Apple-recommended connection
             * parameters (30-45 ms interval, 6 s supervision timeout) so
             * ANCS notifications stay low-latency and the link tolerates
             * interference before iOS declares it lost. */
            esp_ble_conn_update_params_t connection_params = {
                .min_int = CONNECTION_INTERVAL_MIN_UNITS,
                .max_int = CONNECTION_INTERVAL_MAX_UNITS,
                .latency = 0,
                .timeout = CONNECTION_SUPERVISION_TIMEOUT_UNITS,
            };
            memcpy(connection_params.bda,
                   parameter->ble_security.auth_cmpl.bd_addr,
                   sizeof(esp_bd_addr_t));
            if (esp_ble_gap_update_conn_params(&connection_params) != ESP_OK) {
                ESP_LOGW(TAG, "connection parameter update request failed");
            }
            transition(ANCS_SIGNAL_BONDED);
            ESP_LOGI(TAG,
                     "encryption and bonding complete auth_mode=0x%x addr_type=%u",
                     parameter->ble_security.auth_cmpl.auth_mode,
                     parameter->ble_security.auth_cmpl.addr_type);
            maybe_start_discovery();
        } else {
            const int64_t failure_at_ms = now_ms();
            const bool missing_local_bond = current_bond_count() == 0;
            /* NVS read outside the critical section (see owner_persisted_locked). */
            const bool persisted_owner = owner_persisted_bonded();
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.auth_error =
                parameter->ble_security.auth_cmpl.fail_reason;
            s_client.last_auth_error = s_client.auth_error;
            s_client.last_auth_error_at_ms = (uint64_t)failure_at_ms;
            s_client.auth_failed_this_session = true;
            const int auth_error = s_client.auth_error;
            const bool repair_required =
                record_auth_failure_locked(failure_at_ms,
                                           missing_local_bond,
                                           persisted_owner);
            const uint8_t failure_count =
                s_client.auth_failure_count;
            taskEXIT_CRITICAL(&s_shared_state_lock);
            ESP_LOGE(TAG,
                     "authentication failed reason=0x%x count=%u",
                     auth_error,
                     (unsigned int)failure_count);
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.closing = true;
            s_client.session_authenticated = false;
            s_client.link_encrypted = false;
            s_client.ready = false;
            s_client.discovery_retry_due_ms = 0;
            taskEXIT_CRITICAL(&s_shared_state_lock);
            set_state(ANCS_STATE_RECOVERING);
            publish_state();
            (void)esp_ble_gap_disconnect(
                parameter->ble_security.auth_cmpl.bd_addr);
            if (repair_required) {
                (void)esp_timer_stop(s_client.enroll_timer);
                stop_advertising();
                ESP_LOGE(TAG,
                         "authentication protection active; explicitly request enrollment to retry; bonds were not erased");
            } else {
                schedule_advertising_retry();
            }
        }
        break;

    case ESP_GAP_BLE_REMOVE_BOND_DEV_COMPLETE_EVT: {
        if (parameter->remove_bond_dev_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.replace_pending = false;
            s_client.last_replace_error = ESP_FAIL;
            taskEXIT_CRITICAL(&s_shared_state_lock);
            const int remaining = sync_existing_ble_bond();
            ESP_LOGE(TAG,
                     "BLE bond removal failed status=0x%x",
                     parameter->remove_bond_dev_cmpl.status);
            if (remaining > 0) {
                start_advertising();
            }
            break;
        }
        const int remaining = sync_existing_ble_bond();
        /* NVS read outside the critical section (see owner_persisted_locked). */
        const bool persisted_owner_after_wipe = owner_persisted_bonded();
        bool should_open = false;
        taskENTER_CRITICAL(&s_shared_state_lock);
        if (remaining == 0) {
            should_open = s_client.replace_pending;
            s_client.last_replace_error = ESP_OK;
        }
        /* A mid-session stale-bond wipe is not an explicit replacement:
         * with a persisted owner, keep advertising as owned and let the
         * phone re-pair transparently instead of demanding manual pairing. */
        if (should_open && persisted_owner_after_wipe) {
            should_open = false;
        }
        s_client.replace_pending = false;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (should_open) {
            const esp_err_t enroll_error = open_replacement_window();
            if (enroll_error != ESP_OK) {
                taskENTER_CRITICAL(&s_shared_state_lock);
                s_client.last_replace_error = enroll_error;
                taskEXIT_CRITICAL(&s_shared_state_lock);
            }
        }
        break;
    }

    case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
        ESP_LOGI(TAG,
                 "connection parameters status=0x%x requested=%u-%u "
                 "interval_units=%u interval_us=%" PRIu32
                 " latency=%u timeout_ms=%" PRIu32,
                 parameter->update_conn_params.status,
                 parameter->update_conn_params.min_int,
                 parameter->update_conn_params.max_int,
                 parameter->update_conn_params.conn_int,
                 (uint32_t)parameter->update_conn_params.conn_int * 1250U,
                 parameter->update_conn_params.latency,
                 (uint32_t)parameter->update_conn_params.timeout * 10U);
        break;

    case ESP_GAP_BLE_NC_REQ_EVT:
        ESP_LOGE(TAG, "unexpected numeric comparison request rejected");
        (void)esp_ble_confirm_reply(
            parameter->ble_security.ble_req.bd_addr, false);
        break;

    case ESP_GAP_BLE_PASSKEY_REQ_EVT: {
        /* iOS (initiator) asks US to enter ITS passkey. Our IO capability is
         * ESP_IO_CAP_OUT, so Bluedroid would otherwise sit and wait for a
         * numeric input that can never happen on a headless board — the
         * pairing stalls and Settings shows a spinner forever. We do not use
         * the initiator's key (our own static PIN is what authenticates us),
         * so reply with our configured passkey to complete the exchange. */
        const uint32_t passkey = ancs_client_ble_passkey();
        ESP_LOGI(TAG, "peer passkey requested; replying with configured PIN");
        (void)esp_ble_passkey_reply(
            parameter->ble_security.key_notif.bd_addr, true, passkey);
        break;
    }

    case ESP_GAP_BLE_PASSKEY_NOTIF_EVT:
        ESP_LOGI(TAG, "pairing PIN requested; consult the authorized setup page");
        break;

    default:
        break;
    }
}

static void handle_gattc_event(esp_gattc_cb_event_t event,
                               esp_gatt_if_t gattc_if,
                               esp_ble_gattc_cb_param_t *parameter)
{
    switch (event) {
    case ESP_GATTC_REG_EVT:
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.gattc_if = gattc_if;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        ESP_ERROR_CHECK(esp_ble_gap_set_device_name(s_client.device_name));
        ESP_ERROR_CHECK(esp_ble_gap_config_local_privacy(true));
        break;

    case ESP_GATTC_CONNECT_EVT: {
        if (!connection_peer_allowed(parameter->connect.remote_bda)) {
            ESP_LOGW(TAG, "rejected connection from unauthorized peer");
            (void)esp_ble_gap_disconnect(parameter->connect.remote_bda);
            /* Upstream-port: the controller stopped advertising to serve
             * this (now rejected) connection; our cached flag is stale.
             * Clear it and re-arm instead of waiting for a GAP event that
             * never arrives for foreign connections. */
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.advertising = false;
            s_client.advertising_starting = false;
            taskEXIT_CRITICAL(&s_shared_state_lock);
            schedule_advertising_retry();
            break;
        }
        bool reclaimed = false;
        ancs_client_state_t reclaimed_stage = ANCS_STATE_BOOT;
        esp_gatt_if_t old_gattc_if = ESP_GATT_IF_NONE;
        uint16_t old_conn_id = 0;
        taskENTER_CRITICAL(&s_shared_state_lock);
        if (s_client.connected) {
            const bool zombie = !s_client.closing &&
                s_client.stage_deadline_ms != 0 &&
                now_ms() >= s_client.stage_deadline_ms;
            if (!zombie) {
                /* The controller stopped advertising to serve this
                 * connection; our cached flag is stale. Clear it here and
                 * re-arm below instead of waiting for the periodic refresh. */
                s_client.advertising = false;
                s_client.advertising_starting = false;
                taskEXIT_CRITICAL(&s_shared_state_lock);
                /* A second live link while we still hold a healthy session
                 * must be explicitly rejected: silently ignoring it leaves
                 * the new ACL dangling until iOS gives up, and every retry
                 * repeats the stall ("phone came back but cannot connect
                 * for minutes"). */
                ESP_LOGW(TAG,
                         "rejecting second connection while session alive "
                         "stage=%s",
                         ancs_client_state_name(s_client.state));
                (void)esp_ble_gap_disconnect(parameter->connect.remote_bda);
                schedule_advertising_retry();
                break;
            }
            /* Stale session: a previous link died without delivering a
             * DISCONNECT event (or was refused before authenticating), yet
             * connected=true still blocks start_advertising(). A fresh
             * CONNECT from the owner must reclaim the session instead of
             * being ignored, otherwise the device goes dark forever
             * ("manual tap in Settings does nothing"). */
            reclaimed = true;
            reclaimed_stage = s_client.state;
            old_gattc_if = s_client.gattc_if;
            old_conn_id = s_client.conn_id;
        }
        ++s_client.generation;
        s_client.session_authenticated = false;
        s_client.link_encrypted = false;
        /* Fresh session (connect or reclaim): disarm the silence watchdog;
         * it re-arms when this session reaches ready. */
        ancs_watchdog_disarm(&s_client.watchdog);
        s_client.closing = false;
        s_client.close_attempts = 0;
        s_client.close_retry_due_ms = 0;
        s_client.mtu_ready = false;
        s_client.discovery_in_progress = false;
        s_client.discovery_attempt = 0;
        s_client.discovery_retry_due_ms = 0;
        s_client.ready = false;
        s_client.last_stage_error = 0;
        s_client.ready_this_session = false;
        s_client.session_failure_counted = false;
        s_client.auth_failed_this_session = false;
        /* Fresh link: drop escalations queued for the previous session so a
         * bond-wipe/restart decided for a dead link cannot fire against this
         * one before its outcome is known. */
        s_client.reconnect_pending_actions = 0U;
        s_client.prepare_deadline_ms = now_ms() + ANCS_PREPARE_TIMEOUT_MS;
        s_client.stage_deadline_ms = now_ms() + ANCS_AUTH_TIMEOUT_MS;
        s_client.session_deadline_ms = now_ms() + ANCS_SESSION_CEILING_MS;
        s_client.forced_close_grace_ms = 0;
        invalidate_ancs_handles_locked();
        memcpy(s_client.remote_bda,
               parameter->connect.remote_bda,
               sizeof(esp_bd_addr_t));
        s_client.remote_addr_type = parameter->connect.ble_addr_type;
        s_client.conn_id = parameter->connect.conn_id;
        s_client.connected = true;
        s_client.advertising = false;
        s_client.advertising_starting = false;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (reclaimed) {
            ESP_LOGW(TAG,
                     "reclaiming stale session stage=%s for fresh connection",
                     ancs_client_state_name(reclaimed_stage));
            /* The dead link's GATT virtual channel never got its CLOSE (no
             * DISCONNECT event ran the teardown); release it so conn_id and
             * tcb slots cannot leak across reclaims. */
            if (old_gattc_if != ESP_GATT_IF_NONE) {
                (void)esp_ble_gattc_close(old_gattc_if, old_conn_id);
            }
        }
        transition(ANCS_SIGNAL_CONNECTED);

        esp_ble_gatt_creat_conn_params_t connection = {0};
        memcpy(connection.remote_bda,
               parameter->connect.remote_bda,
               sizeof(esp_bd_addr_t));
        connection.remote_addr_type = parameter->connect.ble_addr_type;
        connection.own_addr_type = s_adv_params.own_addr_type;
        connection.is_direct = true;
        connection.is_aux = false;
        connection.phy_mask = 0;
        const esp_err_t error =
            esp_ble_gattc_enh_open(gattc_if, &connection);
        if (error != ESP_OK) {
            ESP_LOGE(TAG, "GATT virtual connection failed: %s", esp_err_to_name(error));
            (void)esp_ble_gap_disconnect(parameter->connect.remote_bda);
        }
        break;
    }

    case ESP_GATTC_OPEN_EVT:
        if (!connection_event_matches(
                parameter->open.conn_id,
                parameter->open.remote_bda)) {
            ESP_LOGW(TAG, "ignored GATT open event from stale peer");
            break;
        }
        if (parameter->open.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "GATT open failed status=0x%x", parameter->open.status);
            (void)esp_ble_gap_disconnect(parameter->open.remote_bda);
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.conn_id = parameter->open.conn_id;
        memcpy(s_client.remote_bda,
               parameter->open.remote_bda,
               sizeof(esp_bd_addr_t));
        taskEXIT_CRITICAL(&s_shared_state_lock);
        transition(ANCS_SIGNAL_ENCRYPTION_STARTED);
        /* A bonded iPhone reconnects with a rotated RPA that never matches
         * the address in our bond store. Forcing re-encryption against that
         * mismatched SM record produced "earlier enc was not done for same
         * device" and a 3~25x connect/kick storm (reason=0x3d) every time
         * the phone left and came back. Start a fresh pairing instead: with
         * a bond present Bluedroid re-runs SC+MITM key exchange, the peer
         * IRK/identity resolves the rotated address, and on success the new
         * link is encrypted AND the bond refreshed to the current address
         * (see AUTH_CMPL handler).
         *
         * v0.4.20: when the NVS owner flag is set, skip the stale-bond
         * eviction entirely.  forget_stale_owner_bond() calls
         * esp_ble_remove_bond_device(), which removes the peer IRK from
         * the controller's resolving list (BTM_SecDeleteDevice →
         * btm_ble_resolving_list_remove_dev).  Without the IRK the
         * controller cannot resolve the rotated RPA, so the SMP procedure
         * falls back to a fresh SC+MITM pairing that iOS refuses with
         * 0x66 (auth failure) because it still holds the old LTK.  The
         * result is a permanent reconnect loop until the user re-pairs.
         * Keeping the bond preserves the IRK in the resolving list, the
         * controller resolves the rotated RPA to the owner's identity, and
         * the existing LTK encrypts the link — no re-pairing needed.
         * When there is no persisted owner (truly stale peers from
         * previous pairings) the eviction still runs as before. */
        bool owner_bonded = false;
        (void)provision_store_load_owner_bonded(&owner_bonded);
        if (!owner_bonded && !bond_list_contains_peer(parameter->open.remote_bda)) {
            forget_stale_owner_bond();
        } else if (owner_bonded && !bond_list_contains_peer(parameter->open.remote_bda)) {
            ESP_LOGI(TAG, "owner bonded, keeping bond for RPA resolution (peer=%02x:%02x:%02x:%02x:%02x:%02x)",
                     parameter->open.remote_bda[0], parameter->open.remote_bda[1],
                     parameter->open.remote_bda[2], parameter->open.remote_bda[3],
                     parameter->open.remote_bda[4], parameter->open.remote_bda[5]);
        }
        if (esp_ble_set_encryption(
                parameter->open.remote_bda, ESP_BLE_SEC_ENCRYPT_MITM) !=
            ESP_OK) {
            ESP_LOGE(TAG, "failed to start link encryption");
            (void)esp_ble_gap_disconnect(parameter->open.remote_bda);
        }
        if (esp_ble_gattc_send_mtu_req(gattc_if, parameter->open.conn_id) !=
            ESP_OK) {
            ESP_LOGE(TAG, "failed to request MTU");
        }
        break;

    case ESP_GATTC_CFG_MTU_EVT:
        if (!gatt_connection_matches(parameter->cfg_mtu.conn_id)) {
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.mtu_ready = true;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (parameter->cfg_mtu.status == ESP_GATT_OK) {
            ESP_LOGI(TAG, "negotiated MTU=%u", parameter->cfg_mtu.mtu);
            maybe_start_discovery();
        } else {
            ESP_LOGE(TAG,
                     "MTU exchange failed status=0x%x",
                     parameter->cfg_mtu.status);
            maybe_start_discovery();
        }
        break;

    case ESP_GATTC_SEARCH_RES_EVT: {
        taskENTER_CRITICAL(&s_shared_state_lock);
        const bool searching = s_client.discovery_in_progress;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (!searching) {
            break;
        }
        if (!gatt_connection_matches(parameter->search_res.conn_id)) {
            break;
        }
        if (uuid_equal(&parameter->search_res.srvc_id.uuid,
                       ANCS_SERVICE_UUID)) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.service_found = true;
            s_client.service_start_handle = parameter->search_res.start_handle;
            s_client.service_end_handle = parameter->search_res.end_handle;
            taskEXIT_CRITICAL(&s_shared_state_lock);
        }
        break;
    }

    case ESP_GATTC_SEARCH_CMPL_EVT: {
        taskENTER_CRITICAL(&s_shared_state_lock);
        const bool searching = s_client.discovery_in_progress;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (!searching) {
            break;
        }
        if (!gatt_connection_matches(parameter->search_cmpl.conn_id)) {
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.discovery_in_progress = false;
        const bool service_found = s_client.service_found;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        /* When the link drops mid-discovery, Bluedroid completes the search
         * with a disconnect status (0x13/0x16/0x3d/0x08) rather than a real
         * "service not found". Treating those as a failed discovery schedules
         * a doomed retry that races the imminent DISCONNECT_EVT handler and
         * feeds the reconnect storm; let the disconnect path own recovery. */
        const uint8_t search_status = parameter->search_cmpl.status;
        /* 0x3d = HCI ERR_CONNECTION_FAILED_TO_ESTABLISH (LSTO); the GATT
         * enum spells 0x3e as CONN_FAIL_ESTABLISH, so compare raw here. */
        if (search_status == ESP_GATT_CONN_TERMINATE_PEER_USER ||
            search_status == ESP_GATT_CONN_TERMINATE_LOCAL_HOST ||
            search_status == 0x3d ||
            search_status == ESP_GATT_CONN_FAIL_ESTABLISH ||
            search_status == 0x08) {
            break;
        }
        if (search_status != ESP_GATT_OK ||
            !service_found) {
            ESP_LOGW(TAG,
                     "ANCS service not available status=0x%x",
                     parameter->search_cmpl.status);
            set_state(ANCS_STATE_RECOVERING);
            schedule_discovery_retry();
            break;
        }
        discover_characteristics();
        break;
    }

    case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
        taskENTER_CRITICAL(&s_shared_state_lock);
        const bool expected = s_client.connected && !s_client.closing &&
            s_client.session_authenticated &&
            s_client.pending_notify_generation == s_client.generation &&
            s_client.pending_notify_handle != INVALID_HANDLE &&
            s_client.pending_notify_handle == parameter->reg_for_notify.handle;
        if (expected) {
            s_client.pending_notify_handle = INVALID_HANDLE;
        }
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (!expected) {
            break;
        }
        if (parameter->reg_for_notify.status != ESP_GATT_OK) {
            ESP_LOGE(TAG,
                     "register for notify failed status=0x%x",
                     parameter->reg_for_notify.status);
            set_state(ANCS_STATE_RECOVERING);
            schedule_discovery_retry();
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        const uint16_t data_source_handle = s_client.data_source_handle;
        const uint16_t notification_source_handle =
            s_client.notification_source_handle;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (parameter->reg_for_notify.handle == data_source_handle) {
            uint16_t cccd_handle = INVALID_HANDLE;
            const esp_err_t error =
                write_cccd(data_source_handle, &cccd_handle);
            if (error != ESP_OK) {
                ESP_LOGE(TAG,
                         "Data Source CCCD write start failed: %s",
                         esp_err_to_name(error));
                set_state(ANCS_STATE_RECOVERING);
                schedule_discovery_retry();
            } else {
                taskENTER_CRITICAL(&s_shared_state_lock);
                if (s_client.data_source_handle == data_source_handle) {
                    s_client.data_source_cccd_handle = cccd_handle;
                }
                taskEXIT_CRITICAL(&s_shared_state_lock);
            }
        } else if (parameter->reg_for_notify.handle ==
                   notification_source_handle) {
            uint16_t cccd_handle = INVALID_HANDLE;
            const esp_err_t error =
                write_cccd(notification_source_handle, &cccd_handle);
            if (error != ESP_OK) {
                ESP_LOGE(TAG,
                         "Notification Source CCCD write start failed: %s",
                         esp_err_to_name(error));
                set_state(ANCS_STATE_RECOVERING);
                schedule_discovery_retry();
            } else {
                taskENTER_CRITICAL(&s_shared_state_lock);
                if (s_client.notification_source_handle ==
                    notification_source_handle) {
                    s_client.notification_source_cccd_handle = cccd_handle;
                }
                taskEXIT_CRITICAL(&s_shared_state_lock);
            }
        }
        break;
    }

    case ESP_GATTC_WRITE_DESCR_EVT: {
        if (!gatt_connection_matches(parameter->write.conn_id)) {
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        const bool expected = s_client.session_authenticated &&
            ((parameter->write.handle != INVALID_HANDLE &&
              parameter->write.handle == s_client.data_source_cccd_handle &&
              !s_client.data_source_subscribed) ||
             (parameter->write.handle != INVALID_HANDLE &&
              parameter->write.handle == s_client.notification_source_cccd_handle &&
              s_client.data_source_subscribed && !s_client.notification_source_subscribed));
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (!expected) {
            break;
        }
        if (parameter->write.status != ESP_GATT_OK) {
            ESP_LOGE(TAG,
                     "CCCD write failed handle=0x%04x status=0x%x",
                     parameter->write.handle,
                     parameter->write.status);
            set_state(ANCS_STATE_RECOVERING);
            schedule_discovery_retry();
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        const uint16_t data_source_cccd_handle =
            s_client.data_source_cccd_handle;
        const uint16_t notification_source_cccd_handle =
            s_client.notification_source_cccd_handle;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (parameter->write.handle == data_source_cccd_handle) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.data_source_subscribed = true;
            taskEXIT_CRITICAL(&s_shared_state_lock);
            transition(ANCS_SIGNAL_DATA_SUBSCRIBED);
            begin_notification_source_subscription();
        } else if (parameter->write.handle ==
                   notification_source_cccd_handle) {
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.notification_source_subscribed = true;
            const bool ready = s_client.connected && s_client.session_authenticated &&
                s_client.link_encrypted && s_client.service_found &&
                s_client.data_source_subscribed;
            if (ready && !s_client.ready) {
                ++s_client.session_id;
                /* Fresh subscription point: iOS replays the whole
                 * Notification Center queue right after we subscribe, so
                 * everything dated before this instant is pre-existing.
                 * Always anchor on the monotonic clock; the wall-clock
                 * snapshot is best-effort and replay_cutoff_ms() backdates
                 * it when SNTP lands late (see S3 fix). */
                s_client.source_subscribed_monotonic_ms = now_ms();
                if (provisioning_runtime_time_synced()) {
                    const time_t now_epoch = time(NULL);
                    s_client.wall_clock_valid = now_epoch > 1600000000;
                    s_client.source_subscribed_at_ms =
                        s_client.wall_clock_valid
                            ? (int64_t)now_epoch * 1000LL
                            : 0;
                } else {
                    s_client.wall_clock_valid = false;
                    s_client.source_subscribed_at_ms = 0;
                }
            }
            s_client.ready = ready;
            s_client.stage_deadline_ms = 0;
            if (ready) {
                /* A healthy ready link is governed by the supervision
                 * timeout, not by a software ceiling. */
                s_client.session_deadline_ms = 0;
                s_client.forced_close_grace_ms = 0;
                if (!s_client.ready_this_session) {
                    s_client.ready_this_session = true;
                    if (s_client.reconnect.session_failures != 0U) {
                        ESP_LOGI(TAG,
                                 "healthy session established; reconnect "
                                 "ladder reset (was %u failures)",
                                 (unsigned int)
                                     s_client.reconnect.session_failures);
                    }
                    ancs_reconnect_note_session_ready(&s_client.reconnect);
                }
                /* A fresh ready session proves the accessory link is alive:
                 * clear any silence-watchdog streak carried over from the
                 * previous session. */
                ancs_watchdog_note_healthy(&s_client.watchdog);
                ancs_watchdog_arm(&s_client.watchdog, (uint64_t)now_ms());
            }
            s_client.discovery_retry_due_ms = 0;
            s_client.last_stage_error = 0;
            taskEXIT_CRITICAL(&s_shared_state_lock);
            transition(ANCS_SIGNAL_NOTIFICATION_SUBSCRIBED);
            if (!ready) {
                ESP_LOGE(TAG, "Notification Source enabled before Data Source");
                set_state(ANCS_STATE_RECOVERING);
            }
        }
        break;
    }

    case ESP_GATTC_NOTIFY_EVT: {
        if (!gatt_connection_matches(parameter->notify.conn_id)) {
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        const uint16_t notification_source_handle =
            s_client.notification_source_handle;
        const uint16_t data_source_handle = s_client.data_source_handle;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (parameter->notify.handle == notification_source_handle) {
            ancs_notification_event_t notification_event;
            const ancs_protocol_error_t error =
                ancs_parse_notification_source(parameter->notify.value,
                                               parameter->notify.value_len,
                                               &notification_event);
            if (error != ANCS_PROTOCOL_OK) {
                ESP_LOGW(TAG,
                         "invalid Notification Source frame length=%u error=%d",
                         parameter->notify.value_len,
                         error);
                break;
            }
            work_item_t item = {
                .type = WORK_NOTIFICATION_EVENT,
                .generation = current_generation(),
                .data.event = notification_event,
            };
            if (!enqueue_work(&item)) {
                ESP_LOGE(TAG,
                         "work queue full for uid=%" PRIu32,
                         notification_event.uid);
            }
        } else if (parameter->notify.handle == data_source_handle) {
            if (parameter->notify.value_len > CONFIG_ANCS_MAX_FRAGMENT_SIZE) {
                ESP_LOGE(TAG,
                         "Data Source fragment too large length=%u",
                         parameter->notify.value_len);
                break;
            }
            data_fragment_t *fragment =
                malloc(sizeof(*fragment) + parameter->notify.value_len);
            if (fragment == NULL) {
                ESP_LOGE(TAG, "no memory for Data Source fragment");
                break;
            }
            fragment->length = parameter->notify.value_len;
            memcpy(fragment->bytes,
                   parameter->notify.value,
                   parameter->notify.value_len);
            work_item_t item = {
                .type = WORK_DATA_FRAGMENT,
                .generation = current_generation(),
                .data.fragment = fragment,
            };
            if (!enqueue_work(&item)) {
                free(fragment);
                ESP_LOGE(TAG, "work queue full for Data Source fragment");
            }
        }
        break;
    }

    case ESP_GATTC_WRITE_CHAR_EVT: {
        if (!gatt_connection_matches(parameter->write.conn_id)) {
            break;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        const uint16_t control_point_handle = s_client.control_point_handle;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (parameter->write.handle != control_point_handle) {
            break;
        }
        work_item_t item = {
            .type = WORK_CONTROL_WRITE_RESULT,
            .generation = current_generation(),
            .data.write_status = parameter->write.status,
        };
        if (!enqueue_work(&item)) {
            ESP_LOGE(TAG, "work queue full for Control Point result");
        }
        break;
    }

    case ESP_GATTC_SRVC_CHG_EVT: {
        taskENTER_CRITICAL(&s_shared_state_lock);
        esp_bd_addr_t remote_bda;
        memcpy(remote_bda, s_client.remote_bda, sizeof(remote_bda));
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (memcmp(parameter->srvc_chg.remote_bda,
                   remote_bda,
                   sizeof(esp_bd_addr_t)) == 0) {
            handle_service_changed();
        }
        break;
    }

    case ESP_GATTC_DISCONNECT_EVT:
        if (!connection_event_matches(
                parameter->disconnect.conn_id,
                parameter->disconnect.remote_bda)) {
            ESP_LOGW(TAG, "ignored disconnect event from stale peer");
            /* Upstream-port: a rejected/stale peer's disconnect never runs
             * the normal recovery path; make sure advertising resumes. */
            schedule_advertising_retry();
            break;
        }
        ESP_LOGW(TAG,
                 "disconnected reason=0x%x conn_id=%u peer=%02x:%02x:%02x:%02x:%02x:%02x",
                 parameter->disconnect.reason,
                 parameter->disconnect.conn_id,
                 parameter->disconnect.remote_bda[0],
                 parameter->disconnect.remote_bda[1],
                 parameter->disconnect.remote_bda[2],
                 parameter->disconnect.remote_bda[3],
                 parameter->disconnect.remote_bda[4],
                 parameter->disconnect.remote_bda[5]);
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.last_disconnect_reason = parameter->disconnect.reason;
        const int disconnect_reason = parameter->disconnect.reason;
        const bool auth_failed = s_client.auth_failed_this_session;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        /* Feed the reconnect ladder once per session. Encryption-setup
         * failures (0x08 "connection failed to be established", 0x3d) and
         * SMP rejections are the asymmetric-bond signature that eventually
         * justifies deleting our side of the bond; everything else is
         * treated as transient RF loss and must never touch the bond.
         *
         * v0.4.21: when the NVS owner flag is set, downgrade AUTH and
         * ENCRYPTION failures to TRANSIENT.  A persisted owner's reconnect
         * failures are expected RPA-resolution churn (the controller may
         * not resolve the rotated RPA on the first try), not an attack or
         * a truly stale bond.  Without this downgrade the hard_failures
         * counter reaches 3 after a few reconnect attempts and the bond
         * repair path (remove_all_ble_bonds) wipes the bond — exactly the
         * 0x66 loop the v0.4.20 OPEN_EVT fix was supposed to prevent.
         * The bond repair path is only appropriate when there is no owner
         * (truly stale peers from previous pairings). */
        const bool has_persisted_owner = owner_persisted_bonded();
        if (auth_failed && !has_persisted_owner) {
            note_session_failure(ANCS_RECONNECT_FAIL_AUTH);
        } else if ((disconnect_reason == 0x08 || disconnect_reason == 0x3D) && !has_persisted_owner) {
            note_session_failure(ANCS_RECONNECT_FAIL_ENCRYPTION);
        } else {
            note_session_failure(ANCS_RECONNECT_FAIL_TRANSIENT);
        }
        reset_connection_session();
        /* v0.4.9: KEEP the bond across disconnects. The previous design
         * dropped the raw bond entry after every session so each reconnect
         * started a fresh MITM pairing, but Bluedroid's SMP rejects that on
         * iOS side (the phone still holds the old LTK and refuses to
         * re-pair) — authentication failed reason=0x66 on every second
         * connect, which is why a reboot demanded a manual re-pair. With
         * the bond kept, a reconnecting owner at its rotated RPA simply
         * fails the raw-address lookup, gets a fresh SC+MITM pairing (see
         * OPEN_EVT), and AUTH_CMPL success refreshes the bond to the new
         * address. Ownership stays in the NVS flag regardless. */
        transition(ANCS_SIGNAL_DISCONNECTED);
        taskENTER_CRITICAL(&s_shared_state_lock);
        const bool reopen = s_client.reopen_after_disconnect;
        s_client.reopen_after_disconnect = false;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (reopen) {
            const esp_err_t error = ancs_client_request_enroll();
            taskENTER_CRITICAL(&s_shared_state_lock);
            s_client.last_replace_error = error;
            taskEXIT_CRITICAL(&s_shared_state_lock);
        } else {
            schedule_advertising_retry();
        }
        break;

    default:
        break;
    }
}

static void gattc_callback(esp_gattc_cb_event_t event,
                           esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t *parameter)
{
    if (event == ESP_GATTC_REG_EVT) {
        if (parameter->reg.status != ESP_GATT_OK ||
            parameter->reg.app_id != ANCS_APP_ID) {
            ESP_LOGE(TAG,
                     "GATT client registration failed status=0x%x",
                     parameter->reg.status);
            return;
        }
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.gattc_if = gattc_if;
        taskEXIT_CRITICAL(&s_shared_state_lock);
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    const esp_gatt_if_t registered_gattc_if = s_client.gattc_if;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (gattc_if == ESP_GATT_IF_NONE || gattc_if == registered_gattc_if) {
        handle_gattc_event(event, gattc_if, parameter);
    }
}

static int sync_existing_ble_bond(void)
{
    const int bond_count = current_bond_count();
    esp_err_t error = bond_count < 0 ? ESP_FAIL : ESP_OK;
    int list_count = bond_count;
    esp_ble_bond_dev_t *bond_list = NULL;
    if (bond_count > 0) {
        bond_list = calloc((size_t)bond_count, sizeof(*bond_list));
        error = bond_list == NULL ? ESP_ERR_NO_MEM
                                 : esp_ble_get_bond_device_list(&list_count, bond_list);
    }
    bool persisted_owner = false;
    const bool owner_ok =
        provision_store_load_owner_bonded(&persisted_owner) == ESP_OK;
    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.bond_store_error = error;
    if (error == ESP_OK && list_count > 0) {
        ble_enroll_note_bonded(&s_enroll, bond_list[0].bd_addr);
        s_client.bonded = true; /* Preserve legacy output; auth is separate. */
    } else if (error == ESP_OK && list_count == 0) {
        /* Empty raw store: ownership is a persistent fact, not an address
         * match. Re-assert the owner flag instead of clearing it — every
         * periodic bond poll used to wipe has_bond here whenever the raw
         * entry was absent (rotated RPA / power cycle), which silenced
         * advertising and made the device invisible to the owner.
         * NOTE: the NVS read above MUST stay OUTSIDE this critical section:
         * nvs_open_from_partition() takes a pthread lock, and taking one
         * inside taskENTER_CRITICAL aborts with "lock_acquire_generic"
         * (abort() at locks.c) — that crash loop is what bricked pairing
         * after v0.4.9's refactor landed on top of this function. */
        if (owner_ok && persisted_owner) {
            const uint8_t owner_addr[ESP_BD_ADDR_LEN] = {0};
            ble_enroll_note_bonded(&s_enroll, owner_addr);
            s_client.bonded = true; /* Preserve legacy output; auth is separate. */
        } else {
            ble_enroll_clear_bond(&s_enroll);
            s_client.bonded = false;
        }
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
    free(bond_list);
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "bond store query failed code=%d; no erase", (int)error);
        return -1;
    }
    ESP_LOGI(TAG, "bond store query count=%d", list_count);
    return list_count;
}

static void load_existing_ble_bond(void)
{
    const int count = sync_existing_ble_bond();
    /* The raw-address bond list is empty whenever the iPhone reconnects with
     * a rotated RPA (and after any reboot/power cycle, since the entry was
     * stored under an address that will never appear again). Ownership is a
     * persistent fact, not an address match: if we ever completed MITM
     * pairing, keep advertising as "has owner" so the phone's automatic
     * reconnect is admitted and re-pairs transparently — no manual pairing
     * after power loss. Only an explicit factory reset clears the flag. */
    bool persisted_owner = false;
    if (provision_store_load_owner_bonded(&persisted_owner) == ESP_OK &&
        persisted_owner) {
        taskENTER_CRITICAL(&s_shared_state_lock);
        const uint8_t owner_addr[ESP_BD_ADDR_LEN] = {0};
        ble_enroll_note_bonded(&s_enroll, owner_addr);
        s_client.bonded = true;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        ESP_LOGI(TAG, "persisted owner bond restored (raw list count=%d)",
                 count);
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (!s_client.initialized) {
        s_client.boot_bond_count = count;
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
}

static esp_err_t remove_all_ble_bonds(void)
{
    const int bond_count = esp_ble_get_bond_device_num();
    if (bond_count < 0) {
        return ESP_FAIL; /* Unknown storage is not an empty store. */
    }
    if (bond_count == 0) {
        taskENTER_CRITICAL(&s_shared_state_lock);
        ble_enroll_clear_bond(&s_enroll);
        s_client.bonded = false;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return ESP_OK;
    }

    esp_ble_bond_dev_t *bond_list =
        calloc((size_t)bond_count, sizeof(*bond_list));
    if (bond_list == NULL) {
        return ESP_ERR_NO_MEM;
    }
    int list_count = bond_count;
    esp_err_t error = esp_ble_get_bond_device_list(&list_count, bond_list);
    if (error == ESP_OK) {
        for (int index = 0; index < list_count; ++index) {
            const esp_err_t remove_error =
                esp_ble_remove_bond_device(bond_list[index].bd_addr);
            if (remove_error != ESP_OK && error == ESP_OK) {
                error = remove_error;
            }
        }
    }
    free(bond_list);
    return error;
}

static esp_err_t init_enroll_button(void)
{
    gpio_config_t config = {
        .pin_bit_mask = 1ULL << CONFIG_ANCS_ENROLL_BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&config);
}

static esp_err_t configure_security(void)
{
    esp_ble_auth_req_t auth_request = ESP_LE_AUTH_REQ_SC_MITM_BOND;
    esp_ble_io_cap_t io_capability = ESP_IO_CAP_OUT;
    uint8_t key_size = 16;
    uint8_t initial_keys = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t response_keys = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t auth_option = ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE;
    uint8_t oob_support = ESP_BLE_OOB_DISABLE;
    uint32_t static_passkey = device_credentials_ble_passkey();
    if (static_passkey < 100000U || static_passkey > 999999U) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t error = esp_ble_gap_set_security_param(
        ESP_BLE_SM_SET_STATIC_PASSKEY,
        &static_passkey,
        sizeof(static_passkey));
    if (error == ESP_OK) {
        error = esp_ble_gap_set_security_param(
            ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_request, sizeof(auth_request));
    }
    if (error == ESP_OK) {
        error = esp_ble_gap_set_security_param(
            ESP_BLE_SM_IOCAP_MODE, &io_capability, sizeof(io_capability));
    }
    if (error == ESP_OK) {
        error = esp_ble_gap_set_security_param(
            ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size));
    }
    if (error == ESP_OK) {
        error = esp_ble_gap_set_security_param(
            ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH,
            &auth_option,
            sizeof(auth_option));
    }
    if (error == ESP_OK) {
        error = esp_ble_gap_set_security_param(
            ESP_BLE_SM_OOB_SUPPORT, &oob_support, sizeof(oob_support));
    }
    if (error == ESP_OK) {
        error = esp_ble_gap_set_security_param(
            ESP_BLE_SM_SET_INIT_KEY, &initial_keys, sizeof(initial_keys));
    }
    if (error == ESP_OK) {
        error = esp_ble_gap_set_security_param(
            ESP_BLE_SM_SET_RSP_KEY, &response_keys, sizeof(response_keys));
    }
    return error;
}

typedef struct {
    bool controller_initialized;
    bool controller_enabled;
    bool bluedroid_initialized;
    bool bluedroid_enabled;
} init_progress_t;

static void cleanup_timer(esp_timer_handle_t *timer)
{
    if (timer == NULL || *timer == NULL) {
        return;
    }
    (void)esp_timer_stop(*timer);
    const esp_err_t error = esp_timer_delete(*timer);
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "timer cleanup failed: %s", esp_err_to_name(error));
    }
    *timer = NULL;
}

static void cleanup_init_resources(const init_progress_t *progress)
{
    if (progress->bluedroid_enabled) {
        const esp_err_t error = esp_bluedroid_disable();
        if (error != ESP_OK) {
            ESP_LOGE(TAG,
                     "Bluedroid disable during cleanup failed: %s",
                     esp_err_to_name(error));
        }
    }
    if (progress->bluedroid_initialized) {
        const esp_err_t error = esp_bluedroid_deinit();
        if (error != ESP_OK) {
            ESP_LOGE(TAG,
                     "Bluedroid deinit during cleanup failed: %s",
                     esp_err_to_name(error));
        }
    }
    if (progress->controller_enabled) {
        const esp_err_t error = esp_bt_controller_disable();
        if (error != ESP_OK) {
            ESP_LOGE(TAG,
                     "BLE controller disable during cleanup failed: %s",
                     esp_err_to_name(error));
        }
    }
    if (progress->controller_initialized) {
        const esp_err_t error = esp_bt_controller_deinit();
        if (error != ESP_OK) {
            ESP_LOGE(TAG,
                     "BLE controller deinit during cleanup failed: %s",
                     esp_err_to_name(error));
        }
    }

    cleanup_timer(&s_client.button_timer);
    cleanup_timer(&s_client.enroll_timer);
    cleanup_timer(&s_client.discovery_retry_timer);
    cleanup_timer(&s_client.advertising_retry_timer);

    if (s_client.worker_task != NULL) {
        vTaskDelete(s_client.worker_task);
        s_client.worker_task = NULL;
    }
    if (s_client.work_queue != NULL) {
        work_item_t item;
        while (xQueueReceive(s_client.work_queue, &item, 0) == pdTRUE) {
            free_work_item(&item);
        }
        vQueueDelete(s_client.work_queue);
        s_client.work_queue = NULL;
    }

    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.initialized = false;
    s_client.connected = false;
    s_client.bonded = false;
    s_client.advertising = false;
    s_client.advertising_starting = false;
    s_client.gattc_if = ESP_GATT_IF_NONE;
    invalidate_ancs_handles_locked();
    taskEXIT_CRITICAL(&s_shared_state_lock);
}

esp_err_t ancs_client_init(void)
{
    init_progress_t progress = {0};
    publish_state();
    const ble_enroll_config_t config = enroll_config();
    ble_enroll_init(&s_enroll, config);
    ble_enroll_button_init(&s_enroll_button, config);

    esp_err_t error = nvs_flash_init();
    if (error != ESP_OK) {
        s_client.bond_store_error = error;
        ESP_LOGE(TAG,
                 "NVS initialization failed; bond data was not erased: %s",
                 esp_err_to_name(error));
        goto init_failed;
    }
    error = device_credentials_init();
    if (error != ESP_OK) {
        ESP_LOGE(TAG,
                 "device credentials initialization failed: %s",
                 esp_err_to_name(error));
        goto init_failed;
    }

    uint8_t base_mac[6];
    error = esp_read_mac(base_mac, ESP_MAC_BASE);
    if (error != ESP_OK) {
        goto init_failed;
    }
    const int name_length = snprintf(s_client.device_name,
                                     sizeof(s_client.device_name),
                                     "iOSMSG-%02X%02X",
                                     base_mac[4],
                                     base_mac[5]);
    if (name_length < 0 || (size_t)name_length >= sizeof(s_client.device_name)) {
        error = ESP_ERR_INVALID_SIZE;
        goto init_failed;
    }

    s_client.work_queue =
        xQueueCreate(CONFIG_ANCS_WORK_QUEUE_LENGTH, sizeof(work_item_t));
    if (s_client.work_queue == NULL) {
        error = ESP_ERR_NO_MEM;
        goto init_failed;
    }
    ancs_reconnect_init(&s_client.reconnect);
    ancs_watchdog_init(&s_client.watchdog);
    if (xTaskCreate(worker_task,
                    "ancs_worker",
                    CONFIG_ANCS_WORKER_STACK_SIZE,
                    NULL,
                    5,
                    &s_client.worker_task) != pdPASS) {
        error = ESP_ERR_NO_MEM;
        goto init_failed;
    }

    const esp_timer_create_args_t advertising_timer_args = {
        .callback = advertising_retry_callback,
        .name = "ancs_adv_retry",
    };
    error = esp_timer_create(
        &advertising_timer_args, &s_client.advertising_retry_timer);
    if (error != ESP_OK) {
        goto init_failed;
    }
    const esp_timer_create_args_t discovery_timer_args = {
        .callback = discovery_retry_callback,
        .name = "ancs_disc_retry",
    };
    error =
        esp_timer_create(&discovery_timer_args, &s_client.discovery_retry_timer);
    if (error != ESP_OK) {
        goto init_failed;
    }
    const esp_timer_create_args_t enroll_timer_args = {
        .callback = enroll_timeout_callback,
        .name = "ancs_enroll_timeout",
    };
    error = esp_timer_create(&enroll_timer_args, &s_client.enroll_timer);
    if (error != ESP_OK) {
        goto init_failed;
    }
    const esp_timer_create_args_t button_timer_args = {
        .callback = enroll_button_callback,
        .name = "ancs_enroll_button",
    };
    error = esp_timer_create(&button_timer_args, &s_client.button_timer);
    if (error != ESP_OK) {
        goto init_failed;
    }
    error = init_enroll_button();
    if (error != ESP_OK) {
        goto init_failed;
    }

    error = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    if (error != ESP_OK) {
        goto init_failed;
    }
    esp_bt_controller_config_t controller_config =
        BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    error = esp_bt_controller_init(&controller_config);
    if (error != ESP_OK) {
        goto init_failed;
    }
    progress.controller_initialized = true;
    error = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (error != ESP_OK) {
        goto init_failed;
    }
    progress.controller_enabled = true;

    esp_bluedroid_config_t bluedroid_config =
        BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    error = esp_bluedroid_init_with_cfg(&bluedroid_config);
    if (error != ESP_OK) {
        goto init_failed;
    }
    progress.bluedroid_initialized = true;
    error = esp_bluedroid_enable();
    if (error != ESP_OK) {
        goto init_failed;
    }
    progress.bluedroid_enabled = true;
    load_existing_ble_bond();
    error = hid_server_init();
    if (error != ESP_OK) {
        goto init_failed;
    }
    error = esp_ble_gattc_register_callback(gattc_callback);
    if (error != ESP_OK) {
        goto init_failed;
    }
    error = esp_ble_gap_register_callback(gap_event_handler);
    if (error != ESP_OK) {
        goto init_failed;
    }
    error = esp_ble_gatt_set_local_mtu(500);
    if (error != ESP_OK) {
        goto init_failed;
    }
    error = configure_security();
    if (error != ESP_OK) {
        goto init_failed;
    }
    error = esp_ble_gattc_app_register(ANCS_APP_ID);
    if (error != ESP_OK) {
        goto init_failed;
    }
    error = esp_timer_start_periodic(
        s_client.button_timer,
        (uint64_t)CONFIG_ANCS_ENROLL_BUTTON_DEBOUNCE_MS * 1000U);
    if (error != ESP_OK) {
        goto init_failed;
    }

    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.initialized = true;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    ESP_LOGI(TAG,
             "initialized device=%s static_notification_bytes=%u cache_entries=%u",
             s_client.device_name,
             (unsigned int)sizeof(ancs_notification_t),
             (unsigned int)CONFIG_ANCS_CACHE_CAPACITY);
    return ESP_OK;

init_failed:
    cleanup_init_resources(&progress);
    set_state(ANCS_STATE_RECOVERING);
    publish_state();
    return error;
}

esp_err_t ancs_client_register_boot_held_callback(
    ancs_client_boot_held_callback_t callback,
    void *context)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.boot_held_callback = callback;
    s_client.boot_held_callback_context = callback == NULL ? NULL : context;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return ESP_OK;
}

esp_err_t ancs_client_request_enroll(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool initialized = s_client.initialized;
    const esp_timer_handle_t enroll_timer = s_client.enroll_timer;
    const bool busy = s_client.connected || s_client.replace_pending;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!initialized || enroll_timer == NULL || busy) {
        return ESP_ERR_INVALID_STATE;
    }
    const int count = sync_existing_ble_bond();
    if (count < 0) {
        return ESP_FAIL;
    }
    if (count == 0 && owner_persisted_bonded()) {
        /* Ownership survives address rotation and power cycles: keep the
         * advertising-as-owned state. But when the raw bond store is EMPTY
         * there is no peer left to reconnect — refusing the enroll window
         * here used to make "重新配对" a no-op after a factory reset of the
         * phone side (iOS forgets its bond, device keeps the NVS flag, then
         * rejects every pairing request). Open the window anyway; MITM +
         * static PIN still gates who can bond. */
        const int64_t now = now_ms();
        taskENTER_CRITICAL(&s_shared_state_lock);
        if (s_client.connected || s_client.replace_pending) {
            taskEXIT_CRITICAL(&s_shared_state_lock);
            return ESP_ERR_INVALID_STATE;
        }
        clear_auth_failure_guard_locked();
        const esp_err_t open_error = ble_enroll_open_window(&s_enroll, now);
        taskEXIT_CRITICAL(&s_shared_state_lock);
        if (open_error != ESP_OK) {
            return open_error;
        }
        (void)esp_timer_stop(enroll_timer);
        (void)esp_timer_start_once(
            enroll_timer, (uint64_t)CONFIG_ANCS_ENROLL_WINDOW_MS * 1000U);
        start_advertising();
        return ESP_OK;
    }
    if (count > 0) {
        /* Existing peers may reconnect; do not silently replace their bond. */
        (void)esp_timer_stop(enroll_timer);
        taskENTER_CRITICAL(&s_shared_state_lock);
        ble_enroll_close_window(&s_enroll);
        taskEXIT_CRITICAL(&s_shared_state_lock);
        start_advertising();
        return ESP_OK;
    }
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_shared_state_lock);
    if (s_client.connected || s_client.replace_pending) {
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    /* Only this explicit request clears the no-peer authentication guard. */
    clear_auth_failure_guard_locked();
    const esp_err_t error = ble_enroll_open_window(&s_enroll, now);
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (error != ESP_OK) {
        return error;
    }
    (void)esp_timer_stop(enroll_timer);
    const esp_err_t timer_error = esp_timer_start_once(
        enroll_timer, (uint64_t)CONFIG_ANCS_ENROLL_WINDOW_MS * 1000U);
    if (timer_error != ESP_OK) {
        taskENTER_CRITICAL(&s_shared_state_lock);
        if (s_enroll.window_deadline_ms == now + CONFIG_ANCS_ENROLL_WINDOW_MS) {
            ble_enroll_close_window(&s_enroll);
        }
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return timer_error;
    }
    start_advertising();
    return ESP_OK;
}

static esp_err_t open_replacement_window(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool connected = s_client.connected;
    if (connected) {
        s_client.reopen_after_disconnect = true;
    }
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return connected ? ESP_OK : ancs_client_request_enroll();
}

esp_err_t ancs_client_replace_enrollment(bool confirmed)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool initialized = s_client.initialized;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!initialized) {
        ESP_LOGW(TAG, "enrollment replacement requested before ANCS initialization completed");
        return ESP_ERR_INVALID_STATE;
    }
    if (!confirmed) {
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.last_replace_error = ESP_ERR_INVALID_STATE;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    clear_auth_failure_guard_locked();
    taskEXIT_CRITICAL(&s_shared_state_lock);
    const int bond_count = esp_ble_get_bond_device_num();
    esp_bd_addr_t connected_peer = {0};
    bool connected = false;
    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.last_replace_error = ESP_OK;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (bond_count < 0) {
        return ESP_FAIL;
    }
    taskENTER_CRITICAL(&s_shared_state_lock);
    s_client.replace_pending = bond_count > 0;
    connected = s_client.connected;
    memcpy(connected_peer, s_client.remote_bda, sizeof(connected_peer));
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (connected) {
        (void)esp_ble_gap_disconnect(connected_peer);
    }
    stop_advertising();
    const esp_err_t error = remove_all_ble_bonds();
    if (error != ESP_OK) {
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.replace_pending = false;
        s_client.last_replace_error = error;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        const int remaining = sync_existing_ble_bond();
        if (remaining > 0) {
            start_advertising();
        }
        return error;
    }
    if (esp_ble_get_bond_device_num() == 0) {
        /* Explicit enrollment replacement: the owner is gone by user
         * request, so the persisted ownership flag must go too — otherwise
         * a later reboot would resurrect "has owner" and refuse factory
         * pairing semantics. */
        (void)provision_store_save_owner_bonded(false);
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.replace_pending = false;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        const esp_err_t enroll_error = open_replacement_window();
        taskENTER_CRITICAL(&s_shared_state_lock);
        s_client.last_replace_error = enroll_error;
        taskEXIT_CRITICAL(&s_shared_state_lock);
        return enroll_error;
    }
    return ESP_OK;
}

uint32_t ancs_client_ble_passkey(void)
{
    return device_credentials_ble_passkey();
}

ancs_client_enrollment_status_t ancs_client_get_enrollment_status(void)
{
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool initialized = s_client.initialized;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    const int bond_count = initialized ? current_bond_count() : -1;
    /* NVS-backed reads MUST happen outside the critical section:
     * nvs_open_from_partition() takes a pthread lock and abort()s when
     * called inside taskENTER_CRITICAL (crash loop seen on boot). */
    const bool persisted_owner_now = owner_persisted_bonded();
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool status_has_bond =
        ble_enroll_has_bond(&s_enroll) || persisted_owner_now;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    taskENTER_CRITICAL(&s_shared_state_lock);
    const ancs_client_enrollment_status_t status = {
        .enroll_active = ble_enroll_window_active(&s_enroll, now),
        .replace_pending = s_client.replace_pending,
        .has_bond = bond_count > 0 || status_has_bond,
        .connected = s_client.connected,
        .pairing_repair_required = s_client.pairing_repair_required,
        .auth_failure_count = s_client.auth_failure_count,
        .auth_error = s_client.auth_error,
        .last_auth_error = s_client.last_auth_error,
        .last_auth_error_at_ms = s_client.last_auth_error_at_ms,
        .bond_count = bond_count,
        .last_replace_error = s_client.last_replace_error,
        .bond_store_known = initialized && bond_count >= 0 && s_client.bond_store_error == ESP_OK,
        .bond_store_error = bond_count < 0 && initialized ? ESP_FAIL : s_client.bond_store_error,
        .boot_bond_count = s_client.boot_bond_count,
        .session_authenticated = s_client.session_authenticated,
        .link_encrypted = s_client.link_encrypted,
        .ancs_service_found = s_client.service_found,
        .data_source_subscribed = s_client.data_source_subscribed,
        .notification_source_subscribed = s_client.notification_source_subscribed,
        .ancs_ready = s_client.connected && !s_client.closing &&
            s_client.session_authenticated && s_client.link_encrypted &&
            s_client.service_found && s_client.data_source_subscribed &&
            s_client.notification_source_subscribed && s_client.ready,
        .enrollment_remaining_seconds = ble_enroll_window_active(&s_enroll, now)
            ? (uint32_t)((s_enroll.window_deadline_ms - now + 999) / 1000) : 0,
        .last_stage_error = s_client.last_stage_error,
        .last_disconnect_reason = s_client.last_disconnect_reason,
        .state = s_client.state,
        .generation = s_client.generation,
    };
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return status;
}

esp_err_t ancs_client_start_advertising(void)
{
    if (!enroll_should_advertise_now()) {
        return ESP_ERR_INVALID_STATE;
    }
    start_advertising();
    return ESP_OK;
}

esp_err_t ancs_client_stop_advertising(void)
{
    stop_advertising();
    return ESP_OK;
}

void ancs_client_set_pairing_allowed(bool allowed)
{
    if (allowed) {
        (void)ancs_client_request_enroll();
        return;
    }
    (void)esp_timer_stop(s_client.enroll_timer);
    taskENTER_CRITICAL(&s_shared_state_lock);
    ble_enroll_close_window(&s_enroll);
    const bool has_bond = ble_enroll_has_bond(&s_enroll);
    taskEXIT_CRITICAL(&s_shared_state_lock);
    if (!has_bond) {
        stop_advertising();
    }
}

bool ancs_client_enroll_active(void)
{
    return enroll_window_active_now();
}

bool ancs_client_replace_pending(void)
{
    return ancs_client_get_enrollment_status().replace_pending;
}

esp_err_t ancs_client_last_replace_error(void)
{
    return ancs_client_get_enrollment_status().last_replace_error;
}

int ancs_client_bond_count(void)
{
    return ancs_client_get_enrollment_status().bond_count;
}

bool ancs_client_has_bond(void)
{
    return ancs_client_get_enrollment_status().has_bond;
}

bool ancs_client_is_connected(void)
{
    taskENTER_CRITICAL(&s_shared_state_lock);
    const bool connected = s_client.connected;
    taskEXIT_CRITICAL(&s_shared_state_lock);
    return connected;
}
