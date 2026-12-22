/* Host test for fallback_held in main/wifi_manager.c: how long a device on the setup
 * hotspot keeps the hub from trying its stored network again.
 *
 * After a power cut the router is often back later than the hub, whose hotspot is up by
 * then. A phone that joined it and stays would hold the hub off the network for good.
 *
 *   make -C test
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define FALLBACK_HELD_MAX_S (15 * 60)
#include "held.inc"

static int failures, checks;
#define CHECK(cond) \
    do { checks++; if (!(cond)) { failures++; printf("FAILED line %d: %s\n", __LINE__, #cond); } } while (0)

#define S 1000000LL

int main(void)
{
    int64_t since = 0;
    CHECK(!fallback_held(false, 100 * S, &since));
    /* Somebody is on it: hands off, for as long as setting it up may take. */
    CHECK(fallback_held(true, 200 * S, &since));
    CHECK(fallback_held(true, 200 * S + 14 * 60 * S, &since));
    /* Gone again, and the next one starts from nothing. */
    CHECK(!fallback_held(false, 1100 * S, &since));
    CHECK(since == 0);
    CHECK(fallback_held(true, 2000 * S, &since));

    /* One that never leaves: a try every quarter of an hour, no more and no fewer. */
    int tries = 0;
    since = 0;
    for (int64_t t = 5000 * S; t < 5000 * S + 4 * 3600 * S; t += 60 * S) {
        tries += !fallback_held(true, t, &since);
    }
    CHECK(tries == 15);

    if (failures) {
        printf("%d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
