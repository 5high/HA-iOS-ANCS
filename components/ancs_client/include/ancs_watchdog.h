#pragma once

#include <stdbool.h>
#include <stdint.h>

/* ANCS silence watchdog: a link can look perfectly healthy (encrypted,
 * subscribed, ancs_ready) while iOS's accessory session has quietly gone
 * deaf — the phone keeps the HID/ATT link but stops pushing Notification
 * Source events. No disconnect ever arrives, so the reconnect ladder never
 * sees a failure and the device stays "connected but deaf" until the user
 * intervenes. This supervisor decides when to force a disconnect so iOS
 * rebuilds the accessory session from scratch (subscribe re-triggers the
 * Notification Center replay).
 *
 * Clock-only decisions, same convention as ancs_reconnect_policy.h: all BLE
 * I/O stays in ancs_client.c. */

/* Silence window before forcing a disconnect. Sleeps/meetings routinely run
 * hours with zero notifications; 60 minutes is deliberately conservative so
 * the watchdog only fires on genuine accessory-session death. */
#define ANCS_WATCHDOG_SILENCE_MS UINT64_C(3600000)
/* Forced disconnects per streak. After this many the accessory-session
 * theory is exhausted; stop poking iOS and leave the link alone. */
#define ANCS_WATCHDOG_MAX_ROUNDS UINT8_C(3)

typedef struct {
    uint64_t silence_deadline_ms; /* 0 = disarmed (not ready yet). */
    uint8_t rounds;               /* forced disconnects this streak. */
    bool exhausted;               /* fired MAX_ROUNDS times. */
} ancs_watchdog_t;

void ancs_watchdog_init(ancs_watchdog_t *watchdog);

/* The link reached ancs_ready (or re-armed after a forced disconnect):
 * start/restart the silence timer. `now_ms` is monotonic uptime ms. */
void ancs_watchdog_arm(ancs_watchdog_t *watchdog, uint64_t now_ms);

/* Any Notification Source event arrived: reset the silence timer. */
void ancs_watchdog_note_event(ancs_watchdog_t *watchdog, uint64_t now_ms);

/* A real session teardown (disconnect / reclaim): disarm but keep the
 * round counter — the streak spans sessions until one goes healthy. */
void ancs_watchdog_disarm(ancs_watchdog_t *watchdog);

/* A healthy session completed: the whole streak is proven fine, clear all. */
void ancs_watchdog_note_healthy(ancs_watchdog_t *watchdog);

/* Called every worker tick while connected+ready. Returns true exactly once
 * per due deadline and consumes the firing (advancing the round). False when
 * disarmed, not yet due, or the budget is exhausted. */
bool ancs_watchdog_due(ancs_watchdog_t *watchdog, uint64_t now_ms);
