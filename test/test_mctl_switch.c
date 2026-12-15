/* Host tests for Matter Switch (0x003B) remote decoder (main/matter_switch.c). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "matter_switch.h"

static int s_checks = 0;

static void check(bool cond, const char *what)
{
    s_checks++;
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        exit(1);
    }
}

static void test_bilresa_dual_button(void)
{
    /* BILRESA E2489: MS | MSR | MSL | MSM, MultiPressMax = 2 */
    const uint32_t f = MATTER_SW_FEAT_MS | MATTER_SW_FEAT_MSR | MATTER_SW_FEAT_MSL | MATTER_SW_FEAT_MSM;
    const uint8_t  m = 2;
    check(!matter_switch_is_scroll(f, m), "E2489 button is not a scroll wheel");

    matter_switch_node_t st = { 0 };
    bool quiet = false;

    /* Initial subscription priming suppresses stale buffered events while
     * recording the highest EventNumber. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 10, true, f, m, &quiet) == ZB_REMOTE_NONE,
          "priming ignores historical press");
    check(st.has_last_event && st.last_event_num == 10, "priming records last EventNumber");

    /* Re-delivered stale event is deduplicated. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 10, false, f, m, &quiet) == ZB_REMOTE_NONE,
          "duplicate EventNumber 10 ignored");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 9, false, f, m, &quiet) == ZB_REMOTE_NONE,
          "older EventNumber 9 ignored");

    /* Single press sequence: InitialPress -> ShortRelease -> MultiPressComplete(1). */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 11, false, f, m, &quiet) == ZB_REMOTE_IGNORED,
          "InitialPress ignored on MSM button");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_SHORT_RELEASE, 0, 12, false, f, m, &quiet) == ZB_REMOTE_IGNORED,
          "ShortRelease ignored on MSM button (no double-fire)");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 13, false, f, m, &quiet) == ZB_REMOTE_SINGLE,
          "MultiPressComplete(1) emits SINGLE");

    /* Double press sequence: InitialPress -> MultiPressOngoing(2) -> MultiPressComplete(2). */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 14, false, f, m, &quiet) == ZB_REMOTE_IGNORED,
          "double press InitialPress ignored");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_ONGOING, 2, 15, false, f, m, &quiet) == ZB_REMOTE_IGNORED,
          "MultiPressOngoing ignored on button");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 2, 16, false, f, m, &quiet) == ZB_REMOTE_DOUBLE,
          "MultiPressComplete(2) emits DOUBLE");

    /* Triple press (e.g. E2490 wheel click with MultiPressMax >= 3). */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 3, 17, false, f, 3, &quiet) == ZB_REMOTE_TRIPLE,
          "MultiPressComplete(3) emits TRIPLE");

    /* Long press & release on ep 2 (bottom button). */
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_INITIAL_PRESS, 0, 18, false, f, m, &quiet) == ZB_REMOTE_IGNORED,
          "ep 2 InitialPress ignored");
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_LONG_PRESS, 0, 19, false, f, m, &quiet) == ZB_REMOTE_HOLD,
          "ep 2 LongPress emits HOLD");
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_LONG_RELEASE, 0, 20, false, f, m, &quiet) == ZB_REMOTE_RELEASE,
          "ep 2 LongRelease emits RELEASE");
}

static void test_bilresa_scroll_wheel(void)
{
    /* BILRESA E2490 scroll CW/CCW endpoints: MS | MSM, no MSL, MultiPressMax = 18. */
    const uint32_t f = MATTER_SW_FEAT_MS | MATTER_SW_FEAT_MSM;
    const uint8_t  m = 18;
    check(matter_switch_is_scroll(f, m), "E2490 CW/CCW endpoint detected as scroll");
    /* A normal button with MSL even if MultiPressMax is high is NOT a scroll wheel. */
    check(!matter_switch_is_scroll(f | MATTER_SW_FEAT_MSL, 10), "MSL switch is not scroll");

    matter_switch_node_t st = { 0 };
    bool quiet = false;

    /* Turning wheel: InitialPress -> MultiPressOngoing(2) -> Ongoing(3) -> Complete(3). */
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_INITIAL_PRESS, 0, 1, false, f, m, &quiet) == ZB_REMOTE_HOLD_TICK,
          "scroll InitialPress emits HOLD_TICK");
    check(!quiet, "first scroll tick is NOT quiet (appears in capture ring)");

    check(matter_switch_decode(&st, 2, MATTER_SW_EV_MULTI_PRESS_ONGOING, 2, 2, false, f, m, &quiet) == ZB_REMOTE_HOLD_TICK,
          "scroll MultiPressOngoing(2) emits HOLD_TICK");
    check(quiet, "second scroll tick IS quiet");

    check(matter_switch_decode(&st, 2, MATTER_SW_EV_MULTI_PRESS_ONGOING, 3, 3, false, f, m, &quiet) == ZB_REMOTE_HOLD_TICK,
          "scroll MultiPressOngoing(3) emits HOLD_TICK");
    check(quiet, "third scroll tick IS quiet");

    check(matter_switch_decode(&st, 2, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 3, 4, false, f, m, &quiet) == ZB_REMOTE_RELEASE,
          "scroll MultiPressComplete ends hold with RELEASE");
    check(!quiet, "scroll release is not quiet");

    /* Quick 1-detent flick skipping InitialPress/Ongoing (only MultiPressComplete(1)). */
    check(matter_switch_decode(&st, 3, MATTER_SW_EV_MULTI_PRESS_COMPLETE, 1, 5, false, f, m, &quiet) == ZB_REMOTE_HOLD_TICK,
          "bare scroll MultiPressComplete(1) nudges with HOLD_TICK");
    check(!quiet, "bare scroll flick is not quiet");

    /* Subsequent turn on ep 2 starts fresh (not quiet on first tick). */
    check(matter_switch_decode(&st, 2, MATTER_SW_EV_INITIAL_PRESS, 0, 6, false, f, m, &quiet) == ZB_REMOTE_HOLD_TICK,
          "next scroll turn emits HOLD_TICK");
    check(!quiet, "new turn first tick is not quiet");
}

static void test_simple_switches(void)
{
    matter_switch_node_t st = { 0 };
    bool quiet = false;

    /* Plain MS + MSR button (no MSM): ShortRelease emits CLICK so buttons.c can pair doubles. */
    const uint32_t f_msr = MATTER_SW_FEAT_MS | MATTER_SW_FEAT_MSR;
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 1, false, f_msr, 0, &quiet) == ZB_REMOTE_IGNORED,
          "MS+MSR ignores InitialPress");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_SHORT_RELEASE, 0, 2, false, f_msr, 0, &quiet) == ZB_REMOTE_CLICK,
          "MS+MSR ShortRelease emits CLICK");

    /* Bare MS button (neither MSR nor MSM): InitialPress emits CLICK. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_INITIAL_PRESS, 0, 3, false, MATTER_SW_FEAT_MS, 0, &quiet) == ZB_REMOTE_CLICK,
          "bare MS emits CLICK on InitialPress");

    /* Latching switch (LS): SwitchLatched emits SINGLE. */
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_LATCHED, 0, 4, false, MATTER_SW_FEAT_LS, 0, &quiet) == ZB_REMOTE_SINGLE,
          "LS SwitchLatched emits SINGLE");
    check(matter_switch_decode(&st, 1, MATTER_SW_EV_LATCHED, 0, 5, false, MATTER_SW_FEAT_MS, 0, &quiet) == ZB_REMOTE_NONE,
          "SwitchLatched ignored without LS feature");
}

int main(void)
{
    test_bilresa_dual_button();
    test_bilresa_scroll_wheel();
    test_simple_switches();
    printf("all %d checks passed\n", s_checks);
    return 0;
}
