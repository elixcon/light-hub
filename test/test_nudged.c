/* Host test for the colour that follows a run of nudges, in buttons.c.
 *
 * A wheel's steps are sent with wide colour deadbands, and nothing says the wheel
 * has stopped. Wrong here, a room that was dimmed with it stays in the colour of
 * some brightness it passed on the way.
 *
 * nudged.inc is extracted from main/buttons.c by the Makefile, never copied.
 *
 *   make -C test
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ZBC_BTN_MAX_SWEEPS, from button_db.h. */
#define CONFIG_ZBC_BUTTON_RULES 12
#include "bdb-types.inc"

typedef struct {
    uint16_t group_id;
    uint8_t  ieee[8];
    uint8_t  ep;
} lighting_target_t;

#include "nudged.inc"

#define STEP_US 300000LL       /* ZBTN_TURN_GAP_US: how often a turning wheel nudges */

static int s_checks;
static void ok(bool cond, const char *what)
{
    s_checks++;
    if (!cond) { printf("FAIL: %s\n", what); exit(1); }
}

static lighting_target_t room(int g)  { return (lighting_target_t){ .group_id = (uint16_t)g }; }
static lighting_target_t light(int n) { return (lighting_target_t){ .ieee = { 1, (uint8_t)n }, .ep = 11 }; }

static int waiting(const btn_nudged_t *tab)
{
    int n = 0;
    for (int i = 0; i < BTN_NUDGED_MAX; i++) n += tab[i].due != 0;
    return n;
}

/* The turn that showed it: an exact step, then coarse ones to 67 %. */
static void test_a_turn_is_settled_once_after_its_last_step(void)
{
    btn_nudged_t tab[BTN_NUDGED_MAX] = { 0 };
    const lighting_target_t r = room(1);
    lighting_target_t out;
    int64_t now = 1000000;
    ok(!nudged_note(tab, &r, false, now), "the first step is exact");
    ok(nudged_next_due(tab) == 0, "and leaves nothing to put right");
    for (int i = 0; i < 20; i++) {
        now += STEP_US;
        ok(nudged_note(tab, &r, true, now), "the next ones are coarse");
        ok(!nudged_take_due(tab, now, &out), "and nothing is due while it turns");
    }
    ok(waiting(tab) == 1, "one room waits, however many steps");
    ok(nudged_next_due(tab) == now + BTN_SETTLE_US, "counted from the last step");
    ok(!nudged_take_due(tab, now + BTN_SETTLE_US - 1, &out), "not before");
    ok(nudged_take_due(tab, now + BTN_SETTLE_US, &out) && out.ep == 0 && out.group_id == 1, "then that room");
    ok(!nudged_take_due(tab, now + 10 * BTN_SETTLE_US, &out) && nudged_next_due(tab) == 0, "once");
}

/* Turned down, then up: another button, the same room, and its first step is exact. */
static void test_turning_back_keeps_it_waiting(void)
{
    btn_nudged_t tab[BTN_NUDGED_MAX] = { 0 };
    const lighting_target_t down = room(1), up = room(1);
    nudged_note(tab, &down, true, 1000);
    ok(!nudged_note(tab, &up, false, 2000), "an exact step stays exact");
    ok(waiting(tab) == 1 && nudged_next_due(tab) == 2000 + BTN_SETTLE_US, "and puts the colour off with it");
}

static void test_rooms_and_lights_are_told_apart(void)
{
    btn_nudged_t tab[BTN_NUDGED_MAX] = { 0 };
    const lighting_target_t r1 = room(1), r2 = room(2), l1 = light(1), l2 = light(2);
    lighting_target_t other_ep = light(1), out;
    other_ep.ep = 12;
    nudged_note(tab, &r1, true, 100);
    nudged_note(tab, &r2, true, 200);
    nudged_note(tab, &l1, true, 300);
    nudged_note(tab, &l2, true, 400);
    nudged_note(tab, &other_ep, true, 500);
    ok(waiting(tab) == 5, "two rooms, two lights and a light's second endpoint");
    ok(nudged_next_due(tab) == 100 + BTN_SETTLE_US, "the first first");
    ok(nudged_take_due(tab, 100 + BTN_SETTLE_US, &out) && out.group_id == 1 && out.ep == 0, "which is the room");
    ok(nudged_next_due(tab) == 200 + BTN_SETTLE_US && waiting(tab) == 4, "the others still wait");
}

/* A colour nothing will put right must be exact in the first place. */
static void test_no_room_means_exact(void)
{
    btn_nudged_t tab[BTN_NUDGED_MAX] = { 0 };
    for (int i = 0; i < BTN_NUDGED_MAX; i++) {
        const lighting_target_t r = room(i + 1);
        ok(nudged_note(tab, &r, true, 100), "there is room for it");
    }
    const lighting_target_t more = room(99), first = room(1);
    ok(!nudged_note(tab, &more, true, 200), "one too many is sent exactly");
    ok(nudged_note(tab, &first, true, 200), "one that waits already stays coarse");
}

int main(void)
{
    test_a_turn_is_settled_once_after_its_last_step();
    test_turning_back_keeps_it_waiting();
    test_rooms_and_lights_are_told_apart();
    test_no_room_means_exact();
    printf("all %d checks passed\n", s_checks);
    return 0;
}
