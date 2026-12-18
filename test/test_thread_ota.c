/* Host tests for Matter-over-Thread OTA:
 *   - main/matter_ota_file.c (compiled whole): Matter OTA header TLV parser,
 *     metadata matcher, DCL applicability & candidate sorting, uint32 string parser.
 *   - tota-admit region (main/thread_ota.cpp): QueryImage admission policy,
 *     sleepy ICD wake-announce state machine, BDX block slicer.
 *   - ota-redir region (main/ota_stream.c): HTTPS -> HTTP redirect refusal. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "matter_ota_file.h"
#include "tota-admit.inc"
#include "ota-redir.inc"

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

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

typedef struct {
    uint8_t buf[2048];
    size_t  len;
} tlv_b_t;

static void b_u8(tlv_b_t *b, uint8_t v) { b->buf[b->len++] = v; }
static void b_tag_u16(tlv_b_t *b, uint8_t tag, uint16_t v)
{
    b_u8(b, 0x25);
    b_u8(b, tag);
    put16(b->buf + b->len, v);
    b->len += 2;
}
static void b_tag_u32(tlv_b_t *b, uint8_t tag, uint32_t v)
{
    b_u8(b, 0x26);
    b_u8(b, tag);
    put32(b->buf + b->len, v);
    b->len += 4;
}
static void b_tag_u8(tlv_b_t *b, uint8_t tag, uint8_t v)
{
    b_u8(b, 0x24);
    b_u8(b, tag);
    b_u8(b, v);
}
static void b_tag_str(tlv_b_t *b, uint8_t tag, const char *s)
{
    const size_t n = strlen(s);
    b_u8(b, 0x2C);
    b_u8(b, tag);
    b_u8(b, (uint8_t)n);
    memcpy(b->buf + b->len, s, n);
    b->len += n;
}
static void b_tag_bytes(tlv_b_t *b, uint8_t tag, const uint8_t *d, size_t n)
{
    b_u8(b, 0x30);
    b_u8(b, tag);
    b_u8(b, (uint8_t)n);
    memcpy(b->buf + b->len, d, n);
    b->len += n;
}

typedef struct {
    uint16_t    vid;
    uint16_t    pid;
    uint32_t    ver;
    const char *ver_str;
    uint32_t    payload;
    bool        has_min;
    uint32_t    min_ver;
    bool        has_max;
    uint32_t    max_ver;
    const char *notes;
    uint8_t     digest_type;
    size_t      digest_len;
} mota_spec_t;

static size_t build_mota_header(uint8_t *out, const mota_spec_t *s, uint32_t *total_out)
{
    tlv_b_t t = { 0 };
    b_u8(&t, 0x15);
    b_tag_u16(&t, 0, s->vid);
    b_tag_u16(&t, 1, s->pid);
    b_tag_u32(&t, 2, s->ver);
    b_tag_str(&t, 3, s->ver_str);
    b_tag_u32(&t, 4, s->payload);
    if (s->has_min) b_tag_u32(&t, 5, s->min_ver);
    if (s->has_max) b_tag_u32(&t, 6, s->max_ver);
    if (s->notes)   b_tag_str(&t, 7, s->notes);
    b_tag_u8(&t, 8, s->digest_type);
    uint8_t dig[64];
    memset(dig, 0xA5, sizeof(dig));
    b_tag_bytes(&t, 9, dig, s->digest_len);
    b_u8(&t, 0x18);

    const uint32_t hdr_size = 16u + (uint32_t)t.len;
    const uint32_t total    = hdr_size + s->payload;
    put32(out, ZBC_MOTA_FILE_ID);
    put64(out + 4, total);
    put32(out + 12, (uint32_t)t.len);
    memcpy(out + 16, t.buf, t.len);
    if (total_out) *total_out = total;
    return hdr_size;
}

static void test_mota_parser(void)
{
    uint8_t        buf[2048];
    uint32_t       total = 0;
    zbc_mota_hdr_t hdr;

    const mota_spec_t ikea = {
        .vid         = 0x117C,
        .pid         = 0x4111,
        .ver         = 0x01000005,
        .ver_str     = "1.0.5",
        .payload     = 262144,
        .has_min     = true,
        .min_ver     = 0x01000001,
        .has_max     = true,
        .max_ver     = 0x01000004,
        .notes       = "https://example.com/notes",
        .digest_type = 1,
        .digest_len  = 32,
    };
    const size_t hlen = build_mota_header(buf, &ikea, &total);
    CHECK(zbc_mota_header_parse(buf, hlen, total, &hdr) == NULL, "valid full Matter OTA header accepted");
    CHECK(hdr.hdr_size == hlen, "hdr_size %u == %zu", hdr.hdr_size, hlen);
    CHECK(hdr.total_size == total, "total_size");
    CHECK(hdr.vendor_id == 0x117C && hdr.product_id == 0x4111, "vid/pid");
    CHECK(hdr.sw_version == 0x01000005 && strcmp(hdr.sw_version_str, "1.0.5") == 0, "version");
    CHECK(hdr.payload_size == 262144, "payload_size");
    CHECK(hdr.has_min_applicable && hdr.min_applicable == 0x01000001, "min_applicable");
    CHECK(hdr.has_max_applicable && hdr.max_applicable == 0x01000004, "max_applicable");
    CHECK(strcmp(hdr.release_notes_url, "https://example.com/notes") == 0, "release_notes_url");
    CHECK(hdr.digest_type == 1 && hdr.digest_len == 32, "digest");

    /* Minimal (optional tags omitted) and remote_total = 0 (skip remote length check). */
    const mota_spec_t minimal = {
        .vid = 0x117C, .pid = 0x4112, .ver = 2, .ver_str = "0.2",
        .payload = 1024, .digest_type = 1, .digest_len = 32,
    };
    const size_t mlen = build_mota_header(buf, &minimal, &total);
    CHECK(zbc_mota_header_parse(buf, mlen, 0, &hdr) == NULL, "minimal Matter OTA header accepted");
    CHECK(!hdr.has_min_applicable && !hdr.has_max_applicable && hdr.release_notes_url[0] == '\0', "optionals empty");

    /* Truncated fixed header and truncated TLV. */
    CHECK(zbc_mota_header_parse(buf, 15, 0, &hdr) != NULL, "short fixed header rejected");
    CHECK(zbc_mota_header_parse(buf, mlen - 1, total, &hdr) != NULL, "truncated TLV rejected");

    /* Wrong remote_total. */
    CHECK(zbc_mota_header_parse(buf, mlen, total + 1, &hdr) != NULL, "remote_total mismatch rejected");

    /* Zigbee magic 0x0BEEF11E rejected. */
    put32(buf, 0x0BEEF11Eu);
    CHECK(zbc_mota_header_parse(buf, mlen, total, &hdr) != NULL, "Zigbee magic rejected");

    /* HeaderSize > 1024 rejected. */
    build_mota_header(buf, &minimal, &total);
    put32(buf + 12, ZBC_MOTA_TLV_MAX + 1u);
    CHECK(zbc_mota_header_parse(buf, sizeof(buf), 0, &hdr) != NULL, "oversized TLV rejected");

    /* Trailing byte inside TLV size rejected. */
    build_mota_header(buf, &minimal, &total);
    put32(buf + 12, (uint32_t)(mlen - 16 + 1));
    put64(buf + 4, (uint64_t)total + 1);
    buf[mlen] = 0x00;
    CHECK(zbc_mota_header_parse(buf, mlen + 1, total + 1, &hdr) != NULL, "trailing TLV byte rejected");

    /* Missing required tag rejected (strip tag 9 by truncating before it and closing). */
    tlv_b_t bad = { 0 };
    b_u8(&bad, 0x15);
    b_tag_u16(&bad, 0, 0x117C);
    b_tag_u16(&bad, 1, 0x4111);
    b_tag_u32(&bad, 2, 10);
    b_tag_str(&bad, 3, "1.0");
    b_tag_u32(&bad, 4, 512);
    b_tag_u8(&bad, 8, 1);
    b_u8(&bad, 0x18);
    put32(buf, ZBC_MOTA_FILE_ID);
    put64(buf + 4, 16u + bad.len + 512u);
    put32(buf + 12, (uint32_t)bad.len);
    memcpy(buf + 16, bad.buf, bad.len);
    CHECK(zbc_mota_header_parse(buf, 16u + bad.len, 0, &hdr) != NULL, "missing ImageDigest rejected");

    /* Duplicate tag rejected. */
    bad.len--; /* remove 0x18 */
    uint8_t dig[32] = { 1 };
    b_tag_bytes(&bad, 9, dig, sizeof(dig));
    b_tag_u16(&bad, 0, 0x117C); /* duplicate tag 0 */
    b_u8(&bad, 0x18);
    put64(buf + 4, 16u + bad.len + 512u);
    put32(buf + 12, (uint32_t)bad.len);
    memcpy(buf + 16, bad.buf, bad.len);
    CHECK(zbc_mota_header_parse(buf, 16u + bad.len, 0, &hdr) != NULL, "duplicate tag rejected");

    /* Inverted min/max applicable rejected. */
    mota_spec_t inv = ikea;
    inv.min_ver = 100;
    inv.max_ver = 50;
    const size_t ilen = build_mota_header(buf, &inv, &total);
    CHECK(zbc_mota_header_parse(buf, ilen, total, &hdr) != NULL, "inverted applicable range rejected");

    /* Invalid VendorId (0 and 0xFFFF) rejected. */
    mota_spec_t zv = minimal;
    zv.vid = 0;
    size_t zlen = build_mota_header(buf, &zv, &total);
    CHECK(zbc_mota_header_parse(buf, zlen, total, &hdr) != NULL, "vid 0 rejected");
    zv.vid = 0xFFFF;
    zlen = build_mota_header(buf, &zv, &total);
    CHECK(zbc_mota_header_parse(buf, zlen, total, &hdr) != NULL, "vid 0xFFFF rejected");

    /* Control byte inside SoftwareVersionString rejected. */
    mota_spec_t ctrl = minimal;
    ctrl.ver_str = "1.0\n2";
    zlen = build_mota_header(buf, &ctrl, &total);
    CHECK(zbc_mota_header_parse(buf, zlen, total, &hdr) != NULL, "control char in version string rejected");

    /* zbc_mota_check_expected checks. */
    build_mota_header(buf, &ikea, &total);
    CHECK(zbc_mota_header_parse(buf, hlen, total, &hdr) == NULL, "reparse ikea");
    zbc_mota_expect_t exp = {
        .has_vendor = true, .vendor_id = 0x117C,
        .has_product = true, .product_id = 0x4111,
        .has_version = true, .sw_version = 0x01000005,
        .has_file_size = true, .file_size = total,
        .has_current_version = true, .current_version = 0x01000004,
    };
    CHECK(zbc_mota_check_expected(&hdr, &exp) == NULL, "matching expectation accepted");
    exp.current_version = 0x01000005;
    CHECK(zbc_mota_check_expected(&hdr, &exp) != NULL, "downgrade/same version rejected");
    exp.current_version = 0x01000000;
    CHECK(zbc_mota_check_expected(&hdr, &exp) != NULL, "below minApplicable rejected");
    exp.current_version = 0x01000004;
    exp.product_id = 0x9999;
    CHECK(zbc_mota_check_expected(&hdr, &exp) != NULL, "wrong product rejected");
    exp.product_id = 0x4111;
    exp.file_size = total + 4;
    CHECK(zbc_mota_check_expected(&hdr, &exp) != NULL, "wrong file_size rejected");
}

static void test_dcl_logic(void)
{
    uint32_t v = 0;
    CHECK(zbc_mota_parse_u32_str("456789", &v) && v == 456789u, "parse u32 string");
    CHECK(zbc_mota_parse_u32_str("4294967295", &v) && v == UINT32_MAX, "parse UINT32_MAX");
    CHECK(!zbc_mota_parse_u32_str("4294967296", &v), "overflow rejected");
    CHECK(!zbc_mota_parse_u32_str("", &v) && !zbc_mota_parse_u32_str("-1", &v) &&
          !zbc_mota_parse_u32_str("12a", &v), "malformed strings rejected");

    uint32_t vers[] = { 10, 50, 20, 50, 5, 30, 20 };
    const size_t n  = zbc_mota_dcl_sort_candidates(vers, 7, 20);
    CHECK(n == 2 && vers[0] == 50 && vers[1] == 30, "sorted deduped newer candidates (n=%zu)", n);

    zbc_mota_dcl_ver_t c = {
        .vendor_id = 0x117C, .product_id = 0x4111, .sw_version = 200, .valid = true,
        .file_size = 32768,
        .has_min_applicable = true, .min_applicable = 100,
        .has_max_applicable = true, .max_applicable = 150,
    };
    strlcpy(c.ota_url, "https://fw.example.com/ikea.ota", sizeof(c.ota_url));
    CHECK(zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 120), "valid https DCL entry applies");
    c.file_size = 0;
    CHECK(zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 120), "omitted otaFileSize still allowed if https url present");
    c.file_size = 32768;
    CHECK(!zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 99), "below minApplicable skipped");
    CHECK(!zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 151), "above maxApplicable skipped");
    CHECK(!zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 200), "equal version skipped");
    c.valid = false;
    CHECK(!zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 120), "softwareVersionValid=false skipped");
    c.valid = true;
    c.ota_url[0] = '\0';
    CHECK(!zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 120), "empty DCL url rejected");
    strlcpy(c.ota_url, "http://fw.example.com/ikea.ota", sizeof(c.ota_url));
    CHECK(!zbc_mota_dcl_applies(&c, 0x117C, 0x4111, 120), "non-https DCL url rejected");
}

static void test_admission_and_wake(void)
{
    tota_admit_in_t in = {
        .fabric_ok = true, .is_thread = true, .has_image = true,
        .has_target = true, .target_node = 0x42, .peer_node = 0x42,
        .supports_bdx_sync = true,
        .query_vid = 0x117C, .query_pid = 0x4111, .query_sw_ver = 10,
        .hdr = { .vendor_id = 0x117C, .product_id = 0x4111, .sw_version = 20,
                 .has_min_applicable = true, .min_applicable = 5,
                 .has_max_applicable = true, .max_applicable = 15 },
    };
    const char *why = NULL;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_OK && why == NULL, "admitted");

    in.is_thread = false;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_NOT_AVAIL, "non-Thread node refused");
    in.is_thread = true;

    in.peer_node = 0x99;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_NOT_AVAIL, "non-target node refused");
    in.peer_node = 0x42;

    in.held = true;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_BUSY, "held -> Busy");
    in.held = false;

    in.probing = true;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_BUSY, "probing -> Busy");
    in.probing = false;

    in.other_xfer_busy = true;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_BUSY, "other transfer -> Busy");
    in.other_xfer_busy = false;

    in.supports_bdx_sync = false;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_UNSUP_PROTO, "no BDX sync -> unsupported");
    in.supports_bdx_sync = true;

    in.query_sw_ver = 20;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_NOT_AVAIL, "same version -> NotAvailable");
    in.query_sw_ver = 16;
    CHECK(tota_admit_check(&in, &why) == TOTA_ADMIT_NOT_AVAIL, "above max_applicable -> NotAvailable");

    /* Sleepy ICD wake-announce state machine. */
    tota_wake_t rows[TOTA_WAKE_ROWS] = { 0 };
    const int64_t t0 = 1000 * 1000000LL;
    tota_wake_arm(rows, TOTA_WAKE_ROWS, 0x11, TOTA_WAKE_NOTIFY, t0);
    CHECK(tota_wake_heard(rows, TOTA_WAKE_ROWS, 0x11, t0 + 5 * 1000000LL) == 0, "throttled inside 15 s");
    CHECK(tota_wake_heard(rows, TOTA_WAKE_ROWS, 0x11, t0 + 15 * 1000000LL) == TOTA_WAKE_NOTIFY, "fires after 15 s");
    CHECK(tota_wake_heard(rows, TOTA_WAKE_ROWS, 0x11, t0 + 20 * 1000000LL) == 0, "throttled again");
    tota_wake_arm(rows, TOTA_WAKE_ROWS, 0x11, TOTA_WAKE_ASK, t0 + 20 * 1000000LL);
    CHECK(tota_wake_heard(rows, TOTA_WAKE_ROWS, 0x11, t0 + 36 * 1000000LL) == (TOTA_WAKE_NOTIFY | TOTA_WAKE_ASK),
          "ORs ask and notify flags");
    tota_wake_clear(rows, TOTA_WAKE_ROWS, 0x11, TOTA_WAKE_ASK);
    CHECK(tota_wake_heard(rows, TOTA_WAKE_ROWS, 0x11, t0 + 55 * 1000000LL) == TOTA_WAKE_NOTIFY, "only notify remains");
    CHECK(tota_wake_heard(rows, TOTA_WAKE_ROWS, 0x11, t0 + 20 * 1000000LL + TOTA_WAKE_ARM_US) == 0,
          "expires after 10 min");

    /* BDX block slicer. */
    uint16_t len = 0;
    bool     eof = false;
    CHECK(tota_bdx_plan_block(0, 1024, 512, &len, &eof) && len == 512 && !eof, "block 0 of 1024");
    CHECK(tota_bdx_plan_block(512, 1024, 512, &len, &eof) && len == 512 && eof, "final exact block");
    CHECK(tota_bdx_plan_block(1000, 1024, 512, &len, &eof) && len == 24 && eof, "short final block");
    CHECK(tota_bdx_plan_block(1024, 1024, 512, &len, &eof) && len == 0 && eof, "zero-length EOF");
    CHECK(!tota_bdx_plan_block(1025, 1024, 512, &len, &eof), "past EOF rejected");
}

static void test_redirects(void)
{
    CHECK(ota_stream_redirect_allowed(true, "https://cdn.example.com/a.ota"), "https->https allowed");
    CHECK(ota_stream_redirect_allowed(true, "HTTPS://cdn.example.com/a.ota"), "case-insensitive https allowed");
    CHECK(ota_stream_redirect_allowed(true, "/files/a.ota"), "relative path redirect allowed");
    CHECK(!ota_stream_redirect_allowed(true, "http://cdn.example.com/a.ota"), "https->http refused");
    CHECK(!ota_stream_redirect_allowed(true, "HTTP://cdn.example.com/a.ota"), "https->HTTP refused");
    CHECK(!ota_stream_redirect_allowed(true, "//cdn.example.com/a.ota"), "scheme-relative redirect refused");
    CHECK(ota_stream_redirect_allowed(false, "http://local/a.ota"), "http->http allowed");
}

int main(void)
{
    test_mota_parser();
    test_dcl_logic();
    test_admission_and_wake();
    test_redirects();
    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
