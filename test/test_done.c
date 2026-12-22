/* What the coordinator remembers of each endpoint's bindings, reporting and fade
 * time (main/zb_coordinator.c): that a lamp paired again is asked for all of it
 * again, and that a new fade time gets to every lamp, whatever is lost on the
 * way. Either failure shows only as a lamp that behaves a little unlike the
 * others until the next restart. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK                0
#define ESP_ERR_INVALID_STATE 0x103
#define portMAX_DELAY         0
#define pdMS_TO_TICKS(ms)     (ms)

#define ZBC_IEEE_LEN 8
#define CONFIG_ZBC_MAX_DEVICES 8
#define CONFIG_ZBC_MAX_ENDPOINTS_PER_DEVICE 2
#define ZBC_FEAT_ONOFF (1u << 0)
#define ZBC_FEAT_LEVEL (1u << 1)
#define ZBC_WORK_FADE 1u
#define ZBC_REFRESH_PACE_MS 60

#define CL_ONOFF 0x0006
#define CL_LEVEL 0x0008
#define ZB_REMOTE_CL_HUE 0xFC00
static const uint16_t ZBC_BINDABLE[] = { CL_ONOFF, CL_LEVEL, 0x0012, 0x0406 };
#define ZBC_BINDABLE_CLUSTERS 4
#define ZBC_DONE_BIT_HUE ZBC_BINDABLE_CLUSTERS

typedef struct { uint8_t ep; uint16_t features; } zbc_endpoint_t;
typedef struct {
    uint8_t ieee[ZBC_IEEE_LEN];
    uint8_t ep_count;
    zbc_endpoint_t eps[CONFIG_ZBC_MAX_ENDPOINTS_PER_DEVICE];
} zbc_device_t;

/* Six lamps; lamp n has the short address n + 1 and the IEEE address n, n, ... */
#define LAMPS 6
static zbc_device_t lamps[LAMPS];
static bool     present[LAMPS], gone[LAMPS];
static int      lose[LAMPS];          /* how many writes to it get lost */
static bool     mute[LAMPS];          /* takes them and never answers */
static uint16_t holds[LAMPS];         /* the fade time it has */
static int      written[LAMPS];
static uint16_t setting;
static int      in_a_row, most_in_a_row, timer_us, posted;
static bool     s_stack_started = true, locked;
static int      s_fade_timer;

static bool ieee_of(uint16_t addr, uint8_t out[ZBC_IEEE_LEN])
{
    if (addr < 1 || addr > LAMPS || !present[addr - 1]) return false;
    memcpy(out, lamps[addr - 1].ieee, ZBC_IEEE_LEN);
    return true;
}
static bool device_db_short_by_ieee(const uint8_t ieee[ZBC_IEEE_LEN], uint16_t *out)
{
    *out = (uint16_t)(ieee[0] + 1);
    return present[ieee[0]];
}
static void device_db_for_each(void (*cb)(const zbc_device_t *, void *), void *ctx)
{
    for (int i = 0; i < LAMPS; i++) {
        if (present[i]) cb(&lamps[i], ctx);
    }
}
static bool reach_is_gone(uint16_t addr) { return gone[addr - 1]; }
static uint16_t settings_transition_ds(void) { return setting; }
static void esp_zigbee_lock_acquire(int t) { (void)t; locked = true; }
static void esp_zigbee_lock_release(void) { locked = false; }
static void vTaskDelay(int t) { (void)t; in_a_row = 0; }
static void work_post(uint32_t bits) { posted += bits == ZBC_WORK_FADE; }
static void esp_timer_stop(int t) { (void)t; timer_us = 0; }
static void esp_timer_start_once(int t, int64_t us) { (void)t; timer_us = (int)us; }

static bool     read_back[LAMPS];
static uint16_t answers[64];
static uint8_t  answer_ep[64];
static int      n_answers;

static int checks, failures;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("\n  FAIL %s", what);
    }
}

static void write_onoff_transition(uint16_t addr, uint8_t ep, uint16_t ds, bool verify)
{
    read_back[addr - 1] = verify;
    check(locked, "written under the stack lock");
    if (++in_a_row > most_in_a_row) most_in_a_row = in_a_row;
    written[addr - 1]++;
    if (lose[addr - 1] > 0) {
        lose[addr - 1]--;
        return;
    }
    holds[addr - 1] = ds;
    if (!mute[addr - 1]) {
        answers[n_answers]     = addr;
        answer_ep[n_answers++] = ep;
    }
}

#include "done.inc"
#include "fade.inc"

static void deliver(void)
{
    for (int i = 0; i < n_answers; i++) {
        fade_answered(answers[i], answer_ep[i]);
    }
    n_answers = 0;
}

/* Runs the worker until its timer stops asking for it; returns the rounds. */
static int rounds(void)
{
    int n = 0;
    do {
        timer_us = 0;
        fade_work();
        deliver();
        n++;
    } while (timer_us && n < 50);
    return n;
}

static void fresh(uint16_t ds)
{
    memset(s_done, 0, sizeof(s_done));
    memset(lose, 0, sizeof(lose));
    memset(mute, 0, sizeof(mute));
    memset(gone, 0, sizeof(gone));
    memset(holds, 0, sizeof(holds));
    memset(written, 0, sizeof(written));
    n_answers = posted = timer_us = in_a_row = most_in_a_row = 0;
    setting = ds;
    for (int i = 0; i < LAMPS; i++) {
        lamps[i] = (zbc_device_t){ .ep_count = 1, .eps = { { .ep = 11, .features = ZBC_FEAT_ONOFF | ZBC_FEAT_LEVEL } } };
        memset(lamps[i].ieee, i, ZBC_IEEE_LEN);
        present[i] = true;
    }
}

static bool all_hold(uint16_t ds)
{
    for (int i = 0; i < LAMPS; i++) {
        if (present[i] && (lamps[i].eps[0].features & ZBC_FEAT_LEVEL) && holds[i] != ds) return false;
    }
    return true;
}

static void test_marks(void)
{
    fresh(0);
    lamps[2].ep_count = 2;
    lamps[2].eps[1]   = (zbc_endpoint_t){ .ep = 12, .features = ZBC_FEAT_ONOFF };
    done_mark(ZBC_DONE_BIND, 3, 11, CL_ONOFF, false);
    done_mark(ZBC_DONE_BIND, 3, 11, CL_LEVEL, true);
    done_mark(ZBC_DONE_CONFIG, 3, 12, CL_ONOFF, false);
    done_mark(ZBC_DONE_BIND, 4, 11, CL_ONOFF, false);
    check(done_has(ZBC_DONE_BIND, 3, 11, CL_ONOFF) && done_has(ZBC_DONE_BIND, 3, 11, CL_LEVEL) &&
          done_has(ZBC_DONE_CONFIG, 3, 12, CL_ONOFF), "answers are kept");
    check(done_refused_ieee(ZBC_DONE_BIND, lamps[2].ieee, 11, CL_LEVEL), "and that one was a refusal");
    check(!done_has(ZBC_DONE_CONFIG, 3, 11, CL_ONOFF), "the two kinds are apart");

    /* Reset and paired again: all of it is asked for again, on both endpoints. */
    done_forget_device(lamps[2].ieee);
    check(!done_has(ZBC_DONE_BIND, 3, 11, CL_ONOFF) && !done_has(ZBC_DONE_BIND, 3, 11, CL_LEVEL) &&
          !done_has(ZBC_DONE_CONFIG, 3, 12, CL_ONOFF), "a new join forgets the device's answers");
    check(!done_refused_ieee(ZBC_DONE_BIND, lamps[2].ieee, 11, CL_LEVEL), "and its refusal");
    check(done_has(ZBC_DONE_BIND, 4, 11, CL_ONOFF), "another device's stand");
    done_mark(ZBC_DONE_BIND, 3, 11, CL_LEVEL, false);
    check(done_has(ZBC_DONE_BIND, 3, 11, CL_LEVEL) &&
          !done_refused_ieee(ZBC_DONE_BIND, lamps[2].ieee, 11, CL_LEVEL), "the new answer counts, not the old");

    /* The first row is all zeroes in its address: an empty row is not its. */
    memset(s_done, 0, sizeof(s_done));
    done_forget_device(lamps[0].ieee);
    check(done_row(lamps[0].ieee, 11) == -1, "nothing to forget makes no row");
}

static void test_fade(void)
{
    fresh(20);
    lamps[5].eps[0].features = ZBC_FEAT_ONOFF;       /* a plug */
    check(zb_apply_onoff_transition() == ESP_OK && posted == 1 && written[0] == 0, "handed to the worker");
    check(rounds() == 2 && all_hold(20), "every lamp has it");
    check(written[0] == 1 && written[4] == 1 && written[5] == 0, "each is written once, the plug not at all");
    check(most_in_a_row == 1, "one at a time");

    fresh(20);
    lose[1] = 1;
    lose[3] = 2;
    zb_apply_onoff_transition();
    rounds();
    check(all_hold(20) && written[1] == 2 && written[3] == 3 && written[0] == 1, "a lost write is sent again");

    fresh(20);
    mute[2] = true;
    zb_apply_onoff_transition();
    check(rounds() < 10 && written[2] == ZBC_FADE_TRIES, "a lamp that never answers is let be");

    /* Out of reach: no tries spent, nothing on air, and no timer kept going. */
    fresh(20);
    gone[4] = true;
    zb_apply_onoff_transition();
    rounds();
    check(written[4] == 0 && timer_us == 0, "a lamp out of reach is not written to");
    gone[4] = false;
    rounds();                                         /* the five-minute scan */
    check(all_hold(20) && written[0] == 1, "it is told once it is back");

    /* Changed again before the answers to the first are in. */
    fresh(20);
    zb_apply_onoff_transition();
    fade_work();
    setting = 5;
    zb_apply_onoff_transition();
    deliver();
    rounds();
    check(all_hold(5), "an answer to the old time does not stand for the new");

    /* One lamp joins, or comes back: only it is written, as persistently as after
     * a change, but not read back. */
    fresh(20);
    lose[2] = 1;
    esp_zigbee_lock_acquire(0);
    fade_post(lamps[2].ieee, lamps[2].eps[0].ep);
    esp_zigbee_lock_release();
    check(posted == 1 && written[2] == 0, "a lamp that joins is left to the worker too");
    rounds();
    check(holds[2] == 20 && written[2] == 2 && !read_back[2], "and written again when that was lost");
    check(written[0] == 0 && written[3] == 0, "the others are left alone");
    zb_apply_onoff_transition();
    rounds();
    check(read_back[2], "a changed setting is read back");

    fresh(20);
    zb_apply_onoff_transition();
    present[1] = false;
    rounds();
    check(written[1] == 0 && s_done[1].fade_left == 0, "a removed lamp is dropped");

    fresh(20);
    s_stack_started = false;
    check(zb_apply_onoff_transition() == ESP_ERR_INVALID_STATE && posted == 0, "no network, nothing to do");
    s_stack_started = true;
}

int main(void)
{
    test_marks();
    test_fade();
    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
