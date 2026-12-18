/* Minimal RFC 6762 IPv4 mDNS responder for the updater.
 *
 * Answers <hostname>.local A queries, _http._tcp.local PTR/SRV/TXT discovery
 * queries, and _services._dns-sd._udp.local service enumeration, and emits
 * unsolicited announcements on IP acquire so caches refresh immediately across
 * a coordinator -> updater handover.
 */
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/sockets.h"

#include "mdns.h"

static const char *TAG = "mdns_mini";

/* >>> host-test region: mdns-mini <<< */
#define MDNS_PORT         5353
#define MDNS_MCAST_ADDR   0xE00000FBu   /* 224.0.0.251 */
#define MDNS_MAX_PKT      512
#define MDNS_MAX_NAME     128
#define MDNS_TTL          120u
#define MDNS_LEGACY_TTL   10u

#define MDNS_TYPE_A       1u
#define MDNS_TYPE_PTR     12u
#define MDNS_TYPE_TXT     16u
#define MDNS_TYPE_SRV     33u
#define MDNS_TYPE_ANY     255u

#define MDNS_CLASS_IN     1u
#define MDNS_CLASS_ANY    255u
#define MDNS_CLASS_FLUSH  0x8000u

#define MDNS_WANT_A       (1u << 0)
#define MDNS_WANT_PTR     (1u << 1)
#define MDNS_WANT_SRV     (1u << 2)
#define MDNS_WANT_TXT     (1u << 3)
#define MDNS_WANT_ENUM    (1u << 4)

typedef struct {
    char     hostname[64];
    char     instance[64];
    char     service[32];
    char     proto[16];
    uint16_t port;
} mdns_mini_cfg_t;

static uint16_t mdns_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static void mdns_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void mdns_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Encodes N DNS labels into wire format ([len][bytes]...[0]). Returns total
 * bytes written including trailing NUL, or 0 if invalid or out of space. */
static size_t mdns_encode_name(uint8_t *out, size_t cap, const char *const *labels, int n)
{
    size_t pos = 0;
    for (int i = 0; i < n; i++) {
        if (!labels[i]) {
            return 0;
        }
        size_t len = strlen(labels[i]);
        if (len == 0 || len > 63 || pos + 1 + len >= cap) {
            return 0;
        }
        out[pos++] = (uint8_t)len;
        memcpy(out + pos, labels[i], len);
        pos += len;
    }
    if (pos >= cap) {
        return 0;
    }
    out[pos++] = 0;
    return pos;
}

/* Decodes a DNS name at `off` (following compression pointers safely) into
 * uncompressed wire label format. Sets `*next_off` to the first byte after the
 * name in the packet. */
static bool mdns_decode_name(const uint8_t *pkt, size_t pkt_len, size_t off,
                             uint8_t *out, size_t out_cap, size_t *next_off)
{
    bool   jumped  = false;
    int    hops    = 0;
    size_t out_len = 0;

    while (off < pkt_len) {
        uint8_t b = pkt[off];
        if (b == 0) {
            if (!jumped) {
                *next_off = off + 1;
            }
            if (out_len >= out_cap) {
                return false;
            }
            out[out_len] = 0;
            return true;
        }
        if ((b & 0xC0u) == 0xC0u) {
            if (off + 1 >= pkt_len || ++hops > 8) {
                return false;
            }
            size_t target = ((size_t)(b & 0x3Fu) << 8) | pkt[off + 1];
            if (target >= pkt_len) {
                return false;
            }
            if (!jumped) {
                *next_off = off + 2;
                jumped    = true;
            }
            off = target;
            continue;
        }
        if ((b & 0xC0u) != 0) {
            return false;
        }
        if (off + 1 + b > pkt_len || out_len + 1 + b >= out_cap) {
            return false;
        }
        out[out_len++] = b;
        memcpy(out + out_len, pkt + off + 1, b);
        out_len += b;
        off += 1 + b;
    }
    return false;
}

/* Case-insensitive equality on two uncompressed DNS wire names. */
static bool mdns_wire_eq(const uint8_t *a, const uint8_t *b)
{
    while (*a || *b) {
        if (*a != *b) {
            return false;
        }
        uint8_t len = *a;
        for (uint8_t i = 0; i < len; i++) {
            if (tolower((unsigned char)a[1 + i]) != tolower((unsigned char)b[1 + i])) {
                return false;
            }
        }
        a += 1 + len;
        b += 1 + len;
    }
    return true;
}

static bool mdns_append_rr(uint8_t *rsp, size_t cap, size_t *pos,
                           const uint8_t *name, size_t name_len,
                           uint16_t type, uint16_t cls, uint32_t ttl,
                           const uint8_t *rdata, size_t rdlen)
{
    if (name_len == 0 || *pos + name_len + 10 + rdlen > cap) {
        return false;
    }
    memcpy(rsp + *pos, name, name_len);
    *pos += name_len;
    mdns_wr16(rsp + *pos, type);
    mdns_wr16(rsp + *pos + 2, cls);
    mdns_wr32(rsp + *pos + 4, ttl);
    mdns_wr16(rsp + *pos + 8, (uint16_t)rdlen);
    *pos += 10;
    if (rdlen > 0) {
        memcpy(rsp + *pos, rdata, rdlen);
        *pos += rdlen;
    }
    return true;
}

typedef struct {
    uint8_t host[MDNS_MAX_NAME];
    size_t  host_len;
    uint8_t svc[MDNS_MAX_NAME];
    size_t  svc_len;
    uint8_t inst[MDNS_MAX_NAME];
    size_t  inst_len;
    bool    have_svc;
} mdns_names_t;

static const uint8_t MDNS_ENUM_WIRE[] = {
    9, '_', 's', 'e', 'r', 'v', 'i', 'c', 'e', 's',
    7, '_', 'd', 'n', 's', '-', 's', 'd',
    4, '_', 'u', 'd', 'p',
    5, 'l', 'o', 'c', 'a', 'l',
    0,
};

static bool mdns_prepare_names(const mdns_mini_cfg_t *cfg, mdns_names_t *nm)
{
    memset(nm, 0, sizeof(*nm));
    if (!cfg->hostname[0]) {
        return false;
    }
    const char *host_lbls[] = { cfg->hostname, "local" };
    nm->host_len            = mdns_encode_name(nm->host, sizeof(nm->host), host_lbls, 2);
    if (!nm->host_len) {
        return false;
    }
    if (cfg->service[0] && cfg->proto[0] && cfg->port) {
        const char *inst        = cfg->instance[0] ? cfg->instance : cfg->hostname;
        const char *svc_lbls[]  = { cfg->service, cfg->proto, "local" };
        const char *inst_lbls[] = { inst, cfg->service, cfg->proto, "local" };
        nm->svc_len             = mdns_encode_name(nm->svc, sizeof(nm->svc), svc_lbls, 3);
        nm->inst_len            = mdns_encode_name(nm->inst, sizeof(nm->inst), inst_lbls, 4);
        nm->have_svc            = nm->svc_len > 0 && nm->inst_len > 0;
    }
    return true;
}

/* Builds an mDNS response packet carrying the records selected by `want`. */
static size_t mdns_build_packet_from(const mdns_names_t *nm, uint16_t port, uint32_t ip_be,
                                     unsigned want, uint16_t id, bool flush, uint32_t ttl,
                                     uint8_t *rsp, size_t rsp_cap)
{
    if (!want || !nm->host_len || ip_be == 0 || rsp_cap < 12) {
        return 0;
    }

    memset(rsp, 0, 12);
    mdns_wr16(rsp, id);
    mdns_wr16(rsp + 2, 0x8400u);   /* QR=1, AA=1 */
    size_t   pos   = 12;
    uint16_t count = 0;

    const uint16_t uniq_cls = (uint16_t)(MDNS_CLASS_IN | (flush ? MDNS_CLASS_FLUSH : 0u));

    if ((want & MDNS_WANT_ENUM) && nm->have_svc) {
        if (mdns_append_rr(rsp, rsp_cap, &pos, MDNS_ENUM_WIRE, sizeof(MDNS_ENUM_WIRE),
                           MDNS_TYPE_PTR, MDNS_CLASS_IN, ttl, nm->svc, nm->svc_len)) {
            count++;
        }
    }
    if ((want & MDNS_WANT_PTR) && nm->have_svc) {
        if (mdns_append_rr(rsp, rsp_cap, &pos, nm->svc, nm->svc_len,
                           MDNS_TYPE_PTR, MDNS_CLASS_IN, ttl, nm->inst, nm->inst_len)) {
            count++;
        }
    }
    if ((want & MDNS_WANT_SRV) && nm->have_svc) {
        uint8_t srv[6 + MDNS_MAX_NAME];
        mdns_wr16(srv, 0);          /* priority */
        mdns_wr16(srv + 2, 0);      /* weight */
        mdns_wr16(srv + 4, port);
        memcpy(srv + 6, nm->host, nm->host_len);
        if (mdns_append_rr(rsp, rsp_cap, &pos, nm->inst, nm->inst_len,
                           MDNS_TYPE_SRV, uniq_cls, ttl, srv, 6 + nm->host_len)) {
            count++;
        }
    }
    if ((want & MDNS_WANT_TXT) && nm->have_svc) {
        const uint8_t empty_txt = 0;
        if (mdns_append_rr(rsp, rsp_cap, &pos, nm->inst, nm->inst_len,
                           MDNS_TYPE_TXT, uniq_cls, ttl, &empty_txt, 1)) {
            count++;
        }
    }
    if (want & MDNS_WANT_A) {
        uint8_t ip4[4];
        memcpy(ip4, &ip_be, 4);
        if (mdns_append_rr(rsp, rsp_cap, &pos, nm->host, nm->host_len,
                           MDNS_TYPE_A, uniq_cls, ttl, ip4, 4)) {
            count++;
        }
    }

    if (!count) {
        return 0;
    }
    mdns_wr16(rsp + 6, count);   /* ANCOUNT */
    return pos;
}

/* Inspects an incoming mDNS query and builds a reply if any question matches
 * our hostname or service. Sets `*unicast` when the reply should go directly to
 * the sender instead of 224.0.0.251:5353. Returns 0 when nothing matches. */
static size_t mdns_build_reply(const uint8_t *req, size_t req_len,
                               const mdns_mini_cfg_t *cfg, uint32_t ip_be,
                               bool legacy_unicast,
                               uint8_t *rsp, size_t rsp_cap, bool *unicast)
{
    if (req_len < 12 || ip_be == 0) {
        return 0;
    }
    const uint16_t id      = mdns_rd16(req);
    const uint16_t flags   = mdns_rd16(req + 2);
    const uint16_t qdcount = mdns_rd16(req + 4);
    if ((flags & 0xF800u) != 0 || qdcount == 0) {
        return 0;   /* must be a standard query (QR=0, OPCODE=0) */
    }

    mdns_names_t nm;
    if (!mdns_prepare_names(cfg, &nm)) {
        return 0;
    }

    unsigned want   = 0;
    bool     all_qu = true;
    size_t   off    = 12;
    uint16_t max_q  = qdcount < 16 ? qdcount : 16;

    for (uint16_t i = 0; i < max_q; i++) {
        uint8_t qname[MDNS_MAX_NAME];
        size_t  next = 0;
        if (!mdns_decode_name(req, req_len, off, qname, sizeof(qname), &next) || next + 4 > req_len) {
            break;
        }
        const uint16_t qtype  = mdns_rd16(req + next);
        const uint16_t qclass = mdns_rd16(req + next + 2);
        const bool     qu     = (qclass & 0x8000u) != 0;
        const uint16_t cls    = (uint16_t)(qclass & 0x7FFFu);
        off                   = next + 4;

        if (cls != MDNS_CLASS_IN && cls != MDNS_CLASS_ANY) {
            continue;
        }

        unsigned matched = 0;
        if (mdns_wire_eq(qname, nm.host)) {
            if (qtype == MDNS_TYPE_A || qtype == MDNS_TYPE_ANY) {
                matched |= MDNS_WANT_A;
            }
        } else if (nm.have_svc && mdns_wire_eq(qname, nm.svc)) {
            if (qtype == MDNS_TYPE_PTR || qtype == MDNS_TYPE_ANY) {
                matched |= MDNS_WANT_PTR | MDNS_WANT_SRV | MDNS_WANT_TXT | MDNS_WANT_A;
            }
        } else if (nm.have_svc && mdns_wire_eq(qname, nm.inst)) {
            if (qtype == MDNS_TYPE_SRV || qtype == MDNS_TYPE_ANY) {
                matched |= MDNS_WANT_SRV | MDNS_WANT_A;
            }
            if (qtype == MDNS_TYPE_TXT || qtype == MDNS_TYPE_ANY) {
                matched |= MDNS_WANT_TXT;
            }
        } else if (nm.have_svc && mdns_wire_eq(qname, MDNS_ENUM_WIRE)) {
            if (qtype == MDNS_TYPE_PTR || qtype == MDNS_TYPE_ANY) {
                matched |= MDNS_WANT_ENUM;
            }
        }

        if (matched) {
            want |= matched;
            if (!qu) {
                all_qu = false;
            }
        }
    }

    if (!want) {
        return 0;
    }
    if (unicast) {
        *unicast = legacy_unicast || all_qu;
    }
    return mdns_build_packet_from(&nm, cfg->port, ip_be, want, legacy_unicast ? id : 0,
                                  !legacy_unicast, legacy_unicast ? MDNS_LEGACY_TTL : MDNS_TTL,
                                  rsp, rsp_cap);
}

static size_t mdns_build_announce(const mdns_mini_cfg_t *cfg, uint32_t ip_be,
                                  uint8_t *rsp, size_t rsp_cap)
{
    mdns_names_t nm;
    if (!mdns_prepare_names(cfg, &nm)) {
        return 0;
    }
    unsigned want = MDNS_WANT_A;
    if (nm.have_svc) {
        want |= MDNS_WANT_PTR | MDNS_WANT_SRV | MDNS_WANT_TXT;
    }
    return mdns_build_packet_from(&nm, cfg->port, ip_be, want, 0, true, MDNS_TTL, rsp, rsp_cap);
}
/* >>> end host-test region: mdns-mini <<< */

static mdns_mini_cfg_t s_cfg;
static portMUX_TYPE    s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t    s_task;

static uint32_t current_sta_ip(void)
{
    esp_netif_ip_info_t info = { 0 };
    esp_netif_t        *sta  = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta || esp_netif_get_ip_info(sta, &info) != ESP_OK) {
        return 0;
    }
    return info.ip.addr;
}

static void join_multicast(int sock, uint32_t ip_be)
{
    struct in_addr if_addr = { .s_addr = ip_be };
    struct ip_mreq mreq    = {
        .imr_multiaddr.s_addr = htonl(MDNS_MCAST_ADDR),
        .imr_interface.s_addr = ip_be,
    };
    setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &if_addr, sizeof(if_addr));
}

static void mdns_task(void *arg)
{
    (void)arg;
    static uint8_t req[MDNS_MAX_PKT];
    static uint8_t rsp[MDNS_MAX_PKT];

    /* Nothing to say before the name and the service are set: the first packet
     * is an announcement of both. */
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Cannot create mDNS socket (errno %d)", errno);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    int     one  = 1;
    uint8_t ttl  = 255;
    uint8_t loop = 0;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    struct sockaddr_in bind_addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(MDNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "Cannot bind UDP/5353 (errno %d)", errno);
        close(sock);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in mcast_dst = {
        .sin_family      = AF_INET,
        .sin_port        = htons(MDNS_PORT),
        .sin_addr.s_addr = htonl(MDNS_MCAST_ADDR),
    };

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint32_t   joined_ip = 0;
    int        announces = 0;
    TickType_t announced = 0;

    for (;;) {
        uint32_t ip = current_sta_ip();
        if (ip && ip != joined_ip) {
            join_multicast(sock, ip);
            joined_ip = ip;
            announces = 2;
        }
        /* Twice, in case one is lost, and a second apart (RFC 6762, 8.3): any
         * packet heard comes round here sooner than that. */
        if (ip && (announces == 2 || (announces == 1 && xTaskGetTickCount() - announced >= pdMS_TO_TICKS(1000)))) {
            mdns_mini_cfg_t cfg;
            portENTER_CRITICAL(&s_cfg_mux);
            cfg = s_cfg;
            portEXIT_CRITICAL(&s_cfg_mux);
            size_t n = mdns_build_announce(&cfg, ip, rsp, sizeof(rsp));
            if (n > 0) {
                sendto(sock, rsp, n, 0, (struct sockaddr *)&mcast_dst, sizeof(mcast_dst));
            }
            announced = xTaskGetTickCount();
            announces--;
        }

        struct sockaddr_in from;
        socklen_t          from_len = sizeof(from);
        int                len      = recvfrom(sock, req, sizeof(req), 0, (struct sockaddr *)&from, &from_len);
        if (len <= 0) {
            continue;
        }
        ip = current_sta_ip();
        if (!ip) {
            continue;
        }
        mdns_mini_cfg_t cfg;
        portENTER_CRITICAL(&s_cfg_mux);
        cfg = s_cfg;
        portEXIT_CRITICAL(&s_cfg_mux);

        bool   unicast = false;
        bool   legacy  = ntohs(from.sin_port) != MDNS_PORT;
        size_t n       = mdns_build_reply(req, (size_t)len, &cfg, ip, legacy, rsp, sizeof(rsp), &unicast);
        if (n > 0) {
            const struct sockaddr *dst     = unicast ? (struct sockaddr *)&from : (struct sockaddr *)&mcast_dst;
            const socklen_t        dst_len = unicast ? from_len : (socklen_t)sizeof(mcast_dst);
            sendto(sock, rsp, n, 0, dst, dst_len);
        }
    }
}

esp_err_t mdns_init(void)
{
    if (s_task) {
        return ESP_OK;
    }
    if (xTaskCreate(mdns_task, "mdns_mini", 4096, NULL, 4, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t mdns_hostname_set(const char *hostname)
{
    if (!hostname || !hostname[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_cfg_mux);
    strlcpy(s_cfg.hostname, hostname, sizeof(s_cfg.hostname));
    portEXIT_CRITICAL(&s_cfg_mux);
    return ESP_OK;
}

esp_err_t mdns_instance_name_set(const char *instance_name)
{
    if (!instance_name) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_cfg_mux);
    strlcpy(s_cfg.instance, instance_name, sizeof(s_cfg.instance));
    portEXIT_CRITICAL(&s_cfg_mux);
    return ESP_OK;
}

/* The last step of setting up: the task starts answering and announcing. */
esp_err_t mdns_service_add(const char *instance_name, const char *service_type,
                           const char *proto, uint16_t port,
                           mdns_txt_item_t txt[], size_t num_items)
{
    (void)txt;
    (void)num_items;
    if (!service_type || !proto || !port) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_cfg_mux);
    if (instance_name && instance_name[0]) {
        strlcpy(s_cfg.instance, instance_name, sizeof(s_cfg.instance));
    }
    strlcpy(s_cfg.service, service_type, sizeof(s_cfg.service));
    strlcpy(s_cfg.proto, proto, sizeof(s_cfg.proto));
    s_cfg.port = port;
    portEXIT_CRITICAL(&s_cfg_mux);
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
    return ESP_OK;
}
