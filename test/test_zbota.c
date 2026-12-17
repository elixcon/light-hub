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
#include <stdlib.h>
#include <string.h>

#include "zb_ota_file.h"

#define ZBC_IEEE_LEN 8
#include "zota-ring.inc"
#include "zota-wake.inc"

#define IMAGE 40000u

/* What zota-buf uses of the rest of zb_ota.c, and a malloc that counts. */
#define STALL_US                   (120 * 1000000LL)
#define portENTER_CRITICAL(m)      ((void)(m))
#define portEXIT_CRITICAL(m)       ((void)(m))
enum { XFER_NONE = 0, XFER_SENDING, XFER_DONE };
static int         s_mux;
static uint32_t    s_gen;
static zota_ring_t s_ring;
static bool        s_probing, s_fetch_running, s_need;
static uint32_t    s_need_offset, s_need_len;
static struct {
    int     phase;
    int64_t progress_us;
} s_xfer;
static int64_t s_now;
static int     allocs;

static int64_t esp_timer_get_time(void) { return s_now; }
static void    notify_data_ready(void) {}
static bool    xfer_busy_locked(int64_t now)
{
    return s_xfer.phase == XFER_SENDING && now - s_xfer.progress_us < STALL_US;
}
static void *test_malloc(size_t n)
{
    void *p = malloc(n);
    allocs += p != NULL;
    return p;
}
static void test_free(void *p)
{
    allocs -= p != NULL;
    free(p);
}
#define malloc test_malloc
#define free   test_free
#include "zota-buf.inc"
#undef malloc
#undef free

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

/* What the index says against what the file says. Sizes are the real files'. */
static void expected(void)
{
    uint8_t       buf[4300], hdr[ZBC_OTA_HDR_MAX];
    zbc_ota_hdr_t out;
    uint32_t      base = 0;

    /* 10082264-zingo_lds_stoftmoln, signed by IKEA: 616 bytes in front of the
     * image and a signature behind it, the download is 1128 bytes longer than the
     * index says. */
    const spec_t s  = { .fc = 0, .hdr_length = 56, .manuf = 0x117C, .type = 0x4105,
                        .version = 0x01010007, .total = 287178, .str = "IKEA lamp" };
    const size_t hn = make_header(hdr, &s);
    memset(buf, 0x11, sizeof(buf));
    memcpy(buf + 616, hdr, hn);
    CHECK(zbc_ota_find_header(buf, sizeof(buf), 288306, &base, &out) == NULL && base == 616, "found at %u\n", base);
    const zbc_ota_expect_t e = { .has_manuf = true, .manuf_code = 0x117C, .has_type = true, .image_type = 0x4105,
                                 .has_version = true, .file_version = 0x01010007, .has_file_size = true, .file_size = 287178 };
    const char *why = zbc_ota_check_expected(&out, &e);
    CHECK(why == NULL, "a signed IKEA file: %s\n", why ? why : "");

    /* SAL2PE1_02015120_OTA: four bytes behind the image. */
    const spec_t t = { .fc = 0, .hdr_length = 56, .manuf = 0x1078, .type = 1, .version = 2, .total = 155838, .str = "plug" };
    const size_t tn = make_header(hdr, &t);
    memcpy(buf, hdr, tn);
    CHECK(zbc_ota_find_header(buf, sizeof(buf), 155842, &base, &out) == NULL && base == 0, "found at %u\n", base);
    const zbc_ota_expect_t size = { .has_file_size = true, .file_size = 155838 };
    CHECK(zbc_ota_check_expected(&out, &size) == NULL, "bytes behind the image\n");

    /* Whatever does differ is refused, and only what was given is compared. */
    const zbc_ota_expect_t none = { 0 };
    CHECK(zbc_ota_check_expected(&out, &none) == NULL, "nothing given\n");
    zbc_ota_expect_t x = size;
    x.file_size++;
    CHECK(zbc_ota_check_expected(&out, &x) != NULL, "another size\n");
    x = (zbc_ota_expect_t){ .has_manuf = true, .manuf_code = 0x1079 };
    CHECK(zbc_ota_check_expected(&out, &x) != NULL, "another manufacturer\n");
    x = (zbc_ota_expect_t){ .has_type = true, .image_type = 2 };
    CHECK(zbc_ota_check_expected(&out, &x) != NULL, "another image type\n");
    x = (zbc_ota_expect_t){ .has_version = true, .file_version = 3 };
    CHECK(zbc_ota_check_expected(&out, &x) != NULL, "another version\n");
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
    /* A 600,000-byte image is 586 pieces, the last one 960 bytes. */
    const uint32_t TOTAL  = 600000u;
    const uint32_t P      = ZOTA_PIECE_SIZE;
    const uint32_t WINDOW = ZOTA_SLOTS - ZOTA_KEEP_BEHIND;
    CHECK(zota_ring_total_pieces(TOTAL) == 586 && zota_ring_expected_len(TOTAL, 585) == 960 &&
              zota_ring_expected_len(TOTAL, 586) == 0,
          "piece math for 600 KB\n");

    zota_ring_t r;
    zota_ring_reset(&r, TOTAL);
    CHECK(!zota_ring_has(&r, 0, 64) && zota_ring_buffered_ahead(&r, 0) == 0, "empty ring\n");

    uint32_t s0 = 99, s1 = 99;
    CHECK(zota_ring_plan(&r, 0, false, &s0, &s1) && s0 == 0 && s1 == WINDOW, "initial plan [%u, %u)\n", s0, s1);
    for (uint32_t s = s0; s < s1; s++) {
        zota_ring_commit(&r, s, zota_ring_expected_len(TOTAL, s));
    }
    CHECK(zota_ring_buffered_ahead(&r, 0) == WINDOW * P, "the window is buffered\n");
    CHECK(zota_ring_has(&r, P - 16u, 64), "a block across two pieces\n");
    CHECK(!zota_ring_has(&r, WINDOW * P - 32u, 64), "a block across the end of the window\n");

    /* Walk across the whole file in 64-byte blocks, refilling whenever the plan
     * asks. Every block must be there, and so must the piece behind it, which a
     * device that missed an answer asks for again. */
    uint32_t fetches = 1, low = UINT32_MAX;
    for (uint32_t off = 0; off < TOTAL; off += 64u) {
        const uint32_t len = (TOTAL - off < 64u) ? (TOTAL - off) : 64u;
        CHECK(zota_ring_has(&r, off, len), "block at %u\n", off);
        const uint32_t cur = off / P;
        if (cur > 0) {
            CHECK(zota_ring_has(&r, (cur - 1u) * P, 64), "the piece behind %u\n", off);
        }
        if (zota_ring_plan(&r, off + len, false, &s0, &s1)) {
            const uint32_t left = zota_ring_buffered_ahead(&r, off + len);
            low                 = left < low && s1 < zota_ring_total_pieces(TOTAL) ? left : low;
            const uint32_t next = (off + len) / P;
            for (uint32_t s = s0; s < s1; s++) {
                CHECK(s % ZOTA_SLOTS != next % ZOTA_SLOTS, "plan would overwrite the piece being read at %u\n", off);
                CHECK(next == 0 || s % ZOTA_SLOTS != (next - 1u) % ZOTA_SLOTS,
                      "plan would overwrite the piece behind %u\n", off);
                zota_ring_commit(&r, s, zota_ring_expected_len(TOTAL, s));
            }
            fetches++;
        }
    }
    CHECK(fetches >= 60 && fetches <= 75, "fetches for 600 KB: %u\n", fetches);
    CHECK(low >= 5u * P, "left to read when a refill starts: %u bytes\n", low);

    /* Back to 0 after the end, as a device that starts over does. */
    CHECK(!zota_ring_has(&r, 0, 64), "the start is gone by the end\n");
    CHECK(zota_ring_plan(&r, 0, true, &s0, &s1) && s0 == 0 && s1 == WINDOW, "start-over plan [%u, %u)\n", s0, s1);

    /* An image that fits whole. */
    zota_ring_reset(&r, 15000);
    CHECK(zota_ring_plan(&r, 0, false, &s0, &s1) && s0 == 0 && s1 == 15, "whole-file plan [%u, %u)\n", s0, s1);
}

/* Stream `gen` open, with nothing in the ring. */
static void buf_open(uint32_t gen, uint32_t total)
{
    uint8_t *old[ZOTA_SLOTS];
    buf_take_locked(old);
    buf_free(old);
    CHECK(allocs == 0, "%d buffers lost\n", allocs);
    s_gen           = gen;
    s_hold          = false;
    s_probing       = false;
    s_fetch_running = false;
    s_xfer.phase    = XFER_NONE;
    zota_ring_reset(&s_ring, total);
}

static const uint8_t *image(void)
{
    static uint8_t img[IMAGE];
    for (size_t i = 0; i < sizeof(img); i++) {
        img[i] = (uint8_t)(i * 7u + (i >> 8) * 31u);
    }
    return img;
}

/* A fetched piece of it, as the fetch task and an upload put it in. */
static bool put(uint32_t gen, uint32_t piece)
{
    const uint16_t len  = zota_ring_expected_len(IMAGE, piece);
    uint8_t       *data = test_malloc(len);
    memcpy(data, image() + piece * ZOTA_PIECE_SIZE, len);
    const bool ok = commit_piece(gen, piece, data, len);
    if (!ok) {
        test_free(data);
    }
    return ok;
}

static void buffer(void)
{
    uint8_t out[64];

    /* Every byte read back through the ring is the image's, also across pieces
     * (48 does not divide one), a block asked for twice is there twice, and each
     * piece is given back once it is behind the device. */
    s_now = 1000000;
    buf_open(1, IMAGE);
    int most = 0, at_refill = 0;
    for (uint32_t off = 0; off < IMAGE; off += 48u) {
        const uint32_t len = IMAGE - off < 48u ? IMAGE - off : 48u;
        uint32_t       s0, s1;
        if (zota_ring_plan(&s_ring, off, false, &s0, &s1)) {
            at_refill = allocs > at_refill ? allocs : at_refill;
            for (uint32_t p = s0; p < s1; p++) {
                CHECK(put(1, p), "piece %u\n", p);
            }
        }
        most = allocs > most ? allocs : most;
        CHECK(buf_read_locked(off, out, len) && memcmp(out, image() + off, len) == 0, "bytes at %u\n", off);
        test_free(buf_pass_locked(off));
        CHECK(buf_read_locked(off, out, len) && memcmp(out, image() + off, len) == 0, "again at %u\n", off);
        if (off >= 64u) {
            CHECK(buf_read_locked(off - 64u, out, 64) && memcmp(out, image() + off - 64u, 64) == 0,
                  "the block before %u\n", off);
        }
        CHECK((uint32_t)allocs == buf_held_locked(), "every buffer is in the ring\n");
    }
    CHECK(most <= (int)ZOTA_SLOTS, "%d pieces held at most\n", most);
    CHECK(at_refill <= (int)(ZOTA_PREFETCH_LOW + ZOTA_KEEP_BEHIND + 1u), "%d pieces held when a refill starts\n", at_refill);
    CHECK(!buf_read_locked(0, out, 48), "what was given back is not served\n");

    /* The same piece again takes the place of the first. */
    const int held = allocs;
    CHECK(put(1, (IMAGE - 1u) / ZOTA_PIECE_SIZE) && allocs == held, "put in twice\n");
    /* A stream that was replaced writes nothing any more. */
    s_gen = 2;
    CHECK(!put(1, 0) && allocs == held, "the old stream\n");
    CHECK(!commit_piece(2, 0, out, ZOTA_PIECE_SIZE + 1u) && !commit_piece(2, 0, out, 0) && !commit_piece(2, 0, NULL, 64),
          "not a piece\n");

    /* Given back when nothing was read for a while, not before, not under a
     * fetch; and the stream goes on with the next fetch. */
    buf_open(3, IMAGE);
    CHECK(put(3, 0), "a piece\n");
    s_need = true;
    s_now += STALL_US - 1;
    buf_release();
    CHECK(allocs == 1, "still there just before the limit\n");
    s_now += 1;
    s_fetch_running = true;
    buf_release();
    CHECK(allocs == 1, "a fetch is filling it\n");
    s_fetch_running = false;
    buf_release();
    CHECK(allocs == 0 && !s_need && !buf_read_locked(0, out, 48), "given back\n");
    CHECK(s_ring.total_size == IMAGE && put(3, 0) && buf_read_locked(0, out, 48), "fetched again\n");
    /* Reading counts as use. */
    s_now += STALL_US - 1;
    (void)buf_read_locked(0, out, 48);
    s_now += STALL_US - 1;
    buf_release();
    CHECK(allocs == 1, "still being read\n");
    s_xfer.phase = XFER_DONE;
    buf_release();
    CHECK(allocs == 0, "the transfer has ended\n");

    /* A pairing is refused while an image is fetched or a device is sent one... */
    buf_open(4, IMAGE);
    put(4, 0);
    s_probing = true;
    CHECK(!ota_stream_hold() && !s_hold && allocs == 1, "the first fetch runs\n");
    s_probing       = false;
    s_fetch_running = true;
    CHECK(!ota_stream_hold() && !s_hold && allocs == 1, "a fetch runs\n");
    s_fetch_running    = false;
    s_xfer.phase       = XFER_SENDING;
    s_xfer.progress_us = s_now;
    CHECK(!ota_stream_hold() && !s_hold && allocs == 1, "a device downloads\n");
    /* ... but not for one that stopped asking, or for a stream nobody has asked for. */
    s_now += STALL_US;
    CHECK(ota_stream_hold() && s_hold && allocs == 0, "a stalled download gives way\n");
    ota_stream_unhold();
    buf_open(5, IMAGE);
    put(5, 0);
    CHECK(ota_stream_hold() && allocs == 0, "a stream nobody reads gives way\n");

    /* Nothing is kept and nothing starts until the pairing is over. */
    CHECK(!put(5, 0) && allocs == 0, "no memory kept meanwhile\n");
    CHECK(!fetch_may_start() && !s_fetch_running, "no fetch meanwhile\n");
    ota_stream_unhold();
    CHECK(fetch_may_start() && s_fetch_running && !fetch_may_start(), "one fetch afterwards\n");
    CHECK(!ota_stream_hold(), "which a pairing waits for in turn\n");
    CHECK(put(5, 0) && buf_read_locked(0, out, 48), "and the stream goes on\n");
}

int main(void)
{
    header();
    qni();
    wake();
    find_header();
    expected();
    content_range();
    zcl_frames();
    ring();
    buffer();
    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
