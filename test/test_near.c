/* Neighbours that are still there: who has acknowledged a frame of ours
 * (radio_coex.c), and what is done about one whose Link Status is missing
 * (near_work in zb_coordinator.c). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IRAM_ATTR
#include "acks.inc"
#include "near.inc"

#define S 1000000LL
#define UP (3600 * S)     /* long after the start */

static int checks, failures;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

/* A Zigbee data frame's MAC header: 0x8861 acked, 0x8841 not. */
static const uint8_t *frame(uint16_t dst, bool ack)
{
    static uint8_t f[32];
    memset(f, 0, sizeof(f));
    f[0] = 30;
    f[1] = ack ? 0x61 : 0x41;
    f[2] = 0x88;
    f[4] = 0x34, f[5] = 0x12;
    f[6] = (uint8_t)dst, f[7] = (uint8_t)(dst >> 8);
    return f;
}

int main(void)
{
    ack_row_t rows[ACK_ROWS] = { 0 };

    check(acks_ago_us(rows, 0x9119, 5 * S) == -1, "nobody has acknowledged anything yet");
    acks_note(rows, frame(0x9119, true), 10 * S);
    int64_t ago = acks_ago_us(rows, 0x9119, 13 * S);
    check(ago > 3 * S - 5000 && ago < 3 * S + 5000, "an acknowledgement and how long ago");
    check(acks_ago_us(rows, 0x1991, 13 * S) == -1, "of that address alone");
    acks_note(rows, frame(0x9119, true), 20 * S);
    ago = acks_ago_us(rows, 0x9119, 21 * S);
    check(ago > S - 5000 && ago < S + 5000, "a later one replaces it");

    acks_note(rows, frame(0xfffc, false), 21 * S);
    check(acks_ago_us(rows, 0xfffc, 21 * S) == -1, "a broadcast is acknowledged by nobody");
    uint8_t ext[32];
    memcpy(ext, frame(0x2222, true), sizeof(ext));
    ext[2] = 0x8c;     /* an extended destination */
    acks_note(rows, ext, 21 * S);
    check(acks_ago_us(rows, 0x2222, 21 * S) == -1, "an extended address is not read as a short one");
    memcpy(ext, frame(0x3333, true), sizeof(ext));
    ext[0] = 5;
    acks_note(rows, ext, 21 * S);
    check(acks_ago_us(rows, 0x3333, 21 * S) == -1, "nor a frame too short to have one");

    /* More devices than rows: the one longest ago gives way. */
    memset(rows, 0, sizeof(rows));
    for (int i = 0; i < ACK_ROWS; i++) {
        acks_note(rows, frame((uint16_t)(0x100 + i), true), (30 + i) * S);
    }
    acks_note(rows, frame(0x100, true), 100 * S);
    acks_note(rows, frame(0x999, true), 101 * S);
    check(acks_ago_us(rows, 0x999, 102 * S) >= 0, "a new one finds a row in a full table");
    check(acks_ago_us(rows, 0x101, 102 * S) == -1, "the oldest one's");
    check(acks_ago_us(rows, 0x100, 102 * S) >= 0, "not that of one heard since");
    bool rest = true;
    for (int i = 2; i < ACK_ROWS; i++) {
        rest = rest && acks_ago_us(rows, (uint16_t)(0x100 + i), 102 * S) >= 0;
    }
    check(rest, "and nobody else's");

    /* The clock's 32 bits go round after 50 days. */
    memset(rows, 0, sizeof(rows));
    const int64_t round = (1LL << 32) << 10;
    acks_note(rows, frame(0x9119, true), round - 2 * S);
    ago = acks_ago_us(rows, 0x9119, round + S);
    check(ago > 3 * S - 5000 && ago < 3 * S + 5000, "the clock going round changes nothing");

    check(near_decide(0, 3, 0, UP) == ZBC_NEAR_LEAVE && near_decide(1, 3, -1, UP) == ZBC_NEAR_LEAVE,
          "one Link Status missed is nothing");
    check(near_decide(2, 3, S, UP) == ZBC_NEAR_KEEP && near_decide(3, 3, ZBC_NEAR_FRESH_US, UP) == ZBC_NEAR_KEEP,
          "one that acknowledges is kept");
    check(near_decide(2, 3, -1, UP) == ZBC_NEAR_ASK && near_decide(3, 7, ZBC_NEAR_FRESH_US + 1, UP) == ZBC_NEAR_ASK,
          "one not heard from is asked");
    check(near_decide(3, 0, -1, UP) == ZBC_NEAR_LEAVE && near_decide(3, 0, 60 * S, UP) == ZBC_NEAR_LEAVE,
          "one the stack has given up, and silent, is left to it");
    check(near_decide(3, 0, S, UP) == ZBC_NEAR_KEEP, "given up but acknowledging, it is taken back");
    check(near_decide(0, 0, -1, 0) == ZBC_NEAR_TRY && near_decide(2, 0, -1, 45 * S) == ZBC_NEAR_TRY,
          "one not heard of since the restart is tried");
    check(near_decide(0, 0, -1, UP) == ZBC_NEAR_LEAVE && near_decide(2, 0, 60 * S, UP) == ZBC_NEAR_LEAVE,
          "later, one that says it does not hear us is not sent to directly");
    check(near_decide(0, 0, S, UP) == ZBC_NEAR_KEEP, "and kept once it acknowledges");

    /* A lamp whose power goes: asked while it ages, then left alone, and never
     * kept. Looks every 5 s, a period every 15 s, given up after age 3. */
    int asked = 0, kept = 0;
    for (int t = 0; t < 600; t += 5) {
        const int     periods = t / 15;
        const uint8_t age     = (uint8_t)(periods > 3 ? 3 : periods);
        const zbc_near_t d    = near_decide(age, periods > 3 ? 0 : 3, t * S, UP);
        asked += d == ZBC_NEAR_ASK;
        kept += d == ZBC_NEAR_KEEP && periods > 1;
    }
    check(asked > 0 && asked <= 6, "a lamp without power is asked a few times");
    check(kept == 0, "and not kept");

    /* The library's own steps (nwk_lqa_2_cost, esp-zigbee-lib 2.1.1). */
    const struct { uint8_t lqi, cost; } lc[] = {
        { 0, 7 }, { 16, 7 }, { 17, 6 }, { 32, 6 }, { 33, 5 }, { 64, 5 }, { 65, 4 }, { 96, 4 },
        { 97, 3 }, { 128, 3 }, { 129, 2 }, { 192, 2 }, { 193, 1 }, { 255, 1 },
    };
    for (size_t i = 0; i < sizeof(lc) / sizeof(lc[0]); i++) {
        check(near_lqi_cost(lc[i].lqi) == lc[i].cost, "link cost");
    }

    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
