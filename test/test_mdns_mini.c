/* The updater's minimal mDNS packet parser and response builder
 * (updater/main/mdns_mini.c). Lifted rather than copied: see test/Makefile. */
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mdns-mini.inc"

static int failures;
static int checks;

#define CHECK(cond, ...)               \
    do {                               \
        checks++;                      \
        if (!(cond)) {                 \
            printf("\n  %s: ", #cond); \
            printf(__VA_ARGS__);       \
            failures++;                \
        }                              \
    } while (0)

static size_t make_query(uint8_t *buf, size_t cap, uint16_t id,
                         const char *const *labels, int n_labels,
                         uint16_t qtype, uint16_t qclass)
{
    memset(buf, 0, 12);
    mdns_wr16(buf, id);
    mdns_wr16(buf + 4, 1);   /* QDCOUNT=1 */
    size_t n = mdns_encode_name(buf + 12, cap - 16, labels, n_labels);
    mdns_wr16(buf + 12 + n, qtype);
    mdns_wr16(buf + 12 + n + 2, qclass);
    return 12 + n + 4;
}

static uint32_t ip4_be(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    uint8_t  raw[4] = { a, b, c, d };
    uint32_t v;
    memcpy(&v, raw, 4);
    return v;
}

/* Counts answers in a response and finds the first answer of `want_type`. */
static bool find_answer(const uint8_t *rsp, size_t len, uint16_t want_type,
                        uint16_t *out_cls, uint32_t *out_ttl,
                        const uint8_t **out_rdata, uint16_t *out_rdlen)
{
    if (len < 12) {
        return false;
    }
    uint16_t an  = mdns_rd16(rsp + 6);
    size_t   off = 12;
    for (uint16_t i = 0; i < an; i++) {
        uint8_t name[MDNS_MAX_NAME];
        size_t  next = 0;
        if (!mdns_decode_name(rsp, len, off, name, sizeof(name), &next) || next + 10 > len) {
            return false;
        }
        uint16_t type  = mdns_rd16(rsp + next);
        uint16_t cls   = mdns_rd16(rsp + next + 2);
        uint32_t ttl   = ((uint32_t)mdns_rd16(rsp + next + 4) << 16) | mdns_rd16(rsp + next + 6);
        uint16_t rdlen = mdns_rd16(rsp + next + 8);
        off            = next + 10 + rdlen;
        if (off > len) {
            return false;
        }
        if (type == want_type) {
            if (out_cls) *out_cls = cls;
            if (out_ttl) *out_ttl = ttl;
            if (out_rdata) *out_rdata = rsp + next + 10;
            if (out_rdlen) *out_rdlen = rdlen;
            return true;
        }
    }
    return false;
}

int main(void)
{
    const mdns_mini_cfg_t cfg = {
        .hostname = "zigbee",
        .instance = "Living.Room Hub",   /* dots and spaces inside single label */
        .service  = "_http",
        .proto    = "_tcp",
        .port     = 80,
    };
    const uint32_t ip = ip4_be(192, 168, 1, 42);
    uint8_t        req[MDNS_MAX_PKT], rsp[MDNS_MAX_PKT];
    bool           unicast = false;

    /* 1. Standard multicast A query (case-insensitive) */
    const char *q_host[] = { "ZiGbEe", "LOCAL" };
    size_t      qlen     = make_query(req, sizeof(req), 0x1234, q_host, 2, MDNS_TYPE_A, MDNS_CLASS_IN);
    size_t      rlen     = mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast);
    CHECK(rlen > 12, "multicast A reply produced\n");
    CHECK(!unicast, "QM question replies multicast\n");
    CHECK(mdns_rd16(rsp) == 0 && mdns_rd16(rsp + 2) == 0x8400 && mdns_rd16(rsp + 6) == 1,
          "header: id=0 flags=0x8400 an=1\n");
    uint16_t       cls = 0, rdlen = 0;
    uint32_t       ttl   = 0;
    const uint8_t *rdata = NULL;
    CHECK(find_answer(rsp, rlen, MDNS_TYPE_A, &cls, &ttl, &rdata, &rdlen), "A record present\n");
    CHECK(cls == (MDNS_CLASS_IN | MDNS_CLASS_FLUSH) && ttl == MDNS_TTL && rdlen == 4 &&
              memcmp(rdata, &ip, 4) == 0,
          "A record fields match (cls=0x%x ttl=%u)\n", cls, ttl);

    /* 2. QU unicast query */
    qlen = make_query(req, sizeof(req), 0, q_host, 2, MDNS_TYPE_A, MDNS_CLASS_IN | 0x8000u);
    rlen = mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast);
    CHECK(rlen > 12 && unicast, "QU question replies unicast\n");

    /* 3. Legacy unicast query (src port != 5353): echoes ID, no flush bit, TTL 10 */
    qlen = make_query(req, sizeof(req), 0xBEEF, q_host, 2, MDNS_TYPE_A, MDNS_CLASS_IN);
    rlen = mdns_build_reply(req, qlen, &cfg, ip, true, rsp, sizeof(rsp), &unicast);
    CHECK(rlen > 12 && unicast && mdns_rd16(rsp) == 0xBEEF, "legacy unicast echoes ID\n");
    CHECK(find_answer(rsp, rlen, MDNS_TYPE_A, &cls, &ttl, &rdata, &rdlen) &&
              cls == MDNS_CLASS_IN && ttl == MDNS_LEGACY_TTL,
          "legacy unicast clears flush bit and uses TTL=10\n");

    /* 4. Unmatched host, AAAA query, and response packets are ignored */
    const char *q_other[] = { "other", "local" };
    qlen                  = make_query(req, sizeof(req), 0, q_other, 2, MDNS_TYPE_A, MDNS_CLASS_IN);
    CHECK(mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast) == 0, "other host ignored\n");
    qlen = make_query(req, sizeof(req), 0, q_host, 2, 28 /* AAAA */, MDNS_CLASS_IN);
    CHECK(mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast) == 0, "AAAA ignored\n");
    qlen = make_query(req, sizeof(req), 0, q_host, 2, MDNS_TYPE_A, MDNS_CLASS_IN);
    mdns_wr16(req + 2, 0x8400);   /* QR=1 response */
    CHECK(mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast) == 0, "responses ignored\n");

    /* 5. Multi-question packet using DNS compression pointer on 2nd question */
    memset(req, 0, sizeof(req));
    mdns_wr16(req + 4, 2);   /* QDCOUNT=2 */
    size_t pos = 12;
    /* Q1: foo.local A */
    const uint8_t q1[] = { 3, 'f', 'o', 'o', 5, 'l', 'o', 'c', 'a', 'l', 0, 0, 1, 0, 1 };
    memcpy(req + pos, q1, sizeof(q1));
    pos += sizeof(q1);
    /* Q2: zigbee + pointer to offset 16 (5, "local", 0), ANY */
    const uint8_t q2[] = { 6, 'z', 'i', 'g', 'b', 'e', 'e', 0xC0, 16, 0, 255, 0, 1 };
    memcpy(req + pos, q2, sizeof(q2));
    pos += sizeof(q2);
    rlen = mdns_build_reply(req, pos, &cfg, ip, false, rsp, sizeof(rsp), &unicast);
    CHECK(rlen > 12 && !unicast && mdns_rd16(rsp + 6) == 1, "compressed 2nd question matched\n");

    /* 6. Pointer loop and malformed packets do not hang or match */
    memset(req, 0, 20);
    mdns_wr16(req + 4, 1);
    req[12] = 0xC0;
    req[13] = 12;   /* self-loop */
    CHECK(mdns_build_reply(req, 20, &cfg, ip, false, rsp, sizeof(rsp), &unicast) == 0, "pointer loop rejected\n");
    CHECK(mdns_build_reply(req, 5, &cfg, ip, false, rsp, sizeof(rsp), &unicast) == 0, "truncated header rejected\n");

    /* 7. PTR _http._tcp.local returns PTR + SRV + TXT + A (4 records) */
    const char *q_svc[] = { "_http", "_tcp", "local" };
    qlen                = make_query(req, sizeof(req), 0, q_svc, 3, MDNS_TYPE_PTR, MDNS_CLASS_IN);
    rlen                = mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast);
    CHECK(rlen > 12 && mdns_rd16(rsp + 6) == 4, "PTR reply carries PTR+SRV+TXT+A (%u)\n", mdns_rd16(rsp + 6));
    CHECK(find_answer(rsp, rlen, MDNS_TYPE_PTR, &cls, NULL, NULL, NULL) && cls == MDNS_CLASS_IN,
          "PTR is shared (no flush bit)\n");
    CHECK(find_answer(rsp, rlen, MDNS_TYPE_SRV, &cls, NULL, &rdata, &rdlen) &&
              cls == (MDNS_CLASS_IN | MDNS_CLASS_FLUSH) && rdlen > 6 && mdns_rd16(rdata + 4) == 80,
          "SRV carries port 80\n");
    CHECK(find_answer(rsp, rlen, MDNS_TYPE_TXT, &cls, NULL, &rdata, &rdlen) && rdlen == 1 && rdata[0] == 0,
          "TXT carries single empty byte\n");

    /* 8. Instance label with dot/space matches SRV query */
    const char *q_inst[] = { "living.room hub", "_http", "_tcp", "local" };
    qlen                 = make_query(req, sizeof(req), 0, q_inst, 4, MDNS_TYPE_SRV, MDNS_CLASS_IN);
    rlen                 = mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast);
    CHECK(rlen > 12 && mdns_rd16(rsp + 6) == 2, "SRV query for instance with dot matches\n");

    /* 9. Service enumeration _services._dns-sd._udp.local */
    const char *q_enum[] = { "_services", "_dns-sd", "_udp", "local" };
    qlen                 = make_query(req, sizeof(req), 0, q_enum, 4, MDNS_TYPE_PTR, MDNS_CLASS_IN);
    rlen                 = mdns_build_reply(req, qlen, &cfg, ip, false, rsp, sizeof(rsp), &unicast);
    CHECK(rlen > 12 && mdns_rd16(rsp + 6) == 1, "service enumeration returns 1 PTR\n");

    /* 10. Gratuitous announcement */
    rlen = mdns_build_announce(&cfg, ip, rsp, sizeof(rsp));
    CHECK(rlen > 12 && mdns_rd16(rsp + 6) == 4, "announce carries 4 records\n");

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
