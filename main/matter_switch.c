/* See matter_switch.h. */
#include "matter_switch.h"

#include <stddef.h>

static bool *scroll_slot(matter_switch_node_t *st, uint16_t ep, bool create)
{
    for (uint8_t i = 0; i < st->scroll_count; i++) {
        if (st->scroll_ep[i] == ep) {
            return &st->scroll_active[i];
        }
    }
    if (!create || st->scroll_count >= MATTER_SW_TRACK_EPS) {
        return NULL;
    }
    uint8_t idx = st->scroll_count++;
    st->scroll_ep[idx]     = ep;
    st->scroll_active[idx] = false;
    return &st->scroll_active[idx];
}

bool matter_switch_is_scroll(uint32_t feature_map, uint8_t multi_press_max)
{
    return (multi_press_max >= 8) && !(feature_map & MATTER_SW_FEAT_MSL);
}

zb_remote_ev_t matter_switch_decode(matter_switch_node_t *st, uint16_t ep, uint32_t event_id,
                                    uint8_t count, uint64_t event_num, bool priming,
                                    uint32_t feature_map, uint8_t multi_press_max,
                                    bool *quiet_out)
{
    if (quiet_out) {
        *quiet_out = false;
    }
    if (!st) {
        return ZB_REMOTE_NONE;
    }

    /* Deduplicate re-delivered events (e.g. after ICD reconnect / resubscribe).
     * During initial priming, record the highest historical event number so
     * buffered presses from before boot never fire, while live presses after
     * OnSubscriptionEstablished have strictly larger event numbers. */
    if (st->has_last_event && event_num <= st->last_event_num) {
        return ZB_REMOTE_NONE;
    }
    st->has_last_event = true;
    st->last_event_num = event_num;

    if (priming) {
        return ZB_REMOTE_NONE;
    }

    if (matter_switch_is_scroll(feature_map, multi_press_max)) {
        bool *active = scroll_slot(st, ep, true);
        switch (event_id) {
        case MATTER_SW_EV_INITIAL_PRESS:
            if (active) {
                if (quiet_out) {
                    *quiet_out = *active;
                }
                *active = true;
            }
            return ZB_REMOTE_HOLD_TICK;
        case MATTER_SW_EV_MULTI_PRESS_ONGOING:
            if (active) {
                if (quiet_out) {
                    *quiet_out = *active;
                }
                *active = true;
            }
            return ZB_REMOTE_HOLD_TICK;
        case MATTER_SW_EV_MULTI_PRESS_COMPLETE:
            if (active && *active) {
                *active = false;
                return ZB_REMOTE_RELEASE;
            }
            /* Device jumped straight to MultiPressComplete without InitialPress
             * or Ongoing: emit a single tick so a quick flick still nudges. */
            return count > 0 ? ZB_REMOTE_HOLD_TICK : ZB_REMOTE_IGNORED;
        case MATTER_SW_EV_SHORT_RELEASE:
            return ZB_REMOTE_IGNORED;
        default:
            return ZB_REMOTE_NONE;
        }
    }

    /* Standard momentary or latching button endpoint (e.g. BILRESA E2489 dual
     * buttons, E2490 wheel-click channels, or any Matter Generic Switch). */
    switch (event_id) {
    case MATTER_SW_EV_LATCHED:
        return (feature_map & MATTER_SW_FEAT_LS) ? ZB_REMOTE_SINGLE : ZB_REMOTE_NONE;

    case MATTER_SW_EV_INITIAL_PRESS:
        /* Only emit on InitialPress when the switch advertises neither release
         * nor multi-press events; otherwise wait for ShortRelease / LongPress /
         * MultiPressComplete so a hold or double press never triggers a click. */
        if (!(feature_map & (MATTER_SW_FEAT_MSR | MATTER_SW_FEAT_MSM))) {
            return ZB_REMOTE_CLICK;
        }
        return ZB_REMOTE_IGNORED;

    case MATTER_SW_EV_LONG_PRESS:
        return ZB_REMOTE_HOLD;

    case MATTER_SW_EV_LONG_RELEASE:
        return ZB_REMOTE_RELEASE;

    case MATTER_SW_EV_SHORT_RELEASE:
        /* MultiPress-capable switches follow ShortRelease with MultiPressComplete;
         * ignore ShortRelease so a single click never double-fires. */
        if (feature_map & MATTER_SW_FEAT_MSM) {
            return ZB_REMOTE_IGNORED;
        }
        return ZB_REMOTE_CLICK;

    case MATTER_SW_EV_MULTI_PRESS_ONGOING:
        return ZB_REMOTE_IGNORED;

    case MATTER_SW_EV_MULTI_PRESS_COMPLETE:
        if (count == 1) {
            return ZB_REMOTE_SINGLE;
        }
        if (count == 2) {
            return ZB_REMOTE_DOUBLE;
        }
        if (count >= 3) {
            return ZB_REMOTE_TRIPLE;
        }
        return ZB_REMOTE_NONE;

    default:
        return ZB_REMOTE_NONE;
    }
}
