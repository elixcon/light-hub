/* See thread_mgr.h. */
#include "thread_mgr.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"

/* >>> host-test region: thread-dnssd <<< */
/* Matches an OpenThread DNS-SD Server query name against light-hub's own
 * Matter operational service (`<CFID>-<NODEID>._matter._tcp.<domain>`) or host
 * (`light-hub.<domain>`). Pure C, so test/test_thread_dnssd.c can exercise it. */
typedef enum {
    THREAD_DNSSD_NONE = 0,
    THREAD_DNSSD_SERVICE_INSTANCE,
    THREAD_DNSSD_SERVICE_BROWSE,
    THREAD_DNSSD_HOST,
} thread_dnssd_match_t;

static bool td_eq_ci(const char *a, const char *b, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

/* Extracts the domain suffix after `_matter._tcp.` or `light-hub.` (always
 * includes trailing dot if present in `full_name`). */
static thread_dnssd_match_t thread_dnssd_classify(const char *full_name, const char *own_inst,
                                                  const char **domain_out)
{
    if (domain_out) {
        *domain_out = NULL;
    }
    if (!full_name || !full_name[0] || !own_inst || !own_inst[0]) {
        return THREAD_DNSSD_NONE;
    }

    static const char kHostPrefix[] = "light-hub.";
    const size_t      host_len      = sizeof(kHostPrefix) - 1u;
    const size_t      name_len      = strlen(full_name);
    if (name_len > host_len && td_eq_ci(full_name, kHostPrefix, host_len)) {
        if (domain_out) {
            *domain_out = full_name + host_len;
        }
        return THREAD_DNSSD_HOST;
    }

    static const char kSvcType[] = "_matter._tcp.";
    const size_t      svc_len    = sizeof(kSvcType) - 1u;
    if (name_len > svc_len && td_eq_ci(full_name, kSvcType, svc_len)) {
        if (domain_out) {
            *domain_out = full_name + svc_len;
        }
        return THREAD_DNSSD_SERVICE_BROWSE;
    }

    const size_t inst_len = strlen(own_inst);
    if (name_len > inst_len + 1u + svc_len &&
        td_eq_ci(full_name, own_inst, inst_len) &&
        full_name[inst_len] == '.' &&
        td_eq_ci(full_name + inst_len + 1u, kSvcType, svc_len)) {
        if (domain_out) {
            *domain_out = full_name + inst_len + 1u + svc_len;
        }
        return THREAD_DNSSD_SERVICE_INSTANCE;
    }
    return THREAD_DNSSD_NONE;
}
/* >>> end host-test region: thread-dnssd <<< */

#if CONFIG_ZBC_THREAD

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_ieee802154_mux.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_openthread.h"
#include "esp_openthread_lock.h"
#include "esp_openthread_netif_glue.h"
#include "esp_openthread_types.h"
#include "esp_random.h"
#include "openthread/border_router.h"
#include "openthread/dataset.h"
#include "openthread/dataset_ftd.h"
#include "openthread/dnssd_server.h"
#include "openthread/instance.h"
#include "openthread/ip6.h"
#include "openthread/link.h"
#include "openthread/srp_server.h"
#include "openthread/thread.h"
#include "openthread/thread_ftd.h"

static const char *TAG = "thread_mgr";

static volatile bool    s_task_created    = false;
static volatile bool    s_active          = false;
static volatile uint8_t s_cached_role     = 0;
static volatile uint8_t s_cached_ch       = 0;
static volatile uint8_t s_pending_lock_ch = 0;
static uint8_t          s_target_ch       = 0;
static uint16_t         s_zb_pan_id       = 0;
static esp_netif_t     *s_ot_netif        = NULL;

static portMUX_TYPE     s_dnssd_mux       = portMUX_INITIALIZER_UNLOCKED;
static char             s_matter_inst[40];
static uint16_t         s_matter_port     = 5540;

static int ot_addr_rank(const otIp6Address *a);

static uint8_t collect_own_ot_addrs(otInstance *inst, otIp6Address out[THREAD_SRP_MAX_ADDRS])
{
    uint8_t count = 0;
    for (int want_rank = 3; want_rank >= 2 && count < THREAD_SRP_MAX_ADDRS; want_rank--) {
        for (const otNetifAddress *a = otIp6GetUnicastAddresses(inst);
             a != NULL && count < THREAD_SRP_MAX_ADDRS; a = a->mNext) {
            if (!a->mValid || a->mRloc) {
                continue;
            }
            if (ot_addr_rank(&a->mAddress) != want_rank) {
                continue;
            }
            bool dup = false;
            for (uint8_t i = 0; i < count; i++) {
                if (memcmp(out[i].mFields.m8, a->mAddress.mFields.m8, 16) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                out[count++] = a->mAddress;
            }
        }
    }
    if (count == 0) {
        const otIp6Address *mleid = otThreadGetMeshLocalEid(inst);
        if (mleid) {
            out[count++] = *mleid;
        }
    }
    return count;
}

static void dnssd_subscribe_cb(void *ctx, const char *full_name)
{
    (void)ctx;
    otInstance *inst = esp_openthread_get_instance();
    if (!inst || !full_name) {
        return;
    }

    char     own_inst[sizeof(s_matter_inst)];
    uint16_t port = 0;
    portENTER_CRITICAL(&s_dnssd_mux);
    memcpy(own_inst, s_matter_inst, sizeof(own_inst));
    port = s_matter_port;
    portEXIT_CRITICAL(&s_dnssd_mux);

    const char                *domain = NULL;
    const thread_dnssd_match_t match  = thread_dnssd_classify(full_name, own_inst, &domain);
    if (match == THREAD_DNSSD_NONE || !domain || !domain[0]) {
        return;
    }

    otIp6Address  addrs[THREAD_SRP_MAX_ADDRS];
    const uint8_t n_addrs = collect_own_ot_addrs(inst, addrs);
    if (n_addrs == 0) {
        ESP_LOGW(TAG, "Thread DNS-SD query '%s' matched (%d) but hub has no OT IPv6 address", full_name, (int)match);
        return;
    }
    ESP_LOGI(TAG, "Thread DNS-SD answering '%s' (%d, %u addrs, port %u)",
             full_name, (int)match, (unsigned)n_addrs, (unsigned)(port ? port : 5540));

    const size_t dom_len = strlen(domain);
    const char  *dot     = (dom_len > 0 && domain[dom_len - 1] == '.') ? "" : ".";
    char         host_fqdn[96];
    snprintf(host_fqdn, sizeof(host_fqdn), "light-hub.%s%s", domain, dot);

    if (match == THREAD_DNSSD_HOST) {
        otDnssdHostInfo hinfo;
        memset(&hinfo, 0, sizeof(hinfo));
        hinfo.mAddressNum = n_addrs;
        hinfo.mAddresses  = addrs;
        hinfo.mTtl        = 120;
        otDnssdQueryHandleDiscoveredHost(inst, full_name, &hinfo);
        return;
    }

    char svc_fqdn[128];
    snprintf(svc_fqdn, sizeof(svc_fqdn), "%s._matter._tcp.%s%s", own_inst, domain, dot);

    otDnssdServiceInstanceInfo sinfo;
    memset(&sinfo, 0, sizeof(sinfo));
    sinfo.mFullName   = svc_fqdn;
    sinfo.mHostName   = host_fqdn;
    sinfo.mAddressNum = n_addrs;
    sinfo.mAddresses  = addrs;
    sinfo.mPort       = port ? port : 5540;
    sinfo.mPriority   = 0;
    sinfo.mWeight     = 0;
    sinfo.mTxtLength  = 0;
    sinfo.mTxtData    = NULL;
    sinfo.mTtl        = 120;
    otDnssdQueryHandleDiscoveredServiceInstance(inst, full_name, &sinfo);
}

static void dnssd_unsubscribe_cb(void *ctx, const char *full_name)
{
    (void)ctx;
    (void)full_name;
}

static void ot_state_changed_cb(otChangedFlags flags, void *ctx)
{
    (void)ctx;
    otInstance *inst = esp_openthread_get_instance();
    if (!inst) {
        return;
    }
    if (flags & OT_CHANGED_THREAD_ROLE) {
        s_cached_role = (uint8_t)otThreadGetDeviceRole(inst);
    }
    if (flags & (OT_CHANGED_THREAD_CHANNEL | OT_CHANGED_ACTIVE_DATASET)) {
        const uint8_t ch = otLinkGetChannel(inst);
        s_cached_ch = ch;
        const uint8_t want = s_pending_lock_ch;
        if (want != 0 && ch == want) {
            s_pending_lock_ch = 0;
            esp_ieee802154_mux_lock_channel(want);
            ESP_LOGI(TAG, "Thread arrived on channel %u; radio mux locked", (unsigned)want);
        }
    }
}

static uint16_t pick_distinct_pan(uint16_t candidate, uint16_t avoid_pan)
{
    uint16_t pan = candidate;
    while (pan == 0x0000 || pan == 0xFFFF || pan == avoid_pan) {
        pan = (uint16_t)(esp_random() & 0xFFFFu);
    }
    return pan;
}

static void configure_on_mesh_prefix(otInstance *inst, const otOperationalDataset *ds)
{
    /* Derive a deterministic ULA /64 on-mesh prefix fd<extPanId[0..4]>::/64 so
     * Matter-over-Thread devices obtain stable SLAAC addresses reachable from
     * light-hub's lwIP stack (and so the hub's own OT netif gets a ULA too). */
    otBorderRouterConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mPrefix.mLength = 64;
    cfg.mPrefix.mPrefix.mFields.m8[0] = 0xFD;
    memcpy(&cfg.mPrefix.mPrefix.mFields.m8[1], ds->mExtendedPanId.m8, 5);
    cfg.mPrefix.mPrefix.mFields.m8[6] = 0x00;
    cfg.mPrefix.mPrefix.mFields.m8[7] = 0x01;
    cfg.mPreference = OT_ROUTE_PREFERENCE_MED;
    cfg.mPreferred  = true;
    cfg.mSlaac      = true;
    cfg.mOnMesh     = true;
    cfg.mStable     = true;

    otError err = otBorderRouterAddOnMeshPrefix(inst, &cfg);
    if (err != OT_ERROR_NONE && err != OT_ERROR_ALREADY) {
        ESP_LOGW(TAG, "otBorderRouterAddOnMeshPrefix failed: %d", (int)err);
    } else {
        otBorderRouterRegister(inst);
    }
}

static void ensure_dataset(otInstance *inst, uint8_t channel, uint16_t zb_pan_id)
{
    otOperationalDataset ds;
    otError err = otDatasetGetActive(inst, &ds);
    bool dirty = false;

    if (err != OT_ERROR_NONE) {
        memset(&ds, 0, sizeof(ds));
        if (otDatasetCreateNewNetwork(inst, &ds) != OT_ERROR_NONE) {
            ESP_LOGE(TAG, "otDatasetCreateNewNetwork failed");
            return;
        }
        static const char kNetName[] = "light-hub";
        memcpy(ds.mNetworkName.m8, kNetName, sizeof(kNetName));
        ds.mComponents.mIsNetworkNamePresent = true;
        dirty = true;
    }

    if (!ds.mComponents.mIsChannelPresent || ds.mChannel != channel) {
        ds.mChannel = channel;
        ds.mComponents.mIsChannelPresent = true;
        dirty = true;
    }
    if (!ds.mComponents.mIsPanIdPresent || ds.mPanId == zb_pan_id ||
        ds.mPanId == 0x0000 || ds.mPanId == 0xFFFF) {
        ds.mPanId = pick_distinct_pan(ds.mPanId, zb_pan_id);
        ds.mComponents.mIsPanIdPresent = true;
        dirty = true;
    }

    if (dirty) {
        ds.mActiveTimestamp.mSeconds++;
        ds.mComponents.mIsActiveTimestampPresent = true;
        err = otDatasetSetActive(inst, &ds);
        if (err != OT_ERROR_NONE) {
            ESP_LOGE(TAG, "otDatasetSetActive failed: %d", (int)err);
        }
    }

    configure_on_mesh_prefix(inst, &ds);
}

static void ot_task_main(void *arg)
{
    (void)arg;

    esp_openthread_platform_config_t config = {
        .radio_config = {
            .radio_mode = RADIO_MODE_NATIVE,
        },
        .host_config = {
            .host_connection_mode = HOST_CONNECTION_MODE_NONE,
        },
        .port_config = {
            .storage_partition_name = "nvs",
            .netif_queue_size       = 10,
            .task_queue_size        = 10,
        },
    };

    /* Note: in ESP-IDF v6, esp_openthread_init() -> esp_openthread_platform_init()
     * initializes the OpenThread lock itself; calling esp_openthread_lock_init()
     * beforehand would make esp_openthread_init() fail with ESP_ERR_INVALID_STATE. */
    esp_err_t ot_err = esp_openthread_init(&config);
    if (ot_err != ESP_OK) {
        ESP_LOGE(TAG, "esp_openthread_init failed: %s", esp_err_to_name(ot_err));
        esp_ieee802154_mux_unlock_channel();
        s_task_created = false;
        vTaskDelete(NULL);
        return;
    }

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_OPENTHREAD();
    s_ot_netif = esp_netif_new(&netif_cfg);
    if (s_ot_netif) {
        void *glue = esp_openthread_netif_glue_init(&config);
        if (glue) {
            esp_netif_attach(s_ot_netif, glue);
        }
    }

    esp_openthread_lock_acquire(portMAX_DELAY);
    otInstance *inst = esp_openthread_get_instance();
    if (inst) {
        ensure_dataset(inst, s_target_ch, s_zb_pan_id);
        (void)otSetStateChangedCallback(inst, ot_state_changed_cb, NULL);
        otSrpServerSetAddressMode(inst, OT_SRP_SERVER_ADDRESS_MODE_UNICAST);
        otSrpServerSetEnabled(inst, true);
        otDnssdQuerySetCallbacks(inst, dnssd_subscribe_cb, dnssd_unsubscribe_cb, NULL);
        otIp6SetEnabled(inst, true);
        otThreadSetEnabled(inst, true);
        s_cached_ch   = otLinkGetChannel(inst);
        s_cached_role = (uint8_t)otThreadGetDeviceRole(inst);
        s_active      = true;
    }
    esp_openthread_lock_release();

    ESP_LOGI(TAG, "OpenThread FTD running on ch %u", (unsigned)s_target_ch);
    esp_openthread_launch_mainloop();

    s_active       = false;
    s_cached_role  = 0;
    s_task_created = false;
    esp_openthread_netif_glue_deinit();
    esp_openthread_deinit();
    vTaskDelete(NULL);
}

esp_err_t thread_mgr_start(uint8_t channel, uint16_t zb_pan_id)
{
    if (s_task_created) {
        return ESP_OK;
    }
    if (channel < 11 || channel > 26) {
        return ESP_ERR_INVALID_ARG;
    }

    s_target_ch       = channel;
    s_zb_pan_id       = zb_pan_id;
    s_pending_lock_ch = 0;
    esp_ieee802154_mux_lock_channel(channel);

    s_task_created = true;
    BaseType_t ok = xTaskCreate(ot_task_main, "ot_main",
                                CONFIG_OPENTHREAD_TASK_SIZE, NULL, 5, NULL);
    if (ok != pdPASS) {
        s_task_created = false;
        esp_ieee802154_mux_unlock_channel();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void thread_mgr_stop(void)
{
    if (!s_task_created && !s_active) {
        return;
    }
    s_active          = false;
    s_cached_role     = 0;
    s_pending_lock_ch = 0;
    if (esp_openthread_lock_acquire(pdMS_TO_TICKS(500))) {
        otInstance *inst = esp_openthread_get_instance();
        if (inst) {
            otThreadSetEnabled(inst, false);
            otIp6SetEnabled(inst, false);
            otSrpServerSetEnabled(inst, false);
        }
        esp_openthread_lock_release();
    }
    /* Release the OpenThread client slot in the radio mux so rx_when_idle and
     * 802.15.4 RX shut down cleanly once Zigbee stops (e.g. fallback SoftAP). */
    (void)esp_ieee802154_mux_disable(ESP_IEEE802154_MUX_OT);
    esp_ieee802154_mux_unlock_channel();
}

bool thread_mgr_is_started(void)
{
    return s_active;
}

bool thread_mgr_is_attached(void)
{
    return s_active && s_cached_role >= (uint8_t)OT_DEVICE_ROLE_CHILD;
}

void thread_mgr_get_status(thread_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_active) {
        return;
    }

    if (!esp_openthread_lock_acquire(pdMS_TO_TICKS(100))) {
        return;
    }
    otInstance *inst = esp_openthread_get_instance();
    if (inst && s_active) {
        otOperationalDataset ds;
        out->running = true;
        out->role    = (uint8_t)otThreadGetDeviceRole(inst);
        if (otDatasetGetActive(inst, &ds) == OT_ERROR_NONE) {
            out->channel = ds.mChannel;
            out->pan_id  = ds.mPanId;
            memcpy(out->ext_pan_id, ds.mExtendedPanId.m8, sizeof(out->ext_pan_id));
            strlcpy(out->network_name, ds.mNetworkName.m8, sizeof(out->network_name));
        }

        uint8_t children = 0;
        otChildInfo cinfo;
        for (uint16_t i = 0; i < otThreadGetMaxAllowedChildren(inst); i++) {
            if (otThreadGetChildInfoByIndex(inst, i, &cinfo) == OT_ERROR_NONE) {
                children++;
            }
        }
        out->child_count = children;

        uint8_t hosts = 0;
        const otSrpServerHost *h = NULL;
        while ((h = otSrpServerGetNextHost(inst, h)) != NULL) {
            if (!otSrpServerHostIsDeleted(h)) {
                hosts++;
            }
        }
        out->srp_hosts = hosts;
    }
    esp_openthread_lock_release();
}

esp_err_t thread_mgr_get_dataset_tlvs(uint8_t *buf, size_t *len_inout)
{
    if (!s_active || !buf || !len_inout) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_openthread_lock_acquire(pdMS_TO_TICKS(200))) {
        return ESP_ERR_TIMEOUT;
    }
    otOperationalDatasetTlvs tlvs;
    otError err = otDatasetGetActiveTlvs(esp_openthread_get_instance(), &tlvs);
    esp_openthread_lock_release();

    if (err != OT_ERROR_NONE) {
        return ESP_FAIL;
    }
    if (*len_inout < tlvs.mLength) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(buf, tlvs.mTlvs, tlvs.mLength);
    *len_inout = tlvs.mLength;
    return ESP_OK;
}

/* >>> host-test region: thread-move <<< */
/* The timestamps for a channel move. When its delay ends, OpenThread takes a
 * Pending Dataset only if its active timestamp is newer than the one in use, and
 * drops it without a word otherwise. A move asked for while another is still
 * pending therefore counts on from that one: counted from the Active Dataset
 * alone, both had the same timestamp, the second was dropped, and Thread stayed
 * on the first move's channel. */
static void move_timestamps(uint64_t active, bool pending, uint64_t pend_active, uint64_t pend_ts,
                            uint64_t *out_active, uint64_t *out_pending)
{
    *out_active  = (pending && pend_active > active ? pend_active : active) + 1;
    *out_pending = (pending && pend_ts > active ? pend_ts : active) + 1;
}

/* The channel the radio mux allows beside the target while a move is under way:
 * the one Zigbee is on. In a second move that is the first one's target, which
 * Thread, up to 30 s behind, may not have reached; allowed only Thread's, the
 * radio stayed there, and Zigbee was deaf until its own change came - the
 * announcement of the move to the lamps included. Thread's is then the channel
 * the mux is still locked to, which it allows anyway. */
static uint8_t move_old_channel(uint8_t thread_ch, uint8_t zb_ch, uint8_t new_ch)
{
    return zb_ch != 0 && zb_ch != new_ch ? zb_ch : thread_ch;
}
/* >>> end host-test region: thread-move <<< */

esp_err_t thread_mgr_migrate_channel(uint8_t new_ch, uint32_t delay_ms)
{
    if (!s_active || new_ch < 11 || new_ch > 26) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_openthread_lock_acquire(pdMS_TO_TICKS(500))) {
        return ESP_ERR_TIMEOUT;
    }
    otInstance *inst = esp_openthread_get_instance();
    otOperationalDataset ds;
    otError err = otDatasetGetActive(inst, &ds);
    if (err == OT_ERROR_NONE) {
        uint8_t old_ch = ds.mChannel;
        otOperationalDataset cur_pend;
        const bool pending = otDatasetGetPending(inst, &cur_pend) == OT_ERROR_NONE &&
                             cur_pend.mComponents.mIsPendingTimestampPresent &&
                             cur_pend.mComponents.mIsActiveTimestampPresent;
        uint64_t next_active, next_pend;
        move_timestamps(ds.mActiveTimestamp.mSeconds, pending,
                        pending ? cur_pend.mActiveTimestamp.mSeconds : 0,
                        pending ? cur_pend.mPendingTimestamp.mSeconds : 0, &next_active, &next_pend);
        /* An earlier move's target: Thread arriving there on the way must not
         * lock the radio to it. */
        s_pending_lock_ch = 0;
        esp_ieee802154_mux_set_transition_channel(
            move_old_channel(old_ch, esp_ieee802154_mux_get_channel(ESP_IEEE802154_MUX_ZB), new_ch), new_ch);
        ds.mChannel = new_ch;
        ds.mActiveTimestamp.mSeconds = next_active;
        ds.mComponents.mIsActiveTimestampPresent = true;
        ds.mPendingTimestamp.mSeconds = next_pend;
        ds.mPendingTimestamp.mTicks   = 0;
        ds.mPendingTimestamp.mAuthoritative = false;
        ds.mComponents.mIsPendingTimestampPresent = true;
        ds.mDelay = delay_ms;
        ds.mComponents.mIsDelayPresent = true;
        err = otDatasetSendMgmtPendingSet(inst, &ds, NULL, 0, NULL, NULL);
        if (err == OT_ERROR_NONE) {
            ESP_LOGI(TAG, "Scheduled Thread channel migration %u -> %u in %" PRIu32 " ms",
                     (unsigned)old_ch, (unsigned)new_ch, delay_ms);
        } else {
            ESP_LOGW(TAG, "otDatasetSendMgmtPendingSet failed: %d", (int)err);
        }
    }
    esp_openthread_lock_release();
    return err == OT_ERROR_NONE ? ESP_OK : ESP_FAIL;
}

static void confirm_channel(uint8_t zb_ch)
{
    if (zb_ch < 11 || zb_ch > 26) {
        return;
    }
    if (!s_active || s_cached_ch == zb_ch) {
        s_pending_lock_ch = 0;
        esp_ieee802154_mux_lock_channel(zb_ch);
        return;
    }
    /* OpenThread's Pending Dataset timer has not fired yet: keep the radio mux
     * transition window open until ot_state_changed_cb sees Thread land on zb_ch. */
    s_pending_lock_ch = zb_ch;
    if (esp_openthread_lock_acquire(pdMS_TO_TICKS(50))) {
        otInstance *inst = esp_openthread_get_instance();
        if (inst && otLinkGetChannel(inst) == zb_ch) {
            s_cached_ch       = zb_ch;
            s_pending_lock_ch = 0;
            esp_ieee802154_mux_lock_channel(zb_ch);
        }
        esp_openthread_lock_release();
    }
}

void thread_mgr_follow(uint8_t channel, uint16_t zb_pan_id)
{
    confirm_channel(channel);
    (void)thread_mgr_start(channel, zb_pan_id);   /* nothing to do once it runs */
}

static int ot_addr_rank(const otIp6Address *a)
{
    /* Link-local fe80:: lowest (1), RLOC/ALOC (iid 0000:00ff:fe00:xxxx) next (2),
     * mesh-local / ULA / GUA highest (3). */
    if (a->mFields.m8[0] == 0xFE && (a->mFields.m8[1] & 0xC0) == 0x80) {
        return 1;
    }
    if (a->mFields.m8[8] == 0x00 && a->mFields.m8[9] == 0x00 &&
        a->mFields.m8[10] == 0x00 && a->mFields.m8[11] == 0xFF &&
        a->mFields.m8[12] == 0xFE && a->mFields.m8[13] == 0x00) {
        return 2;
    }
    return 3;
}

esp_err_t thread_mgr_srp_resolve(const char *instance_name,
                                 uint8_t ip6_out[][16], size_t *addr_count_inout,
                                 uint16_t *port_out, void **lwip_netif_out,
                                 char *host_out, size_t host_cap,
                                 uint8_t *txt_out, size_t *txt_len_inout)
{
    if (!s_active || !instance_name || !instance_name[0]) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!esp_openthread_lock_acquire(pdMS_TO_TICKS(100))) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t res = ESP_ERR_NOT_FOUND;
    otInstance *inst = esp_openthread_get_instance();
    const otSrpServerHost *host = NULL;
    const size_t prefix_len = strlen(instance_name);

    while (inst && (host = otSrpServerGetNextHost(inst, host)) != NULL) {
        if (otSrpServerHostIsDeleted(host)) {
            continue;
        }
        const otSrpServerService *svc = NULL;
        while ((svc = otSrpServerHostGetNextService(host, svc)) != NULL) {
            if (otSrpServerServiceIsDeleted(svc)) {
                continue;
            }
            const char *full = otSrpServerServiceGetInstanceName(svc);
            if (!full || strncasecmp(full, instance_name, prefix_len) != 0 || full[prefix_len] != '.') {
                continue;
            }
            uint8_t addr_num = 0;
            const otIp6Address *addrs = otSrpServerHostGetAddresses(host, &addr_num);
            if (!addrs || addr_num == 0) {
                continue;
            }
            if (ip6_out && addr_count_inout && *addr_count_inout > 0) {
                const size_t max_addrs = *addr_count_inout;
                size_t out_n = 0;
                /* Copy highest-ranked addresses first (ULA/ML-EID before RLOC/LL). */
                for (int want_rank = 3; want_rank >= 1 && out_n < max_addrs; want_rank--) {
                    for (uint8_t i = 0; i < addr_num && out_n < max_addrs; i++) {
                        if (ot_addr_rank(&addrs[i]) == want_rank) {
                            memcpy(ip6_out[out_n++], addrs[i].mFields.m8, 16);
                        }
                    }
                }
                *addr_count_inout = out_n;
            }
            if (port_out) {
                *port_out = otSrpServerServiceGetPort(svc);
            }
            if (lwip_netif_out) {
                *lwip_netif_out = s_ot_netif ? esp_netif_get_netif_impl(s_ot_netif) : NULL;
            }
            if (host_out && host_cap > 0) {
                const char *hname = otSrpServerHostGetFullName(host);
                size_t hlen = 0;
                if (hname) {
                    const char *dot = strchr(hname, '.');
                    hlen = dot ? (size_t)(dot - hname) : strlen(hname);
                    if (hlen >= host_cap) {
                        hlen = host_cap - 1;
                    }
                    memcpy(host_out, hname, hlen);
                }
                host_out[hlen] = '\0';
            }
            if (txt_out && txt_len_inout) {
                uint16_t tlen = 0;
                const uint8_t *tdata = otSrpServerServiceGetTxtData(svc, &tlen);
                if (tdata && tlen > 0) {
                    size_t copy = tlen < *txt_len_inout ? tlen : *txt_len_inout;
                    memcpy(txt_out, tdata, copy);
                    *txt_len_inout = copy;
                } else {
                    *txt_len_inout = 0;
                }
            }
            res = ESP_OK;
            break;
        }
        if (res == ESP_OK) {
            break;
        }
    }

    esp_openthread_lock_release();
    return res;
}

void thread_mgr_set_matter_service(uint64_t compressed_fabric_id, uint64_t own_node_id, uint16_t port)
{
    char inst[sizeof(s_matter_inst)];
    if (compressed_fabric_id != 0 && own_node_id != 0) {
        snprintf(inst, sizeof(inst), "%016" PRIX64 "-%016" PRIX64, compressed_fabric_id, own_node_id);
    } else {
        inst[0] = '\0';
    }
    portENTER_CRITICAL(&s_dnssd_mux);
    memcpy(s_matter_inst, inst, sizeof(s_matter_inst));
    s_matter_port = port ? port : 5540;
    portEXIT_CRITICAL(&s_dnssd_mux);
    if (inst[0]) {
        ESP_LOGI(TAG, "Thread DNS-SD advertising hub Matter service %s (port %u)", inst, (unsigned)(port ? port : 5540));
    }
}

#else

#if CONFIG_IEEE802154_RADIO_MUX
#include "esp_ieee802154_mux.h"
#endif

esp_err_t thread_mgr_start(uint8_t channel, uint16_t zb_pan_id)
{
    (void)channel;
    (void)zb_pan_id;
    return ESP_ERR_NOT_SUPPORTED;
}

void thread_mgr_stop(void)
{
}

bool thread_mgr_is_started(void)
{
    return false;
}

bool thread_mgr_is_attached(void)
{
    return false;
}

void thread_mgr_get_status(thread_status_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
    }
}

esp_err_t thread_mgr_get_dataset_tlvs(uint8_t *buf, size_t *len_inout)
{
    (void)buf;
    (void)len_inout;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t thread_mgr_migrate_channel(uint8_t new_ch, uint32_t delay_ms)
{
    (void)new_ch;
    (void)delay_ms;
    return ESP_ERR_NOT_SUPPORTED;
}

void thread_mgr_follow(uint8_t channel, uint16_t zb_pan_id)
{
    (void)zb_pan_id;
#if CONFIG_IEEE802154_RADIO_MUX
    esp_ieee802154_mux_lock_channel(channel);
#else
    (void)channel;
#endif
}

esp_err_t thread_mgr_srp_resolve(const char *instance_name,
                                 uint8_t ip6_out[][16], size_t *addr_count_inout,
                                 uint16_t *port_out, void **lwip_netif_out,
                                 char *host_out, size_t host_cap,
                                 uint8_t *txt_out, size_t *txt_len_inout)
{
    (void)instance_name;
    (void)ip6_out;
    (void)addr_count_inout;
    (void)port_out;
    (void)lwip_netif_out;
    (void)host_out;
    (void)host_cap;
    (void)txt_out;
    (void)txt_len_inout;
    return ESP_ERR_NOT_FOUND;
}

void thread_mgr_set_matter_service(uint64_t compressed_fabric_id, uint64_t own_node_id, uint16_t port)
{
    (void)compressed_fabric_id;
    (void)own_node_id;
    (void)port;
}

#endif /* CONFIG_ZBC_THREAD */
