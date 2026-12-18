/* Host tests for OpenThread DNS-SD query matching (main/thread_mgr.c). */
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "thread-dnssd.inc"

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

int main(void)
{
    const char *own = "0123456789ABCDEF-0000000000000001";
    const char *dom = NULL;

    CHECK(thread_dnssd_classify("0123456789ABCDEF-0000000000000001._matter._tcp.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_SERVICE_INSTANCE &&
          dom && strcmp(dom, "default.service.arpa.") == 0,
          "exact instance query");

    CHECK(thread_dnssd_classify("0123456789abcdef-0000000000000001._MATTER._TCP.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_SERVICE_INSTANCE &&
          dom && strcmp(dom, "default.service.arpa.") == 0,
          "case-insensitive instance query");

    CHECK(thread_dnssd_classify("_matter._tcp.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_SERVICE_BROWSE &&
          dom && strcmp(dom, "default.service.arpa.") == 0,
          "service browse query");

    CHECK(thread_dnssd_classify("light-hub.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_HOST &&
          dom && strcmp(dom, "default.service.arpa.") == 0,
          "host AAAA query");

    CHECK(thread_dnssd_classify("LIGHT-HUB.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_HOST,
          "case-insensitive host query");

    /* Rejections: other nodes, other services, empty domain, empty own_inst. */
    CHECK(thread_dnssd_classify("0123456789ABCDEF-0000000000000002._matter._tcp.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_NONE,
          "other node instance ignored");
    CHECK(thread_dnssd_classify("0123456789ABCDEF-0000000000000001._matterc._udp.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_NONE,
          "other service ignored");
    CHECK(thread_dnssd_classify("other-host.default.service.arpa.",
                                own, &dom) == THREAD_DNSSD_NONE,
          "other host ignored");
    CHECK(thread_dnssd_classify("light-hub.", own, &dom) == THREAD_DNSSD_NONE,
          "missing domain suffix ignored");
    CHECK(thread_dnssd_classify("0123456789ABCDEF-0000000000000001._matter._tcp.default.service.arpa.",
                                "", &dom) == THREAD_DNSSD_NONE,
          "empty own_inst ignored");

    if (failures) {
        printf("\n%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
