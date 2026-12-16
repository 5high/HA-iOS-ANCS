#include "ancs_watchdog.h"

#include <stddef.h>

void ancs_watchdog_init(ancs_watchdog_t *watchdog)
{
    if (watchdog == NULL) {
        return;
    }
    watchdog->silence_deadline_ms = 0U;
    watchdog->rounds = 0U;
    watchdog->exhausted = false;
}

void ancs_watchdog_arm(ancs_watchdog_t *watchdog, uint64_t now_ms)
{
    if (watchdog == NULL) {
        return;
    }
    watchdog->silence_deadline_ms = now_ms + ANCS_WATCHDOG_SILENCE_MS;
}

void ancs_watchdog_note_event(ancs_watchdog_t *watchdog, uint64_t now_ms)
{
    if (watchdog == NULL || watchdog->silence_deadline_ms == 0U) {
        return;
    }
    watchdog->silence_deadline_ms = now_ms + ANCS_WATCHDOG_SILENCE_MS;
}

void ancs_watchdog_disarm(ancs_watchdog_t *watchdog)
{
    if (watchdog == NULL) {
        return;
    }
    watchdog->silence_deadline_ms = 0U;
}

void ancs_watchdog_note_healthy(ancs_watchdog_t *watchdog)
{
    if (watchdog == NULL) {
        return;
    }
    watchdog->silence_deadline_ms = 0U;
    watchdog->rounds = 0U;
    watchdog->exhausted = false;
}

bool ancs_watchdog_due(ancs_watchdog_t *watchdog, uint64_t now_ms)
{
    if (watchdog == NULL || watchdog->exhausted ||
        watchdog->silence_deadline_ms == 0U ||
        now_ms < watchdog->silence_deadline_ms) {
        return false;
    }
    /* Consume this firing: re-arm for the next round, or mark exhausted. */
    watchdog->silence_deadline_ms = now_ms + ANCS_WATCHDOG_SILENCE_MS;
    if (watchdog->rounds < UINT8_MAX) {
        watchdog->rounds++;
    }
    if (watchdog->rounds >= ANCS_WATCHDOG_MAX_ROUNDS) {
        watchdog->exhausted = true;
        watchdog->silence_deadline_ms = 0U;
    }
    return true;
}
