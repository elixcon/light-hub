/* Host test for host_is_local in main/auth_http.c: which Host headers a hub without keys
 * answers.
 *
 * Too lax, and a page on the internet drives the lights of whoever opens it (DNS
 * rebinding). Too strict, and the hub refuses its own owner.
 *
 *   make -C test
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "host-local.inc"

int main(void)
{
    static const char *const OURS[] = {
        "192.0.2.10", "192.0.2.10:80", "10.0.0.7:8080", "[fe80::1]", "[fd00::2]:80",
        "zigbee", "zigbee:80", "zigbee.local", "Zigbee.LOCAL", "zigbee.local.", "zigbee.local.:80",
        "light-hub.fritz.box", "hub.lan", "hub.home", "hub.home.arpa", "hub.internal", "hub.localdomain",
        "localhost:5173",
    };
    static const char *const THEIRS[] = {
        "", ":80", ".", "evil.example", "evil.example:80", "evil.example.", "zigbee.local.evil.example",
        "notlocal.example", "xlocal.", "evil-fritz.box", "192.0.2.10.evil.example", "1.2.3.4.nip.io", ".local",
    };
    int failures = 0, checks = 0;
    for (size_t i = 0; i < sizeof(OURS) / sizeof(OURS[0]); i++, checks++) {
        if (!host_is_local(OURS[i])) { failures++; printf("FAILED: \"%s\" refused\n", OURS[i]); }
    }
    for (size_t i = 0; i < sizeof(THEIRS) / sizeof(THEIRS[0]); i++, checks++) {
        /* A bare name cannot be registered, whatever dot ends it. */
        const bool bare = strcmp(THEIRS[i], "xlocal.") == 0;
        if (host_is_local(THEIRS[i]) != bare) { failures++; printf("FAILED: \"%s\"\n", THEIRS[i]); }
    }
    if (failures) {
        printf("%d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
