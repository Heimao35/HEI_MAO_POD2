/* Host UI tests: UI/system-power sources only enqueue haptic events. Provide
 * no-op definitions so tests do not need the ESP I2C worker. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef enum {
    HAPTIC_EVENT_CLICK_DOWN = 0,
    HAPTIC_EVENT_CLICK_UP,
    HAPTIC_EVENT_SWITCH,
    HAPTIC_EVENT_POWER,
    HAPTIC_EVENT_RATCHET,
    HAPTIC_EVENT_NOTIFY,
    HAPTIC_EVENT_CHARGE_IN,
    HAPTIC_EVENT_CHARGE_OUT,
} haptic_event_t;
#ifdef UI_HOST_HAPTIC_RECORD
/* Optional hook for tests that assert which haptic events UI code enqueues. */
extern void ui_host_haptic_record(haptic_event_t event);
static inline void haptic_play(haptic_event_t event) { ui_host_haptic_record(event); }
#else
static inline void haptic_play(haptic_event_t event) { (void)event; }
#endif
static inline bool haptic_power_feedback(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return false;
}
static inline bool haptic_start_alarm_rounds(uint8_t rounds)
{
    (void)rounds;
    return false;
}
static inline bool haptic_start_timer_alarm(void)
{
    return false;
}
static inline void haptic_stop_timer_alarm(void)
{
}
static inline bool haptic_timer_alarm_active(void)
{
    return false;
}
