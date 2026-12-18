/* Host test for the Matter lamps' command gate in main/matter_ctl.cpp, and for
 * when a device counts as gone.
 *
 * The gate decides which command goes to a lamp and which waits; its faults show
 * on hardware only as a light that sometimes does the wrong thing - comes back on
 * after a fade off, skips the warm-off's colour, lags a slider by seconds. The
 * region is plain C inside a C++ file (see test/Makefile), extracted, never
 * copied.
 *
 *   make -C test
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* zb_coordinator.h's, which the region reads an On/Off by. */
typedef enum {
    ZB_ONOFF_OFF = 0,
    ZB_ONOFF_ON,
    ZB_ONOFF_TOGGLE,
} zb_onoff_cmd_t;

#include "mctl-gate.inc"

static int failures;
static int checks;

#define EXPECT(cond, ...) do {                     \
        checks++;                                  \
        if (!(cond)) {                             \
            printf("\n  line %d: ", __LINE__);     \
            printf(__VA_ARGS__);                   \
            failures++;                            \
        }                                          \
    } while (0)

#define S 1000000LL

static mctl_cmd_t mk(uint8_t kind, uint16_t a, uint16_t b)
{
    mctl_cmd_t c = { 0 };
    c.kind = kind;
    c.a    = a;
    c.b    = b;
    return c;
}

/* The next command the gate lets out, with the counters discarded. */
static bool next(mctl_gate_t *g, int64_t now, bool can_send, mctl_cmd_t *out)
{
    int dropped = 0, timed_out = 0;
    return mctl_gate_next(g, now, can_send, out, &dropped, &timed_out);
}

static void test_first_goes_second_waits(void)
{
    mctl_gate_t g = { 0 };
    mctl_cmd_t  c;
    const mctl_cmd_t on = mk(MCTL_CMD_ONOFF, 1, 0);
    mctl_gate_admit(&g, &on, 0);
    EXPECT(next(&g, 0, true, &c) && c.kind == MCTL_CMD_ONOFF, "an idle lamp's command did not go");
    EXPECT(!next(&g, 1000, true, &c), "a second command went while the first was unanswered");

    /* Two levels while the On is out: the newer replaces the older. */
    const mctl_cmd_t l1 = mk(MCTL_CMD_LEVEL, 50, 0), l2 = mk(MCTL_CMD_LEVEL, 200, 0);
    mctl_gate_admit(&g, &l1, 1000);
    mctl_gate_admit(&g, &l2, 2000);
    EXPECT(!next(&g, 3000, true, &c), "a queued command overtook the one on its way");
    mctl_gate_done(&g, 4000);
    EXPECT(next(&g, 4000, true, &c) && c.kind == MCTL_CMD_LEVEL && c.a == 200,
           "the newer level did not replace the older (got kind %u a %u)", c.kind, c.a);
    mctl_gate_done(&g, 5000);
    EXPECT(!g.busy && !next(&g, 5000, true, &c), "the gate did not end idle");
}

static void test_level_before_colour(void)
{
    mctl_gate_t g = { 0 };
    mctl_cmd_t  c;
    const mctl_cmd_t first = mk(MCTL_CMD_LEVEL, 10, 0);
    mctl_gate_admit(&g, &first, 0);
    next(&g, 0, true, &c);
    /* A curve's colour, then its level: both wait; the level goes first. */
    const mctl_cmd_t ct = mk(MCTL_CMD_CT, 370, 0), lvl = mk(MCTL_CMD_LEVEL, 100, 0);
    mctl_gate_admit(&g, &ct, 10);
    mctl_gate_admit(&g, &lvl, 20);
    mctl_gate_done(&g, 30);
    EXPECT(next(&g, 30, true, &c) && c.kind == MCTL_CMD_LEVEL, "the colour went before its level");
    mctl_gate_done(&g, 40);
    EXPECT(next(&g, 40, true, &c) && c.kind == MCTL_CMD_CT && c.a == 370,
           "the colour was lost behind the level");

    /* Hue and xy are colour too: one replaces the other, neither replaces a level. */
    const mctl_cmd_t hs = mk(MCTL_CMD_HS, 1, 2), xy = mk(MCTL_CMD_XY, 3, 4), l = mk(MCTL_CMD_LEVEL, 5, 0);
    mctl_gate_admit(&g, &hs, 50);
    mctl_gate_admit(&g, &l, 51);
    mctl_gate_admit(&g, &xy, 52);
    mctl_gate_done(&g, 60);
    EXPECT(next(&g, 60, true, &c) && c.kind == MCTL_CMD_LEVEL, "a colour replaced a level");
    mctl_gate_done(&g, 70);
    EXPECT(next(&g, 70, true, &c) && c.kind == MCTL_CMD_XY && c.a == 3, "xy did not replace hue");
}

/* Without a transition a warm-off is the colour, then the off. It queues behind a
 * command of the same channel that has not gone yet instead of replacing it. */
static void test_instant_warm_off(void)
{
    mctl_gate_t g = { 0 };
    mctl_cmd_t  c;
    const mctl_cmd_t first = mk(MCTL_CMD_LEVEL, 3, 0), warm = mk(MCTL_CMD_WARM_OFF, 454, 0);
    mctl_gate_admit(&g, &first, 0);        /* both before anything is sent */
    mctl_gate_admit(&g, &warm, 0);
    EXPECT(next(&g, 1000, true, &c) && c.kind == MCTL_CMD_LEVEL && c.a == 3, "the first command was replaced");
    mctl_gate_done(&g, 2000);
    EXPECT(next(&g, 2000, true, &c) && c.kind == MCTL_CMD_WARM_OFF && c.step == MCTL_WARM_COLOUR,
           "the warm-off did not start with its colour");
    EXPECT(!next(&g, 2001, true, &c), "the off overtook the colour");
    mctl_gate_done(&g, 3000);
    EXPECT(next(&g, 3000, true, &c) && c.kind == MCTL_CMD_WARM_OFF && c.step == MCTL_WARM_OFF && c.a == 454,
           "the off did not follow its colour");
    /* A level asked for meanwhile waits for the off, not the other way round. */
    const mctl_cmd_t lvl = mk(MCTL_CMD_LEVEL, 100, 0);
    mctl_gate_admit(&g, &lvl, 3100);
    EXPECT(!next(&g, 3200, true, &c), "a level overtook the off");
    mctl_gate_done(&g, 4000);
    EXPECT(next(&g, 4000, true, &c) && c.kind == MCTL_CMD_LEVEL, "the level after the off was lost");
}

/* When the off of a 0.8 s warm-off is due, counted from its dim's answer. */
#define OFF8 1700000

/* A warm-off sent at `t` that has had its dim and its colour answered at once and
 * waits for the dim to end. */
static mctl_gate_t fading(int64_t t, uint16_t ds)
{
    mctl_gate_t g    = { 0 };
    mctl_cmd_t  c, warm = mk(MCTL_CMD_WARM_OFF, 454, 1);
    warm.transition_ds  = ds;
    mctl_gate_admit(&g, &warm, t);
    EXPECT(next(&g, t, true, &c) && c.step == MCTL_WARM_DIM && c.transition_ds == ds, "no dim first");
    mctl_gate_done(&g, t);
    EXPECT(next(&g, t, true, &c) && c.step == MCTL_WARM_COLOUR && c.transition_ds == ds, "no colour with the dim");
    mctl_gate_done(&g, t);
    return g;
}

/* The colour is there when the dim ends, however long the dim took to be answered,
 * and the off waits for the dim counted from its answer. */
static void test_colour_ends_with_the_dim(void)
{
    static const struct { int64_t rtt_us; uint16_t colour_ds; } k[] = {
        { 0, 8 }, { 1, 7 }, { 100000, 7 }, { 150000, 6 }, { 790000, 0 }, { 800000, 0 }, { 3 * S, 0 },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        mctl_gate_t g = { 0 };
        mctl_cmd_t  c, warm = mk(MCTL_CMD_WARM_OFF, 454, 1);
        warm.transition_ds  = 8;
        mctl_gate_admit(&g, &warm, 0);
        next(&g, 1 * S, true, &c);                          /* a second for the session */
        const int64_t t = 1 * S + k[i].rtt_us;
        mctl_gate_done(&g, t);
        EXPECT(next(&g, t, true, &c) && c.step == MCTL_WARM_COLOUR && c.transition_ds == k[i].colour_ds,
               "answered after %lld us: colour over %u ds, not %u", (long long)k[i].rtt_us, c.transition_ds,
               k[i].colour_ds);
        mctl_gate_done(&g, t + 100000);
        EXPECT(!next(&g, t + OFF8 - 1, true, &c) && next(&g, t + OFF8, true, &c) && c.step == MCTL_WARM_OFF,
               "answered after %lld us: the off did not wait for the dim", (long long)k[i].rtt_us);
        /* A colour answered after the dim has run: the off goes at once. */
        g.inflight.step = MCTL_WARM_COLOUR;
        mctl_gate_done(&g, t + 5 * S);
        EXPECT(next(&g, t + 5 * S, true, &c) && c.step == MCTL_WARM_OFF, "the off waited for nothing");
    }
}

/* With a transition the off waits for it: sent at once, it cut the fade short and
 * the lamp jumped to its warmest at nearly full brightness (2026-12-18). */
static void test_warm_off_waits_for_its_fade(void)
{
    mctl_cmd_t  c;
    mctl_gate_t g = fading(10 * S, 8);
    EXPECT(mctl_gate_due_in(&g, 10 * S) == OFF8, "due in %lld us", (long long)mctl_gate_due_in(&g, 10 * S));
    EXPECT(!next(&g, 10 * S + OFF8 - 1, true, &c), "the off cut the fade short");
    EXPECT(next(&g, 10 * S + OFF8, true, &c) && c.kind == MCTL_CMD_WARM_OFF && c.step == MCTL_WARM_OFF, "no off after the fade");
    EXPECT(mctl_gate_due_in(&g, 10 * S + OFF8) == 0, "an off on its way is still due");
    mctl_gate_done(&g, 12 * S);
    EXPECT(!g.busy, "the gate did not end idle");

    /* The stale limit counts from when the off was due, and still ends it. */
    g = fading(0, 30);
    EXPECT(next(&g, 5 * S + MCTL_STALE_US - 1, true, &c) && c.step == MCTL_WARM_OFF, "the off went stale during its fade");
    g = fading(0, 30);
    EXPECT(!next(&g, 5 * S + MCTL_STALE_US, true, &c) && !g.busy, "a stale off went");

    /* Whatever says on or off or how bright, meanwhile, replaces the off. */
    const mctl_cmd_t on = mk(MCTL_CMD_ONOFF, ZB_ONOFF_ON, 0), lvl = mk(MCTL_CMD_LEVEL, 100, 0);
    const mctl_cmd_t in = mk(MCTL_CMD_FADE_IN, 100, 0), off = mk(MCTL_CMD_ONOFF, ZB_ONOFF_OFF, 0);
    const mctl_cmd_t *newer[] = { &on, &lvl, &in, &off };
    for (int i = 0; i < 4; i++) {
        g = fading(0, 8);
        mctl_gate_admit(&g, newer[i], 300000);
        EXPECT(next(&g, 300000, true, &c) && c.kind == newer[i]->kind && c.a == newer[i]->a && c.step == 0,
               "command %u waited for the off", newer[i]->kind);
        mctl_gate_done(&g, 400000);
        while (next(&g, 3 * S, true, &c)) {
            EXPECT(c.kind != MCTL_CMD_WARM_OFF, "the off came after command %u", newer[i]->kind);
            mctl_gate_done(&g, 3 * S);
        }
    }

    /* The same for one that comes while the dim or the colour is still on its way. */
    mctl_cmd_t warm    = mk(MCTL_CMD_WARM_OFF, 454, 1);
    warm.transition_ds = 8;
    for (int step = MCTL_WARM_DIM; step <= MCTL_WARM_COLOUR; step++) {
        g = (mctl_gate_t){ 0 };
        mctl_gate_admit(&g, &warm, 0);
        next(&g, 0, true, &c);
        if (step == MCTL_WARM_COLOUR) {
            mctl_gate_done(&g, 500);
            next(&g, 500, true, &c);
        }
        EXPECT(c.step == step, "at step %d, not %d", c.step, step);
        mctl_gate_admit(&g, &lvl, 1000);
        mctl_gate_done(&g, 2000);
        EXPECT(next(&g, 2000, true, &c) && c.kind == MCTL_CMD_LEVEL && !g.pending[MCTL_CH_LEVEL].kind,
               "a level behind step %d did not replace the off", step);
    }

    /* A Toggle means "from off", and a colour says nothing of on or off: both wait. */
    const mctl_cmd_t toggle = mk(MCTL_CMD_ONOFF, ZB_ONOFF_TOGGLE, 0), ct = mk(MCTL_CMD_CT, 300, 0);
    const mctl_cmd_t *later[] = { &toggle, &ct };
    for (int i = 0; i < 2; i++) {
        g = fading(0, 8);
        mctl_gate_admit(&g, later[i], 300000);
        EXPECT(!next(&g, 300000, true, &c), "command %u overtook the off", later[i]->kind);
        EXPECT(next(&g, OFF8, true, &c) && c.kind == MCTL_CMD_WARM_OFF, "the off was lost to %u", later[i]->kind);
        mctl_gate_done(&g, 2 * S);
        EXPECT(next(&g, 2 * S, true, &c) && c.kind == later[i]->kind, "command %u was lost", later[i]->kind);
    }

    /* A second fade out changes nothing, whenever it comes. */
    const mctl_cmd_t again = mk(MCTL_CMD_FADE_OFF, 0, 0);
    g = fading(0, 8);
    mctl_gate_admit(&g, &again, 300000);
    EXPECT(!next(&g, 300000, true, &c), "a second off cut the fade short");
    EXPECT(next(&g, OFF8, true, &c) && c.kind == MCTL_CMD_WARM_OFF, "a second off replaced the first");
    g = (mctl_gate_t){ 0 };
    mctl_gate_admit(&g, &warm, 0);
    next(&g, 0, true, &c);
    mctl_gate_admit(&g, &again, 1000);
    mctl_gate_done(&g, 2000);
    EXPECT(next(&g, 2000, true, &c) && c.step == MCTL_WARM_COLOUR, "a second off behind the dim replaced it");
    mctl_gate_done(&g, 3000);
    EXPECT(!next(&g, 3000, true, &c) && next(&g, 2000 + OFF8, true, &c) && c.step == MCTL_WARM_OFF,
           "a second off behind the dim cut the fade short");
    mctl_gate_done(&g, 2 * S);
    EXPECT(!g.busy, "the second off was left behind");
}

/* A lamp that switched itself off at the end of its dim needs no off. */
static void test_dark_before_its_off(void)
{
    mctl_cmd_t  c;
    mctl_gate_t g = fading(0, 8);
    EXPECT(!mctl_gate_dark(&g) && !g.busy, "the off still waits for a dark lamp");
    EXPECT(!next(&g, 5 * S, true, &c), "a dark lamp was sent an off");

    /* What waited behind the off goes now. */
    const mctl_cmd_t toggle = mk(MCTL_CMD_ONOFF, ZB_ONOFF_TOGGLE, 0);
    g = fading(0, 8);
    mctl_gate_admit(&g, &toggle, 300000);
    EXPECT(mctl_gate_dark(&g) && next(&g, 1 * S, true, &c) && c.kind == MCTL_CMD_ONOFF, "the toggle still waited");
    EXPECT(!mctl_gate_dark(&g) && g.busy && g.sent, "a toggle on its way was dropped");

    /* Said while the dim or another command is out, it changes nothing: that may be
     * a report from before it. */
    mctl_cmd_t warm    = mk(MCTL_CMD_WARM_OFF, 454, 1);
    warm.transition_ds = 8;
    g = (mctl_gate_t){ 0 };
    EXPECT(!mctl_gate_dark(&g) && !g.busy, "an idle gate did something");
    mctl_gate_admit(&g, &warm, 0);
    EXPECT(!mctl_gate_dark(&g) && next(&g, 0, true, &c) && c.step == MCTL_WARM_DIM, "the dim was dropped");
    EXPECT(!mctl_gate_dark(&g) && g.sent, "a dim on its way was dropped");
    mctl_gate_done(&g, 1000);
    EXPECT(!mctl_gate_dark(&g) && next(&g, 1000, true, &c) && c.step == MCTL_WARM_COLOUR, "the colour was dropped");
}

static void test_fade_in_is_two_steps(void)
{
    mctl_gate_t g = { 0 };
    mctl_cmd_t  c;
    const mctl_cmd_t fi = mk(MCTL_CMD_FADE_IN, 120, 0);
    mctl_gate_admit(&g, &fi, 0);
    EXPECT(next(&g, 0, true, &c) && c.kind == MCTL_CMD_FADE_IN && c.step == 0, "no preset first");
    /* A ramp asked for before the preset is answered does not replace the ramp
     * half of the fade in: it waits. */
    const mctl_cmd_t lvl = mk(MCTL_CMD_LEVEL, 80, 0);
    mctl_gate_admit(&g, &lvl, 10);
    mctl_gate_done(&g, 20);
    EXPECT(next(&g, 20, true, &c) && c.kind == MCTL_CMD_FADE_IN && c.step == 1 && c.a == 120,
           "the ramp did not follow the preset");
    mctl_gate_done(&g, 30);
    EXPECT(next(&g, 30, true, &c) && c.kind == MCTL_CMD_LEVEL && c.a == 80, "the later level was lost");
    /* A failed preset still lets the ramp out: done is done, answered or not. */
    mctl_gate_done(&g, 40);
    mctl_gate_admit(&g, &fi, 50);
    next(&g, 50, true, &c);
    mctl_gate_done(&g, 60);
    EXPECT(next(&g, 60, true, &c) && c.step == 1, "the ramp was skipped after the preset");
}

static void test_waiting_for_a_session(void)
{
    mctl_gate_t g = { 0 };
    mctl_cmd_t  c;
    int dropped = 0, timed_out = 0;
    const mctl_cmd_t on = mk(MCTL_CMD_ONOFF, 1, 0);
    mctl_gate_admit(&g, &on, 0);
    EXPECT(!mctl_gate_next(&g, 5 * S, false, &c, &dropped, &timed_out), "a command went with no session");
    EXPECT(mctl_gate_next(&g, 10 * S, true, &c, &dropped, &timed_out) && c.kind == MCTL_CMD_ONOFF,
           "a command held for the session did not go once it was up");
    EXPECT(dropped == 0, "a command held for 10 s was dropped");

    /* Held past the stale limit, it is dropped - whether or not the session came -
     * and whatever waited behind it gets its own chance. */
    mctl_gate_t h = { 0 };
    const mctl_cmd_t lvl = mk(MCTL_CMD_LEVEL, 7, 0);
    mctl_gate_admit(&h, &on, 0);
    EXPECT(!mctl_gate_next(&h, MCTL_STALE_US + 1, false, &c, &dropped, &timed_out), "a stale command went");
    EXPECT(dropped == 1 && !h.busy, "a stale command was not dropped (%d)", dropped);
    mctl_gate_admit(&h, &on, 100 * S);
    EXPECT(mctl_gate_next(&h, 100 * S, true, &c, &dropped, &timed_out), "the On did not go");
    /* A level asked for a second before the unanswered On is given up on. */
    mctl_gate_admit(&h, &lvl, 100 * S + MCTL_GATE_TIMEOUT_US - 1 * S);
    dropped = 0;
    EXPECT(mctl_gate_next(&h, 100 * S + MCTL_GATE_TIMEOUT_US, true, &c, &dropped, &timed_out) &&
               c.kind == MCTL_CMD_LEVEL,
           "an answer that never came held the gate shut");
    EXPECT(timed_out == 1 && dropped == 0, "timed out %d, dropped %d", timed_out, dropped);
    /* Behind a command that hangs until the timeout, even one asked for right
     * after it is not stale yet when the gate opens: it was lost that way on
     * 2026-12-15, with the timeout longer than the stale limit. */
    mctl_gate_done(&h, 200 * S);
    mctl_gate_admit(&h, &on, 200 * S);
    mctl_gate_next(&h, 200 * S, true, &c, &dropped, &timed_out);
    mctl_gate_admit(&h, &lvl, 200 * S + 1);
    dropped = timed_out = 0;
    EXPECT(mctl_gate_next(&h, 200 * S + MCTL_GATE_TIMEOUT_US, true, &c, &dropped, &timed_out) &&
               c.kind == MCTL_CMD_LEVEL,
           "the command behind one that hung was lost");
    EXPECT(timed_out == 1 && dropped == 0, "timed out %d, dropped %d", timed_out, dropped);
    EXPECT(MCTL_ANSWER_MS * 1000LL < MCTL_GATE_TIMEOUT_US && MCTL_GATE_TIMEOUT_US < MCTL_STALE_US,
           "the limits are out of order");
}

/* A command that got no answer goes again, unless a newer one took its place. */
static void test_unanswered_goes_again(void)
{
    const int64_t A = MCTL_ANSWER_MS * 1000LL;
    const mctl_cmd_t l1 = mk(MCTL_CMD_LEVEL, 50, 0), l2 = mk(MCTL_CMD_LEVEL, 200, 0), ct = mk(MCTL_CMD_CT, 370, 0);
    mctl_gate_t g = { 0 };
    mctl_cmd_t  c;
    mctl_gate_admit(&g, &l1, 0);
    next(&g, 0, true, &c);
    mctl_gate_again(&g);
    EXPECT(!next(&g, A, false, &c), "it went with no session");
    EXPECT(next(&g, A + 1 * S, true, &c) && c.kind == MCTL_CMD_LEVEL && c.a == 50,
           "the unanswered level did not go again");

    /* A newer level wins; the colour that waited too still follows. */
    mctl_gate_admit(&g, &ct, A + 2 * S);
    mctl_gate_admit(&g, &l2, A + 3 * S);
    mctl_gate_again(&g);
    EXPECT(next(&g, 2 * A, true, &c) && c.kind == MCTL_CMD_LEVEL && c.a == 200, "the older level went again");
    mctl_gate_done(&g, 2 * A);
    EXPECT(next(&g, 2 * A, true, &c) && c.kind == MCTL_CMD_CT, "the colour was lost");

    /* A colour is not replaced by a level: it goes again, then the level. */
    mctl_gate_admit(&g, &l1, 2 * A);
    mctl_gate_again(&g);
    EXPECT(next(&g, 2 * A, true, &c) && c.kind == MCTL_CMD_CT, "the unanswered colour was lost to a level");
    mctl_gate_done(&g, 2 * A);
    EXPECT(next(&g, 2 * A, true, &c) && c.kind == MCTL_CMD_LEVEL && c.a == 50, "the level was lost");
    mctl_gate_done(&g, 2 * A);
    EXPECT(!g.busy, "the gate did not end idle");

    /* A later step of a command with several repeats that step, not the first. */
    const mctl_cmd_t warm = mk(MCTL_CMD_WARM_OFF, 454, 0);
    mctl_gate_admit(&g, &warm, 100 * S);
    next(&g, 100 * S, true, &c);
    mctl_gate_done(&g, 100 * S);
    next(&g, 100 * S, true, &c);
    mctl_gate_again(&g);
    EXPECT(next(&g, 100 * S + A, true, &c) && c.kind == MCTL_CMD_WARM_OFF && c.step == MCTL_WARM_OFF,
           "the off was not repeated");
    mctl_gate_done(&g, 100 * S + A);

    /* Nobody ever answers: the tries end at the stale limit, counted from the press. */
    int dropped = 0, timed_out = 0, tries = 0;
    int64_t t = 200 * S;
    mctl_gate_admit(&g, &l1, t);
    while (tries < 10 && mctl_gate_next(&g, t, true, &c, &dropped, &timed_out)) {
        tries++;
        t += A;
        mctl_gate_again(&g);
    }
    EXPECT(tries == 3 && dropped == 1 && !g.busy, "%d tries, %d dropped", tries, dropped);

    /* Nothing on its way: nothing to repeat. */
    mctl_gate_again(&g);
    EXPECT(!g.busy && !next(&g, t, true, &c), "an idle gate sent something");
}

static void test_needs_session(void)
{
    EXPECT(mctl_needs_session(1, 0, 5 * S), "a lamp never heard kept its session");
    EXPECT(mctl_needs_session(1, 4 * S, 5 * S), "a silent lamp kept its session");
    /* 2026-12-15: the lamp's report came in after the command it never got. */
    EXPECT(mctl_needs_session(1, 6 * S, 5 * S), "a lamp that only sends kept its session");
    EXPECT(mctl_needs_session(3, 4 * S, 5 * S), "a silent bridge kept its session");
    EXPECT(!mctl_needs_session(3, 6 * S, 5 * S), "a bridge slow with one lamp lost the others' session");
}

static void test_unreachable(void)
{
    EXPECT(!mctl_refuses(true, 0, 1000 * S), "a device that is up was refused");
    EXPECT(!mctl_refuses(false, 0, 1 * S), "a device still connecting at boot was refused");
    EXPECT(!mctl_refuses(false, 100 * S, 100 * S + MCTL_UNREACH_US), "refused at exactly the limit");
    EXPECT(mctl_refuses(false, 100 * S, 100 * S + MCTL_UNREACH_US + 1), "a device down past the limit was not refused");
}

int main(void)
{
    test_first_goes_second_waits();
    test_level_before_colour();
    test_instant_warm_off();
    test_colour_ends_with_the_dim();
    test_warm_off_waits_for_its_fade();
    test_dark_before_its_off();
    test_fade_in_is_two_steps();
    test_waiting_for_a_session();
    test_unanswered_goes_again();
    test_needs_session();
    test_unreachable();
    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
