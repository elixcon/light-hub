/* Pairing a Matter device, and finding the lamps on it.
 *
 * On the network only, from a code another app gives out: somebody picks "Turn
 * on pairing mode" in Apple Home (multi-admin), and types the code into our page.
 * BLE stays off. The device is found over DNS-SD, then commissioned the way
 * CHIP's own DeviceCommissioner does it, on the Server's objects instead of a
 * controller stack's (see matter_fabric.cpp for why):
 *
 *   PASE (as initiator) -> ArmFailSafe -> CSRRequest -> AddTrustedRootCertificate
 *   -> AddNOC -> CASE on our fabric -> CommissioningComplete -> endpoint discovery
 *
 * Each step runs in the previous one's callback, on the CHIP thread. The one step
 * that blocks - the DNS-SD browse - runs in a task of its own: mdns_query_ptr
 * waits for answers, and the CHIP thread must never wait.
 *
 * Device attestation is not checked (a decision, not an omission): a lamp whose
 * certificate was not verified is paired, and shown as such.
 *
 * One pairing at a time; the page polls its progress from /api/matter. */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "mdns.h"

#include <app-common/zap-generated/cluster-objects.h>
#include <app/ConcreteAttributePath.h>
#include <app/InteractionModelEngine.h>
#include <app/ReadClient.h>
#include <app/server/Server.h>
#include <controller/InvokeInteraction.h>
#include <credentials/CHIPCert.h>
#include <lib/core/TLV.h>
#include <messaging/ReliableMessageProtocolConfig.h>
#include <platform/CHIPDeviceLayer.h>
#include <protocols/secure_channel/PASESession.h>
#include <setup_payload/ManualSetupPayloadParser.h>
#include <setup_payload/QRCodeSetupPayloadParser.h>

#include <esp_matter.h>

#include "device_db.h"
#include "heap_watch.h"
#include "matter_ble.h"
#include "matter_priv.h"
#include "mlight_db.h"
#include "mremote_db.h"
#include "sdkconfig.h"
#include "settings.h"
#include "thread_mgr.h"

#if CONFIG_ENABLE_CHIPOBLE && CONFIG_ENABLE_ESP32_BLE_CONTROLLER
#include <ble/Ble.h>
#include <lib/support/SetupDiscriminator.h>
#include <platform/internal/BLEManager.h>
#endif

static const char *TAG = "mpair";

using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;

/* >>> host-test region: mctl-disc <<< */
/* Which endpoints of a paired Matter device are lamps, and what each one can do:
 * a pure function of what the device's Descriptor, Color Control and (Bridged)
 * Basic Information clusters said, so test/test_mctl_disc.c can drive it. Plain C
 * inside a C++ file, as the `matter` region is. */

/* Device types that are a light, from the Matter device library. Plug-in units
 * count: a dimmable plug with a lamp in it is a lamp to everybody here. */
#define MCTL_DT_ON_OFF_LIGHT         0x0100u
#define MCTL_DT_DIMMABLE_LIGHT       0x0101u
#define MCTL_DT_ON_OFF_PLUG          0x010Au
#define MCTL_DT_DIMMABLE_PLUG        0x010Bu
#define MCTL_DT_COLOR_TEMP_LIGHT     0x010Cu
#define MCTL_DT_EXTENDED_COLOR_LIGHT 0x010Du
/* An endpoint that stands for a device behind a hub. */
#define MCTL_DT_BRIDGED_NODE         0x0013u
/* A Matter Generic Switch (e.g. IKEA BILRESA dual button or scroll wheel). */
#define MCTL_DT_GENERIC_SWITCH       0x000Fu

/* Color Control's FeatureMap. */
#define MCTL_CC_HUE_SAT (1u << 0)
#define MCTL_CC_XY      (1u << 3)
#define MCTL_CC_CT      (1u << 4)

#define MCTL_DISC_STR   33
#define MCTL_SW_LBL_STR 24

typedef struct {
    uint16_t ep;
    bool     light;           /* a light device type was listed */
    bool     sw;              /* Generic Switch device type (0x000F) was listed */
    bool     bridged;         /* ...on an endpoint standing for a device behind a hub */
    bool     onoff, level, color;   /* light server clusters */
    bool     has_switch;      /* Switch server cluster (0x003B) */
    uint32_t cc_features;     /* Color Control FeatureMap, 0 until read */
    uint16_t ct_min, ct_max;  /* ColorTempPhysicalMin/MaxMireds, 0 until read */
    uint32_t sw_features;     /* Switch cluster FeatureMap */
    uint8_t  sw_positions;    /* Switch NumberOfPositions */
    uint8_t  sw_multi_max;    /* Switch MultiPressMax */
    char     sw_label[MCTL_SW_LBL_STR]; /* FixedLabel if advertised */
    /* Bridged Device Basic Information: what a hub says about the lamp. */
    char     label[MCTL_DISC_STR];
    char     vendor[MCTL_DISC_STR];
    char     product[MCTL_DISC_STR];
    uint16_t vendor_id, product_id;
} mctl_disc_ep_t;

/* Basic Information on endpoint 0: what the device says about itself. */
typedef struct {
    char     label[MCTL_DISC_STR];
    char     vendor[MCTL_DISC_STR];
    char     product[MCTL_DISC_STR];
    uint16_t vendor_id, product_id;
    bool     is_icd;          /* ICDManagement (0x0046) in endpoint 0 ServerList */
} mctl_disc_node_t;

static bool mctl_disc_light_type(uint32_t type)
{
    switch (type) {
    case MCTL_DT_ON_OFF_LIGHT:
    case MCTL_DT_DIMMABLE_LIGHT:
    case MCTL_DT_ON_OFF_PLUG:
    case MCTL_DT_DIMMABLE_PLUG:
    case MCTL_DT_COLOR_TEMP_LIGHT:
    case MCTL_DT_EXTENDED_COLOR_LIGHT:
        return true;
    default:
        return false;
    }
}

static bool mctl_disc_switch_type(uint32_t type)
{
    return type == MCTL_DT_GENERIC_SWITCH;
}

/* A lamp is an endpoint that says it is a light and can be switched. A device
 * type alone is not enough: an endpoint that lists one without an On/Off server
 * has nothing to send a command to. */
static bool mctl_disc_is_lamp(const mctl_disc_ep_t *e)
{
    return e->light && e->onoff;
}

/* A switch endpoint must advertise Generic Switch and host Switch (0x003B). */
static bool mctl_disc_is_switch(const mctl_disc_ep_t *e)
{
    return e->sw && e->has_switch;
}

/* What a lamp can do, in the feature bits every other light here carries. Colour
 * comes from Color Control's FeatureMap, never from the device type: an Extended
 * Color Light may lack colour temperature, and the page must not offer what the
 * lamp would refuse. */
static uint16_t mctl_disc_features(const mctl_disc_ep_t *e)
{
    uint16_t f = ZBC_FEAT_ONOFF;
    if (e->level) {
        f |= ZBC_FEAT_LEVEL;
    }
    if (e->color) {
        if (e->cc_features & MCTL_CC_HUE_SAT) {
            f |= ZBC_FEAT_COLOR_HS;
        }
        if (e->cc_features & MCTL_CC_XY) {
            f |= ZBC_FEAT_COLOR_XY;
        }
        if (e->cc_features & MCTL_CC_CT) {
            f |= ZBC_FEAT_COLOR_TEMP;
        }
    }
    return f;
}

/* Copies a name without splitting a UTF-8 character at the cut. */
static void mctl_disc_copy(char *out, size_t cap, const char *in)
{
    size_t n = strlen(in);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)in[n] & 0xC0) == 0x80) {
            n--;              /* back off to the start of the cut character */
        }
    }
    memcpy(out, in, n);
    out[n] = '\0';
}

/* What the lamp is called here to begin with. Behind a hub, what the hub calls it
 * - "Kitchen ceiling", which somebody typed into the hub's app - and failing that
 * its product. On a device of its own, the name the device carries, or its
 * product, numbered when the device has more than one lamp (a dual plug). */
static void mctl_disc_name(const mctl_disc_ep_t *e, const mctl_disc_node_t *n, int lamps_on_node,
                           char *out, size_t cap)
{
    const char *base;
    if (e->bridged) {
        base = e->label[0] ? e->label : (e->product[0] ? e->product : n->product);
    } else {
        base = n->label[0] ? n->label : n->product;
    }
    if (!base[0]) {
        base = "Matter lamp";
    }
    /* A name a person gave the lamp in the hub's app is used as it is. */
    if (base == e->label) {
        mctl_disc_copy(out, cap, base);
        return;
    }
    if (lamps_on_node > 1) {
        char tmp[MCTL_DISC_STR + 8];
        snprintf(tmp, sizeof(tmp), "%s %u", base, (unsigned)e->ep);
        mctl_disc_copy(out, cap, tmp);
        return;
    }
    mctl_disc_copy(out, cap, base);
}

/* Maker and model: the lamp's own behind a hub, where the hub says them, and the
 * device's otherwise - a Hue Bridge is not the lamp. */
static void mctl_disc_identity(const mctl_disc_ep_t *e, const mctl_disc_node_t *n, const char **vendor,
                               const char **product, uint16_t *vendor_id, uint16_t *product_id)
{
    const bool own = e->bridged && (e->vendor[0] || e->product[0]);
    *vendor     = own && e->vendor[0] ? e->vendor : n->vendor;
    *product    = own && e->product[0] ? e->product : n->product;
    *vendor_id  = e->bridged && e->vendor_id ? e->vendor_id : n->vendor_id;
    *product_id = e->bridged && e->product_id ? e->product_id : n->product_id;
}
static void mctl_disc_remote_name(const mctl_disc_node_t *n, char *out, size_t cap)
{
    const char *base = n->label[0] ? n->label : n->product;
    if (!base[0]) {
        base = "Matter remote";
    }
    mctl_disc_copy(out, cap, base);
}
/* >>> end host-test region: mctl-disc <<< */

namespace {

/* ------------------------------------------------------------ progress */

enum step_t : uint8_t {
    ST_IDLE = 0,
    ST_FIND,        /* DNS-SD browse for the device in pairing mode */
    ST_BLE,         /* on-demand BLE scan & connect (factory-new Thread devices) */
    ST_PASE,
    ST_ARM,         /* ArmFailSafe */
    ST_CSR,
    ST_ROOT,        /* AddTrustedRootCertificate */
    ST_NOC,         /* AddNOC */
    ST_THREAD,      /* AddOrUpdateThreadNetwork + ConnectNetwork */
    ST_CASE,
    ST_COMPLETE,    /* CommissioningComplete */
    ST_READ,        /* endpoint discovery */
    ST_DONE,
    ST_FAILED,
};

const char *const STEP_NAMES[] = { "idle", "find", "ble", "pase", "arm", "csr", "root", "noc",
                                   "thread", "case", "complete", "read", "done", "failed" };
static_assert(sizeof(STEP_NAMES) / sizeof(STEP_NAMES[0]) == MCTL_PAIR_STEPS, "a step without a name");

/* How long a pairing may take, all steps together. BLE scan, PASE with a slow
 * PBKDF, Thread attachment and SRP registration can take up to two minutes. */
constexpr uint32_t kPairTimeoutS  = 150;
/* The device's fail-safe. Long enough for every step after PASE, including
 * Thread network attachment; should the box die halfway, the device forgets
 * the half-done pairing by itself after this long. */
constexpr uint16_t kFailSafeS     = 120;
/* How long the browse keeps looking. Apple's pairing mode advertises within a
 * second or two; a Thread device's record comes through the border router's
 * advertising proxy, which can take longer. Manual codes always keep the full
 * 15 s DNS-SD browse (5 x 3 s) before falling back to BLE; only QR codes that
 * explicitly indicate BLE-only rendezvous shorten the initial DNS-SD probe. */
constexpr int      kFindAttempts       = 5;
constexpr uint32_t kFindWindowMs       = 3000;
constexpr int      kFindQrBleAttempts  = 2;
constexpr uint32_t kFindQrBleWindowMs  = 2500;
/* Wait window after ConnectNetwork for the Thread device to attach and
 * register its operational `_matter._tcp` record with our local SRP Server. */
constexpr int64_t  kSrpWaitMs          = 30000;
constexpr uint32_t kSrpPollMs          = 500;

portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* Shared with other tasks, under s_mux. */
struct {
    uint8_t  step;
    uint8_t  state;              /* mctl_pair_state_t */
    char     error[96];
    uint64_t node;
    uint8_t  lamps;
    uint8_t  remotes;
    int64_t  started_us;
    uint32_t gen;                /* bumps per pairing, so a late callback finds it gone */
    /* The code, and what the browse found. */
    uint32_t pin;
    bool     short_disc;
    uint16_t disc;
    bool     try_ble;
    bool     qr_ble_hint;
    bool     via_ble;
    bool     found;
    uint8_t  ext_pan_id[8];
    uint32_t heap_low[MCTL_PAIR_STEPS];
    uint8_t  addr[16];           /* IPv6, or IPv4-mapped */
    uint16_t port;
    void    *netif;              /* lwIP netif of the answer, for a link-local address */
} s_p;

/* CHIP thread only. */
PASESession  *s_pase;
SessionHolder s_pase_session;
SessionHolder s_case_session;
int64_t       s_srp_deadline_us;
/* CSRRequest's nonce is 32 bytes (Controller::kCSRNonceLength, in a header this
 * build does not otherwise pull in). */
uint8_t       s_nonce[32];
uint8_t       s_lamp_fabric;
/* The lamp's certificate, between the CSR step that makes it and the AddNOC that
 * sends it. Static rather than on the heap: one pairing at a time, 400 bytes. */
uint8_t       s_noc[Credentials::kMaxCHIPCertLength];
size_t        s_noc_len;
/* The key from the lamp's CSR, between the answer that carries it and the work
 * item that signs for it. */
Crypto::P256PublicKey s_lamp_key;

void case_connected(void *, Messaging::ExchangeManager &, const SessionHandle & session);
void case_failed(void *, const ScopedNodeId &, CHIP_ERROR err);
Callback::Callback<OnDeviceConnected>         s_on_case(case_connected, nullptr);
Callback::Callback<OnDeviceConnectionFailure> s_on_case_fail(case_failed, nullptr);

/* Caller holds s_mux. The step that is ending gets the heap's low so far. */
void note_heap_locked()
{
    if (s_p.step < MCTL_PAIR_STEPS) {
        s_p.heap_low[s_p.step] = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    }
}

void set_step(step_t st)
{
    portENTER_CRITICAL(&s_mux);
    note_heap_locked();
    s_p.step = st;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "Pairing: %s", STEP_NAMES[st]);
}

bool pairing_live(uint32_t gen)
{
    portENTER_CRITICAL(&s_mux);
    const bool live = s_p.gen == gen && s_p.state == MCTL_PAIR_RUNNING;
    portEXIT_CRITICAL(&s_mux);
    return live;
}

uint32_t current_gen()
{
    portENTER_CRITICAL(&s_mux);
    const uint32_t g = s_p.gen;
    portEXIT_CRITICAL(&s_mux);
    return g;
}

void timeout_cb(System::Layer *, void *);
void srp_poll_cb(System::Layer *, void *);

/* Releases everything the pairing holds. Deferred to its own event, never run
 * inside a PASE or invoke callback: the object calling us is still on the stack. */
void cleanup_work(intptr_t)
{
    if (s_pase) {
        Platform::Delete(s_pase);
        s_pase = nullptr;
    }
    if (s_pase_session) {
        /* A PASE session outliving its pairing is a door left open. */
        s_pase_session->AsSecureSession()->MarkForEviction();
        s_pase_session.Release();
    }
    s_case_session.Release();
    /* A CASE attempt still running would otherwise answer the next pairing. */
    s_on_case.Cancel();
    s_on_case_fail.Cancel();
    DeviceLayer::SystemLayer().CancelTimer(timeout_cb, nullptr);
    DeviceLayer::SystemLayer().CancelTimer(srp_poll_cb, nullptr);
    if (matter_ble_is_active()) {
        matter_ble_stop_async(nullptr, 0);
    }
}

void finish(mctl_pair_state_t state, const char *error)
{
    portENTER_CRITICAL(&s_mux);
    if (s_p.state != MCTL_PAIR_RUNNING) {
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    note_heap_locked();
    s_p.state = (uint8_t)state;
    s_p.step  = state == MCTL_PAIR_DONE ? ST_DONE : ST_FAILED;
    strlcpy(s_p.error, error ? error : "", sizeof(s_p.error));
    s_p.gen++;
    portEXIT_CRITICAL(&s_mux);
    heap_watch_mark("mpair_end", (uint32_t)state);
    if (state == MCTL_PAIR_DONE) {
        ESP_LOGI(TAG, "Pairing done");
    } else {
        ESP_LOGW(TAG, "Pairing failed: %s", error);
    }
    if (DeviceLayer::PlatformMgr().ScheduleWork(cleanup_work, 0) != CHIP_NO_ERROR) {
        ESP_LOGW(TAG, "Could not schedule the pairing's clean-up");
    }
}

void fail(const char *what, CHIP_ERROR err)
{
    char msg[96];
    snprintf(msg, sizeof(msg), "%s (%" CHIP_ERROR_FORMAT ")", what, err.Format());
    finish(MCTL_PAIR_FAILED, msg);
}

void timeout_cb(System::Layer *, void *)
{
    fail("the device stopped answering", CHIP_ERROR_TIMEOUT);
}

/* One command to the device, its answer handed to `ok` - unless the pairing has
 * ended meanwhile, in which case nobody is listening any more. */
template <typename Req, typename OnOk>
void invoke(const SessionHandle & session, const Req & req, const char *what, OnOk ok)
{
    const uint32_t gen = current_gen();
    CHIP_ERROR err = Controller::InvokeCommandRequest(
        &Server::GetInstance().GetExchangeManager(), session, kRootEndpointId, req,
        [gen, ok](const ConcreteCommandPath &, const StatusIB &, const typename Req::ResponseType & rsp) {
            if (pairing_live(gen)) {
                ok(rsp);
            }
        },
        [gen, what](CHIP_ERROR e) {
            if (pairing_live(gen)) {
                fail(what, e);
            }
        });
    if (err != CHIP_NO_ERROR) {
        fail(what, err);
    }
}

/* ------------------------------------------------ the commissioning steps */

void on_complete(const GeneralCommissioning::Commands::CommissioningCompleteResponse::DecodableType & rsp);
void on_discovered(NodeId node, CHIP_ERROR err, int lamps, int remotes);

/* Our name in the lamp's own list of who controls it - what Apple Home shows
 * under the lamp's connected services. A nicety: nothing waits for it. */
void send_label(const SessionHandle & session)
{
    char label[33];
    strlcpy(label, settings_name(), sizeof(label));
    OperationalCredentials::Commands::UpdateFabricLabel::Type req;
    req.label = CharSpan::fromCharString(label);
    CHIP_ERROR err = Controller::InvokeCommandRequest(
        &Server::GetInstance().GetExchangeManager(), session, kRootEndpointId, req,
        [](const ConcreteCommandPath &, const StatusIB &,
           const OperationalCredentials::Commands::NOCResponse::DecodableType &) {},
        [](CHIP_ERROR e) { ESP_LOGW(TAG, "The lamp did not take our label: %" CHIP_ERROR_FORMAT, e.Format()); });
    (void)err;
}

void case_connected(void *, Messaging::ExchangeManager &, const SessionHandle & session)
{
    if (!pairing_live(current_gen())) {
        return;
    }
    s_case_session.Grab(session);
    set_step(ST_COMPLETE);
    invoke(session, GeneralCommissioning::Commands::CommissioningComplete::Type(), "CommissioningComplete failed",
           on_complete);
}

void case_failed(void *, const ScopedNodeId &, CHIP_ERROR err)
{
    if (pairing_live(current_gen())) {
        fail("the device could not be reached on our fabric", err);
    }
}


void on_complete(const GeneralCommissioning::Commands::CommissioningCompleteResponse::DecodableType & rsp)
{
    if (rsp.errorCode != GeneralCommissioning::CommissioningErrorEnum::kOk) {
        char msg[64];
        snprintf(msg, sizeof(msg), "the device refused CommissioningComplete (%u)", (unsigned)rsp.errorCode);
        finish(MCTL_PAIR_FAILED, msg);
        return;
    }
    /* Paired: the device is ours now, whatever happens next. The PASE session
     * has done its job. */
    if (s_pase_session) {
        s_pase_session->AsSecureSession()->MarkForEviction();
        s_pase_session.Release();
    }
    NodeId node;
    portENTER_CRITICAL(&s_mux);
    node = s_p.node;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "Commissioned node 0x%016" PRIx64 "; its fabric index for us is %u", node, s_lamp_fabric);

    auto session = s_case_session.Get();
    if (!session.HasValue()) {
        finish(MCTL_PAIR_FAILED, "the session closed before the lamps were read");
        return;
    }
    send_label(session.Value());
    set_step(ST_READ);
    CHIP_ERROR err = mctl::discover_start(node, s_lamp_fabric, session.Value(), on_discovered);
    if (err != CHIP_NO_ERROR) {
        fail("could not read the device's endpoints", err);
    }
}

void start_case(NodeId node)
{
    set_step(ST_CASE);
    Server::GetInstance().GetCASESessionManager()->FindOrEstablishSession(ScopedNodeId(node, mctl::fabric_index()),
                                                                          &s_on_case, &s_on_case_fail);
}

void srp_poll_cb(System::Layer *, void *arg)
{
    const uint32_t gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    if (!pairing_live(gen)) {
        return;
    }

    NodeId node;
    portENTER_CRITICAL(&s_mux);
    node = s_p.node;
    portEXIT_CRITICAL(&s_mux);

    const FabricInfo *fi = Server::GetInstance().GetFabricTable().FindFabricWithIndex(mctl::fabric_index());
    bool srp_ready = false;
    if (fi) {
        char inst[40];
        snprintf(inst, sizeof(inst), "%016" PRIX64 "-%016" PRIX64,
                 fi->GetCompressedFabricId(), static_cast<uint64_t>(node));
        srp_ready = (thread_mgr_srp_resolve(inst, nullptr, nullptr, nullptr, nullptr,
                                            nullptr, 0, nullptr, nullptr) == ESP_OK);
    }

    if (srp_ready || esp_timer_get_time() >= s_srp_deadline_us) {
        ESP_LOGI(TAG, "Thread SRP %s for node 0x%016" PRIx64 "; starting CASE",
                 srp_ready ? "registered" : "wait elapsed", static_cast<uint64_t>(node));
        start_case(node);
        return;
    }

    DeviceLayer::SystemLayer().StartTimer(System::Clock::Milliseconds32(kSrpPollMs), srp_poll_cb, arg);
}

void after_ble_stopped(intptr_t arg)
{
    const uint32_t gen = static_cast<uint32_t>(arg);
    if (!pairing_live(gen)) {
        return;
    }
    set_step(ST_CASE);
    s_srp_deadline_us = esp_timer_get_time() + kSrpWaitMs * 1000LL;
    srp_poll_cb(nullptr, reinterpret_cast<void *>(static_cast<uintptr_t>(gen)));
}

void finish_ble_and_case(uint32_t gen)
{
    if (!pairing_live(gen)) {
        return;
    }
    if (s_pase_session) {
        s_pase_session->AsSecureSession()->MarkForEviction();
        s_pase_session.Release();
    }
    /* Tear down NimBLE asynchronously before CASE so 100% of the radio and
     * ~35 KB of BLE heap return to Thread + Zigbee + Wi-Fi. */
    matter_ble_stop_async(after_ble_stopped, static_cast<intptr_t>(gen));
}

void on_connect_net(const NetworkCommissioning::Commands::ConnectNetworkResponse::DecodableType & rsp)
{
    if (rsp.networkingStatus != NetworkCommissioning::NetworkCommissioningStatusEnum::kSuccess) {
        char msg[80];
        snprintf(msg, sizeof(msg), "the device could not join Thread (status %u)",
                 static_cast<unsigned>(rsp.networkingStatus));
        finish(MCTL_PAIR_FAILED, msg);
        return;
    }
    ESP_LOGI(TAG, "Device joined local Thread network; tearing down BLE before CASE");
    finish_ble_and_case(current_gen());
}

void on_add_thread_net(const NetworkCommissioning::Commands::NetworkConfigResponse::DecodableType & rsp)
{
    if (rsp.networkingStatus != NetworkCommissioning::NetworkCommissioningStatusEnum::kSuccess) {
        char msg[80];
        snprintf(msg, sizeof(msg), "the device refused Thread credentials (status %u)",
                 static_cast<unsigned>(rsp.networkingStatus));
        finish(MCTL_PAIR_FAILED, msg);
        return;
    }
    auto pase = s_pase_session.Get();
    if (!pase.HasValue()) {
        finish(MCTL_PAIR_FAILED, "the BLE pairing session closed before ConnectNetwork");
        return;
    }

    uint8_t ext_pan[8];
    portENTER_CRITICAL(&s_mux);
    memcpy(ext_pan, s_p.ext_pan_id, sizeof(ext_pan));
    portEXIT_CRITICAL(&s_mux);

    const uint32_t gen = current_gen();
    NetworkCommissioning::Commands::ConnectNetwork::Type req;
    req.networkID = ByteSpan(ext_pan, sizeof(ext_pan));
    req.breadcrumb.SetValue(3);

    /* Some single-radio Thread devices drop BLE immediately upon switching to
     * 802.15.4 for Thread attach; if ConnectNetwork gets a transport disconnect
     * rather than a cluster failure, still tear down BLE and poll SRP. */
    CHIP_ERROR err = Controller::InvokeCommandRequest(
        &Server::GetInstance().GetExchangeManager(), pase.Value(), kRootEndpointId, req,
        [gen](const ConcreteCommandPath &, const StatusIB &,
              const NetworkCommissioning::Commands::ConnectNetworkResponse::DecodableType & crsp) {
            if (pairing_live(gen)) {
                on_connect_net(crsp);
            }
        },
        [gen](CHIP_ERROR e) {
            if (!pairing_live(gen)) {
                return;
            }
            bool ble_drop = (e == CHIP_ERROR_TIMEOUT || e == CHIP_ERROR_CONNECTION_ABORTED);
#if CONFIG_ENABLE_CHIPOBLE && CONFIG_ENABLE_ESP32_BLE_CONTROLLER
            ble_drop = ble_drop || (e == BLE_ERROR_REMOTE_DEVICE_DISCONNECTED ||
                                    e == BLE_ERROR_CHIPOBLE_PROTOCOL_ABORT);
#endif
            if (ble_drop) {
                ESP_LOGW(TAG, "BLE closed during ConnectNetwork (%" CHIP_ERROR_FORMAT
                              "); checking local Thread SRP anyway", e.Format());
                finish_ble_and_case(gen);
            } else {
                fail("ConnectNetwork failed", e);
            }
        });
    if (err != CHIP_NO_ERROR) {
        fail("ConnectNetwork failed", err);
    }
}

void on_noc(const OperationalCredentials::Commands::NOCResponse::DecodableType & rsp)
{
    if (rsp.statusCode != OperationalCredentials::NodeOperationalCertStatusEnum::kOk) {
        char msg[80];
        snprintf(msg, sizeof(msg), "the device refused our certificate (status %u%s)", (unsigned)rsp.statusCode,
                 rsp.statusCode == OperationalCredentials::NodeOperationalCertStatusEnum::kTableFull
                     ? ": its fabric table is full" : "");
        finish(MCTL_PAIR_FAILED, msg);
        return;
    }
    s_lamp_fabric = rsp.fabricIndex.HasValue() ? rsp.fabricIndex.Value() : 0;
    NodeId node;
    bool   via_ble;
    portENTER_CRITICAL(&s_mux);
    node    = s_p.node;
    via_ble = s_p.via_ble;
    portEXIT_CRITICAL(&s_mux);

    if (!via_ble) {
        /* On-network device already has IP connectivity; go straight to CASE. */
        start_case(node);
        return;
    }

    auto pase = s_pase_session.Get();
    if (!pase.HasValue()) {
        finish(MCTL_PAIR_FAILED, "the BLE pairing session closed before Thread provisioning");
        return;
    }

    uint8_t ds_buf[254];
    size_t  ds_len = sizeof(ds_buf);
    thread_status_t ts;
    thread_mgr_get_status(&ts);
    if (!ts.running || thread_mgr_get_dataset_tlvs(ds_buf, &ds_len) != ESP_OK || ds_len == 0) {
        finish(MCTL_PAIR_FAILED, "the local Thread network is not ready");
        return;
    }

    portENTER_CRITICAL(&s_mux);
    memcpy(s_p.ext_pan_id, ts.ext_pan_id, sizeof(s_p.ext_pan_id));
    portEXIT_CRITICAL(&s_mux);

    set_step(ST_THREAD);
    NetworkCommissioning::Commands::AddOrUpdateThreadNetwork::Type req;
    req.operationalDataset = ByteSpan(ds_buf, ds_len);
    req.breadcrumb.SetValue(2);
    invoke(pase.Value(), req, "AddOrUpdateThreadNetwork failed", on_add_thread_net);
}

void on_root(const DataModel::NullObjectType &)
{
    auto pase = s_pase_session.Get();
    if (!pase.HasValue()) {
        finish(MCTL_PAIR_FAILED, "the pairing session closed");
        return;
    }
    /* The certificate issued at the CSR step, not a second one for the same key. */
    set_step(ST_NOC);
    OperationalCredentials::Commands::AddNOC::Type req;
    req.NOCValue         = ByteSpan(s_noc, s_noc_len);
    req.IPKValue         = mctl::fabric_ipk();
    /* We administer the lamp: its ACL gets an entry for our node. */
    req.caseAdminSubject = mctl::fabric_own_node();
    req.adminVendorId    = static_cast<VendorId>(mctl::fabric_vendor_id());
    invoke(pase.Value(), req, "AddNOC failed", on_noc);
}

void issue_work(intptr_t gen);

void on_csr(const OperationalCredentials::Commands::CSRResponse::DecodableType & rsp)
{
    /* NOCSRElements: a structure holding the CSR (tag 1) and our nonce (tag 2). */
    TLV::TLVReader reader;
    reader.Init(rsp.NOCSRElements);
    TLV::TLVType outer;
    ByteSpan     csr, nonce;
    CHIP_ERROR   err = reader.Next(TLV::kTLVType_Structure, TLV::AnonymousTag());
    if (err == CHIP_NO_ERROR) {
        err = reader.EnterContainer(outer);
    }
    while (err == CHIP_NO_ERROR && (err = reader.Next()) == CHIP_NO_ERROR) {
        if (reader.GetTag() == TLV::ContextTag(1)) {
            err = reader.Get(csr);
        } else if (reader.GetTag() == TLV::ContextTag(2)) {
            err = reader.Get(nonce);
        }
    }
    if (err == CHIP_END_OF_TLV) {
        err = CHIP_NO_ERROR;
    }
    if (err != CHIP_NO_ERROR || csr.empty()) {
        fail("the device's CSR did not parse", err != CHIP_NO_ERROR ? err : CHIP_ERROR_INVALID_TLV_ELEMENT);
        return;
    }
    if (!nonce.data_equal(ByteSpan(s_nonce))) {
        finish(MCTL_PAIR_FAILED, "the device's CSR answered another request");
        return;
    }
    err = Crypto::VerifyCertificateSigningRequest(csr.data(), csr.size(), s_lamp_key);
    if (err != CHIP_NO_ERROR) {
        fail("the device's CSR is not valid", err);
        return;
    }
    /* Signing is an ECDSA operation under an X.509 writer, a few KB of stack,
     * and this callback runs at the bottom of CHIP's receive path on the CHIP
     * task's 8 KB. It gets an event of its own. */
    if (DeviceLayer::PlatformMgr().ScheduleWork(issue_work, (intptr_t)current_gen()) != CHIP_NO_ERROR) {
        finish(MCTL_PAIR_FAILED, "the Matter task did not take the signing");
    }
}

/* Signs the lamp's certificate and sends our root: the step after the CSR. */
void issue_work(intptr_t gen)
{
    if (!pairing_live((uint32_t)gen)) {
        return;
    }
    const NodeId node = mctl::fabric_new_node_id();
    MutableByteSpan nocSpan(s_noc);
    CHIP_ERROR err = node == kUndefinedNodeId ? CHIP_ERROR_INTERNAL : mctl::fabric_issue_noc(s_lamp_key, node, nocSpan);
    if (err != CHIP_NO_ERROR) {
        fail("could not sign the device's certificate", err);
        return;
    }
    s_noc_len = nocSpan.size();
    portENTER_CRITICAL(&s_mux);
    s_p.node = node;
    portEXIT_CRITICAL(&s_mux);

    uint8_t         rcac[Credentials::kMaxCHIPCertLength];
    MutableByteSpan rcacSpan(rcac);
    err = mctl::fabric_root_cert(rcacSpan);
    auto pase = s_pase_session.Get();
    if (err != CHIP_NO_ERROR || !pase.HasValue()) {
        fail("our root certificate is missing", err != CHIP_NO_ERROR ? err : CHIP_ERROR_INCORRECT_STATE);
        return;
    }
    set_step(ST_ROOT);
    OperationalCredentials::Commands::AddTrustedRootCertificate::Type req;
    req.rootCACertificate = rcacSpan;
    /* The request is encoded before this returns, so the stack buffer may go. */
    invoke(pase.Value(), req, "AddTrustedRootCertificate failed", on_root);
}

void on_armed(const GeneralCommissioning::Commands::ArmFailSafeResponse::DecodableType & rsp)
{
    if (rsp.errorCode != GeneralCommissioning::CommissioningErrorEnum::kOk) {
        char msg[64];
        snprintf(msg, sizeof(msg), "the device would not arm its fail-safe (%u)", (unsigned)rsp.errorCode);
        finish(MCTL_PAIR_FAILED, msg);
        return;
    }
    auto pase = s_pase_session.Get();
    if (!pase.HasValue() || Crypto::DRBG_get_bytes(s_nonce, sizeof(s_nonce)) != CHIP_NO_ERROR) {
        finish(MCTL_PAIR_FAILED, "the pairing session closed");
        return;
    }
    set_step(ST_CSR);
    OperationalCredentials::Commands::CSRRequest::Type req;
    req.CSRNonce = ByteSpan(s_nonce);
    invoke(pase.Value(), req, "CSRRequest failed", on_csr);
}

class PaseDelegate : public SessionEstablishmentDelegate
{
public:
    void OnSessionEstablishmentError(CHIP_ERROR err) override
    {
        /* A wrong code shows up here, as a failed PAKE exchange. */
        fail("the device did not accept the code", err);
    }

    void OnSessionEstablished(const SessionHandle & session) override
    {
        if (!pairing_live(current_gen())) {
            return;
        }
        s_pase_session.Grab(session);
        set_step(ST_ARM);
        GeneralCommissioning::Commands::ArmFailSafe::Type req;
        req.expiryLengthSeconds = kFailSafeS;
        req.breadcrumb          = 1;
        invoke(session, req, "ArmFailSafe failed", on_armed);
    }
};

PaseDelegate s_pase_delegate;

/* Shared PASE startup for both UDP (on-network) and CHIPoBLE transports. */
void start_pase(const Transport::PeerAddress & peer, uint32_t pin)
{
    set_step(ST_PASE);

    SessionManager & sessions = Server::GetInstance().GetSecureSessionManager();
    auto session = sessions.CreateUnauthenticatedSession(peer, GetDefaultMRPConfig());
    if (!session.HasValue()) {
        fail("no session slot for the pairing", CHIP_ERROR_NO_MEMORY);
        return;
    }
    s_pase = Platform::New<PASESession>();
    if (!s_pase) {
        fail("no memory for the pairing", CHIP_ERROR_NO_MEMORY);
        return;
    }
    /* The three calls DeviceCommissioner::EstablishPASEConnection makes, on the
     * Server's objects. The exchange is made immediately before Pair, which takes
     * it over and frees it on failure. */
    Messaging::ExchangeContext * exch = Server::GetInstance().GetExchangeManager().NewContext(session.Value(), s_pase);
    if (!exch) {
        fail("no exchange for the pairing", CHIP_ERROR_NO_MEMORY);
        return;
    }
    CHIP_ERROR err = s_pase->Pair(sessions, pin, GetLocalMRPConfig(), exch, &s_pase_delegate);
    if (err != CHIP_NO_ERROR) {
        fail("PASE did not start", err);
    }
}

bool ensure_fabric_for_pairing()
{
    CHIP_ERROR err = mctl::fabric_ensure();
    if (err == CHIP_ERROR_BUSY) {
        finish(MCTL_PAIR_FAILED, "a controller is adding this box right now; try again in a minute");
        return false;
    }
    if (err == CHIP_ERROR_NO_MEMORY) {
        finish(MCTL_PAIR_FAILED, "this box has no Matter fabric slot left; remove a controller first");
        return false;
    }
    if (err != CHIP_NO_ERROR) {
        fail("could not make our fabric", err);
        return false;
    }
    return true;
}

/* On the CHIP thread, once the browse has found the device on the network. */
void pase_work(intptr_t gen)
{
    if (!pairing_live((uint32_t)gen) || !ensure_fabric_for_pairing()) {
        return;
    }

    Inet::IPAddress addr;
    uint16_t        port;
    void           *netif;
    uint32_t        pin;
    portENTER_CRITICAL(&s_mux);
    memcpy(addr.Addr, s_p.addr, sizeof(addr.Addr));
    port  = s_p.port;
    netif = s_p.netif;
    pin   = s_p.pin;
    portEXIT_CRITICAL(&s_mux);

    Inet::InterfaceId iface(static_cast<struct netif *>(netif));
    const Transport::PeerAddress peer = Transport::PeerAddress::UDP(addr, port, addr.IsIPv6LinkLocal() ? iface
                                                                                           : Inet::InterfaceId::Null());
    char ip[Inet::IPAddress::kMaxStringLength];
    addr.ToString(ip);
    ESP_LOGI(TAG, "Found it at [%s]:%u; PASE", ip, port);

    DeviceLayer::SystemLayer().StartTimer(System::Clock::Seconds32(kPairTimeoutS), timeout_cb, nullptr);
    start_pase(peer, pin);
}

#if CONFIG_ENABLE_CHIPOBLE && CONFIG_ENABLE_ESP32_BLE_CONTROLLER
void on_ble_conn_ok(void *appState, BLE_CONNECTION_OBJECT connObj)
{
    const uint32_t gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(appState));
    Ble::BleLayer *ble = DeviceLayer::Internal::BLEMgr().GetBleLayer();
    if (!pairing_live(gen)) {
        if (ble) {
            ble->CloseBleConnection(connObj);
        }
        return;
    }
    if (!ble) {
        finish(MCTL_PAIR_FAILED, "BLE layer unavailable");
        return;
    }
    CHIP_ERROR err = ble->NewBleConnectionByObject(connObj);
    if (err != CHIP_NO_ERROR) {
        fail("could not open CHIPoBLE endpoint", err);
        return;
    }
    uint32_t pin;
    portENTER_CRITICAL(&s_mux);
    pin = s_p.pin;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "Connected over BLE (con %u); PASE", static_cast<unsigned>(connObj));
    start_pase(Transport::PeerAddress::BLE(), pin);
}

void on_ble_conn_err(void *appState, CHIP_ERROR err)
{
    const uint32_t gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(appState));
    if (pairing_live(gen)) {
        fail("no device with that code answered over Bluetooth", err);
    }
}

void ble_connect_work(intptr_t arg)
{
    const uint32_t gen = static_cast<uint32_t>(arg);
    if (!pairing_live(gen) || !ensure_fabric_for_pairing()) {
        return;
    }

    bool     short_disc;
    uint16_t disc;
    portENTER_CRITICAL(&s_mux);
    short_disc = s_p.short_disc;
    disc       = s_p.disc;
    portEXIT_CRITICAL(&s_mux);

    Ble::BleLayer *ble = DeviceLayer::Internal::BLEMgr().GetBleLayer();
    if (!ble) {
        finish(MCTL_PAIR_FAILED, "BLE layer unavailable");
        return;
    }

    DeviceLayer::SystemLayer().StartTimer(System::Clock::Seconds32(kPairTimeoutS), timeout_cb, nullptr);

    SetupDiscriminator sd;
    if (short_disc) {
        sd.SetShortValue(static_cast<uint8_t>(disc));
    } else {
        sd.SetLongValue(disc);
    }

    ESP_LOGI(TAG, "Scanning over BLE for %s discriminator %u", short_disc ? "short" : "long", disc);
    CHIP_ERROR err = ble->NewBleConnectionByDiscriminator(
        sd, reinterpret_cast<void *>(static_cast<uintptr_t>(gen)), on_ble_conn_ok, on_ble_conn_err);
    if (err != CHIP_NO_ERROR) {
        fail("could not start Bluetooth scan", err);
    }
}
#endif

/* ---------------------------------------------------------- the browse */

const char *txt_value(const mdns_result_t *r, const char *key)
{
    for (size_t i = 0; i < r->txt_count; i++) {
        if (r->txt[i].key && strcmp(r->txt[i].key, key) == 0) {
            return r->txt[i].value;
        }
    }
    return nullptr;
}

/* The discriminator the device advertises (TXT "D", the long one) against the
 * one in the code: a manual code carries only its top four bits. */
bool disc_matches(const mdns_result_t *r, bool short_disc, uint16_t disc)
{
    const char *d = txt_value(r, "D");
    if (!d || !d[0]) {
        return false;
    }
    const long v = strtol(d, nullptr, 10);
    if (v < 0 || v > 0xFFF) {
        return false;
    }
    return short_disc ? ((v >> 8) & 0xF) == disc : v == disc;
}

/* Rank of an address for PASE: a routable IPv6 first (a Thread device's comes
 * through the border router, and nothing else reaches it), then link-local IPv6
 * on the interface it was heard on, then IPv4. 0 unusable. */
int addr_rank(const esp_ip_addr_t & a)
{
    if (a.type == ESP_IPADDR_TYPE_V6) {
        const uint8_t *b = reinterpret_cast<const uint8_t *>(a.u_addr.ip6.addr);
        const bool link_local = b[0] == 0xFE && (b[1] & 0xC0) == 0x80;
        return link_local ? 2 : 3;
    }
    if (a.type == ESP_IPADDR_TYPE_V4) {
        return a.u_addr.ip4.addr ? 1 : 0;
    }
    return 0;
}

void to_bytes(const esp_ip_addr_t & a, uint8_t out[16])
{
    if (a.type == ESP_IPADDR_TYPE_V6) {
        memcpy(out, a.u_addr.ip6.addr, 16);
        return;
    }
    /* IPv4-mapped, the form CHIP's IPAddress keeps a v4 address in. */
    uint32_t w[4] = { 0, 0, lwip_htonl(0xFFFF), a.u_addr.ip4.addr };
    memcpy(out, w, 16);
}

bool pick_address(const mdns_result_t *r, uint8_t out[16], void **netif)
{
    int best = 0;
    for (const mdns_ip_addr_t *a = r->addr; a; a = a->next) {
        const int rank = addr_rank(a->addr);
        if (rank > best) {
            best = rank;
            to_bytes(a->addr, out);
        }
    }
    if (best == 0 && r->hostname) {
        /* Answered without addresses: ask for the host. */
        esp_ip6_addr_t v6;
        esp_ip4_addr_t v4;
        if (mdns_query_aaaa(r->hostname, 1500, &v6) == ESP_OK) {
            esp_ip_addr_t a = {};
            a.type          = ESP_IPADDR_TYPE_V6;
            a.u_addr.ip6    = v6;
            best            = addr_rank(a);
            to_bytes(a, out);
        } else if (mdns_query_a(r->hostname, 1500, &v4) == ESP_OK) {
            esp_ip_addr_t a = {};
            a.type          = ESP_IPADDR_TYPE_V4;
            a.u_addr.ip4    = v4;
            best            = addr_rank(a);
            to_bytes(a, out);
        }
    }
    *netif = r->esp_netif ? esp_netif_get_netif_impl(r->esp_netif) : nullptr;
    if (!*netif) {
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        *netif           = sta ? esp_netif_get_netif_impl(sta) : nullptr;
    }
    return best > 0;
}

void find_task(void *arg)
{
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    bool     short_disc;
    uint16_t disc;
    bool     try_ble;
    bool     qr_ble_hint;
    portENTER_CRITICAL(&s_mux);
    short_disc  = s_p.short_disc;
    disc        = s_p.disc;
    try_ble     = s_p.try_ble;
    qr_ble_hint = s_p.qr_ble_hint;
    portEXIT_CRITICAL(&s_mux);

    bool found = false;
    {
        const int      attempts = (try_ble && qr_ble_hint) ? kFindQrBleAttempts : kFindAttempts;
        const uint32_t window   = (try_ble && qr_ble_hint) ? kFindQrBleWindowMs : kFindWindowMs;
        for (int attempt = 0; attempt < attempts && !found && pairing_live(gen); attempt++) {
            mdns_result_t *results = nullptr;
            if (mdns_query_ptr("_matterc", "_udp", window, 16, &results) != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            for (const mdns_result_t *r = results; r && !found; r = r->next) {
                if (!disc_matches(r, short_disc, disc) || r->port == 0) {
                    continue;
                }
                uint8_t addr[16];
                void   *netif = nullptr;
                if (!pick_address(r, addr, &netif)) {
                    continue;
                }
                portENTER_CRITICAL(&s_mux);
                if (s_p.gen == gen) {
                    memcpy(s_p.addr, addr, sizeof(addr));
                    s_p.port    = r->port;
                    s_p.netif   = netif;
                    s_p.via_ble = false;
                    s_p.found   = true;
                    found       = true;
                }
                portEXIT_CRITICAL(&s_mux);
                if (found) {
                    ESP_LOGI(TAG, "Pairing: \"%s\" is in pairing mode", r->instance_name ? r->instance_name : "?");
                }
            }
            mdns_query_results_free(results);
        }
    }
    if (found) {
        if (DeviceLayer::PlatformMgr().ScheduleWork(pase_work, (intptr_t)gen) != CHIP_NO_ERROR) {
            finish(MCTL_PAIR_FAILED, "the Matter task did not take the pairing");
        }
#if CONFIG_ENABLE_CHIPOBLE && CONFIG_ENABLE_ESP32_BLE_CONTROLLER
    } else if (try_ble && pairing_live(gen)) {
        set_step(ST_BLE);
        if (matter_ble_start() != ESP_OK) {
            finish(MCTL_PAIR_FAILED, "could not start Bluetooth for pairing");
        } else if (pairing_live(gen)) {
            portENTER_CRITICAL(&s_mux);
            s_p.via_ble = true;
            portEXIT_CRITICAL(&s_mux);
            if (DeviceLayer::PlatformMgr().ScheduleWork(ble_connect_work, (intptr_t)gen) != CHIP_NO_ERROR) {
                finish(MCTL_PAIR_FAILED, "the Matter task did not take the BLE pairing");
            }
        } else {
            matter_ble_stop();
        }
#endif
    } else if (pairing_live(gen)) {
        finish(MCTL_PAIR_FAILED, "no device in pairing mode with that code was found on the network");
    }
    vTaskDelete(nullptr);
}

/* -------------------------------------------------- endpoint discovery */

/* Endpoints a device may have in all, lamps or not - a Hue Bridge lists its
 * sensors and switches too - and lamps/switches kept per device while reading. */
constexpr int kMaxEps      = 64;
constexpr int kMaxLamps    = CONFIG_ZBC_MAX_MATTER_LIGHTS;
constexpr int kMaxSwitches = ZBC_MREMOTE_MAX_EPS;

void copy_span(char *out, size_t cap, const CharSpan & in)
{
    size_t n = in.size() < cap - 1 ? in.size() : cap - 1;
    /* A cut inside a UTF-8 character would leave half of it behind, so a cut
     * backs off to the start of the character it falls in - as mctl_disc_copy
     * does. A name that fits is copied whole: "Café" keeps its é. */
    if (n < in.size()) {
        while (n > 0 && ((unsigned char)in.data()[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(out, in.data(), n);
    out[n] = '\0';
}

class Discoverer : public ReadClient::Callback
{
public:
    NodeId                 node        = kUndefinedNodeId;
    uint8_t                lamp_fabric = 0;
    mctl::discover_done_fn done        = nullptr;
    bool                   busy        = false;
    /* The last read found lamps and the table had no room for one of them. */
    bool                   full        = false;

    CHIP_ERROR Start(NodeId n, uint8_t fab, const SessionHandle & session, mctl::discover_done_fn cb)
    {
        VerifyOrReturnError(!busy, CHIP_ERROR_BUSY);
        node        = n;
        lamp_fabric = fab;
        done        = cb;
        phase       = 1;
        n_types     = 0;
        n_lamps     = 0;
        n_switches  = 0;
        full        = false;
        error       = CHIP_NO_ERROR;
        memset(&basic, 0, sizeof(basic));
        session_.Grab(session);
        busy = true;
        CHIP_ERROR err = Read();
        if (err != CHIP_NO_ERROR) {
            busy = false;
            session_.Release();
        }
        return err;
    }

    void OnAttributeData(const ConcreteDataAttributePath & path, TLV::TLVReader * data, const StatusIB & status) override
    {
        if (!data || !status.IsSuccess()) {
            return;
        }
        if (phase == 1) {
            NoteTypes(path, *data);
        } else {
            NoteDetail(path, *data);
        }
    }

    void OnError(CHIP_ERROR err) override { error = err; }

    void OnDone(ReadClient * client) override
    {
        Platform::Delete(client);
        if (error == CHIP_NO_ERROR && phase == 1) {
            const int nl = CountLights();
            const int ns = CountSwitches();
            if (nl == 0 && ns == 0) {
                Finish(CHIP_NO_ERROR);
                return;
            }
            phase = 2;
            CHIP_ERROR err = Read();
            if (err != CHIP_NO_ERROR) {
                Finish(err);
            }
            return;
        }
        Finish(error);
    }

private:
    int              phase   = 0;
    CHIP_ERROR       error   = CHIP_NO_ERROR;
    SessionHolder    session_;
    /* Phase 1: every endpoint's device types, reduced to flags. */
    struct { uint16_t ep; bool light, sw, bridged; } types[kMaxEps];
    int              n_types    = 0;
    /* Phase 2: the light and switch endpoints in detail. */
    mctl_disc_ep_t   lamps[kMaxLamps];
    int              n_lamps    = 0;
    mctl_disc_ep_t   switches[kMaxSwitches];
    int              n_switches = 0;
    mctl_disc_node_t basic;
    AttributePathParams paths[9];

    CHIP_ERROR Read()
    {
        auto session = session_.Get();
        VerifyOrReturnError(session.HasValue(), CHIP_ERROR_INCORRECT_STATE);
        size_t n = 0;
        if (phase == 1) {
            paths[n++] = AttributePathParams(Descriptor::Id, Descriptor::Attributes::DeviceTypeList::Id);
            paths[n++] = AttributePathParams(kRootEndpointId, Descriptor::Id, Descriptor::Attributes::ServerList::Id);
        } else {
            paths[n++] = AttributePathParams(Descriptor::Id, Descriptor::Attributes::ServerList::Id);
            paths[n++] = AttributePathParams(kRootEndpointId, BasicInformation::Id);
            if (n_lamps > 0) {
                paths[n++] = AttributePathParams(ColorControl::Id, ColorControl::Attributes::FeatureMap::Id);
                paths[n++] = AttributePathParams(ColorControl::Id, ColorControl::Attributes::ColorTempPhysicalMinMireds::Id);
                paths[n++] = AttributePathParams(ColorControl::Id, ColorControl::Attributes::ColorTempPhysicalMaxMireds::Id);
                paths[n++] = AttributePathParams(BridgedDeviceBasicInformation::Id, kInvalidAttributeId);
            }
            if (n_switches > 0) {
                paths[n++] = AttributePathParams(Switch::Id, Switch::Attributes::FeatureMap::Id);
                paths[n++] = AttributePathParams(Switch::Id, Switch::Attributes::NumberOfPositions::Id);
                paths[n++] = AttributePathParams(Switch::Id, Switch::Attributes::MultiPressMax::Id);
                if (n < 9) {
                    paths[n++] = AttributePathParams(FixedLabel::Id, FixedLabel::Attributes::LabelList::Id);
                }
            }
        }
        ReadPrepareParams params(session.Value());
        params.mpAttributePathParamsList    = paths;
        params.mAttributePathParamsListSize = n;
        params.mIsFabricFiltered            = false;
        auto client = Platform::MakeUnique<ReadClient>(InteractionModelEngine::GetInstance(),
                                                       &Server::GetInstance().GetExchangeManager(), *this,
                                                       ReadClient::InteractionType::Read);
        VerifyOrReturnError(client, CHIP_ERROR_NO_MEMORY);
        ReturnErrorOnFailure(client->SendRequest(params));
        client.release();
        return CHIP_NO_ERROR;
    }

    void NoteType(EndpointId ep, uint32_t type)
    {
        for (int i = 0; i < n_types; i++) {
            if (types[i].ep == ep) {
                types[i].light   |= mctl_disc_light_type(type);
                types[i].sw      |= mctl_disc_switch_type(type);
                types[i].bridged |= type == MCTL_DT_BRIDGED_NODE;
                return;
            }
        }
        if (n_types < kMaxEps) {
            types[n_types].ep      = ep;
            types[n_types].light   = mctl_disc_light_type(type);
            types[n_types].sw      = mctl_disc_switch_type(type);
            types[n_types].bridged = type == MCTL_DT_BRIDGED_NODE;
            n_types++;
        }
    }

    void NoteTypes(const ConcreteDataAttributePath & path, TLV::TLVReader & data)
    {
        if (path.mEndpointId == kRootEndpointId &&
            path.mClusterId == Descriptor::Id &&
            path.mAttributeId == Descriptor::Attributes::ServerList::Id) {
            if (path.IsListItemOperation()) {
                ClusterId c;
                if (Decode(data, c) && c == IcdManagement::Id) {
                    basic.is_icd = true;
                }
                return;
            }
            Descriptor::Attributes::ServerList::TypeInfo::DecodableType list;
            if (Decode(data, list)) {
                auto it = list.begin();
                while (it.Next()) {
                    if (it.GetValue() == IcdManagement::Id) {
                        basic.is_icd = true;
                    }
                }
            }
            return;
        }
        if (path.mClusterId != Descriptor::Id || path.mAttributeId != Descriptor::Attributes::DeviceTypeList::Id) {
            return;
        }
        /* A long list can arrive in pieces: the list, then items appended. */
        if (path.IsListItemOperation()) {
            Descriptor::Structs::DeviceTypeStruct::DecodableType item;
            if (DataModel::Decode(data, item) == CHIP_NO_ERROR) {
                NoteType(path.mEndpointId, item.deviceType);
            }
            return;
        }
        Descriptor::Attributes::DeviceTypeList::TypeInfo::DecodableType list;
        if (DataModel::Decode(data, list) != CHIP_NO_ERROR) {
            return;
        }
        auto it = list.begin();
        while (it.Next()) {
            NoteType(path.mEndpointId, it.GetValue().deviceType);
        }
    }

    int CountLights()
    {
        n_lamps = 0;
        for (int i = 0; i < n_types && n_lamps < kMaxLamps; i++) {
            if (types[i].light) {
                memset(&lamps[n_lamps], 0, sizeof(lamps[n_lamps]));
                lamps[n_lamps].ep      = types[i].ep;
                lamps[n_lamps].light   = true;
                lamps[n_lamps].bridged = types[i].bridged;
                n_lamps++;
            }
        }
        return n_lamps;
    }

    int CountSwitches()
    {
        n_switches = 0;
        for (int i = 0; i < n_types && n_switches < kMaxSwitches; i++) {
            if (types[i].sw) {
                memset(&switches[n_switches], 0, sizeof(switches[n_switches]));
                switches[n_switches].ep           = types[i].ep;
                switches[n_switches].sw           = true;
                switches[n_switches].bridged      = types[i].bridged;
                switches[n_switches].sw_positions = 2;
                n_switches++;
            }
        }
        return n_switches;
    }

    mctl_disc_ep_t *Lamp(EndpointId ep)
    {
        for (int i = 0; i < n_lamps; i++) {
            if (lamps[i].ep == ep) {
                return &lamps[i];
            }
        }
        return nullptr;
    }

    mctl_disc_ep_t *SwitchEp(EndpointId ep)
    {
        for (int i = 0; i < n_switches; i++) {
            if (switches[i].ep == ep) {
                return &switches[i];
            }
        }
        return nullptr;
    }

    void NoteCluster(mctl_disc_ep_t *e, ClusterId c)
    {
        e->onoff      |= c == OnOff::Id;
        e->level      |= c == LevelControl::Id;
        e->color      |= c == ColorControl::Id;
        e->has_switch |= c == Switch::Id;
    }

    template <typename T>
    static bool Decode(TLV::TLVReader & data, T & out)
    {
        return DataModel::Decode(data, out) == CHIP_NO_ERROR;
    }

    void NoteDetail(const ConcreteDataAttributePath & path, TLV::TLVReader & data)
    {
        if (path.mEndpointId == kRootEndpointId && path.mClusterId == Descriptor::Id &&
            path.mAttributeId == Descriptor::Attributes::ServerList::Id) {
            if (path.IsListItemOperation()) {
                ClusterId c;
                if (Decode(data, c) && c == IcdManagement::Id) {
                    basic.is_icd = true;
                }
            } else {
                Descriptor::Attributes::ServerList::TypeInfo::DecodableType list;
                if (Decode(data, list)) {
                    auto it = list.begin();
                    while (it.Next()) {
                        if (it.GetValue() == IcdManagement::Id) {
                            basic.is_icd = true;
                        }
                    }
                }
            }
            return;
        }
        if (path.mClusterId == BasicInformation::Id && path.mEndpointId == kRootEndpointId) {
            CharSpan s;
            switch (path.mAttributeId) {
            case BasicInformation::Attributes::VendorName::Id:
                if (Decode(data, s)) copy_span(basic.vendor, sizeof(basic.vendor), s);
                break;
            case BasicInformation::Attributes::ProductName::Id:
                if (Decode(data, s)) copy_span(basic.product, sizeof(basic.product), s);
                break;
            case BasicInformation::Attributes::NodeLabel::Id:
                if (Decode(data, s)) copy_span(basic.label, sizeof(basic.label), s);
                break;
            case BasicInformation::Attributes::VendorID::Id: {
                VendorId v;
                if (Decode(data, v)) basic.vendor_id = static_cast<uint16_t>(v);
                break;
            }
            case BasicInformation::Attributes::ProductID::Id:
                Decode(data, basic.product_id);
                break;
            default:
                break;
            }
            return;
        }
        mctl_disc_ep_t *e  = Lamp(path.mEndpointId);
        mctl_disc_ep_t *sw = SwitchEp(path.mEndpointId);
        if (!e && !sw) {
            return;
        }
        if (path.mClusterId == Descriptor::Id && path.mAttributeId == Descriptor::Attributes::ServerList::Id) {
            if (path.IsListItemOperation()) {
                ClusterId c;
                if (Decode(data, c)) {
                    if (e)  NoteCluster(e, c);
                    if (sw) NoteCluster(sw, c);
                }
                return;
            }
            Descriptor::Attributes::ServerList::TypeInfo::DecodableType list;
            if (Decode(data, list)) {
                auto it = list.begin();
                while (it.Next()) {
                    const ClusterId c = it.GetValue();
                    if (e)  NoteCluster(e, c);
                    if (sw) NoteCluster(sw, c);
                }
            }
            return;
        }
        if (sw && path.mClusterId == Switch::Id) {
            switch (path.mAttributeId) {
            case Switch::Attributes::FeatureMap::Id:
                Decode(data, sw->sw_features);
                break;
            case Switch::Attributes::NumberOfPositions::Id:
                Decode(data, sw->sw_positions);
                break;
            case Switch::Attributes::MultiPressMax::Id:
                Decode(data, sw->sw_multi_max);
                break;
            default:
                break;
            }
            return;
        }
        if (sw && path.mClusterId == FixedLabel::Id &&
            path.mAttributeId == FixedLabel::Attributes::LabelList::Id) {
            auto apply_lbl = [sw](const FixedLabel::Structs::LabelStruct::DecodableType & item) {
                if (!sw->sw_label[0] && !item.value.empty()) {
                    copy_span(sw->sw_label, sizeof(sw->sw_label), item.value);
                }
            };
            if (path.IsListItemOperation()) {
                FixedLabel::Structs::LabelStruct::DecodableType item;
                if (Decode(data, item)) {
                    apply_lbl(item);
                }
            } else {
                FixedLabel::Attributes::LabelList::TypeInfo::DecodableType list;
                if (Decode(data, list)) {
                    auto it = list.begin();
                    while (it.Next()) {
                        apply_lbl(it.GetValue());
                    }
                }
            }
            return;
        }
        if (!e) {
            return;
        }
        if (path.mClusterId == ColorControl::Id) {
            switch (path.mAttributeId) {
            case ColorControl::Attributes::FeatureMap::Id:
                Decode(data, e->cc_features);
                break;
            case ColorControl::Attributes::ColorTempPhysicalMinMireds::Id:
                Decode(data, e->ct_min);
                break;
            case ColorControl::Attributes::ColorTempPhysicalMaxMireds::Id:
                Decode(data, e->ct_max);
                break;
            default:
                break;
            }
            return;
        }
        if (path.mClusterId == BridgedDeviceBasicInformation::Id) {
            CharSpan s;
            switch (path.mAttributeId) {
            case BridgedDeviceBasicInformation::Attributes::NodeLabel::Id:
                if (Decode(data, s)) copy_span(e->label, sizeof(e->label), s);
                break;
            case BridgedDeviceBasicInformation::Attributes::VendorName::Id:
                if (Decode(data, s)) copy_span(e->vendor, sizeof(e->vendor), s);
                break;
            case BridgedDeviceBasicInformation::Attributes::ProductName::Id:
                if (Decode(data, s)) copy_span(e->product, sizeof(e->product), s);
                break;
            case BridgedDeviceBasicInformation::Attributes::VendorID::Id: {
                VendorId v;
                if (Decode(data, v)) e->vendor_id = static_cast<uint16_t>(v);
                break;
            }
            case BridgedDeviceBasicInformation::Attributes::ProductID::Id:
                Decode(data, e->product_id);
                break;
            default:
                break;
            }
        }
    }

    int StoreLamps()
    {
        int lamps_on_node = 0;
        for (int i = 0; i < n_lamps; i++) {
            lamps_on_node += mctl_disc_is_lamp(&lamps[i]);
        }
        int stored = 0;
        for (int i = 0; i < n_lamps; i++) {
            const mctl_disc_ep_t *e = &lamps[i];
            if (!mctl_disc_is_lamp(e)) {
                continue;
            }
            zbc_mlight_t row = {};
            row.node_id       = node;
            row.remote_ep     = e->ep;
            row.lamp_fabric   = lamp_fabric;
            row.features      = mctl_disc_features(e);
            row.flags         = e->bridged ? ZBC_MLIGHT_BRIDGED : 0;
            if (row.features & ZBC_FEAT_COLOR_TEMP) {
                row.ct_min_mireds = e->ct_min;
                row.ct_max_mireds = e->ct_max;
            }
            mctl_disc_name(e, &basic, lamps_on_node, row.name, sizeof(row.name));
            const char *vendor, *product;
            mctl_disc_identity(e, &basic, &vendor, &product, &row.vendor_id, &row.product_id);
            strlcpy(row.vendor, vendor, sizeof(row.vendor));
            strlcpy(row.product, product, sizeof(row.product));
            uint16_t        id  = 0;
            const esp_err_t put = mlight_db_put(&row, &id);
            if (put == ESP_OK) {
                stored++;
                ESP_LOGI(TAG, "Lamp %u: \"%s\" (%s %s), endpoint %u, features 0x%02x, %u-%u mireds%s", id, row.name,
                         row.vendor, row.product, e->ep, row.features, row.ct_min_mireds, row.ct_max_mireds,
                         e->bridged ? ", behind a hub" : "");
            } else {
                full = full || put == ESP_ERR_NO_MEM;
                ESP_LOGW(TAG, "No room for lamp \"%s\"", row.name);
            }
        }
        return stored;
    }

    int StoreRemote()
    {
        zbc_mremote_t row = {};
        row.node_id     = node;
        row.lamp_fabric = lamp_fabric;
        row.vendor_id   = basic.vendor_id;
        row.product_id  = basic.product_id;
        row.flags       = basic.is_icd ? ZBC_MREMOTE_FLAG_ICD : 0;
        strlcpy(row.vendor, basic.vendor, sizeof(row.vendor));
        strlcpy(row.product, basic.product, sizeof(row.product));
        mctl_disc_remote_name(&basic, row.name, sizeof(row.name));

        for (int i = 0; i < n_switches && row.ep_count < ZBC_MREMOTE_MAX_EPS; i++) {
            const mctl_disc_ep_t *e = &switches[i];
            if (!mctl_disc_is_switch(e)) {
                continue;
            }
            zbc_mswitch_ep_t *dst = &row.eps[row.ep_count++];
            dst->ep              = e->ep;
            dst->feature_map     = e->sw_features;
            dst->positions       = e->sw_positions ? e->sw_positions : 2;
            dst->multi_press_max = e->sw_multi_max;
            strlcpy(dst->label, e->sw_label, sizeof(dst->label));
        }
        if (row.ep_count == 0) {
            return 0;
        }
        uint16_t id = 0;
        const esp_err_t put = mremote_db_put(&row, &id);
        if (put == ESP_OK) {
            ESP_LOGI(TAG, "Remote %u: \"%s\" (%s %s), %u switch endpoint(s)%s", id, row.name,
                     row.vendor, row.product, (unsigned)row.ep_count,
                     basic.is_icd ? ", ICD" : "");
            return 1;
        }
        full = full || put == ESP_ERR_NO_MEM;
        ESP_LOGW(TAG, "No room for Matter remote \"%s\"", row.name);
        return 0;
    }

    void Finish(CHIP_ERROR err)
    {
        const int stored_lamps   = err == CHIP_NO_ERROR ? StoreLamps() : 0;
        const int stored_remotes = err == CHIP_NO_ERROR ? StoreRemote() : 0;
        busy = false;
        session_.Release();
        mctl::discover_done_fn cb = done;
        done = nullptr;
        if (cb) {
            cb(node, err, stored_lamps, stored_remotes);
        }
    }
};

Discoverer *s_disc;

void on_discovered(NodeId node, CHIP_ERROR err, int lamps, int remotes)
{
    if (err != CHIP_NO_ERROR) {
        fail("could not read the device's endpoints", err);
        return;
    }
    if (lamps == 0 && remotes == 0) {
        /* Paired, and of no use here: tell it to forget us again rather than
         * leave a fabric behind in its table. */
        mctl_remove_node(node, s_lamp_fabric);
        finish(MCTL_PAIR_FAILED, s_disc && s_disc->full ? "this box has no room for another Matter device"
                                                        : "that device has no light or switch on it");
        return;
    }
    bool was_ble = false;
    portENTER_CRITICAL(&s_mux);
    s_p.lamps   = (uint8_t)lamps;
    s_p.remotes = (uint8_t)remotes;
    was_ble     = s_p.via_ble;
    portEXIT_CRITICAL(&s_mux);
    mctl::ctl_reload_now();
    if (was_ble) {
        mctl::note_thread_node(node);
    }
    finish(MCTL_PAIR_DONE, nullptr);
}

} // namespace

namespace mctl {

CHIP_ERROR discover_start(NodeId node, uint8_t lamp_fabric, const SessionHandle & session, discover_done_fn done)
{
    if (!s_disc) {
        /* About 2.5 KB: allocated for the first pairing or rescan, then kept,
         * since a box that pairs once usually pairs again. */
        s_disc = Platform::New<Discoverer>();
        VerifyOrReturnError(s_disc, CHIP_ERROR_NO_MEMORY);
    }
    return s_disc->Start(node, lamp_fabric, session, done);
}

bool commission_busy()
{
    portENTER_CRITICAL(&s_mux);
    const bool busy = s_p.state == MCTL_PAIR_RUNNING;
    portEXIT_CRITICAL(&s_mux);
    return busy;
}

esp_err_t commission_start(uint32_t pin, bool short_disc, uint16_t disc, bool try_ble, bool qr_ble_hint)
{
    uint32_t gen;
    portENTER_CRITICAL(&s_mux);
    if (s_p.state == MCTL_PAIR_RUNNING) {
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_p.gen++;
    gen             = s_p.gen;
    s_p.state       = MCTL_PAIR_RUNNING;
    s_p.step        = ST_FIND;
    s_p.error[0]    = '\0';
    s_p.node        = 0;
    s_p.lamps       = 0;
    s_p.remotes     = 0;
    s_p.started_us  = esp_timer_get_time();
    memset(s_p.heap_low, 0, sizeof(s_p.heap_low));
    s_p.pin         = pin;
    s_p.short_disc  = short_disc;
    s_p.disc        = disc;
    s_p.try_ble     = try_ble;
    s_p.qr_ble_hint = qr_ble_hint;
    s_p.via_ble     = false;
    s_p.found       = false;
    memset(s_p.ext_pan_id, 0, sizeof(s_p.ext_pan_id));
    portEXIT_CRITICAL(&s_mux);

    heap_watch_mark("mpair_start", disc);
    ESP_LOGI(TAG, "Pairing: looking for a device with %s discriminator %u (ble=%d qr_ble=%d)",
             short_disc ? "short" : "long", disc, (int)try_ble, (int)qr_ble_hint);
    if (xTaskCreate(find_task, "mpair_find", 4096, (void *)(uintptr_t)gen, 3, nullptr) != pdPASS) {
        finish(MCTL_PAIR_FAILED, "no memory to start looking");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void commission_status(mctl_status_t *out)
{
    portENTER_CRITICAL(&s_mux);
    out->pair_state = s_p.state;
    strlcpy(out->pair_step, STEP_NAMES[s_p.step < sizeof(STEP_NAMES) / sizeof(STEP_NAMES[0]) ? s_p.step : 0],
            sizeof(out->pair_step));
    strlcpy(out->pair_error, s_p.error, sizeof(out->pair_error));
    out->pair_node_id = s_p.node;
    out->pair_lamps   = s_p.lamps;
    out->pair_remotes = s_p.remotes;
    out->pair_ago_s   = s_p.started_us ? (uint32_t)((esp_timer_get_time() - s_p.started_us) / 1000000) : 0;
    memcpy(out->pair_heap_low, s_p.heap_low, sizeof(out->pair_heap_low));
    for (int i = 0; i < MCTL_PAIR_STEPS; i++) {
        out->pair_step_names[i] = STEP_NAMES[i];
    }
    portEXIT_CRITICAL(&s_mux);
}

} // namespace mctl

/* Parses the code on the caller's task - the parsers are plain functions - and
 * hands the rest to the browse. */
extern "C" esp_err_t mctl_pair(const char *code)
{
    if (!mctl_running()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!code) {
        return ESP_ERR_INVALID_ARG;
    }
    std::string s;
    for (const char *c = code; *c; c++) {
        if (*c != ' ' && *c != '\t') {
            s += *c;
        }
    }
    SetupPayload payload;
    CHIP_ERROR   err;
    if (s.rfind("MT:", 0) == 0) {
        err = QRCodeSetupPayloadParser(s).populatePayload(payload);
    } else {
        err = ManualSetupPayloadParser(s).populatePayload(payload);
    }
    if (err != CHIP_NO_ERROR || !PayloadContents::IsValidSetupPIN(payload.setUpPINCode)) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool     short_disc = payload.discriminator.IsShortDiscriminator();
    const uint16_t disc       = short_disc ? payload.discriminator.GetShortValue() : payload.discriminator.GetLongValue();
    if (mctl::commission_busy()) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Our fabric before anything else, so what stops it - a full fabric table, a
     * controller adding the box right now - is answered to the request rather
     * than as a pairing that fails later. Under the CHIP lock: the FabricTable is
     * the Server's. A key, a certificate and a signature: well under a second. */
    {
        esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
        err = mctl::fabric_ensure();
    }
    if (err == CHIP_ERROR_BUSY) {
        return MCTL_ERR_BRIDGE_BUSY;
    }
    if (err == CHIP_ERROR_NO_MEMORY) {
        return MCTL_ERR_NO_FABRIC_SLOT;
    }
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Could not make our fabric: %" CHIP_ERROR_FORMAT, err.Format());
        return ESP_FAIL;
    }
    /* Always browse DNS-SD first (even for BLE-sticker QR codes, which may
     * already be on-network in commissioning mode). BLE fallback is permitted
     * for manual codes and QR codes advertising BLE when local Thread is up;
     * only QR codes that specify BLE without OnNetwork shorten the DNS-SD browse. */
    bool try_ble     = false;
    bool qr_ble_hint = false;
    if (payload.rendezvousInformation.HasValue()) {
        const auto rv = payload.rendezvousInformation.Value();
        try_ble     = rv.Has(RendezvousInformationFlag::kBLE);
        qr_ble_hint = try_ble && !rv.Has(RendezvousInformationFlag::kOnNetwork);
    } else {
        try_ble     = true;
        qr_ble_hint = false;
    }
#if !(CONFIG_ENABLE_CHIPOBLE && CONFIG_ENABLE_ESP32_BLE_CONTROLLER && CONFIG_ZBC_THREAD)
    try_ble     = false;
    qr_ble_hint = false;
#else
    if (try_ble && !thread_mgr_is_started()) {
        try_ble     = false;
        qr_ble_hint = false;
    }
#endif
    return mctl::commission_start(payload.setUpPINCode, short_disc, disc, try_ble, qr_ble_hint);
}
