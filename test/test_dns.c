/* Host test for build_response in main/captive_dns.c: the setup hotspot's DNS, which
 * takes whatever a device in range sends it.
 *
 *   make -C test
 */
#include <arpa/inet.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dns-answer.inc"

static int failures, checks;
#define CHECK(cond) \
    do { checks++; if (!(cond)) { failures++; printf("FAILED line %d: %s\n", __LINE__, #cond); } } while (0)

/* A query for captive.example, with `extra` bytes behind the question (EDNS). */
static int query(uint8_t *q, uint8_t type, int extra)
{
    static const uint8_t HEAD[] = { 0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 1,
                                    7, 'c', 'a', 'p', 't', 'i', 'v', 'e', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0 };
    memcpy(q, HEAD, sizeof(HEAD));
    int n = sizeof(HEAD);
    q[n++] = 0; q[n++] = type; q[n++] = 0; q[n++] = 1;
    memset(q + n, 0, (size_t)extra);
    return n + extra;
}

int main(void)
{
    uint8_t q[600], r[600];
    const uint32_t ip = htonl(0xC0A80401);

    int n = query(q, 1, 11), len = build_response(q, n, r, sizeof(r), ip);
    CHECK(len == n - 11 + 16);
    CHECK(r[0] == 0x12 && r[1] == 0x34 && (r[2] & 0x80));
    CHECK(r[7] == 1 && r[11] == 0);             /* one answer, and no additional records claimed */
    CHECK(memcmp(r + len - 4, &ip, 4) == 0);

    /* IPv6 and HTTPS: the name has none, said at once. */
    static const uint8_t NONE[] = { 28, 65 };
    for (int i = 0; i < 2; i++) {
        n   = query(q, NONE[i], 11);
        len = build_response(q, n, r, sizeof(r), ip);
        CHECK(len == n - 11);
        CHECK((r[2] & 0x80) && r[3] == 0x80 && r[6] == 0 && r[7] == 0 && r[11] == 0);
    }

    /* Nothing else gets one, and nothing is read or written past its buffer. */
    n = query(q, 1, 0);
    for (int cut = 0; cut < n; cut++) {
        CHECK(build_response(q, cut, r, sizeof(r), ip) == 0);
    }
    CHECK(build_response(q, n, r, n + 15, ip) == 0);
    q[2] |= 0x80;
    CHECK(build_response(q, n, r, sizeof(r), ip) == 0);   /* a response, not a query */
    n = query(q, 1, 0);
    q[12] = 0xC0;
    CHECK(build_response(q, n, r, sizeof(r), ip) == 0);   /* a pointer for a name */
    memset(q, 63, sizeof(q));
    memcpy(q, (uint8_t[]){ 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0 }, 12);
    for (len = 12; len <= 512; len++) {
        CHECK(build_response(q, len, r, sizeof(r), ip) == 0);   /* a name that never ends */
    }

    if (failures) {
        printf("%d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
