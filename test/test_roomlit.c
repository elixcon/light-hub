/* Whether a room is lit, from main/lighting.c, as the page, the buttons and
 * Matter read it, and the number that tells an open page it has changed.
 *
 * Lifted rather than copied: see test/Makefile. With the reports alone a lamp
 * unplugged while lit held its room at "on" for good, and the page's switch only
 * ever sent off. The answer also changes with time alone, and a page that is not
 * told so goes on showing the old one. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZBC_UNKNOWN           (-1)
#define ZBC_IEEE_LEN          8
#define CONFIG_ZBC_MAX_GROUPS 8

#include "fadein.inc"

#define S 1000000LL   /* one second of esp_timer_get_time() */

typedef struct {
    int     on_off;
    int64_t said_us, sent_us;
    bool    there, sent_off, present;
} zbc_endpoint_t;
typedef struct {
    zbc_endpoint_t e;
} zbc_device_t;
typedef struct {
    int member_count;
    struct {
        uint8_t ieee[ZBC_IEEE_LEN];
        uint8_t ep;
    } members[4];
} zbc_group_t;

static zbc_endpoint_t lamps[4];
static zbc_group_t    rooms[2];
static int64_t        now;
static bool           no_memory;

static bool lighting_get_device(const uint8_t *ieee, zbc_device_t *out)
{
    out->e = lamps[ieee[0]];
    return out->e.present;
}
static const zbc_endpoint_t *lighting_find_endpoint(const zbc_device_t *dev, uint8_t ep)
{
    return ep == 1 ? &dev->e : NULL;
}
static int endpoint_lit(const zbc_device_t *dev, const zbc_endpoint_t *e)
{
    (void)dev;
    return zbc_believed_on(e->on_off, (uint32_t)(e->said_us / S), e->there, e->sent_off, e->sent_us, now);
}
static size_t group_db_snapshot(zbc_group_t *buf, size_t max)
{
    (void)max;
    memcpy(buf, rooms, sizeof(rooms));
    return 2;
}
static void *test_calloc(size_t n, size_t size) { return no_memory ? NULL : calloc(n, size); }

#define calloc test_calloc
#include "roomlit.inc"
#undef calloc

static int checks, failures;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("\n  FAIL %s", what);
    }
}

/* Two lamps in the first room, one in the second; all dark and in reach. */
static void fresh(void)
{
    now = 1000 * S;
    memset(rooms, 0, sizeof(rooms));
    for (int i = 0; i < 4; i++) {
        lamps[i] = (zbc_endpoint_t){ .on_off = 0, .said_us = 500 * S, .there = true, .present = true };
    }
    rooms[0].member_count = 2;
    rooms[1].member_count = 1;
    for (int i = 0; i < 2; i++) {
        rooms[0].members[i].ieee[0] = (uint8_t)i;
        rooms[0].members[i].ep      = 1;
    }
    rooms[1].members[0].ieee[0] = 2;
    rooms[1].members[0].ep      = 1;
}

static void tell(int lamp, bool on)
{
    lamps[lamp].sent_us  = now;
    lamps[lamp].sent_off = !on;
}

int main(void)
{
    fresh();
    check(lighting_group_lit(&rooms[0]) == 0, "all dark");
    lamps[1].on_off = 1;
    check(lighting_group_lit(&rooms[0]) == 1, "one lit is lit");
    lamps[0].on_off = ZBC_UNKNOWN;
    check(lighting_group_lit(&rooms[0]) == 1, "also beside one that has never said");
    lamps[1].on_off = 0;
    check(lighting_group_lit(&rooms[0]) == 0, "one dark, one not known: dark");
    lamps[1].on_off = ZBC_UNKNOWN;
    check(lighting_group_lit(&rooms[0]) == ZBC_UNKNOWN, "nobody knows");
    lamps[0].present = lamps[1].present = false;
    check(lighting_group_lit(&rooms[0]) == ZBC_UNKNOWN, "no lamp there");
    fresh();
    rooms[0].member_count = 0;
    check(lighting_group_lit(&rooms[0]) == ZBC_UNKNOWN, "an empty room");
    fresh();
    lamps[0].on_off = 1;
    rooms[0].members[0].ep = 9;
    check(lighting_group_lit(&rooms[0]) == 0, "an endpoint that is gone does not count");

    /* Unplugged while lit, the other lamp dark. */
    fresh();
    lamps[0].on_off = 1;
    uint32_t was = lighting_rooms_lit();
    lamps[0].there = false;
    check(lighting_group_lit(&rooms[0]) == 0, "a lamp out of reach does not hold the room on");
    check(lighting_rooms_lit() != was, "and the page is told");

    /* Told to come on, and it never does: ours for six seconds, then its own. */
    fresh();
    was = lighting_rooms_lit();
    tell(2, true);
    const uint32_t told = lighting_rooms_lit();
    check(lighting_group_lit(&rooms[1]) == 1 && told != was, "told on: on at once");
    now += 5 * S;
    check(lighting_rooms_lit() == told, "nothing new while that stands");
    now += 2 * S;
    check(lighting_group_lit(&rooms[1]) == 0 && lighting_rooms_lit() == was, "then what the lamp says");

    /* The same news in another room is other news. */
    fresh();
    lamps[0].on_off = 1;
    was = lighting_rooms_lit();
    lamps[0].on_off = 0;
    lamps[2].on_off = 1;
    check(lighting_rooms_lit() != was, "which room is lit counts");
    was = lighting_rooms_lit();
    lamps[2].on_off = ZBC_UNKNOWN;
    check(lighting_rooms_lit() != was, "not known is not dark");
    was = lighting_rooms_lit();
    no_memory = true;
    lamps[0].on_off = 1;
    check(lighting_rooms_lit() == was, "without memory: no news");
    no_memory = false;
    check(lighting_rooms_lit() != was, "told once there is some");

    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
