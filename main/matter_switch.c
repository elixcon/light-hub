/* See matter_switch.h. */
#include "matter_switch.h"

#include <stddef.h>

static matter_switch_scroll_t *scroll_slot(matter_switch_node_t *st, uint16_t ep)
{
    for (uint8_t i = 0; i < st->scroll_count; i++) {
        if (st->scroll[i].ep == ep) {
            return &st->scroll[i];
        }
    }
    if (st->scroll_count >= MATTER_SW_TRACK_EPS) {
        return NULL;
    }
    matter_switch_scroll_t *w = &st->scroll[st->scroll_count++];
    *w = (matter_switch_scroll_t){ .ep = ep };
    return w;
}

/* The notches a wheel's event adds to those already passed on. */
static uint8_t scroll_notches(matter_switch_scroll_t *w, uint32_t event_id, uint8_t count, uint8_t max)
{
    if (event_id == MATTER_SW_EV_INITIAL_PRESS) {
        w->active = true;
        if (w->early < UINT8_MAX) {
            w->early++;
        }
        return 1;
    }

    const bool complete = event_id == MATTER_SW_EV_MULTI_PRESS_COMPLETE;
    uint8_t    add      = 0;
    /* 0 is a sequence that ran past MultiPressMax, and says nothing of how far. */
    if (count > 0 && count <= max) {
        if (count < w->counted) {
            w->counted = 0;      /* the last sequence's end was lost: this is a new one */
        }
        add = count - w->counted;
        const uint8_t known = add < w->early ? add : w->early;
        add       -= known;
        w->early  -= known;
        w->counted = count;
        w->active  = true;
    }
    if (complete) {
        w->active  = false;
        w->counted = 0;
        w->early   = 0;
    }
    return add;
}

bool matter_switch_is_scroll(uint32_t feature_map, uint8_t multi_press_max)
{
    return (multi_press_max >= 8) && !(feature_map & MATTER_SW_FEAT_MSL);
}

zb_remote_ev_t matter_switch_decode(matter_switch_node_t *st, uint16_t ep, uint32_t event_id,
                                    uint8_t count, uint64_t event_num, bool priming,
                                    uint32_t feature_map, uint8_t multi_press_max,
                                    bool *quiet_out, uint8_t *notches_out)
{
    if (quiet_out) {
        *quiet_out = false;
    }
    if (notches_out) {
        *notches_out = 0;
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
        matter_switch_scroll_t *w = scroll_slot(st, ep);
        if (!w) {
            return ZB_REMOTE_NONE;
        }
        switch (event_id) {
        case MATTER_SW_EV_INITIAL_PRESS:
        case MATTER_SW_EV_MULTI_PRESS_ONGOING:
        case MATTER_SW_EV_MULTI_PRESS_COMPLETE: {
            const bool    quiet = w->active;
            const uint8_t add   = scroll_notches(w, event_id, count, multi_press_max);
            if (add == 0) {
                return ZB_REMOTE_IGNORED;
            }
            if (quiet_out) {
                *quiet_out = quiet;
            }
            if (notches_out) {
                *notches_out = add;
            }
            return ZB_REMOTE_TURN;
        }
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
