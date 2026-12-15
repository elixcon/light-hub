/* The Zigbee OTA file header and Query Next Image parse, main/zb_ota_file.c.
 *
 * A leaf, compiled whole. What the header check lets through is served byte for
 * byte to a lamp, and what it refuses never reaches flash - so the two faults
 * worth catching are a file served under the wrong identity (a lamp flashed
 * with another model's firmware only by the lamp's own check, if it has one)
 * and a real image refused for no reason, which is only ever seen as "the
 * update button does nothing". */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "zb_ota_file.h"

#define ZBC_IEEE_LEN 8
#include "zota-ring.inc"
#include "zota-wake.inc"

static int failures;
static int checks;

#define CHECK(cond, ...)                               \
    do {                                               \
        checks++;                                      \
        if (!(cond)) {                                 \
            printf("\n  %s: ", #cond);                 \
            printf(__VA_ARGS__);                       \
            failures++;                                \
        }                                              \
    } while (0)

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

typedef struct {
    uint16_t fc;
    uint16_t hdr_length;
    uint16_t manuf;
    uint16_t type;
    uint32_t version;
    uint32_t total;
    const char *str;
} spec_t;

static size_t make_header(uint8_t *h, const spec_t *s)
{
    memset(h, 0, ZBC_OTA_HDR_MAX);
    put32(h, 0x0BEEF11E);
    put16(h + 4, 0x0100);
    put16(h + 6, s->hdr_length);
    put16(h + 8, s->fc);
    put16(h + 10, s->manuf);
    put16(h + 12, s->type);
    put32(h + 14, s->version);
    put16(h + 18, 0x0002);
    if (s->str) {
        memcpy(h + 20, s->str, strlen(s->str) < 32 ? strlen(s->str) : 32);
    }
    put32(h + 52, s->total);
    size_t at = 56;
    if (s->fc & 1) {
        h[at++] = 0x02;
    }
    if (s->fc & 2) {
        memset(h + at, 0xAB, 8);
        at += 8;
    }
    if (s->fc & 4) {
        put16(h + at, 0x0003);
        put16(h + at + 2, 0x0007);
        at += 4;
    }
    return at;
}

static void header(void)
{
    uint8_t       h[ZBC_OTA_HDR_MAX];
    zbc_ota_hdr_t out;

    /* The first 64 bytes of the Hue file in the Zigbee2MQTT index,
     * 100B-010C-01001A02-ConfLight-Lamps_0012.zigbee, as downloaded. */
    static const uint8_t HUE[] = {
        0x1e, 0xf1, 0xee, 0x0b, 0x00, 0x01, 0x38, 0x00, 0x00, 0x00, 0x0b, 0x10, 0x0c, 0x01, 0x02, 0x1a,
        0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0xbc, 0x14, 0x04, 0x00, 0x00, 0xf0, 0x40, 0x03, 0x00, 0x00, 0x2a, 0x00,
    };
    const char *why = zbc_ota_header_check(HUE, sizeof(HUE), 267452, &out);
    CHECK(why == NULL, "a real Hue file is refused: %s\n", why ? why : "");
    CHECK(out.manuf_code == 4107 && out.image_type == 268 && out.file_version == 16783874,
          "Hue identity: 0x%04x 0x%04x 0x%08x\n", out.manuf_code, out.image_type, out.file_version);
    CHECK(out.total == 267452 && out.hdr_length == 56 && out.hdr_string[0] == '\0', "Hue total %u\n", out.total);
    CHECK(zbc_ota_header_check(HUE, sizeof(HUE), 0, &out) == NULL, "a length not yet known is fine\n");
    CHECK(zbc_ota_header_check(HUE, 56, 267452, &out) == NULL, "56 bytes are enough without options\n");
    CHECK(zbc_ota_header_check(HUE, 55, 267452, &out) != NULL, "55 bytes are not\n");
    CHECK(zbc_ota_header_check(HUE, sizeof(HUE), 267453, &out) != NULL, "one byte longer than it says\n");
    CHECK(zbc_ota_header_check(HUE, sizeof(HUE), 267451, &out) != NULL, "one byte shorter than it says\n");

    /* Every optional field. */
    spec_t s = { .fc = 7, .hdr_length = 69, .manuf = 0x117C, .type = 0x2803, .version = 0x23053631,
                 .total = 227500, .str = "EBL tradfri_wrgb" };
    size_t n = make_header(h, &s);
    CHECK(n == ZBC_OTA_HDR_MAX, "all options come to %zu bytes\n", n);
    why = zbc_ota_header_check(h, n, 227500, &out);
    CHECK(why == NULL, "all options refused: %s\n", why ? why : "");
    CHECK(out.hw_range && out.hw_min == 3 && out.hw_max == 7, "hardware range %u..%u\n", out.hw_min, out.hw_max);
    CHECK(strcmp(out.hdr_string, "EBL tradfri_wrgb") == 0, "header string '%s'\n", out.hdr_string);
    CHECK(zbc_ota_header_check(h, n - 1, 227500, &out) != NULL, "options announced but not all there\n");

    /* A header string of exactly 32 bytes has no terminator in the file. */
    s.str = "0123456789ABCDEF0123456789ABCDEF";
    n     = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 227500, &out) == NULL && strlen(out.hdr_string) == 32,
          "a 32-byte string: '%s'\n", out.hdr_string);
    h[25] = 0x07;
    h[26] = 0xC3;
    CHECK(zbc_ota_header_check(h, n, 227500, &out) == NULL && out.hdr_string[5] == '.' && out.hdr_string[6] == '.',
          "unprintable bytes in the string are replaced: '%s'\n", out.hdr_string);

    /* Refusals. */
    const spec_t ok = { .fc = 0, .hdr_length = 56, .manuf = 0x1189, .type = 0x00A0, .version = 0x03197310,
                        .total = 314466, .str = "A60S_RGBW" };
    s = ok;
    n = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) == NULL, "the base case\n");

    h[0] = 0x1F;
    CHECK(zbc_ota_header_check(h, n, 314466, &out) != NULL, "wrong magic\n");
    /* IKEA's signed files start with "NGIS"; the browser trims that off. */
    memcpy(h, "NGIS", 4);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) != NULL, "a signing wrapper\n");

    n = make_header(h, &s);
    put16(h + 4, 0x0200);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) != NULL, "header version 2\n");

    s            = ok;
    s.hdr_length = 55;
    n            = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) != NULL, "a header shorter than 56\n");
    s            = ok;
    s.fc         = 4;
    s.hdr_length = 56;
    n            = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) != NULL, "hardware versions announced, length not grown\n");
    s            = ok;
    s.hdr_length = 60;
    s.total      = 59;
    n            = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 0, &out) != NULL, "a total shorter than the header\n");

    s       = ok;
    s.manuf = 0xFFFF;
    n       = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) != NULL, "wildcard manufacturer\n");
    s      = ok;
    s.type = 0xFFC0;
    n      = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) != NULL, "security credential image type\n");
    s.type = 0xFFBF;
    n      = make_header(h, &s);
    CHECK(zbc_ota_header_check(h, n, 314466, &out) == NULL, "the last firmware image type\n");

    CHECK(zbc_ota_header_check(NULL, 69, 0, &out) != NULL, "no buffer\n");
}

static void qni(void)
{
    zbc_ota_qni_t q;
    /* fc 0, Hue 0x100B, type 0x010C, version 0x01001A02 */
    static const uint8_t PLAIN[] = { 0x00, 0x0B, 0x10, 0x0C, 0x01, 0x02, 0x1A, 0x00, 0x01 };
    CHECK(zbc_ota_qni_parse(PLAIN, sizeof(PLAIN), &q), "plain query\n");
    CHECK(q.manuf_code == 0x100B && q.image_type == 0x010C && q.file_version == 0x01001A02 && !q.hw_present,
          "plain query fields 0x%04x 0x%04x 0x%08x\n", q.manuf_code, q.image_type, q.file_version);

    static const uint8_t HW[] = { 0x01, 0x89, 0x11, 0xA0, 0x00, 0x10, 0x73, 0x19, 0x03, 0x05, 0x00 };
    CHECK(zbc_ota_qni_parse(HW, sizeof(HW), &q), "query with hardware version\n");
    CHECK(q.manuf_code == 0x1189 && q.image_type == 0x00A0 && q.file_version == 0x03197310 && q.hw_present &&
              q.hw_version == 5,
          "hardware query fields\n");

    CHECK(!zbc_ota_qni_parse(PLAIN, 8, &q), "8 bytes\n");
    CHECK(!zbc_ota_qni_parse(HW, 9, &q), "hardware version announced but missing\n");
    CHECK(!zbc_ota_qni_parse(HW, 10, &q), "half a hardware version\n");
    uint8_t odd[sizeof(PLAIN)];
    memcpy(odd, PLAIN, sizeof(odd));
    odd[0] = 0x02;
    CHECK(!zbc_ota_qni_parse(odd, sizeof(odd), &q), "an undefined field control bit\n");
    CHECK(!zbc_ota_qni_parse(NULL, 9, &q), "no payload\n");
}

/* The notify held for a sleepy device (zb_ota.c). What goes wrong unseen:
 * notifies on every frame of a turning wheel, which is airtime during exactly
 * the presses the radio counters watch, and a remote that never gets one
 * because the row was lost - "the update button does nothing" again. */
static void wake(void)
{
    const int64_t S = 1000000LL;
    static const uint8_t A[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
    static const uint8_t B[8] = { 2, 2, 2, 2, 2, 2, 2, 2 };
    zota_wake_t rows[ZOTA_WAKE_ROWS];
    uint8_t     got[8];
    memset(rows, 0, sizeof(rows));

    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 0), "not armed\n");
    zota_wake_arm(rows, ZOTA_WAKE_ROWS, A, 100 * S);
    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 105 * S), "right after the direct notify\n");
    CHECK(!zota_wake_take(rows, ZOTA_WAKE_ROWS, got), "nothing due yet\n");
    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, B, 111 * S), "another device\n");
    CHECK(zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 110 * S), "heard 10 s after the notify\n");
    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 110 * S + 1), "the next frame of the same press\n");
    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 125 * S), "still due and not yet sent: not posted twice\n");
    CHECK(zota_wake_take(rows, ZOTA_WAKE_ROWS, got) && memcmp(got, A, 8) == 0, "taken\n");
    CHECK(!zota_wake_take(rows, ZOTA_WAKE_ROWS, got), "taken once\n");
    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 113 * S), "3 s after the last one\n");
    CHECK(zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 121 * S), "a later press\n");
    zota_wake_take(rows, ZOTA_WAKE_ROWS, got);

    /* Ten minutes after arming it gives up, and the row is free. */
    CHECK(zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 100 * S + ZOTA_WAKE_ARM_US - 1), "just before expiry\n");
    zota_wake_take(rows, ZOTA_WAKE_ROWS, got);
    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 100 * S + ZOTA_WAKE_ARM_US + 20 * S), "expired\n");
    CHECK(!rows[0].used, "an expired row is freed\n");

    /* A query disarms it. */
    zota_wake_arm(rows, ZOTA_WAKE_ROWS, A, 1000 * S);
    zota_wake_clear(rows, ZOTA_WAKE_ROWS, A);
    CHECK(!zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 1020 * S), "cleared by a query\n");

    /* Re-arming the same device keeps one row and restarts both clocks. */
    memset(rows, 0, sizeof(rows));
    zota_wake_arm(rows, ZOTA_WAKE_ROWS, A, 0);
    zota_wake_arm(rows, ZOTA_WAKE_ROWS, A, 500 * S);
    CHECK(!rows[1].used, "one row per device\n");
    CHECK(zota_wake_heard(rows, ZOTA_WAKE_ROWS, A, 500 * S + ZOTA_WAKE_ARM_US - S), "re-armed clock\n");

    /* Full: the row nearest expiry makes way. */
    memset(rows, 0, sizeof(rows));
    for (int i = 0; i < ZOTA_WAKE_ROWS; i++) {
        uint8_t id[8] = { 0 };
        id[7] = (uint8_t)(10 + i);
        zota_wake_arm(rows, ZOTA_WAKE_ROWS, id, (i == 2 ? 1 : 10 + i) * S);
    }
    zota_wake_arm(rows, ZOTA_WAKE_ROWS, B, 30 * S);
    CHECK(rows[2].used && memcmp(rows[2].ieee, B, 8) == 0, "the oldest row replaced\n");
    uint8_t first[8] = { 0 };
    first[7] = 10;
    CHECK(zota_wake_heard(rows, ZOTA_WAKE_ROWS, first, 60 * S), "the others kept\n");
}

static void find_header(void)
{
    uint8_t       buf[4300];
    uint8_t       hdr[ZBC_OTA_HDR_MAX];
    zbc_ota_hdr_t out;
    uint32_t      base = 999;

    const spec_t s = { .fc = 0, .hdr_length = 56, .manuf = 0x117C, .type = 0x2201,
                       .version = 0x24040005, .total = 300000, .str = "IKEA bulb" };
    const size_t hn = make_header(hdr, &s);

    /* Plain image at offset 0. */
    memset(buf, 0xAA, sizeof(buf));
    memcpy(buf, hdr, hn);
    CHECK(zbc_ota_find_header(buf, sizeof(buf), 300000, &base, &out) == NULL && base == 0 &&
              out.manuf_code == 0x117C && out.total == 300000,
          "plain header at 0 (base=%u)\n", base);

    /* IKEA "NGIS" wrapper (e.g. 560 bytes before real OTA header) with a false magic inside. */
    memset(buf, 0x11, sizeof(buf));
    memcpy(buf, "NGIS", 4);
    put32(buf + 40, ZBC_OTA_FILE_ID); /* bogus magic followed by junk header version */
    memcpy(buf + 560, hdr, hn);
    const char *why = zbc_ota_find_header(buf, sizeof(buf), 300000 + 560, &base, &out);
    CHECK(why == NULL && base == 560 && out.image_type == 0x2201,
          "wrapped header after false magic (base=%u, why=%s)\n", base, why ? why : "");

    /* Trailing signature bytes in remote_total are allowed as long as remote >= base + total. */
    CHECK(zbc_ota_find_header(buf, sizeof(buf), 300000 + 560 + 256, &base, &out) == NULL && base == 560,
          "wrapped with trailing signature\n");
    /* Remote file shorter than base + total must be refused. */
    CHECK(zbc_ota_find_header(buf, sizeof(buf), 300000 + 559, &base, &out) != NULL,
          "truncated wrapped remote_total\n");

    /* Header placed past ZBC_OTA_WRAPPER_MAX is not found. */
    memset(buf, 0x22, sizeof(buf));
    memcpy(buf + ZBC_OTA_WRAPPER_MAX + 4, hdr, hn);
    CHECK(zbc_ota_find_header(buf, sizeof(buf), 0, &base, &out) != NULL,
          "past wrapper scan limit\n");
}

static void content_range(void)
{
    uint32_t s = 0, e = 0, t = 0;
    CHECK(zbc_ota_parse_content_range("bytes 0-16383/612345", &s, &e, &t) &&
              s == 0 && e == 16383 && t == 612345,
          "standard Content-Range\n");
    CHECK(zbc_ota_parse_content_range("  Bytes  4096-8191/100000  ", &s, &e, &t) &&
              s == 4096 && e == 8191 && t == 100000,
          "case-insensitive with whitespace\n");
    CHECK(zbc_ota_parse_content_range("bytes 99-99/100", &s, &e, &t) &&
              s == 99 && e == 99 && t == 100,
          "single-byte range at EOF\n");
    CHECK(!zbc_ota_parse_content_range("bytes */100", &s, &e, &t), "unsatisfied range\n");
    CHECK(!zbc_ota_parse_content_range("bytes 0-100/100", &s, &e, &t), "end == total\n");
    CHECK(!zbc_ota_parse_content_range("bytes 20-10/100", &s, &e, &t), "start > end\n");
    CHECK(!zbc_ota_parse_content_range("items 0-10/100", &s, &e, &t), "wrong unit\n");
    CHECK(!zbc_ota_parse_content_range("bytes 0-10/*", &s, &e, &t), "unknown total\n");
    CHECK(!zbc_ota_parse_content_range("bytes 0-10/100extra", &s, &e, &t), "trailing junk\n");
    CHECK(!zbc_ota_parse_content_range(NULL, &s, &e, &t), "NULL\n");
}

static void zcl_frames(void)
{
    /* Image Block Request (0x03) parsing. */
    zbc_ota_ibr_t ibr;
    static const uint8_t IBR_PLAIN[] = {
        0x00,                   /* fc = 0 */
        0x0B, 0x10,             /* manuf 0x100B */
        0x0C, 0x01,             /* type 0x010C */
        0x02, 0x1A, 0x00, 0x01, /* version 0x01001A02 */
        0x40, 0x10, 0x00, 0x00, /* offset 0x00001040 */
        0x32,                   /* max_data_size = 50 */
    };
    CHECK(zbc_ota_ibr_parse(IBR_PLAIN, sizeof(IBR_PLAIN), &ibr), "plain IBR\n");
    CHECK(ibr.manuf_code == 0x100B && ibr.image_type == 0x010C && ibr.file_version == 0x01001A02 &&
              ibr.file_offset == 0x1040 && ibr.max_data_size == 50 && !ibr.has_node_addr && !ibr.has_block_delay,
          "plain IBR fields\n");
    CHECK(!zbc_ota_ibr_parse(IBR_PLAIN, sizeof(IBR_PLAIN) - 1, &ibr), "truncated plain IBR\n");

    /* IBR with both optional fields: node IEEE (bit 0) + min block period (bit 1). */
    uint8_t ibr_opt[24];
    memcpy(ibr_opt, IBR_PLAIN, 14);
    ibr_opt[0] = 0x03;
    for (int i = 0; i < 8; i++) {
        ibr_opt[14 + i] = (uint8_t)(0xA0 + i);
    }
    put16(ibr_opt + 22, 250);
    CHECK(zbc_ota_ibr_parse(ibr_opt, sizeof(ibr_opt), &ibr) && ibr.has_node_addr && ibr.has_block_delay &&
              ibr.node_addr[0] == 0xA0 && ibr.node_addr[7] == 0xA7 && ibr.block_delay == 250,
          "IBR with IEEE and block delay\n");
    CHECK(!zbc_ota_ibr_parse(ibr_opt, sizeof(ibr_opt) - 1, &ibr), "IBR truncated block delay\n");
    ibr_opt[0] = 0x04;
    CHECK(!zbc_ota_ibr_parse(ibr_opt, sizeof(ibr_opt), &ibr), "IBR undefined fc bit\n");

    /* Upgrade End Request (0x06) parsing. */
    zbc_ota_uer_t uer;
    static const uint8_t UER[] = { 0x00, 0x0B, 0x10, 0x0C, 0x01, 0x02, 0x1A, 0x00, 0x01 };
    CHECK(zbc_ota_uer_parse(UER, sizeof(UER), &uer) && uer.status == 0x00 && uer.manuf_code == 0x100B &&
              uer.image_type == 0x010C && uer.file_version == 0x01001A02,
          "UER parse\n");
    CHECK(!zbc_ota_uer_parse(UER, 8, &uer), "UER truncated\n");

    /* Response builders byte-for-byte. */
    const zbc_ota_hdr_t hdr = {
        .manuf_code   = 0x100B,
        .image_type   = 0x010C,
        .file_version = 0x01001A02,
        .total        = 267452,
    };
    uint8_t asdu[ZBC_OTA_MAX_ASDU];

    /* QNI Response: NO_IMAGE_AVAILABLE (4 bytes). */
    size_t n = zbc_ota_build_qni_rsp(0x42, ZBC_OTA_STATUS_NO_IMAGE, NULL, asdu, sizeof(asdu));
    static const uint8_t EXP_QNI_NO[] = { 0x19, 0x42, 0x02, 0x98 };
    CHECK(n == sizeof(EXP_QNI_NO) && memcmp(asdu, EXP_QNI_NO, n) == 0, "QNI rsp NO_IMAGE\n");

    /* QNI Response: SUCCESS (16 bytes). */
    n = zbc_ota_build_qni_rsp(0x43, ZBC_OTA_STATUS_SUCCESS, &hdr, asdu, sizeof(asdu));
    static const uint8_t EXP_QNI_OK[] = {
        0x19, 0x43, 0x02, 0x00,
        0x0B, 0x10, 0x0C, 0x01, 0x02, 0x1A, 0x00, 0x01,
        0xBC, 0x14, 0x04, 0x00,
    };
    CHECK(n == sizeof(EXP_QNI_OK) && memcmp(asdu, EXP_QNI_OK, n) == 0, "QNI rsp SUCCESS\n");
    CHECK(zbc_ota_build_qni_rsp(0x43, ZBC_OTA_STATUS_SUCCESS, &hdr, asdu, 15) == 0, "QNI rsp cap too small\n");

    /* Image Block Response: SUCCESS with 64 bytes -> 81 bytes <= 82 APS max ASDU. */
    uint8_t payload[ZBC_OTA_MAX_BLOCK_DATA];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(i ^ 0x5A);
    }
    n = zbc_ota_build_block_rsp_data(0x77, &hdr, 0x00012340, payload, ZBC_OTA_MAX_BLOCK_DATA, asdu, sizeof(asdu));
    static const uint8_t EXP_BLK_HDR[] = {
        0x19, 0x77, 0x05, 0x00,
        0x0B, 0x10, 0x0C, 0x01, 0x02, 0x1A, 0x00, 0x01,
        0x40, 0x23, 0x01, 0x00, 64,
    };
    CHECK(n == 81 && n <= ZBC_OTA_MAX_ASDU && memcmp(asdu, EXP_BLK_HDR, sizeof(EXP_BLK_HDR)) == 0 &&
              memcmp(asdu + 17, payload, 64) == 0,
          "Block rsp data 64B (n=%zu)\n", n);
    CHECK(zbc_ota_build_block_rsp_data(0x77, &hdr, 0, payload, 65, asdu, sizeof(asdu)) == 0,
          "Block rsp refuses > 64B\n");

    /* Image Block Response: WAIT_FOR_DATA (14 bytes). */
    n = zbc_ota_build_block_rsp_wait(0x88, 0, 2, 0, asdu, sizeof(asdu));
    static const uint8_t EXP_WAIT[] = {
        0x19, 0x88, 0x05, 0x97,
        0x00, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00,
        0x00, 0x00,
    };
    CHECK(n == sizeof(EXP_WAIT) && memcmp(asdu, EXP_WAIT, n) == 0, "Block rsp WAIT_FOR_DATA\n");

    /* Image Block Response: ABORT (4 bytes). */
    n = zbc_ota_build_block_rsp_status(0x89, ZBC_OTA_STATUS_ABORT, asdu, sizeof(asdu));
    static const uint8_t EXP_ABORT[] = { 0x19, 0x89, 0x05, 0x95 };
    CHECK(n == sizeof(EXP_ABORT) && memcmp(asdu, EXP_ABORT, n) == 0, "Block rsp ABORT\n");

    /* Upgrade End Response (19 bytes). */
    n = zbc_ota_build_upgrade_end_rsp(0x99, &hdr, 10, 20, asdu, sizeof(asdu));
    static const uint8_t EXP_UER_RSP[] = {
        0x19, 0x99, 0x07,
        0x0B, 0x10, 0x0C, 0x01, 0x02, 0x1A, 0x00, 0x01,
        0x0A, 0x00, 0x00, 0x00,
        0x14, 0x00, 0x00, 0x00,
    };
    CHECK(n == sizeof(EXP_UER_RSP) && memcmp(asdu, EXP_UER_RSP, n) == 0, "Upgrade End rsp\n");

    /* Default Response (5 bytes, global FC 0x18). */
    n = zbc_ota_build_default_rsp(0xAA, ZBC_OTA_CMD_PAGE_REQ, ZBC_OTA_STATUS_UNSUP_CMD, asdu, sizeof(asdu));
    static const uint8_t EXP_DEF[] = { 0x18, 0xAA, 0x0B, 0x04, 0x81 };
    CHECK(n == sizeof(EXP_DEF) && memcmp(asdu, EXP_DEF, n) == 0, "Default rsp\n");
}

static void ring(void)
{
    /* 8-sector (32 KiB) ring streaming a 600,000-byte image (147 sectors; last sector = 1984 B). */
    const uint32_t TOTAL = 600000u;
    const uint32_t TOTAL_SEC = zota_ring_total_sectors(TOTAL);
    CHECK(TOTAL_SEC == 147 && zota_ring_expected_len(TOTAL, 146) == 1984 &&
              zota_ring_expected_len(TOTAL, 147) == 0,
          "sector math for 600 KB\n");

    zota_ring_t r;
    zota_ring_reset(&r, TOTAL, 8);
    CHECK(!zota_ring_has(&r, 0, 64) && zota_ring_buffered_ahead(&r, 0) == 0, "empty ring\n");

    /* Initial plan at offset 0: keep=1, window=7 -> fetches sectors [0, 7). */
    uint32_t s0 = 99, s1 = 99;
    CHECK(zota_ring_plan(&r, 0, false, &s0, &s1) && s0 == 0 && s1 == 7,
          "initial 8-slot plan [%u, %u)\n", s0, s1);
    for (uint32_t s = s0; s < s1; s++) {
        zota_ring_commit(&r, s, zota_ring_expected_len(TOTAL, s));
    }
    CHECK(zota_ring_buffered_ahead(&r, 0) == 7u * 4096u, "7 sectors buffered\n");
    CHECK(zota_ring_has(&r, 4080, 64), "cross-sector hit 0..1\n");
    CHECK(!zota_ring_has(&r, 7u * 4096u - 32u, 64), "cross-sector miss at edge of slot 6\n");

    /* Walk sequentially across the entire 600 KB file in 64-byte blocks, simulating
     * background refills whenever zota_ring_plan asks. Every block must hit AND
     * sector (cur_sec - 1) must remain cached for retries (keep-behind = 1). */
    uint32_t fetches = 1;
    for (uint32_t off = 0; off < TOTAL; off += 64u) {
        const uint32_t len = (TOTAL - off < 64u) ? (TOTAL - off) : 64u;
        if (!zota_ring_has(&r, off, len)) {
            CHECK(zota_ring_plan(&r, off, true, &s0, &s1), "forced refill at off %u\n", off);
            for (uint32_t s = s0; s < s1; s++) {
                zota_ring_commit(&r, s, zota_ring_expected_len(TOTAL, s));
            }
            fetches++;
        }
        CHECK(zota_ring_has(&r, off, len), "block hit at off %u\n", off);
        /* Keep-behind check: once we are in sector >= 1, the preceding sector stays valid
         * before any new prefetch that wraps over cur_sec - 2. */
        const uint32_t cur_sec = off / 4096u;
        if (cur_sec > 0) {
            CHECK(zota_ring_has(&r, (cur_sec - 1u) * 4096u, 64),
                  "keep-behind sector %u still valid at off %u\n", cur_sec - 1u, off);
        }
        if (zota_ring_plan(&r, off + len, false, &s0, &s1)) {
            /* Refill must NEVER overwrite cur_sec or cur_sec - 1! */
            const uint32_t next_cur = (off + len) / 4096u;
            for (uint32_t s = s0; s < s1; s++) {
                const uint32_t slot = s % r.num_slots;
                CHECK(slot != (next_cur % r.num_slots), "plan would clobber cur_sec at off %u\n", off);
                if (next_cur > 0) {
                    CHECK(slot != ((next_cur - 1u) % r.num_slots),
                          "plan would clobber keep-behind at off %u\n", off);
                }
                zota_ring_commit(&r, s, zota_ring_expected_len(TOTAL, s));
            }
            fetches++;
        }
    }
    CHECK(fetches >= 25 && fetches <= 40, "reasonable fetch count for 600 KB on 32 KiB ring (%u)\n", fetches);

    /* Seek back to 0 after reaching EOF: must miss and plan from sector 0. */
    CHECK(!zota_ring_has(&r, 0, 64), "sector 0 evicted after EOF\n");
    CHECK(zota_ring_plan(&r, 0, true, &s0, &s1) && s0 == 0 && s1 == 7,
          "seek-back plan [%u, %u)\n", s0, s1);

    /* Invalidation drops the slot cleanly. */
    zota_ring_commit(&r, 0, 4096);
    CHECK(zota_ring_has(&r, 0, 64), "slot 0 committed\n");
    zota_ring_invalidate(&r, 0);
    CHECK(!zota_ring_has(&r, 0, 64), "slot 0 invalidated\n");

    /* Small image (<= 32 KiB, 5 sectors): keep-behind = 0, whole image fits at once. */
    zota_ring_reset(&r, 20000, 8);
    CHECK(zota_ring_plan(&r, 0, false, &s0, &s1) && s0 == 0 && s1 == 5,
          "small image whole-file plan [%u, %u)\n", s0, s1);

    /* Legacy 16-sector (64 KiB) ring: caps fetch at ZOTA_FETCH_MAX_SECTORS = 8. */
    zota_ring_reset(&r, TOTAL, 16);
    CHECK(zota_ring_plan(&r, 0, false, &s0, &s1) && s0 == 0 && s1 == 8,
          "16-slot initial fetch capped at 8 [%u, %u)\n", s0, s1);
}

int main(void)
{
    header();
    qni();
    wake();
    find_header();
    content_range();
    zcl_frames();
    ring();
    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
