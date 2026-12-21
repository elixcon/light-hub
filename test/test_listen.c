/* The listening window after a send (radio_coex.c): how long it stays open, and
 * that windows never take more than their share of the time, whatever is sent. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define IRAM_ATTR
#include "listen-window.inc"

static int checks, failures;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

/* Sends every `every` us from `t` on for `span` us; the time windows were open. */
static int64_t run(listen_t *w, int64_t t, int64_t span, int64_t every, int *refused)
{
    int64_t open = 0, end = t;
    for (int64_t now = t; now < t + span; now += every) {
        if (!listen_open(w, now)) {
            (*refused)++;
            continue;
        }
        open += w->until_us - (now > end ? now : end);
        end = w->until_us;
    }
    return open;
}

int main(void)
{
    const int64_t s  = 1000000;
    int           no = 0;
    listen_t      w  = { 0 };

    check(listen_open(&w, 10 * s) && w.until_us == 10 * s + LISTEN_WINDOW_US, "a send opens a window");
    check(w.credit_us == LISTEN_CREDIT_US - LISTEN_WINDOW_US, "which is charged for");
    check(listen_open(&w, 10 * s + 5000) && w.until_us == 10 * s + 5000 + LISTEN_WINDOW_US,
          "a second send moves its end");
    check(w.credit_us >= LISTEN_CREDIT_US - LISTEN_WINDOW_US - 5000, "and is charged only for what it adds");

    /* A command a second, an exchange of three frames each, is never held back. */
    w = (listen_t){ 0 };
    for (int i = 0; i < 600; i++) {
        (void)run(&w, (20 + i) * s, 45000, 15000, &no);
    }
    check(no == 0, "a command a second always has its windows");

    /* A room of sixteen lamps at once, two frames each, after a quiet spell. */
    w = (listen_t){ 0 };
    (void)run(&w, 100 * s, 32 * 12000, 12000, &no);
    check(no == 0, "so does a whole room at once");

    /* Sent without a pause for a minute, at several rates: the share, plus what
     * had been saved up and one window's worth of rounding. */
    const int64_t every[] = { 700, 3000, 12000, 24000, 26000, 40000, 60000, 100000 };
    for (size_t i = 0; i < sizeof(every) / sizeof(every[0]); i++) {
        w  = (listen_t){ 0 };
        no = 0;
        const int64_t open = run(&w, 200 * s, 60 * s, every[i], &no);
        check(open <= 60 * s / LISTEN_SHARE + LISTEN_CREDIT_US + LISTEN_WINDOW_US, "the share holds");
        check(open >= 60 * s / LISTEN_SHARE * 9 / 10, "and is made use of");
        check(no > 0, "by refusing windows");
    }

    /* Refused, a window that is open is left to end when it would have. */
    w = (listen_t){ .until_us = 5 * s + 10000, .at_us = 5 * s, .credit_us = 1000 };
    check(!listen_open(&w, 5 * s) && w.until_us == 5 * s + 10000, "a refusal leaves an open window alone");

    /* Saved up again after a pause, and never more than the reserve. */
    check(listen_open(&w, 900 * s) && w.credit_us == LISTEN_CREDIT_US - LISTEN_WINDOW_US,
          "a pause fills the reserve and no more");

    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
