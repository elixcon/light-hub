/* Matter Switch cluster (0x003B) event decoder for Matter-over-Thread remotes
 * (IKEA BILRESA E2489 dual button, E2490 scroll wheel, and any standard Matter
 * Generic Switch).
 *
 * Leaf module (zero ESP-IDF or CHIP dependencies): compiles directly on the
 * host with cc so test/test_mctl_switch.c exercises every gesture, scroll
 * detent sequence, boot-priming replay guard, and EventNumber deduplication. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "remote.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Matter Switch cluster (0x003B) FeatureMap bits. */
#define MATTER_SW_FEAT_LS   (1u << 0)  /* LatchingSwitch */
#define MATTER_SW_FEAT_MS   (1u << 1)  /* MomentarySwitch */
#define MATTER_SW_FEAT_MSR  (1u << 2)  /* MomentarySwitchRelease */
#define MATTER_SW_FEAT_MSL  (1u << 3)  /* MomentarySwitchLongPress */
#define MATTER_SW_FEAT_MSM  (1u << 4)  /* MomentarySwitchMultiPress */

/* Matter Switch cluster (0x003B) Event IDs. */
#define MATTER_SW_EV_LATCHED             0x00u
#define MATTER_SW_EV_INITIAL_PRESS       0x01u
#define MATTER_SW_EV_LONG_PRESS          0x02u
#define MATTER_SW_EV_SHORT_RELEASE       0x03u
#define MATTER_SW_EV_LONG_RELEASE        0x04u
#define MATTER_SW_EV_MULTI_PRESS_ONGOING 0x05u
#define MATTER_SW_EV_MULTI_PRESS_COMPLETE 0x06u

#define MATTER_SW_TRACK_EPS 12

/* One direction of a wheel, within one multi-press sequence. */
typedef struct {
    uint16_t ep;
    bool     active;       /* the sequence has begun: what follows is quiet */
    uint8_t  counted;      /* the running count the wheel last gave */
    uint8_t  early;        /* notches passed on at their InitialPress, ahead of the count */
} matter_switch_scroll_t;

typedef struct {
    bool     has_last_event;
    uint64_t last_event_num;
    matter_switch_scroll_t scroll[MATTER_SW_TRACK_EPS];
    uint8_t  scroll_count;
} matter_switch_node_t;

/* True when a Switch endpoint behaves like a scroll wheel detent channel
 * (e.g. IKEA BILRESA E2490 CW/CCW endpoints with high MultiPressMax >= 8 and
 * no LongPress feature). */
bool matter_switch_is_scroll(uint32_t feature_map, uint8_t multi_press_max);

/* Decode one Matter Switch cluster event into light-hub's zb_remote_ev_t.
 *
 * - `st`: per-node deduplication & scroll state (zero-initialized).
 * - `ep`: Matter endpoint ID that emitted the event.
 * - `event_id`: MATTER_SW_EV_*.
 * - `count`: MultiPressOngoing's currentNumberOfPressesCounted or
 *            MultiPressComplete's totalNumberOfPressesCounted (0 otherwise).
 * - `event_num`: Matter EventHeader::mEventNumber.
 * - `priming`: true while the initial subscription priming report is arriving
 *              (updates last_event_num without firing stale buffered presses).
 * - `feature_map`, `multi_press_max`: Switch cluster metadata from discovery.
 * - `quiet_out`: set true on repeated scroll ticks so the capture ring and logs
 *                are not flooded (may be NULL).
 * - `notches_out`: with ZB_REMOTE_TURN, how many notches this event adds (1 or
 *                  more), 0 with any other (may be NULL).
 *
 * A wheel's notches are a multi-press. A BILRESA sends InitialPress for a notch at
 * once and the count of all so far up to half a second later, so each InitialPress
 * is passed on as one notch and taken off the count that follows: the first notch
 * is not waited for, and the total is the wheel's own, also when events are lost.
 * (The method of https://github.com/Vituhlos/ha-ikea-bilresa.) */
zb_remote_ev_t matter_switch_decode(matter_switch_node_t *st, uint16_t ep, uint32_t event_id,
                                    uint8_t count, uint64_t event_num, bool priming,
                                    uint32_t feature_map, uint8_t multi_press_max,
                                    bool *quiet_out, uint8_t *notches_out);

#ifdef __cplusplus
}
#endif
