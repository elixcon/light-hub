/* Local OpenThread SRP Server DNS-SD hook for Matter operational resolution.
 *
 * When light-hub acts as a Matter controller for Thread devices joined to its
 * own local Thread network (IKEA Kajplats lights, IKEA Bilresa remotes), those
 * devices register `_matter._tcp` with light-hub's on-chip OpenThread SRP
 * Server rather than Wi-Fi mDNS. Wrapping chip::Dnssd::ChipDnssdResolve lets
 * CASESessionManager resolve local Thread nodes straight from the SRP table in
 * <1 ms (with their SLAAC ULA / ML-EID IPv6 addresses, OpenThread lwIP netif,
 * and ICD/MRP TXT records SII/SAI/SAT) while falling back unchanged to Wi-Fi
 * mDNS for Wi-Fi and external Border Router devices. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* >>> host-test region: srp-txt <<< */
/* Parse DNS wire-format TXT records (`[len][key=val]...` or `[len][flag]`)
 * into null-terminated keys (copied into `key_buf`) and value pointers/lengths
 * referencing `wire`. Returns the number of entries decoded (at most max_entries). */
typedef struct {
    const char    *key;
    const uint8_t *data;
    size_t         data_size;
} srp_txt_entry_t;

static size_t srp_parse_txt(const uint8_t *wire, size_t wire_len,
                            srp_txt_entry_t *entries, size_t max_entries,
                            char *key_buf, size_t key_cap)
{
    if (!wire || wire_len == 0 || !entries || max_entries == 0 || !key_buf || key_cap == 0) {
        return 0;
    }
    size_t pos = 0, out = 0, kpos = 0;
    while (pos < wire_len && out < max_entries) {
        const size_t rlen = wire[pos++];
        if (rlen == 0) {
            continue;
        }
        if (pos + rlen > wire_len) {
            break;
        }
        const uint8_t *rec = &wire[pos];
        pos += rlen;

        /* Split on first '='; entries without '=' have an empty value. */
        size_t eq = 0;
        while (eq < rlen && rec[eq] != '=') {
            eq++;
        }
        if (eq == 0 || kpos + eq + 1 > key_cap) {
            continue;
        }
        memcpy(&key_buf[kpos], rec, eq);
        key_buf[kpos + eq] = '\0';
        entries[out].key = &key_buf[kpos];
        kpos += eq + 1;

        if (eq < rlen) {
            entries[out].data      = &rec[eq + 1];
            entries[out].data_size = rlen - eq - 1;
        } else {
            entries[out].data      = NULL;
            entries[out].data_size = 0;
        }
        out++;
    }
    return out;
}
/* >>> end host-test region: srp-txt <<< */

#ifndef ZBC_HOST_TEST

#include "sdkconfig.h"

#if CONFIG_ZBC_THREAD

#include <stdlib.h>
#include "esp_log.h"
#include "matter_priv.h"
#include "thread_mgr.h"

#include <inet/IPAddress.h>
#include <inet/InetInterface.h>
#include <lib/dnssd/platform/Dnssd.h>
#include <lib/support/CHIPMem.h>
#include <lib/support/CHIPMemString.h>
#include <platform/CHIPDeviceLayer.h>

using namespace chip;
using namespace chip::Dnssd;

namespace {

const char *const SRP_TAG = "msrp";

constexpr size_t kMaxSrpTxtBytes   = 160;
constexpr size_t kMaxSrpTxtEntries = 12;

struct SrpResolveWork {
    char                 name[Common::kInstanceNameMaxLength + 1];
    char                 host[kHostNameMaxLength + 1];
    char                 type[kDnssdTypeMaxSize + 1];
    DnssdServiceProtocol protocol;
    uint16_t             port;
    void                *lwip_netif;
    uint8_t              ip6[THREAD_SRP_MAX_ADDRS][16];
    size_t               addr_cnt;
    uint8_t              txt[kMaxSrpTxtBytes];
    size_t               txt_len;
    DnssdResolveCallback callback;
    void                *context;
};

void deliver_srp_resolve(intptr_t arg)
{
    SrpResolveWork *w = reinterpret_cast<SrpResolveWork *>(arg);
    if (!w) {
        return;
    }

    DnssdService svc = {};
    Platform::CopyString(svc.mName, w->name);
    Platform::CopyString(svc.mHostName, w->host);
    Platform::CopyString(svc.mType, w->type);
    svc.mProtocol      = w->protocol;
    svc.mAddressType   = Inet::IPAddressType::kIPv6;
    svc.mTransportType = Inet::IPAddressType::kIPv6;
    svc.mPort          = w->port;
    svc.mInterface     = Inet::InterfaceId(static_cast<struct netif *>(w->lwip_netif));

    Inet::IPAddress addrs[THREAD_SRP_MAX_ADDRS];
    for (size_t i = 0; i < w->addr_cnt; i++) {
        memcpy(addrs[i].Addr, w->ip6[i], 16);
    }

    srp_txt_entry_t parsed[kMaxSrpTxtEntries];
    TextEntry       chip_txt[kMaxSrpTxtEntries];
    char            key_buf[kMaxSrpTxtBytes];
    const size_t    n_txt = srp_parse_txt(w->txt, w->txt_len, parsed, kMaxSrpTxtEntries, key_buf, sizeof(key_buf));
    for (size_t i = 0; i < n_txt; i++) {
        chip_txt[i].mKey      = parsed[i].key;
        chip_txt[i].mData     = parsed[i].data;
        chip_txt[i].mDataSize = parsed[i].data_size;
    }
    svc.mTextEntries   = n_txt > 0 ? chip_txt : nullptr;
    svc.mTextEntrySize = n_txt;

    if (const char *dash = strchr(w->name, '-')) {
        char *end = nullptr;
        unsigned long long nid = strtoull(dash + 1, &end, 16);
        if (end && end != dash + 1 && *end == '\0' && nid != 0) {
            mctl::note_thread_node(static_cast<NodeId>(nid));
        }
    }

    if (w->callback) {
        w->callback(w->context, &svc, Span<Inet::IPAddress>(addrs, w->addr_cnt), CHIP_NO_ERROR);
    }
    Platform::Delete(w);
}

} // namespace

extern "C" CHIP_ERROR
__real__ZN4chip5Dnssd16ChipDnssdResolveEPNS0_12DnssdServiceENS_4Inet11InterfaceIdEPFvPvS2_RKNS_4SpanINS3_9IPAddressEEENS_9ChipErrorEES5_(
    DnssdService *service, Inet::InterfaceId interface, DnssdResolveCallback callback, void *context);

extern "C" CHIP_ERROR
__wrap__ZN4chip5Dnssd16ChipDnssdResolveEPNS0_12DnssdServiceENS_4Inet11InterfaceIdEPFvPvS2_RKNS_4SpanINS3_9IPAddressEEENS_9ChipErrorEES5_(
    DnssdService *service, Inet::InterfaceId interface, DnssdResolveCallback callback, void *context)
{
    if (service && callback && service->mName[0] != '\0' &&
        strcmp(service->mType, "_matter") == 0 &&
        service->mProtocol == DnssdServiceProtocol::kDnssdProtocolTcp) {
        uint8_t  ip6[THREAD_SRP_MAX_ADDRS][16];
        size_t   addr_cnt = THREAD_SRP_MAX_ADDRS;
        uint16_t port     = 0;
        void    *netif    = nullptr;
        char     host[kHostNameMaxLength + 1] = {};
        uint8_t  txt[kMaxSrpTxtBytes];
        size_t   txt_len  = sizeof(txt);

        if (thread_mgr_srp_resolve(service->mName, ip6, &addr_cnt, &port, &netif,
                                   host, sizeof(host), txt, &txt_len) == ESP_OK && addr_cnt > 0) {
            SrpResolveWork *w = Platform::New<SrpResolveWork>();
            if (w) {
                memset(w, 0, sizeof(*w));
                Platform::CopyString(w->name, service->mName);
                Platform::CopyString(w->host, host[0] ? host : service->mName);
                Platform::CopyString(w->type, service->mType);
                w->protocol   = service->mProtocol;
                w->port       = port ? port : 5540;
                w->lwip_netif = netif;
                w->addr_cnt   = addr_cnt;
                memcpy(w->ip6, ip6, addr_cnt * 16);
                w->txt_len    = txt_len;
                if (txt_len > 0) {
                    memcpy(w->txt, txt, txt_len);
                }
                w->callback = callback;
                w->context  = context;

                ESP_LOGI(SRP_TAG, "Resolved Thread node %s via local SRP (%u addr, port %u, %u B TXT)",
                         w->name, (unsigned)addr_cnt, (unsigned)w->port, (unsigned)txt_len);
                CHIP_ERROR err = DeviceLayer::PlatformMgr().ScheduleWork(
                    deliver_srp_resolve, reinterpret_cast<intptr_t>(w));
                if (err == CHIP_NO_ERROR) {
                    return CHIP_NO_ERROR;
                }
                Platform::Delete(w);
                return err;
            }
        }
    }

    return __real__ZN4chip5Dnssd16ChipDnssdResolveEPNS0_12DnssdServiceENS_4Inet11InterfaceIdEPFvPvS2_RKNS_4SpanINS3_9IPAddressEEENS_9ChipErrorEES5_(
        service, interface, callback, context);
}

#endif /* CONFIG_ZBC_THREAD */
#endif /* !ZBC_HOST_TEST */
