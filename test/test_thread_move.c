/* The dataset timestamps of a Thread channel move (thread_mgr.c). OpenThread is
 * modelled by its one rule that matters here: a Pending Dataset whose delay has
 * run out replaces the Active one only if its active timestamp is newer. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "thread-move.inc"

static int checks, failures;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

typedef struct { uint64_t active, pending; int ch; } ds_t;

static ds_t ask(uint64_t active, const ds_t *pend, int ch)
{
    ds_t d = { .ch = ch };
    move_timestamps(active, pend != NULL, pend ? pend->active : 0, pend ? pend->pending : 0, &d.active,
                    &d.pending);
    return d;
}

static void fire(uint64_t *active, int *ch, const ds_t *d)
{
    if (d->active > *active) {
        *active = d->active;
        *ch     = d->ch;
    }
}

int main(void)
{
    uint64_t active = 7;
    int      ch     = 20;

    ds_t a = ask(active, NULL, 25);
    check(a.active == 8 && a.pending == 8, "one move counts on from the active dataset");
    fire(&active, &ch, &a);
    check(ch == 25 && active == 8, "one move is taken");

    /* The second asked for while the first is pending, the first firing before
     * the second is registered: the case that left Thread on channel 25. */
    active = 7, ch = 20;
    a      = ask(active, NULL, 25);
    ds_t b = ask(active, &a, 20);
    check(b.pending > a.pending, "the second pending dataset is newer than the first");
    fire(&active, &ch, &a);
    fire(&active, &ch, &b);
    check(ch == 20, "the second move is taken after the first");

    /* The second replacing the first before it fires. */
    active = 7, ch = 20;
    fire(&active, &ch, &b);
    check(ch == 20 && active == b.active, "the second move is taken on its own");

    /* A stale pending dataset must not turn the clock back. */
    const ds_t old = { .active = 3, .pending = 3, .ch = 11 };
    a = ask(9, &old, 15);
    check(a.active == 10 && a.pending == 10, "an older pending dataset is passed over");

    /* What the radio may be tuned to beside the target. */
    check(move_old_channel(20, 20, 25) == 20, "one move: the channel both are on");
    check(move_old_channel(20, 25, 20) == 25, "a move back before Thread has followed: Zigbee's");
    check(move_old_channel(20, 25, 15) == 25, "or on to a third: Zigbee's");
    check(move_old_channel(25, 20, 20) == 25, "a move given up: the one Thread went to");
    check(move_old_channel(20, 0, 25) == 20, "Zigbee's not known: Thread's");

    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
