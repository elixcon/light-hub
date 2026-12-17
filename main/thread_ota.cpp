/* See thread_ota.h.
 *
 * Matter-over-Thread OTA Software Update Provider (cluster 0x0029 on ep 0),
 * non-blocking BDX sender backed by ota_stream.c's 16 KiB RAM ring, on-demand
 * CSA MainNet DCL update checker, and sleepy ICD wake-announce manager. */
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "matter_ota_file.h"

/* >>> host-test region: tota-admit <<< */
/* Pure admission, sleepy ICD wake-announce, and BDX block-slicing state
 * machines. Plain C inside a C++ file so test/test_thread_ota.c compiles them
 * directly on the host. */

#define TOTA_BDX_MAX_BLOCK  512u
#define TOTA_WAKE_ROWS      4u
#define TOTA_WAKE_ARM_US    (10 * 60 * 1000000LL)
#define TOTA_WAKE_GAP_US    (15 * 1000000LL)

#define TOTA_WAKE_ASK       (1u << 0)
#define TOTA_WAKE_NOTIFY    (1u << 1)

typedef enum {
    TOTA_ADMIT_OK = 0,
    TOTA_ADMIT_BUSY,
    TOTA_ADMIT_NOT_AVAIL,
    TOTA_ADMIT_UNSUP_PROTO,
} tota_admit_res_t;

typedef struct {
    bool     fabric_ok;
    bool     is_thread;
    bool     has_image;
    bool     probing;
    bool     held;
    bool     has_target;
    uint64_t target_node;
    uint64_t peer_node;
    bool     other_xfer_busy;
    bool     supports_bdx_sync;
    uint16_t query_vid;
    uint16_t query_pid;
    uint32_t query_sw_ver;
    zbc_mota_hdr_t hdr;
} tota_admit_in_t;

static tota_admit_res_t tota_admit_check(const tota_admit_in_t *in, const char **reason_out)
{
    const char *why = NULL;
    tota_admit_res_t res = TOTA_ADMIT_NOT_AVAIL;

    if (!in) {
        why = "internal error";
    } else if (!in->fabric_ok) {
        why = "wrong fabric";
    } else if (!in->is_thread) {
        why = "not a local Thread device";
    } else if (!in->has_target || in->peer_node != in->target_node) {
        why = in->has_target ? "the image is for another device" : "no device has been chosen for the image";
    } else if (in->held) {
        res = TOTA_ADMIT_BUSY;
        why = "a Matter pairing is running";
    } else if (in->probing) {
        res = TOTA_ADMIT_BUSY;
        why = "fetching the start of the image";
    } else if (!in->has_image) {
        why = "no image ready";
    } else if (in->other_xfer_busy) {
        res = TOTA_ADMIT_BUSY;
        why = "another Thread transfer is in progress";
    } else if (!in->supports_bdx_sync) {
        res = TOTA_ADMIT_UNSUP_PROTO;
        why = "device does not support synchronous BDX";
    } else if (in->query_vid != in->hdr.vendor_id || in->query_pid != in->hdr.product_id) {
        why = "the image is for another vendor or product";
    } else if (in->hdr.sw_version <= in->query_sw_ver) {
        why = "the device already runs this or a newer version";
    } else if (in->hdr.has_min_applicable && in->query_sw_ver < in->hdr.min_applicable) {
        why = "the device firmware is older than minApplicableSoftwareVersion";
    } else if (in->hdr.has_max_applicable && in->query_sw_ver > in->hdr.max_applicable) {
        why = "the device firmware is newer than maxApplicableSoftwareVersion";
    } else {
        res = TOTA_ADMIT_OK;
        why = NULL;
    }

    if (reason_out) {
        *reason_out = why;
    }
    return res;
}

typedef struct {
    bool     used;
    uint64_t node_id;
    uint8_t  flags;           /* TOTA_WAKE_ASK | TOTA_WAKE_NOTIFY */
    int64_t  until_us;
    int64_t  last_sent_us;
    uint8_t  attempts;
} tota_wake_t;

static tota_wake_t *tota_wake_find(tota_wake_t *rows, size_t n, uint64_t node_id)
{
    for (size_t i = 0; i < n; i++) {
        if (rows[i].used && rows[i].node_id == node_id) {
            return &rows[i];
        }
    }
    return NULL;
}

static void tota_wake_arm(tota_wake_t *rows, size_t n, uint64_t node_id, uint8_t flags, int64_t now)
{
    if (node_id == 0 || flags == 0) {
        return;
    }
    tota_wake_t *r = tota_wake_find(rows, n, node_id);
    for (size_t i = 0; !r && i < n; i++) {
        if (!rows[i].used || rows[i].until_us <= now) {
            r = &rows[i];
        }
    }
    if (!r) {
        r = &rows[0];
        for (size_t i = 1; i < n; i++) {
            if (rows[i].until_us < r->until_us) {
                r = &rows[i];
            }
        }
    }
    if (!r->used || r->node_id != node_id) {
        memset(r, 0, sizeof(*r));
        r->used    = true;
        r->node_id = node_id;
    }
    r->flags       |= flags;
    r->until_us     = now + TOTA_WAKE_ARM_US;
    r->last_sent_us = now;
}

/* Returns the armed flags due right now (0 if none, expired, or throttled). */
static uint8_t tota_wake_heard(tota_wake_t *rows, size_t n, uint64_t node_id, int64_t now)
{
    tota_wake_t *r = tota_wake_find(rows, n, node_id);
    if (!r) {
        return 0;
    }
    if (now >= r->until_us) {
        r->used  = false;
        r->flags = 0;
        return 0;
    }
    if (now - r->last_sent_us < TOTA_WAKE_GAP_US) {
        return 0;
    }
    r->last_sent_us = now;
    if (r->attempts < UINT8_MAX) {
        r->attempts++;
    }
    return r->flags;
}

static void tota_wake_clear(tota_wake_t *rows, size_t n, uint64_t node_id, uint8_t flags)
{
    tota_wake_t *r = tota_wake_find(rows, n, node_id);
    if (!r) {
        return;
    }
    r->flags &= (uint8_t)~flags;
    if (r->flags == 0) {
        r->used = false;
    }
}

static bool tota_bdx_plan_block(uint32_t offset, uint32_t total, uint16_t max_block,
                                uint16_t *len_out, bool *eof_out)
{
    if (!len_out || !eof_out || max_block == 0 || offset > total) {
        return false;
    }
    if (offset == total) {
        *len_out = 0;
        *eof_out = true;
        return true;
    }
    const uint32_t rem  = total - offset;
    const uint16_t take = rem <= max_block ? (uint16_t)rem : max_block;
    *len_out = take;
    *eof_out = (offset + take >= total);
    return true;
}
/* >>> end host-test region: tota-admit <<< */

#ifndef ZBC_HOST_TEST

#include "sdkconfig.h"
#include "thread_ota.h"

#include "freertos/FreeRTOS.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <app-common/zap-generated/cluster-objects.h>
#include <app/InteractionModelEngine.h>
#include <app/ReadClient.h>
#include <app/clusters/ota-provider/ota-provider-delegate.h>
#include <app/server/Server.h>
#include <controller/InvokeInteraction.h>
#include <controller/WriteInteraction.h>
#include <crypto/CHIPCryptoPAL.h>
#include <messaging/ExchangeContext.h>
#include <messaging/ExchangeDelegate.h>
#include <platform/CHIPDeviceLayer.h>
#include <protocols/bdx/BdxTransferSession.h>
#include <protocols/bdx/BdxUri.h>
#include <protocols/interaction_model/StatusCode.h>

#include "matter_ctl.h"
#include "matter_priv.h"
#include "mlight_db.h"
#include "mremote_db.h"
#include "ota_stream.h"
#include "state_rev.h"
#include "thread_mgr.h"

static const char *TAG = "thread_ota";

using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;

#if CONFIG_ZBC_THREAD

namespace {

constexpr char     kDclVersionsUrl[]  = "https://on.dcl.csa-iot.org/dcl/model/versions";
constexpr size_t   kDclMaxJsonBytes   = 4096;
constexpr size_t   kDclMaxProbeVers   = 8;
constexpr size_t   kMaxNodes          = CONFIG_ZBC_MAX_MATTER_NODES;
constexpr size_t   kUpdateTokenLen    = 16;
constexpr uint32_t kBusyDelayS        = 30;
constexpr uint32_t kBdxWatchdogMs     = 5000;
constexpr System::Clock::Timeout kBdxTimeout = System::Clock::Seconds16(5 * 60);

enum xfer_phase_t : uint8_t {
    XFER_NONE = 0,
    XFER_SENDING,      /* QueryImage admitted / BDX transfer running */
    XFER_DOWNLOADED,   /* BDX BlockAckEOF received; waiting for ApplyUpdateRequest */
    XFER_APPLYING,     /* ApplyUpdateResponse(kProceed) sent; device rebooting */
    XFER_DONE,         /* NotifyUpdateApplied received or new version verified */
    XFER_FAILED,       /* BDX error/timeout or aborted */
};

enum check_state_t : uint8_t {
    CHK_IDLE = 0,
    CHK_RUNNING,
    CHK_DONE,
    CHK_ERROR,
};

struct node_info_t {
    bool     used;
    uint64_t node_id;
    bool     has_requestor_known;
    bool     has_requestor;
    bool     sw_known;
    uint32_t sw_version;
    char     sw_version_str[ZBC_MOTA_VER_STR_MAX + 1];
    bool     hw_known;
    uint16_t hw_version;
    bool     update_possible_known;
    bool     update_possible;
    uint8_t  update_state;
    int8_t   update_progress;     /* -1 when null/unknown */
    bool     default_prov_written;
    int64_t  read_us;
    int64_t  queried_us;
};

struct xfer_t {
    xfer_phase_t phase;
    uint64_t     node_id;
    uint32_t     from_version;
    uint32_t     to_version;
    char         to_version_str[ZBC_MOTA_VER_STR_MAX + 1];
    uint32_t     offset;
    uint32_t     size;
    uint16_t     block_size;
    int64_t      started_us;
    int64_t      progress_us;
    uint16_t     bdx_status;
    uint8_t      next_log_pct;
    uint8_t      token[kUpdateTokenLen];
    char         file_des[24];
    char         fail_reason[64];
};

struct last_query_t {
    bool     seen;
    uint64_t node_id;
    uint16_t vendor_id;
    uint16_t product_id;
    uint32_t sw_version;
    int64_t  at_us;
    const char *answer;
};

struct check_t {
    check_state_t      state;
    uint64_t           node_id;
    uint16_t           vendor_id;
    uint16_t           product_id;
    uint32_t           current_ver;
    bool               available;
    zbc_mota_dcl_ver_t cand;
    char               error[OTA_STREAM_ERR_MAX];
    int64_t            at_us;
};

struct start_req_t {
    uint64_t          node_id;
    zbc_mota_expect_t expect;
};

portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

uint32_t          s_file_gen;
zbc_mota_hdr_t    s_hdr;
zbc_mota_expect_t s_expect;
bool              s_has_target;
uint64_t          s_target_node;
char              s_probe_err[OTA_STREAM_ERR_MAX];

xfer_t       s_xfer;
last_query_t s_last;
uint32_t     s_queries;
uint32_t     s_refused;
uint32_t     s_wait_stalls;
node_info_t  s_info[kMaxNodes];
tota_wake_t  s_wake[TOTA_WAKE_ROWS];
check_t      s_check;

void schedule_notify(uint64_t node_id);
void schedule_ask(uint64_t node_id);
void schedule_bdx_data_ready();
void schedule_bdx_abort(bool mark_failed, const char *reason);

/* ----------------------------------------------------- helpers */

void fmt_node_id(uint64_t node_id, char out[17])
{
    snprintf(out, 17, "%016" PRIX64, node_id);
}

void copy_char_span(char *dst, size_t cap, const CharSpan & in)
{
    if (cap == 0) {
        return;
    }
    size_t n = in.size() < cap - 1 ? in.size() : cap - 1;
    if (n < in.size()) {
        while (n > 0 && ((unsigned char)in.data()[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, in.data(), n);
    dst[n] = '\0';
}

node_info_t *info_slot_locked(uint64_t node_id, bool create)
{
    node_info_t *free_row = nullptr;
    node_info_t *oldest   = nullptr;
    for (size_t i = 0; i < kMaxNodes; i++) {
        node_info_t *r = &s_info[i];
        if (r->used && r->node_id == node_id) {
            return r;
        }
        if (!r->used && !free_row) {
            free_row = r;
        }
        if (r->used && (!oldest || r->read_us < oldest->read_us)) {
            oldest = r;
        }
    }
    if (!create) {
        return nullptr;
    }
    node_info_t *r = free_row ? free_row : oldest;
    if (r) {
        memset(r, 0, sizeof(*r));
        r->used            = true;
        r->node_id         = node_id;
        r->update_progress = -1;
    }
    return r;
}

/* Looks up a node's stored VID/PID from mlight_db or mremote_db. Returns false
 * if no persisted row exists for `node_id` or if it is a bridged endpoint. */
bool lookup_node_vid_pid(uint64_t node_id, uint16_t *vid_out, uint16_t *pid_out, bool *is_thread_out)
{
    if (node_id == 0) {
        return false;
    }
    zbc_mremote_t rem;
    if (mremote_db_get_by_node(node_id, &rem)) {
        if (vid_out) *vid_out = rem.vendor_id;
        if (pid_out) *pid_out = rem.product_id;
        if (is_thread_out) {
            *is_thread_out = (rem.flags & ZBC_MREMOTE_FLAG_THREAD) != 0 || mctl_node_is_thread(node_id);
        }
        return true;
    }
    uint16_t     ids[CONFIG_ZBC_MAX_MATTER_LIGHTS];
    const size_t n = mlight_db_list_ids(ids, CONFIG_ZBC_MAX_MATTER_LIGHTS);
    for (size_t i = 0; i < n; i++) {
        zbc_mlight_t row;
        if (mlight_db_get(ids[i], &row) && row.node_id == node_id) {
            if (row.flags & ZBC_MLIGHT_BRIDGED) {
                if (is_thread_out) *is_thread_out = false;
                return true;
            }
            if (vid_out) *vid_out = row.vendor_id;
            if (pid_out) *pid_out = row.product_id;
            if (is_thread_out) {
                *is_thread_out = (row.flags & ZBC_MLIGHT_THREAD) != 0 || mctl_node_is_thread(node_id);
            }
            return true;
        }
    }
    return false;
}

const char *validate_thread_node(uint64_t node_id, uint16_t *vid_out, uint16_t *pid_out)
{
    if (!mctl_running() || !mctl_has_fabric()) {
        return "Matter controller is not running";
    }
    if (!thread_mgr_is_started()) {
        return "Thread network is not running";
    }
    if (node_id == 0) {
        return "node_id is required";
    }
    uint16_t vid = 0, pid = 0;
    bool     is_thread = false;
    if (!lookup_node_vid_pid(node_id, &vid, &pid, &is_thread)) {
        return "unknown Matter device";
    }
    if (!is_thread) {
        return "only local Thread devices are updated here";
    }
    if (vid_out) *vid_out = vid;
    if (pid_out) *pid_out = pid;
    return nullptr;
}

/* ----------------------------------------------------- async BDX sender */

class ThreadBdxSender final : public Messaging::ExchangeDelegate, public Messaging::UnsolicitedMessageHandler
{
public:
    CHIP_ERROR Prepare(const ScopedNodeId & peer, const char *file_des, uint32_t total_size)
    {
        AbortAndReset(false, nullptr);

        BitFlags<bdx::TransferControlFlags> flags;
        flags.Set(bdx::TransferControlFlags::kReceiverDrive);
        CHIP_ERROR err = mTransfer.WaitForTransfer(bdx::TransferRole::kSender, flags,
                                                   TOTA_BDX_MAX_BLOCK, kBdxTimeout);
        if (err != CHIP_NO_ERROR) {
            return err;
        }
        mPeer       = peer;
        mTotalSize  = total_size;
        mOffset     = 0;
        mBlockSize  = TOTA_BDX_MAX_BLOCK;
        mActive     = true;
        mWaiting    = false;
        strlcpy(mFileDes, file_des, sizeof(mFileDes));
        StartWatchdog();
        return CHIP_NO_ERROR;
    }

    void AbortAndReset(bool send_abort, const char *fail_reason)
    {
        StopWatchdog();
        if (send_abort && mExchangeCtx != nullptr) {
            if (mTransfer.AbortTransfer(bdx::StatusCode::kUnknown) == CHIP_NO_ERROR) {
                bdx::TransferSession::OutputEvent ev;
                mTransfer.PollOutput(ev, System::SystemClock().GetMonotonicTimestamp());
                if (ev.EventType == bdx::TransferSession::OutputEventType::kMsgToSend) {
                    (void)mExchangeCtx->SendMessage(ev.msgTypeData.ProtocolId,
                                                    ev.msgTypeData.MessageType,
                                                    std::move(ev.MsgData));
                    mExchangeCtx = nullptr;
                }
            }
        }
        mTransfer.Reset();
        if (mExchangeCtx != nullptr) {
            mExchangeCtx->Close();
            mExchangeCtx = nullptr;
        }
        mActive  = false;
        mWaiting = false;
        mPeer    = ScopedNodeId();
        if (fail_reason) {
            MarkFailed(0, fail_reason);
        }
    }

    void OnStreamDataReady()
    {
        if (!mActive || !mWaiting || mExchangeCtx == nullptr) {
            return;
        }
        TryServePendingBlock();
    }

    /* UnsolicitedMessageHandler */
    CHIP_ERROR OnUnsolicitedMessageReceived(const PayloadHeader & payloadHeader,
                                            Messaging::ExchangeDelegate *& newDelegate) override
    {
        (void)payloadHeader;
        newDelegate = this;
        return CHIP_NO_ERROR;
    }

    /* ExchangeDelegate */
    CHIP_ERROR OnMessageReceived(Messaging::ExchangeContext * ec, const PayloadHeader & payloadHeader,
                                 System::PacketBufferHandle && payload) override
    {
        if (!ec) {
            return CHIP_ERROR_INVALID_ARGUMENT;
        }
        const ScopedNodeId peer = ec->GetSessionHandle()->GetPeer();
        if (!mActive || peer != mPeer) {
            ESP_LOGW(TAG, "Ignoring unexpected BDX message from node 0x%016" PRIx64 " (fabric %u)",
                     peer.GetNodeId(), peer.GetFabricIndex());
            return CHIP_ERROR_ACCESS_DENIED;
        }

        if (mExchangeCtx != nullptr && mExchangeCtx != ec) {
            /* Same admitted node opened a fresh BDX exchange (e.g. retry after timeout). */
            ESP_LOGW(TAG, "Node 0x%016" PRIx64 " restarted BDX on a new exchange", peer.GetNodeId());
            mExchangeCtx->Close();
            mExchangeCtx = nullptr;
            mWaiting     = false;
            mTransfer.Reset();
            BitFlags<bdx::TransferControlFlags> flags;
            flags.Set(bdx::TransferControlFlags::kReceiverDrive);
            (void)mTransfer.WaitForTransfer(bdx::TransferRole::kSender, flags,
                                            TOTA_BDX_MAX_BLOCK, kBdxTimeout);
        }
        mExchangeCtx = ec;
        /* Keep exchange alive across both immediate and async (ring-refill) replies. */
        mExchangeCtx->WillSendMessage();

        CHIP_ERROR err = mTransfer.HandleMessageReceived(payloadHeader, std::move(payload),
                                                         System::SystemClock().GetMonotonicTimestamp());
        if (err != CHIP_NO_ERROR) {
            ESP_LOGW(TAG, "BDX HandleMessageReceived error: %" CHIP_ERROR_FORMAT, err.Format());
            AbortAndReset(true, "malformed BDX message");
            return err;
        }
        DrainOutput();
        return CHIP_NO_ERROR;
    }

    void OnResponseTimeout(Messaging::ExchangeContext * ec) override
    {
        ESP_LOGW(TAG, "BDX exchange timed out");
        if (ec == mExchangeCtx) {
            mExchangeCtx = nullptr;
        }
        AbortAndReset(false, "Thread BDX transfer timed out");
    }

    void OnExchangeClosing(Messaging::ExchangeContext * ec) override
    {
        if (ec == mExchangeCtx) {
            if (mWaiting) {
                /* We still held WillSendMessage() ownership: release cleanly. */
                mExchangeCtx->Close();
            }
            mExchangeCtx = nullptr;
        }
    }

private:
    void StartWatchdog()
    {
        DeviceLayer::SystemLayer().StartTimer(System::Clock::Milliseconds32(kBdxWatchdogMs),
                                              WatchdogCb, this);
    }

    void StopWatchdog()
    {
        DeviceLayer::SystemLayer().CancelTimer(WatchdogCb, this);
    }

    static void WatchdogCb(System::Layer *, void * appState)
    {
        static_cast<ThreadBdxSender *>(appState)->OnWatchdog();
    }

    void OnWatchdog()
    {
        if (!mActive) {
            return;
        }
        DrainOutput();
        if (mActive && mWaiting) {
            /* If the stream was cleared or errored out, abort BDX promptly;
             * otherwise re-try serving (which also re-kicks a refill if needed). */
            if (!ota_stream_has_image(OTA_OWNER_THREAD)) {
                AbortAndReset(true, "firmware stream stopped");
                return;
            }
            TryServePendingBlock();
        }
        if (mActive) {
            StartWatchdog();
        }
    }

    void MarkFailed(uint16_t bdx_status, const char *reason)
    {
        portENTER_CRITICAL(&s_mux);
        if (s_xfer.phase == XFER_SENDING) {
            s_xfer.phase       = XFER_FAILED;
            s_xfer.bdx_status  = bdx_status;
            s_xfer.progress_us = esp_timer_get_time();
            strlcpy(s_xfer.fail_reason, reason ? reason : "BDX transfer failed", sizeof(s_xfer.fail_reason));
        }
        portEXIT_CRITICAL(&s_mux);
        ota_stream_xfer_abort(OTA_OWNER_THREAD);
        zbc_state_bump();
    }

    void TryServePendingBlock()
    {
        uint16_t want   = 0;
        bool     is_eof = false;
        if (!tota_bdx_plan_block(mOffset, mTotalSize, mBlockSize, &want, &is_eof)) {
            AbortAndReset(true, "invalid BDX offset");
            return;
        }

        if (want > 0) {
            const ota_read_res_t r = ota_stream_read(OTA_OWNER_THREAD, mOffset, mBlockBuf, want);
            if (r == OTA_READ_WAIT) {
                portENTER_CRITICAL(&s_mux);
                s_wait_stalls++;
                portEXIT_CRITICAL(&s_mux);
                return; /* Stay in mWaiting; on_data_ready will call us back. */
            }
            if (r != OTA_READ_OK) {
                AbortAndReset(true, "firmware stream interrupted");
                return;
            }
        }

        mWaiting = false;
        bdx::TransferSession::BlockData blk;
        blk.Data   = mBlockBuf;
        blk.Length = want;
        blk.IsEof  = is_eof;

        CHIP_ERROR err = mTransfer.PrepareBlock(blk);
        if (err != CHIP_NO_ERROR) {
            ESP_LOGE(TAG, "BDX PrepareBlock failed: %" CHIP_ERROR_FORMAT, err.Format());
            AbortAndReset(true, "BDX PrepareBlock failed");
            return;
        }

        mOffset += want;
        uint8_t log_pct = 0;
        portENTER_CRITICAL(&s_mux);
        if (s_xfer.phase == XFER_SENDING) {
            s_xfer.offset      = mOffset;
            s_xfer.progress_us = esp_timer_get_time();
            const uint32_t pct = s_xfer.size ? (uint32_t)((uint64_t)mOffset * 100 / s_xfer.size) : 100;
            if (pct >= s_xfer.next_log_pct) {
                log_pct             = (uint8_t)pct;
                s_xfer.next_log_pct = (uint8_t)((pct / 10 + 1) * 10);
            }
        }
        portEXIT_CRITICAL(&s_mux);
        if (log_pct) {
            ESP_LOGI(TAG, "Thread node 0x%016" PRIx64 " has %u %% of the image", mPeer.GetNodeId(), log_pct);
        }
        DrainOutput();
    }

    void DrainOutput()
    {
        for (int guard = 0; guard < 16; guard++) {
            bdx::TransferSession::OutputEvent ev;
            mTransfer.PollOutput(ev, System::SystemClock().GetMonotonicTimestamp());
            if (ev.EventType == bdx::TransferSession::OutputEventType::kNone) {
                break;
            }
            switch (ev.EventType) {
            case bdx::TransferSession::OutputEventType::kMsgToSend: {
                if (mExchangeCtx == nullptr) {
                    AbortAndReset(false, "BDX exchange closed");
                    return;
                }
                Messaging::SendFlags flags;
                const bool is_status = ev.msgTypeData.HasMessageType(
                    Protocols::SecureChannel::MsgType::StatusReport);
                if (!is_status) {
                    flags.Set(Messaging::SendMessageFlags::kExpectResponse);
                    mExchangeCtx->SetResponseTimeout(kBdxTimeout);
                }
                CHIP_ERROR err = mExchangeCtx->SendMessage(ev.msgTypeData.ProtocolId,
                                                           ev.msgTypeData.MessageType,
                                                           std::move(ev.MsgData), flags);
                if (err != CHIP_NO_ERROR) {
                    ESP_LOGW(TAG, "BDX SendMessage failed: %" CHIP_ERROR_FORMAT, err.Format());
                    AbortAndReset(false, "failed to send BDX packet");
                    return;
                }
                if (is_status) {
                    mExchangeCtx = nullptr;
                }
                break;
            }
            case bdx::TransferSession::OutputEventType::kInitReceived: {
                const uint64_t start_off = mTransfer.GetStartOffset();
                uint16_t blk = mTransfer.GetTransferBlockSize();
                if (blk == 0 || blk > TOTA_BDX_MAX_BLOCK) {
                    blk = TOTA_BDX_MAX_BLOCK;
                }
                const auto & init = ev.transferInitData;
                const bool des_ok = init.FileDesignator != nullptr &&
                                    init.FileDesLength == strlen(mFileDes) &&
                                    memcmp(init.FileDesignator, mFileDes, init.FileDesLength) == 0;
                if (!des_ok) {
                    ESP_LOGW(TAG, "BDX ReceiveInit unknown file designator");
                    (void)mTransfer.RejectTransfer(bdx::StatusCode::kFileDesignatorUnknown);
                    break;
                }
                if (start_off > mTotalSize) {
                    (void)mTransfer.RejectTransfer(bdx::StatusCode::kStartOffsetNotSupported);
                    break;
                }
                mOffset    = (uint32_t)start_off;
                mBlockSize = blk;

                bdx::TransferSession::TransferAcceptData acc;
                acc.ControlMode  = bdx::TransferControlFlags::kReceiverDrive;
                acc.MaxBlockSize = mBlockSize;
                acc.StartOffset  = start_off;
                acc.Length       = mTotalSize - start_off;
                CHIP_ERROR err   = mTransfer.AcceptTransfer(acc);
                if (err != CHIP_NO_ERROR) {
                    ESP_LOGE(TAG, "BDX AcceptTransfer failed: %" CHIP_ERROR_FORMAT, err.Format());
                    AbortAndReset(true, "BDX AcceptTransfer failed");
                    return;
                }
                portENTER_CRITICAL(&s_mux);
                if (s_xfer.phase == XFER_SENDING) {
                    s_xfer.offset      = mOffset;
                    s_xfer.block_size  = mBlockSize;
                    s_xfer.progress_us = esp_timer_get_time();
                }
                portEXIT_CRITICAL(&s_mux);
                ESP_LOGI(TAG, "BDX accepted for 0x%016" PRIx64 " (block %u B, offset %" PRIu32 "/%" PRIu32 ")",
                         mPeer.GetNodeId(), (unsigned)mBlockSize, mOffset, mTotalSize);
                zbc_state_bump();
                break;
            }
            case bdx::TransferSession::OutputEventType::kQueryWithSkipReceived: {
                const uint64_t skip = ev.bytesToSkip.BytesToSkip;
                if (skip > mTotalSize - mOffset) {
                    AbortAndReset(true, "BDX skip past end of image");
                    return;
                }
                mOffset += (uint32_t)skip;
                mWaiting = true;
                TryServePendingBlock();
                break;
            }
            case bdx::TransferSession::OutputEventType::kQueryReceived:
                mWaiting = true;
                TryServePendingBlock();
                break;
            case bdx::TransferSession::OutputEventType::kAckEOFReceived: {
                ESP_LOGW(TAG, "Thread node 0x%016" PRIx64 " finished BDX download (%" PRIu32 " bytes)",
                         mPeer.GetNodeId(), mTotalSize);
                const uint64_t nid = mPeer.GetNodeId();
                (void)nid;
                AbortAndReset(false, nullptr);
                portENTER_CRITICAL(&s_mux);
                if (s_xfer.phase == XFER_SENDING) {
                    s_xfer.phase       = XFER_DOWNLOADED;
                    s_xfer.offset      = s_xfer.size;
                    s_xfer.progress_us = esp_timer_get_time();
                }
                portEXIT_CRITICAL(&s_mux);
                ota_stream_xfer_end(OTA_OWNER_THREAD);
                zbc_state_bump();
                return;
            }
            case bdx::TransferSession::OutputEventType::kStatusReceived: {
                const uint16_t code = static_cast<uint16_t>(ev.statusData.statusCode);
                ESP_LOGW(TAG, "BDX peer sent StatusReport 0x%04x", code);
                char msg[48];
                snprintf(msg, sizeof(msg), "device stopped BDX transfer (0x%04x)", code);
                AbortAndReset(false, nullptr);
                MarkFailed(code, msg);
                return;
            }
            case bdx::TransferSession::OutputEventType::kTransferTimeout:
                ESP_LOGW(TAG, "BDX TransferSession timeout");
                AbortAndReset(false, "Thread BDX transfer timed out");
                return;
            case bdx::TransferSession::OutputEventType::kInternalError:
                ESP_LOGE(TAG, "BDX internal error");
                AbortAndReset(false, "BDX internal error");
                return;
            default:
                break;
            }
        }
    }

    bdx::TransferSession         mTransfer;
    Messaging::ExchangeContext * mExchangeCtx = nullptr;
    ScopedNodeId                 mPeer;
    bool                         mActive      = false;
    bool                         mWaiting     = false;
    uint32_t                     mTotalSize   = 0;
    uint32_t                     mOffset      = 0;
    uint16_t                     mBlockSize   = TOTA_BDX_MAX_BLOCK;
    char                         mFileDes[24] = {};
    uint8_t                      mBlockBuf[TOTA_BDX_MAX_BLOCK];
};

ThreadBdxSender s_bdx;

/* ------------------------------------------- OTAProviderDelegate (0x0029) */

class ThreadOtaProvider final : public OTAProviderDelegate
{
public:
    void HandleQueryImage(CommandHandler * commandObj, const ConcreteCommandPath & commandPath,
                          const OtaSoftwareUpdateProvider::Commands::QueryImage::DecodableType & commandData) override
    {
        if (!commandObj) {
            return;
        }
        const ScopedNodeId peer = commandObj->GetExchangeContext()->GetSessionHandle()->GetPeer();
        const uint64_t     nid  = peer.GetNodeId();
        const uint16_t     vid  = static_cast<uint16_t>(commandData.vendorID);
        const uint16_t     pid  = commandData.productID;
        const uint32_t     ver  = commandData.softwareVersion;
        const int64_t      now  = esp_timer_get_time();

        bool bdx_sync = false;
        auto proto_it = commandData.protocolsSupported.begin();
        while (proto_it.Next()) {
            if (proto_it.GetValue() == OtaSoftwareUpdateProvider::DownloadProtocolEnum::kBDXSynchronous) {
                bdx_sync = true;
            }
        }

        const bool fabric_ok = mctl::fabric_index() != kUndefinedFabricIndex &&
                               peer.GetFabricIndex() == mctl::fabric_index();
        const bool is_thread = fabric_ok && mctl_node_is_thread(nid);
        const bool have      = ota_stream_has_image(OTA_OWNER_THREAD);
        const bool probing   = ota_stream_is_probing(OTA_OWNER_THREAD);
        const bool held      = ota_stream_is_held();

        tota_admit_in_t in = {};
        in.fabric_ok         = fabric_ok;
        in.is_thread         = is_thread;
        in.has_image         = have;
        in.probing           = probing;
        in.held              = held;
        in.peer_node         = nid;
        in.supports_bdx_sync = bdx_sync;
        in.query_vid         = vid;
        in.query_pid         = pid;
        in.query_sw_ver      = ver;

        portENTER_CRITICAL(&s_mux);
        s_queries++;
        s_last.seen       = true;
        s_last.node_id    = nid;
        s_last.vendor_id  = vid;
        s_last.product_id = pid;
        s_last.sw_version = ver;
        s_last.at_us      = now;
        if (is_thread) {
            tota_wake_clear(s_wake, TOTA_WAKE_ROWS, nid, TOTA_WAKE_NOTIFY);
            node_info_t *info = info_slot_locked(nid, true);
            if (info) {
                info->has_requestor_known = true;
                info->has_requestor       = true;
                info->sw_known            = true;
                info->sw_version          = ver;
                if (commandData.hardwareVersion.HasValue()) {
                    info->hw_known   = true;
                    info->hw_version = commandData.hardwareVersion.Value();
                }
                info->queried_us = now;
            }
        }
        in.has_target      = s_has_target;
        in.target_node     = s_target_node;
        in.other_xfer_busy = (s_xfer.phase == XFER_SENDING && s_xfer.node_id != nid &&
                              now - s_xfer.progress_us < OTA_STREAM_STALL_US);
        in.hdr             = s_hdr;
        portEXIT_CRITICAL(&s_mux);

        const char            *why = nullptr;
        const tota_admit_res_t res = tota_admit_check(&in, &why);

        OtaSoftwareUpdateProvider::Commands::QueryImageResponse::Type rsp;
        if (res != TOTA_ADMIT_OK) {
            portENTER_CRITICAL(&s_mux);
            s_refused++;
            s_last.answer = why;
            portEXIT_CRITICAL(&s_mux);

            if (res == TOTA_ADMIT_BUSY) {
                rsp.status = OtaSoftwareUpdateProvider::StatusEnum::kBusy;
                rsp.delayedActionTime.Emplace(kBusyDelayS);
            } else if (res == TOTA_ADMIT_UNSUP_PROTO) {
                rsp.status = OtaSoftwareUpdateProvider::StatusEnum::kDownloadProtocolNotSupported;
            } else {
                rsp.status = OtaSoftwareUpdateProvider::StatusEnum::kNotAvailable;
            }
            ESP_LOGI(TAG, "QueryImage from 0x%016" PRIx64 " (vid 0x%04x pid 0x%04x ver %" PRIu32 "): %s",
                     nid, vid, pid, ver, why ? why : "refused");
            commandObj->AddResponse(commandPath, rsp);
            zbc_state_bump();
            return;
        }

        uint8_t token[kUpdateTokenLen];
        if (Crypto::DRBG_get_bytes(token, sizeof(token)) != CHIP_NO_ERROR) {
            commandObj->AddStatus(commandPath, Protocols::InteractionModel::Status::Failure);
            return;
        }

        char file_des[24];
        snprintf(file_des, sizeof(file_des), "ota-%" PRIu32, ++s_file_gen);

        char uri_buf[64];
        MutableCharSpan uri_span(uri_buf, sizeof(uri_buf));
        CHIP_ERROR err = bdx::MakeURI(mctl::fabric_own_node(), CharSpan::fromCharString(file_des), uri_span);
        if (err != CHIP_NO_ERROR) {
            ESP_LOGE(TAG, "bdx::MakeURI failed: %" CHIP_ERROR_FORMAT, err.Format());
            commandObj->AddStatus(commandPath, Protocols::InteractionModel::Status::Failure);
            return;
        }

        err = s_bdx.Prepare(peer, file_des, in.hdr.total_size);
        if (err != CHIP_NO_ERROR) {
            ESP_LOGE(TAG, "BDX Prepare failed: %" CHIP_ERROR_FORMAT, err.Format());
            rsp.status = OtaSoftwareUpdateProvider::StatusEnum::kBusy;
            rsp.delayedActionTime.Emplace(kBusyDelayS);
            commandObj->AddResponse(commandPath, rsp);
            return;
        }

        portENTER_CRITICAL(&s_mux);
        memset(&s_xfer, 0, sizeof(s_xfer));
        s_xfer.phase        = XFER_SENDING;
        s_xfer.node_id      = nid;
        s_xfer.from_version = ver;
        s_xfer.to_version   = in.hdr.sw_version;
        strlcpy(s_xfer.to_version_str, in.hdr.sw_version_str, sizeof(s_xfer.to_version_str));
        s_xfer.size         = in.hdr.total_size;
        s_xfer.started_us   = now;
        s_xfer.progress_us  = now;
        s_xfer.next_log_pct = 10;
        memcpy(s_xfer.token, token, sizeof(token));
        strlcpy(s_xfer.file_des, file_des, sizeof(s_xfer.file_des));
        s_last.answer = nullptr;
        portEXIT_CRITICAL(&s_mux);

        ota_stream_xfer_begin(OTA_OWNER_THREAD);
        ota_stream_kick_refill(OTA_OWNER_THREAD, 0, false);

        rsp.status = OtaSoftwareUpdateProvider::StatusEnum::kUpdateAvailable;
        rsp.imageURI.Emplace(uri_span);
        rsp.softwareVersion.Emplace(in.hdr.sw_version);
        rsp.softwareVersionString.Emplace(CharSpan::fromCharString(in.hdr.sw_version_str));
        rsp.updateToken.Emplace(ByteSpan(token, sizeof(token)));
        rsp.userConsentNeeded.Emplace(false);

        ESP_LOGW(TAG, "Thread node 0x%016" PRIx64 " starts downloading v%s (%" PRIu32 " -> %" PRIu32 ", %" PRIu32 " B)",
                 nid, in.hdr.sw_version_str, ver, in.hdr.sw_version, in.hdr.total_size);
        commandObj->AddResponse(commandPath, rsp);
        zbc_state_bump();
    }

    void HandleApplyUpdateRequest(
        CommandHandler * commandObj, const ConcreteCommandPath & commandPath,
        const OtaSoftwareUpdateProvider::Commands::ApplyUpdateRequest::DecodableType & commandData) override
    {
        if (!commandObj) {
            return;
        }
        const ScopedNodeId peer = commandObj->GetExchangeContext()->GetSessionHandle()->GetPeer();
        const uint64_t     nid  = peer.GetNodeId();
        const int64_t      now  = esp_timer_get_time();

        bool ok = false;
        char ver_str[ZBC_MOTA_VER_STR_MAX + 1] = {};
        portENTER_CRITICAL(&s_mux);
        if (mctl::fabric_index() != kUndefinedFabricIndex &&
            peer.GetFabricIndex() == mctl::fabric_index() &&
            (s_xfer.phase == XFER_DOWNLOADED || s_xfer.phase == XFER_SENDING || s_xfer.phase == XFER_APPLYING) &&
            s_xfer.node_id == nid &&
            commandData.newVersion == s_xfer.to_version &&
            commandData.updateToken.data_equal(ByteSpan(s_xfer.token, sizeof(s_xfer.token)))) {
            ok                 = true;
            s_xfer.phase       = XFER_APPLYING;
            s_xfer.offset      = s_xfer.size;
            s_xfer.progress_us = now;
            s_has_target       = false;
            strlcpy(ver_str, s_xfer.to_version_str, sizeof(ver_str));
        }
        portEXIT_CRITICAL(&s_mux);

        if (!ok) {
            ESP_LOGW(TAG, "ApplyUpdateRequest from 0x%016" PRIx64 " did not match active transfer", nid);
            commandObj->AddStatus(commandPath, Protocols::InteractionModel::Status::InvalidCommand);
            return;
        }

        s_bdx.AbortAndReset(false, nullptr);
        ota_stream_xfer_end(OTA_OWNER_THREAD);

        OtaSoftwareUpdateProvider::Commands::ApplyUpdateResponse::Type rsp;
        rsp.action            = OtaSoftwareUpdateProvider::ApplyUpdateActionEnum::kProceed;
        rsp.delayedActionTime = 0;
        ESP_LOGW(TAG, "Thread node 0x%016" PRIx64 " verified v%s (%" PRIu32 ") and is applying it",
                 nid, ver_str, commandData.newVersion);
        commandObj->AddResponse(commandPath, rsp);
        zbc_state_bump();
    }

    void HandleNotifyUpdateApplied(
        CommandHandler * commandObj, const ConcreteCommandPath & commandPath,
        const OtaSoftwareUpdateProvider::Commands::NotifyUpdateApplied::DecodableType & commandData) override
    {
        if (!commandObj) {
            return;
        }
        const ScopedNodeId peer = commandObj->GetExchangeContext()->GetSessionHandle()->GetPeer();
        const uint64_t     nid  = peer.GetNodeId();
        const int64_t      now  = esp_timer_get_time();

        bool matched = false;
        portENTER_CRITICAL(&s_mux);
        if (mctl::fabric_index() != kUndefinedFabricIndex &&
            peer.GetFabricIndex() == mctl::fabric_index() &&
            s_xfer.node_id == nid &&
            (s_xfer.phase == XFER_APPLYING || s_xfer.phase == XFER_DOWNLOADED || s_xfer.phase == XFER_DONE) &&
            commandData.softwareVersion == s_xfer.to_version &&
            commandData.updateToken.data_equal(ByteSpan(s_xfer.token, sizeof(s_xfer.token)))) {
            matched            = true;
            s_xfer.phase       = XFER_DONE;
            s_xfer.progress_us = now;
            node_info_t *info  = info_slot_locked(nid, true);
            if (info) {
                info->sw_known   = true;
                info->sw_version = commandData.softwareVersion;
                if (s_xfer.to_version_str[0]) {
                    strlcpy(info->sw_version_str, s_xfer.to_version_str, sizeof(info->sw_version_str));
                }
                info->read_us = now;
            }
        }
        portEXIT_CRITICAL(&s_mux);

        if (!matched) {
            ESP_LOGW(TAG, "NotifyUpdateApplied from 0x%016" PRIx64 " (ver %" PRIu32 ") did not match",
                     nid, commandData.softwareVersion);
            commandObj->AddStatus(commandPath, Protocols::InteractionModel::Status::InvalidCommand);
            return;
        }

        ESP_LOGW(TAG, "Thread node 0x%016" PRIx64 " confirmed update to %" PRIu32, nid, commandData.softwareVersion);
        commandObj->AddStatus(commandPath, Protocols::InteractionModel::Status::Success);
        zbc_state_bump();
    }
};

ThreadOtaProvider s_provider;

/* ------------------------------------- Endpoint 0 reader & provider announcer */

/* Reads ep0 BasicInformation (SoftwareVersion, SoftwareVersionString, HardwareVersion),
 * Descriptor::ServerList, and OtaSoftwareUpdateRequestor::{UpdatePossible, UpdateState,
 * UpdateStateProgress} over an active CASE session, then self-deletes. */
class Ep0Reader final : public ReadClient::Callback
{
public:
    explicit Ep0Reader(uint64_t node_id) : mNodeId(node_id) {}

    CHIP_ERROR Start(const SessionHandle & session)
    {
        size_t n = 0;
        mPaths[n++] = AttributePathParams(kRootEndpointId, BasicInformation::Id,
                                          BasicInformation::Attributes::SoftwareVersion::Id);
        mPaths[n++] = AttributePathParams(kRootEndpointId, BasicInformation::Id,
                                          BasicInformation::Attributes::SoftwareVersionString::Id);
        mPaths[n++] = AttributePathParams(kRootEndpointId, BasicInformation::Id,
                                          BasicInformation::Attributes::HardwareVersion::Id);
        mPaths[n++] = AttributePathParams(kRootEndpointId, Descriptor::Id,
                                          Descriptor::Attributes::ServerList::Id);
        mPaths[n++] = AttributePathParams(kRootEndpointId, OtaSoftwareUpdateRequestor::Id,
                                          OtaSoftwareUpdateRequestor::Attributes::UpdatePossible::Id);
        mPaths[n++] = AttributePathParams(kRootEndpointId, OtaSoftwareUpdateRequestor::Id,
                                          OtaSoftwareUpdateRequestor::Attributes::UpdateState::Id);
        mPaths[n++] = AttributePathParams(kRootEndpointId, OtaSoftwareUpdateRequestor::Id,
                                          OtaSoftwareUpdateRequestor::Attributes::UpdateStateProgress::Id);

        ReadPrepareParams params(session);
        params.mpAttributePathParamsList    = mPaths;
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

    void OnAttributeData(const ConcreteDataAttributePath & path, TLV::TLVReader * data,
                         const StatusIB & status) override
    {
        if (!data || !status.IsSuccess() || path.mEndpointId != kRootEndpointId) {
            return;
        }
        if (path.mClusterId == BasicInformation::Id) {
            if (path.mAttributeId == BasicInformation::Attributes::SoftwareVersion::Id) {
                if (DataModel::Decode(*data, mSwVer) == CHIP_NO_ERROR) {
                    mSwKnown = true;
                }
            } else if (path.mAttributeId == BasicInformation::Attributes::SoftwareVersionString::Id) {
                CharSpan s;
                if (DataModel::Decode(*data, s) == CHIP_NO_ERROR) {
                    copy_char_span(mSwStr, sizeof(mSwStr), s);
                }
            } else if (path.mAttributeId == BasicInformation::Attributes::HardwareVersion::Id) {
                if (DataModel::Decode(*data, mHwVer) == CHIP_NO_ERROR) {
                    mHwKnown = true;
                }
            }
        } else if (path.mClusterId == Descriptor::Id &&
                   path.mAttributeId == Descriptor::Attributes::ServerList::Id) {
            mHasReqKnown = true;
            if (path.IsListItemOperation()) {
                ClusterId c;
                if (DataModel::Decode(*data, c) == CHIP_NO_ERROR && c == OtaSoftwareUpdateRequestor::Id) {
                    mHasReq = true;
                }
            } else {
                Descriptor::Attributes::ServerList::TypeInfo::DecodableType list;
                if (DataModel::Decode(*data, list) == CHIP_NO_ERROR) {
                    auto it = list.begin();
                    while (it.Next()) {
                        if (it.GetValue() == OtaSoftwareUpdateRequestor::Id) {
                            mHasReq = true;
                        }
                    }
                }
            }
        } else if (path.mClusterId == OtaSoftwareUpdateRequestor::Id) {
            mHasReqKnown = true;
            mHasReq      = true;
            if (path.mAttributeId == OtaSoftwareUpdateRequestor::Attributes::UpdatePossible::Id) {
                if (DataModel::Decode(*data, mUpdatePossible) == CHIP_NO_ERROR) {
                    mUpdatePossibleKnown = true;
                }
            } else if (path.mAttributeId == OtaSoftwareUpdateRequestor::Attributes::UpdateState::Id) {
                OtaSoftwareUpdateRequestor::UpdateStateEnum st;
                if (DataModel::Decode(*data, st) == CHIP_NO_ERROR) {
                    mUpdateState = static_cast<uint8_t>(st);
                }
            } else if (path.mAttributeId == OtaSoftwareUpdateRequestor::Attributes::UpdateStateProgress::Id) {
                DataModel::Nullable<uint8_t> prog;
                if (DataModel::Decode(*data, prog) == CHIP_NO_ERROR) {
                    mUpdateProgress = prog.IsNull() ? -1 : (int8_t)(prog.Value() > 100 ? 100 : prog.Value());
                }
            }
        }
    }

    void OnError(CHIP_ERROR err) override
    {
        ESP_LOGW(TAG, "Read ep0 OTA info for 0x%016" PRIx64 " failed: %" CHIP_ERROR_FORMAT,
                 mNodeId, err.Format());
    }

    void OnDone(ReadClient * client) override
    {
        Platform::Delete(client);
        const int64_t now = esp_timer_get_time();
        bool changed      = false;
        portENTER_CRITICAL(&s_mux);
        if (mSwKnown || mHasReqKnown || mHwKnown) {
            node_info_t *info = info_slot_locked(mNodeId, true);
            if (info) {
                if (mHasReqKnown) {
                    info->has_requestor_known = true;
                    info->has_requestor       = mHasReq;
                }
                if (mSwKnown) {
                    info->sw_known   = true;
                    info->sw_version = mSwVer;
                }
                if (mSwStr[0]) {
                    strlcpy(info->sw_version_str, mSwStr, sizeof(info->sw_version_str));
                }
                if (mHwKnown) {
                    info->hw_known   = true;
                    info->hw_version = mHwVer;
                }
                if (mUpdatePossibleKnown) {
                    info->update_possible_known = true;
                    info->update_possible       = mUpdatePossible;
                }
                info->update_state    = mUpdateState;
                info->update_progress = mUpdateProgress;
                info->read_us         = now;
                changed               = true;
            }
            tota_wake_clear(s_wake, TOTA_WAKE_ROWS, mNodeId, TOTA_WAKE_ASK);
            /* Post-reboot confirmation fallback if the device skipped NotifyUpdateApplied. */
            if (mSwKnown && s_xfer.node_id == mNodeId &&
                (s_xfer.phase == XFER_APPLYING || s_xfer.phase == XFER_DOWNLOADED) &&
                mSwVer == s_xfer.to_version) {
                s_xfer.phase       = XFER_DONE;
                s_xfer.progress_us = now;
                changed            = true;
            }
        }
        portEXIT_CRITICAL(&s_mux);
        if (changed) {
            ESP_LOGI(TAG, "Thread node 0x%016" PRIx64 " firmware: v%s (%" PRIu32 "), ota_req=%d, state=%u, prog=%d",
                     mNodeId, mSwStr[0] ? mSwStr : "?", mSwVer, mHasReq ? 1 : 0,
                     (unsigned)mUpdateState, (int)mUpdateProgress);
            zbc_state_bump();
        }
        Platform::Delete(this);
    }

private:
    uint64_t            mNodeId;
    AttributePathParams mPaths[7];
    bool                mHasReqKnown         = false;
    bool                mHasReq              = false;
    bool                mSwKnown             = false;
    uint32_t            mSwVer               = 0;
    char                mSwStr[ZBC_MOTA_VER_STR_MAX + 1] = {};
    bool                mHwKnown             = false;
    uint16_t            mHwVer               = 0;
    bool                mUpdatePossibleKnown = false;
    bool                mUpdatePossible      = true;
    uint8_t             mUpdateState         = 0;
    int8_t              mUpdateProgress      = -1;
};

void send_announce_on_session(uint64_t node_id, const SessionHandle & session)
{
    const NodeId own_node = mctl::fabric_own_node();
    if (own_node == kUndefinedNodeId) {
        return;
    }
    const uint64_t cfid = mctl::fabric_compressed_id();
    if (cfid != 0) {
        thread_mgr_set_matter_service(cfid, own_node, CHIP_PORT);
    }

    OtaSoftwareUpdateRequestor::Commands::AnnounceOTAProvider::Type cmd;
    cmd.providerNodeID     = own_node;
    cmd.vendorID           = static_cast<VendorId>(mctl::fabric_vendor_id());
    cmd.announcementReason = OtaSoftwareUpdateRequestor::AnnouncementReasonEnum::kUrgentUpdateAvailable;
    cmd.endpoint           = kRootEndpointId;

    CHIP_ERROR err = Controller::InvokeCommandRequest(
        &Server::GetInstance().GetExchangeManager(), session, kRootEndpointId, cmd,
        [node_id](const ConcreteCommandPath &, const StatusIB &, const DataModel::NullObjectType &) {
            ESP_LOGI(TAG, "AnnounceOTAProvider accepted by Thread node 0x%016" PRIx64, node_id);
        },
        [node_id](CHIP_ERROR e) {
            ESP_LOGW(TAG, "AnnounceOTAProvider to 0x%016" PRIx64 " failed: %" CHIP_ERROR_FORMAT,
                     node_id, e.Format());
        });
    if (err != CHIP_NO_ERROR) {
        ESP_LOGW(TAG, "Could not send AnnounceOTAProvider to 0x%016" PRIx64 ": %" CHIP_ERROR_FORMAT,
                 node_id, err.Format());
    }
}

void write_default_provider_then_announce(uint64_t node_id, const SessionHandle & session)
{
    bool already_written = false;
    portENTER_CRITICAL(&s_mux);
    node_info_t *info = info_slot_locked(node_id, false);
    if (info) {
        already_written = info->default_prov_written;
    }
    portEXIT_CRITICAL(&s_mux);

    if (already_written) {
        send_announce_on_session(node_id, session);
        return;
    }

    const NodeId own_node = mctl::fabric_own_node();
    if (own_node == kUndefinedNodeId) {
        return;
    }

    OtaSoftwareUpdateRequestor::Structs::ProviderLocation::Type loc;
    loc.providerNodeID = own_node;
    loc.endpoint       = kRootEndpointId;
    const OtaSoftwareUpdateRequestor::Structs::ProviderLocation::Type list_arr[1] = { loc };
    const DataModel::List<const OtaSoftwareUpdateRequestor::Structs::ProviderLocation::Type> list(list_arr, 1);

    /* Keep session alive until WriteAttribute finishes, then invoke AnnounceOTAProvider. */
    auto holder = Platform::MakeUnique<SessionHolder>();
    if (!holder) {
        send_announce_on_session(node_id, session);
        return;
    }
    holder->Grab(session);
    SessionHolder *raw = holder.get();

    CHIP_ERROR err = Controller::WriteAttribute<OtaSoftwareUpdateRequestor::Attributes::DefaultOTAProviders::TypeInfo>(
        session, kRootEndpointId, list,
        [node_id](const ConcreteAttributePath &) {
            portENTER_CRITICAL(&s_mux);
            node_info_t *i = info_slot_locked(node_id, true);
            if (i) {
                i->default_prov_written = true;
            }
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGI(TAG, "DefaultOTAProviders set on Thread node 0x%016" PRIx64, node_id);
        },
        [node_id](const ConcreteAttributePath *, CHIP_ERROR e) {
            ESP_LOGW(TAG, "DefaultOTAProviders write on 0x%016" PRIx64 " returned %" CHIP_ERROR_FORMAT " (continuing)",
                     node_id, e.Format());
        },
        [node_id, raw](WriteClient *) {
            auto s = raw->Get();
            if (s.HasValue()) {
                send_announce_on_session(node_id, s.Value());
            }
            Platform::Delete(raw);
        });
    if (err == CHIP_NO_ERROR) {
        holder.release();
    } else {
        Platform::Delete(holder.release());
        send_announce_on_session(node_id, session);
    }
}

void run_ep0_read_on_session(uint64_t node_id, const SessionHandle & session)
{
    Ep0Reader *rd = Platform::New<Ep0Reader>(node_id);
    if (!rd) {
        return;
    }
    if (rd->Start(session) != CHIP_NO_ERROR) {
        Platform::Delete(rd);
    }
}

/* Connects to `node_id` via CASE (if matter_ctl does not already hold an active
 * session) to perform an ep0 read and/or AnnounceOTAProvider, then self-deletes. */
struct NodeSessionOp {
    uint64_t node_id;
    uint8_t  flags; /* TOTA_WAKE_ASK | TOTA_WAKE_NOTIFY */
    Callback::Callback<OnDeviceConnected>         on_conn;
    Callback::Callback<OnDeviceConnectionFailure> on_fail;

    NodeSessionOp(uint64_t nid, uint8_t f)
        : node_id(nid), flags(f), on_conn(OnConn, this), on_fail(OnFail, this) {}

    static void OnConn(void * ctx, Messaging::ExchangeManager &, const SessionHandle & session)
    {
        auto *op = static_cast<NodeSessionOp *>(ctx);
        if (op->flags & TOTA_WAKE_ASK) {
            run_ep0_read_on_session(op->node_id, session);
        }
        if (op->flags & TOTA_WAKE_NOTIFY) {
            write_default_provider_then_announce(op->node_id, session);
        }
        Platform::Delete(op);
    }

    static void OnFail(void * ctx, const ScopedNodeId &, CHIP_ERROR err)
    {
        auto *op = static_cast<NodeSessionOp *>(ctx);
        ESP_LOGW(TAG, "Thread OTA session to 0x%016" PRIx64 " failed (%" CHIP_ERROR_FORMAT ")%s",
                 op->node_id, err.Format(),
                 mctl_node_is_icd(op->node_id) ? "; armed for next wake" : "");
        Platform::Delete(op);
    }
};

void dispatch_node_op_chip(uint64_t node_id, uint8_t flags)
{
    if (mctl::fabric_index() == kUndefinedFabricIndex) {
        return;
    }
    /* For sleepy ICD remotes, always arm wake retry for 10 min so a button press
     * delivers the read/announce if the direct attempt misses the wake window. */
    if (mctl_node_is_icd(node_id)) {
        portENTER_CRITICAL(&s_mux);
        tota_wake_arm(s_wake, TOTA_WAKE_ROWS, node_id, flags, esp_timer_get_time());
        portEXIT_CRITICAL(&s_mux);
    }

    SessionHolder existing;
    if (mctl::node_active_session(node_id, existing)) {
        auto s = existing.Get();
        if (s.HasValue()) {
            if (flags & TOTA_WAKE_ASK) {
                run_ep0_read_on_session(node_id, s.Value());
            }
            if (flags & TOTA_WAKE_NOTIFY) {
                write_default_provider_then_announce(node_id, s.Value());
            }
            return;
        }
    }

    auto *op = Platform::New<NodeSessionOp>(node_id, flags);
    if (!op) {
        return;
    }
    Server::GetInstance().GetCASESessionManager()->FindOrEstablishSession(
        ScopedNodeId(node_id, mctl::fabric_index()), &op->on_conn, &op->on_fail);
}

struct work_op_t {
    uint64_t node_id;
    uint8_t  flags;
};

void node_op_work(intptr_t arg)
{
    auto *w = reinterpret_cast<work_op_t *>(arg);
    if (w) {
        dispatch_node_op_chip(w->node_id, w->flags);
        Platform::Delete(w);
    }
}

void schedule_node_op(uint64_t node_id, uint8_t flags)
{
    auto *w = Platform::New<work_op_t>();
    if (!w) {
        return;
    }
    w->node_id = node_id;
    w->flags   = flags;
    if (DeviceLayer::PlatformMgr().ScheduleWork(node_op_work, reinterpret_cast<intptr_t>(w)) != CHIP_NO_ERROR) {
        Platform::Delete(w);
    }
}

void schedule_notify(uint64_t node_id) { schedule_node_op(node_id, TOTA_WAKE_NOTIFY); }
void schedule_ask(uint64_t node_id)    { schedule_node_op(node_id, TOTA_WAKE_ASK); }

void bdx_data_ready_work(intptr_t)
{
    s_bdx.OnStreamDataReady();
}

void schedule_bdx_data_ready()
{
    (void)DeviceLayer::PlatformMgr().ScheduleWork(bdx_data_ready_work, 0);
}

struct bdx_abort_req_t {
    bool mark_failed;
    char reason[64];
};

void bdx_abort_work(intptr_t arg)
{
    auto *r = reinterpret_cast<bdx_abort_req_t *>(arg);
    s_bdx.AbortAndReset(true, (r && r->mark_failed) ? r->reason : nullptr);
    Platform::Delete(r);
}

void schedule_bdx_abort(bool mark_failed, const char *reason)
{
    auto *r = Platform::New<bdx_abort_req_t>();
    if (!r) {
        return;
    }
    r->mark_failed = mark_failed;
    r->reason[0]   = '\0';
    if (reason) {
        strlcpy(r->reason, reason, sizeof(r->reason));
    }
    if (DeviceLayer::PlatformMgr().ScheduleWork(bdx_abort_work, reinterpret_cast<intptr_t>(r)) != CHIP_NO_ERROR) {
        Platform::Delete(r);
    }
}

/* ----------------------------------------------------- ota_stream hooks */

void thread_stream_accepted(void *ctx)
{
    const auto *req = static_cast<const start_req_t *>(ctx);
    portENTER_CRITICAL(&s_mux);
    s_expect       = req->expect;
    s_has_target   = req->node_id != 0;
    s_target_node  = req->node_id;
    s_probe_err[0] = '\0';
    s_wait_stalls  = 0;
    s_xfer.phase   = XFER_NONE;
    portEXIT_CRITICAL(&s_mux);
}

const char *thread_stream_parse_header(const uint8_t *buf, size_t have, uint32_t remote_total,
                                       uint32_t *base_offset_out, uint32_t *total_out, void *ctx)
{
    (void)ctx;
    zbc_mota_expect_t exp;
    portENTER_CRITICAL(&s_mux);
    exp = s_expect;
    portEXIT_CRITICAL(&s_mux);

    zbc_mota_hdr_t hdr = {};
    const char *why = zbc_mota_header_parse(buf, have, remote_total, &hdr);
    if (!why) {
        why = zbc_mota_check_expected(&hdr, &exp);
    }
    if (why) {
        return why;
    }

    portENTER_CRITICAL(&s_mux);
    s_hdr = hdr;
    portEXIT_CRITICAL(&s_mux);

    *base_offset_out = 0;
    *total_out       = hdr.total_size;
    return nullptr;
}

void thread_stream_url_ready(void *ctx, uint32_t pieces_buffered)
{
    (void)ctx;
    zbc_mota_hdr_t hdr;
    uint64_t       target = 0;
    portENTER_CRITICAL(&s_mux);
    hdr            = s_hdr;
    target         = s_has_target ? s_target_node : 0;
    s_probe_err[0] = '\0';
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "Streaming Matter image: vid 0x%04x, pid 0x%04x, v%s (%" PRIu32 "), %" PRIu32 " B (%" PRIu32 " KB buffered)",
             hdr.vendor_id, hdr.product_id, hdr.sw_version_str, hdr.sw_version, hdr.total_size, pieces_buffered);
    if (target != 0) {
        schedule_notify(target);
    }
}

void thread_stream_data_ready()
{
    schedule_bdx_data_ready();
}

void thread_stream_probe_failed(const char *why)
{
    portENTER_CRITICAL(&s_mux);
    strlcpy(s_probe_err, why ? why : "download failed", sizeof(s_probe_err));
    portEXIT_CRITICAL(&s_mux);
}

void thread_stream_evicted()
{
    portENTER_CRITICAL(&s_mux);
    s_has_target   = false;
    s_target_node  = 0;
    s_xfer.phase   = XFER_NONE;
    s_probe_err[0] = '\0';
    portEXIT_CRITICAL(&s_mux);
    schedule_bdx_abort(false, nullptr);
}

const ota_stream_ops_t s_stream_ops = {
    .on_accepted     = thread_stream_accepted,
    .parse_header    = thread_stream_parse_header,
    .on_url_ready    = thread_stream_url_ready,
    .on_data_ready   = thread_stream_data_ready,
    .on_probe_failed = thread_stream_probe_failed,
    .on_evicted      = thread_stream_evicted,
};

/* ------------------------------------------- CSA MainNet DCL JSON client */

int dcl_http_get_json(const char *url, char *buf, size_t cap, int *status_out)
{
    esp_http_client_config_t cfg = {};
    cfg.url                   = url;
    cfg.method                = HTTP_METHOD_GET;
    cfg.timeout_ms            = 12000;
    cfg.buffer_size           = 1024;
    cfg.buffer_size_tx        = 512;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return -1;
    }
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return -1;
    }
    (void)esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status_out) {
        *status_out = status;
    }
    int total = 0;
    if (status == 200) {
        while (total < (int)cap - 1) {
            int r = esp_http_client_read(client, buf + total, (int)(cap - 1 - (size_t)total));
            if (r < 0) {
                total = -1;
                break;
            }
            if (r == 0) {
                break;
            }
            total += r;
        }
        if (total >= 0) {
            buf[total] = '\0';
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return total;
}

bool json_u32_field(const cJSON *obj, const char *key, uint32_t *out)
{
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!j) {
        return false;
    }
    if (cJSON_IsNumber(j) && j->valuedouble >= 0.0 && j->valuedouble <= 4294967295.0) {
        *out = (uint32_t)j->valuedouble;
        return true;
    }
    if (cJSON_IsString(j) && j->valuestring) {
        return zbc_mota_parse_u32_str(j->valuestring, out);
    }
    return false;
}

void dcl_check_job(void *ctx)
{
    (void)ctx;
    uint64_t node_id = 0;
    uint16_t vid = 0, pid = 0;
    uint32_t cur_ver = 0;

    portENTER_CRITICAL(&s_mux);
    node_id = s_check.node_id;
    vid     = s_check.vendor_id;
    pid     = s_check.product_id;
    cur_ver = s_check.current_ver;
    portEXIT_CRITICAL(&s_mux);

    char *buf = static_cast<char *>(malloc(kDclMaxJsonBytes));
    if (!buf) {
        portENTER_CRITICAL(&s_mux);
        s_check.state = CHK_ERROR;
        strlcpy(s_check.error, "out of memory querying DCL", sizeof(s_check.error));
        s_check.at_us = esp_timer_get_time();
        portEXIT_CRITICAL(&s_mux);
        zbc_state_bump();
        return;
    }

    char url[160];
    snprintf(url, sizeof(url), "%s/%u/%u", kDclVersionsUrl, (unsigned)vid, (unsigned)pid);
    int status = 0;
    int len    = dcl_http_get_json(url, buf, kDclMaxJsonBytes, &status);

    if (status == 404) {
        free(buf);
        portENTER_CRITICAL(&s_mux);
        s_check.state     = CHK_DONE;
        s_check.available = false;
        s_check.error[0]  = '\0';
        s_check.at_us     = esp_timer_get_time();
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGI(TAG, "DCL has no firmware entries for vid 0x%04x pid 0x%04x", vid, pid);
        zbc_state_bump();
        return;
    }
    if (len <= 0 || status != 200) {
        free(buf);
        portENTER_CRITICAL(&s_mux);
        s_check.state = CHK_ERROR;
        if (status > 0) {
            snprintf(s_check.error, sizeof(s_check.error), "CSA DCL answered HTTP %d", status);
        } else {
            strlcpy(s_check.error, "could not reach CSA DCL", sizeof(s_check.error));
        }
        s_check.at_us = esp_timer_get_time();
        portEXIT_CRITICAL(&s_mux);
        zbc_state_bump();
        return;
    }

    uint32_t versions[32];
    size_t   ver_count = 0;
    cJSON   *root      = cJSON_ParseWithLength(buf, (size_t)len);
    if (!root) {
        free(buf);
        portENTER_CRITICAL(&s_mux);
        s_check.state = CHK_ERROR;
        strlcpy(s_check.error, "could not parse CSA DCL version list", sizeof(s_check.error));
        s_check.at_us = esp_timer_get_time();
        portEXIT_CRITICAL(&s_mux);
        zbc_state_bump();
        return;
    }
    const cJSON *mvers = cJSON_GetObjectItemCaseSensitive(root, "modelVersions");
    const cJSON *arr   = cJSON_GetObjectItemCaseSensitive(mvers, "softwareVersions");
    if (cJSON_IsArray(arr)) {
        const int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n && ver_count < sizeof(versions) / sizeof(versions[0]); i++) {
            const cJSON *item = cJSON_GetArrayItem(arr, i);
            uint32_t v = 0;
            if (cJSON_IsNumber(item) && item->valuedouble >= 0.0 && item->valuedouble <= 4294967295.0) {
                v = (uint32_t)item->valuedouble;
                versions[ver_count++] = v;
            } else if (cJSON_IsString(item) && zbc_mota_parse_u32_str(item->valuestring, &v)) {
                versions[ver_count++] = v;
            }
        }
    }
    cJSON_Delete(root);

    const size_t newer = zbc_mota_dcl_sort_candidates(versions, ver_count, cur_ver);
    bool               found = false;
    zbc_mota_dcl_ver_t best  = {};
    bool               io_err = false;

    for (size_t i = 0; i < newer && i < kDclMaxProbeVers && !found; i++) {
        snprintf(url, sizeof(url), "%s/%u/%u/%" PRIu32,
                 kDclVersionsUrl, (unsigned)vid, (unsigned)pid, versions[i]);
        status = 0;
        len    = dcl_http_get_json(url, buf, kDclMaxJsonBytes, &status);
        if (len <= 0 || status != 200) {
            if (status != 404) {
                io_err = true;
            }
            continue;
        }
        cJSON *vroot = cJSON_ParseWithLength(buf, (size_t)len);
        if (!vroot) {
            continue;
        }
        const cJSON *mv = cJSON_GetObjectItemCaseSensitive(vroot, "modelVersion");
        if (cJSON_IsObject(mv)) {
            zbc_mota_dcl_ver_t cand = {};
            uint32_t u = 0;
            cand.vendor_id  = json_u32_field(mv, "vid", &u) ? (uint16_t)u : vid;
            cand.product_id = json_u32_field(mv, "pid", &u) ? (uint16_t)u : pid;
            cand.sw_version = json_u32_field(mv, "softwareVersion", &u) ? u : versions[i];
            const cJSON *sv_valid = cJSON_GetObjectItemCaseSensitive(mv, "softwareVersionValid");
            cand.valid = cJSON_IsBool(sv_valid) && cJSON_IsTrue(sv_valid);
            if (json_u32_field(mv, "minApplicableSoftwareVersion", &u)) {
                cand.has_min_applicable = true;
                cand.min_applicable     = u;
            }
            if (json_u32_field(mv, "maxApplicableSoftwareVersion", &u)) {
                cand.has_max_applicable = true;
                cand.max_applicable     = u;
            }
            (void)json_u32_field(mv, "otaFileSize", &cand.file_size);
            const cJSON *s;
            s = cJSON_GetObjectItemCaseSensitive(mv, "softwareVersionString");
            if (cJSON_IsString(s) && s->valuestring) {
                strlcpy(cand.sw_version_str, s->valuestring, sizeof(cand.sw_version_str));
            }
            s = cJSON_GetObjectItemCaseSensitive(mv, "otaUrl");
            if (cJSON_IsString(s) && s->valuestring) {
                strlcpy(cand.ota_url, s->valuestring, sizeof(cand.ota_url));
            }
            s = cJSON_GetObjectItemCaseSensitive(mv, "releaseNotesUrl");
            if (cJSON_IsString(s) && s->valuestring) {
                strlcpy(cand.release_notes_url, s->valuestring, sizeof(cand.release_notes_url));
            }
            if (zbc_mota_dcl_applies(&cand, vid, pid, cur_ver)) {
                best  = cand;
                found = true;
            }
        }
        cJSON_Delete(vroot);
    }
    free(buf);

    portENTER_CRITICAL(&s_mux);
    if (s_check.node_id == node_id) {
        if (found) {
            s_check.state     = CHK_DONE;
            s_check.available = true;
            s_check.cand      = best;
            s_check.error[0]  = '\0';
        } else if (io_err) {
            s_check.state     = CHK_ERROR;
            s_check.available = false;
            strlcpy(s_check.error, "could not fetch firmware details from CSA DCL", sizeof(s_check.error));
        } else {
            s_check.state     = CHK_DONE;
            s_check.available = false;
            s_check.error[0]  = '\0';
        }
        s_check.at_us = esp_timer_get_time();
    }
    portEXIT_CRITICAL(&s_mux);

    if (found) {
        ESP_LOGI(TAG, "DCL update for 0x%016" PRIx64 ": v%s (%" PRIu32 "), %" PRIu32 " B",
                 node_id, best.sw_version_str, best.sw_version, best.file_size);
    } else {
        ESP_LOGI(TAG, "DCL check for 0x%016" PRIx64 " (vid 0x%04x pid 0x%04x cur %" PRIu32 "): %s",
                 node_id, vid, pid, cur_ver, io_err ? "error" : "up to date");
    }
    zbc_state_bump();
}

const char *state_name(const ota_stream_stats_t *st, const xfer_t *xfer, int64_t now)
{
    if (st->probing) {
        return "fetching";
    }
    if (xfer->phase == XFER_SENDING) {
        return (now - xfer->progress_us < OTA_STREAM_STALL_US) ? "serving" : "stalled";
    }
    if (xfer->phase == XFER_DOWNLOADED || xfer->phase == XFER_APPLYING) {
        return "applying";
    }
    if (xfer->phase == XFER_DONE) {
        return "finished";
    }
    if (xfer->phase == XFER_FAILED) {
        return "failed";
    }
    if (!st->have) {
        return "idle";
    }
    return "ready";
}

} // namespace

/* ------------------------------------------- Internal mctl C++ hooks */

namespace mctl {

void thread_ota_start()
{
    CHIP_ERROR err = Server::GetInstance().GetExchangeManager().RegisterUnsolicitedMessageHandlerForProtocol(
        Protocols::BDX::Id, &s_bdx);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Could not register Thread OTA BDX handler: %" CHIP_ERROR_FORMAT, err.Format());
    } else {
        ESP_LOGI(TAG, "Matter Thread OTA Provider & BDX responder ready");
    }
}

void thread_ota_note_discovered(NodeId node, bool has_ota_req,
                                bool sw_known, uint32_t sw_ver, const char *sw_str,
                                bool hw_known, uint16_t hw_ver)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    node_info_t *info = info_slot_locked(node, true);
    if (info) {
        info->has_requestor_known = true;
        info->has_requestor       = has_ota_req;
        if (sw_known) {
            info->sw_known   = true;
            info->sw_version = sw_ver;
        }
        if (sw_str && sw_str[0]) {
            strlcpy(info->sw_version_str, sw_str, sizeof(info->sw_version_str));
        }
        if (hw_known) {
            info->hw_known   = true;
            info->hw_version = hw_ver;
        }
        info->read_us = now;
    }
    portEXIT_CRITICAL(&s_mux);
}

void thread_ota_on_node_awake(NodeId node, const SessionHandle *session, bool sub_established)
{
    const int64_t now        = esp_timer_get_time();
    bool          want_read  = false;
    uint8_t       wake_flags = 0;

    portENTER_CRITICAL(&s_mux);
    node_info_t *info = info_slot_locked(node, false);
    if (sub_established) {
        const bool confirming = (s_xfer.node_id == node &&
                                 (s_xfer.phase == XFER_APPLYING || s_xfer.phase == XFER_DOWNLOADED));
        if (!info || !info->sw_known || confirming) {
            want_read = true;
        }
    }
    wake_flags = tota_wake_heard(s_wake, TOTA_WAKE_ROWS, node, now);
    portEXIT_CRITICAL(&s_mux);

    if (want_read) {
        wake_flags |= TOTA_WAKE_ASK;
    }
    if (wake_flags == 0) {
        return;
    }
    if (session && (*session)->IsActiveSession()) {
        if (wake_flags & TOTA_WAKE_ASK) {
            run_ep0_read_on_session(node, *session);
        }
        if (wake_flags & TOTA_WAKE_NOTIFY) {
            write_default_provider_then_announce(node, *session);
        }
    } else {
        dispatch_node_op_chip(node, wake_flags);
    }
}

void thread_ota_note_node_removed(NodeId node)
{
    bool abort_bdx = false;
    portENTER_CRITICAL(&s_mux);
    for (size_t i = 0; i < kMaxNodes; i++) {
        if (s_info[i].used && s_info[i].node_id == node) {
            memset(&s_info[i], 0, sizeof(s_info[i]));
        }
    }
    tota_wake_clear(s_wake, TOTA_WAKE_ROWS, node, TOTA_WAKE_ASK | TOTA_WAKE_NOTIFY);
    if (s_has_target && s_target_node == node) {
        s_has_target  = false;
        s_target_node = 0;
    }
    if (s_xfer.node_id == node && s_xfer.phase == XFER_SENDING) {
        s_xfer.phase = XFER_NONE;
        abort_bdx    = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (abort_bdx) {
        s_bdx.AbortAndReset(false, nullptr);
        ota_stream_xfer_abort(OTA_OWNER_THREAD);
    }
}

} // namespace mctl

/* ---------------------------------------------------------- Public C API */

extern "C" {

void *thread_ota_provider_delegate(void)
{
    return static_cast<OTAProviderDelegate *>(&s_provider);
}

const char *thread_ota_start_url(uint64_t node_id, const char *url, const zbc_mota_expect_t *expect)
{
    uint16_t    vid = 0, pid = 0;
    const char *why = validate_thread_node(node_id, &vid, &pid);
    if (why) {
        return why;
    }

    start_req_t req = {};
    req.node_id     = node_id;
    if (expect) {
        req.expect = *expect;
    }
    /* Always enforce the target Thread device's VID/PID (and current version when known). */
    if (vid != 0) {
        req.expect.has_vendor = true;
        req.expect.vendor_id  = vid;
    }
    if (pid != 0) {
        req.expect.has_product = true;
        req.expect.product_id  = pid;
    }
    portENTER_CRITICAL(&s_mux);
    const node_info_t *info = info_slot_locked(node_id, false);
    if (info && info->sw_known && !req.expect.has_current_version) {
        req.expect.has_current_version = true;
        req.expect.current_version     = info->sw_version;
    }
    portEXIT_CRITICAL(&s_mux);

    return ota_stream_start_url(OTA_OWNER_THREAD, &s_stream_ops, url, ZBC_MOTA_HDR_MAX, &req);
}

const char *thread_ota_start_push(uint64_t node_id, const uint8_t *hdr_bytes, size_t hdr_len,
                                  zbc_mota_hdr_t *hdr_out)
{
    uint16_t    vid = 0, pid = 0;
    const char *why = validate_thread_node(node_id, &vid, &pid);
    if (why) {
        return why;
    }

    zbc_mota_hdr_t hdr = {};
    why = zbc_mota_header_parse(hdr_bytes, hdr_len, 0, &hdr);
    if (why) {
        return why;
    }

    zbc_mota_expect_t exp = {};
    if (vid != 0) {
        exp.has_vendor = true;
        exp.vendor_id  = vid;
    }
    if (pid != 0) {
        exp.has_product = true;
        exp.product_id  = pid;
    }
    portENTER_CRITICAL(&s_mux);
    const node_info_t *info = info_slot_locked(node_id, false);
    if (info && info->sw_known) {
        exp.has_current_version = true;
        exp.current_version     = info->sw_version;
    }
    portEXIT_CRITICAL(&s_mux);

    why = zbc_mota_check_expected(&hdr, &exp);
    if (why) {
        return why;
    }

    const char *no = ota_stream_start_push(OTA_OWNER_THREAD, &s_stream_ops, hdr.total_size);
    if (no) {
        return no;
    }

    portENTER_CRITICAL(&s_mux);
    s_hdr          = hdr;
    s_has_target   = true;
    s_target_node  = node_id;
    s_probe_err[0] = '\0';
    s_wait_stalls  = 0;
    s_xfer.phase   = XFER_NONE;
    portEXIT_CRITICAL(&s_mux);

    if (hdr_out) {
        *hdr_out = hdr;
    }
    ESP_LOGI(TAG, "Local Matter image stream for 0x%016" PRIx64 ": vid 0x%04x, pid 0x%04x, v%s (%" PRIu32 "), %" PRIu32 " B",
             node_id, hdr.vendor_id, hdr.product_id, hdr.sw_version_str, hdr.sw_version, hdr.total_size);
    zbc_state_bump();
    return nullptr;
}

esp_err_t thread_ota_handle_chunk(httpd_req_t *req, uint32_t offset)
{
    return ota_stream_handle_chunk(OTA_OWNER_THREAD, req, offset, thread_ota_status_json);
}

void thread_ota_forget(void)
{
    portENTER_CRITICAL(&s_mux);
    s_has_target   = false;
    s_target_node  = 0;
    s_xfer.phase   = XFER_NONE;
    s_probe_err[0] = '\0';
    memset(s_wake, 0, sizeof(s_wake));
    portEXIT_CRITICAL(&s_mux);

    schedule_bdx_abort(false, nullptr);
    ota_stream_clear(OTA_OWNER_THREAD);
    ESP_LOGI(TAG, "Thread device firmware stream cleared");
    zbc_state_bump();
}

const char *thread_ota_set_target(uint64_t node_id)
{
    if (node_id != 0) {
        const char *why = validate_thread_node(node_id, nullptr, nullptr);
        if (why) {
            return why;
        }
        if (!ota_stream_has_image(OTA_OWNER_THREAD)) {
            return "no Thread firmware image is ready";
        }
    }
    bool stopped = false;
    portENTER_CRITICAL(&s_mux);
    s_has_target  = node_id != 0;
    s_target_node = node_id;
    if (s_xfer.phase == XFER_SENDING && (node_id == 0 || s_xfer.node_id != node_id)) {
        stopped      = true;
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
    if (stopped) {
        schedule_bdx_abort(false, nullptr);
        ota_stream_xfer_abort(OTA_OWNER_THREAD);
    }
    zbc_state_bump();
    return nullptr;
}

const char *thread_ota_notify(uint64_t node_id)
{
    const char *why = validate_thread_node(node_id, nullptr, nullptr);
    if (why) {
        return why;
    }
    if (!ota_stream_has_image(OTA_OWNER_THREAD)) {
        return "no Thread firmware image is ready";
    }
    portENTER_CRITICAL(&s_mux);
    s_has_target  = true;
    s_target_node = node_id;
    if (s_xfer.phase != XFER_SENDING || s_xfer.node_id != node_id) {
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
    schedule_notify(node_id);
    zbc_state_bump();
    return nullptr;
}

const char *thread_ota_ask(uint64_t node_id)
{
    const char *why = validate_thread_node(node_id, nullptr, nullptr);
    if (why) {
        return why;
    }
    schedule_ask(node_id);
    return nullptr;
}

const char *thread_ota_check(uint64_t node_id)
{
    uint16_t    vid = 0, pid = 0;
    const char *why = validate_thread_node(node_id, &vid, &pid);
    if (why) {
        return why;
    }
    if (vid == 0 || pid == 0) {
        return "device vendor or product id is unknown";
    }

    bool     sw_known = false;
    uint32_t cur_ver  = 0;
    portENTER_CRITICAL(&s_mux);
    const node_info_t *info = info_slot_locked(node_id, false);
    if (info && info->sw_known) {
        sw_known = true;
        cur_ver  = info->sw_version;
    }
    portEXIT_CRITICAL(&s_mux);

    if (!sw_known) {
        return "device software version is not known yet; read it first";
    }

    portENTER_CRITICAL(&s_mux);
    if (s_check.state == CHK_RUNNING) {
        portEXIT_CRITICAL(&s_mux);
        return "an update check is running right now";
    }
    memset(&s_check, 0, sizeof(s_check));
    s_check.state       = CHK_RUNNING;
    s_check.node_id     = node_id;
    s_check.vendor_id   = vid;
    s_check.product_id  = pid;
    s_check.current_ver = cur_ver;
    s_check.at_us       = esp_timer_get_time();
    portEXIT_CRITICAL(&s_mux);

    const char *no = ota_stream_run_oneshot(OTA_OWNER_THREAD, dcl_check_job, nullptr);
    if (no) {
        portENTER_CRITICAL(&s_mux);
        s_check.state = CHK_IDLE;
        portEXIT_CRITICAL(&s_mux);
        return no;
    }
    zbc_state_bump();
    return nullptr;
}

cJSON *thread_ota_status_json(void)
{
    const int64_t now = esp_timer_get_time();

    portENTER_CRITICAL(&s_mux);
    const zbc_mota_hdr_t hdr        = s_hdr;
    const bool           has_target = s_has_target;
    const uint64_t       target     = s_target_node;
    const xfer_t         xfer       = s_xfer;
    const last_query_t   last       = s_last;
    const uint32_t       queries    = s_queries;
    const uint32_t       refused    = s_refused;
    const uint32_t       stalls     = s_wait_stalls;
    const check_t        chk        = s_check;
    char                 probe_err[sizeof(s_probe_err)];
    memcpy(probe_err, s_probe_err, sizeof(probe_err));
    bool     dev_ver_known = false;
    uint32_t dev_ver       = 0;
    char     dev_ver_str[ZBC_MOTA_VER_STR_MAX + 1] = {};
    if (xfer.phase != XFER_NONE) {
        const node_info_t *ni = info_slot_locked(xfer.node_id, false);
        if (ni && ni->sw_known) {
            dev_ver_known = true;
            dev_ver       = ni->sw_version;
            strlcpy(dev_ver_str, ni->sw_version_str, sizeof(dev_ver_str));
        }
    }
    portEXIT_CRITICAL(&s_mux);

    ota_stream_stats_t st;
    const uint32_t     cursor = xfer.phase == XFER_SENDING ? xfer.offset : 0;
    ota_stream_get_stats(OTA_OWNER_THREAD, cursor, &st);

    const char *state = state_name(&st, &xfer, now);
    const char *err   = st.error[0] ? st.error : (probe_err[0] ? probe_err : xfer.fail_reason);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", state);
    cJSON_AddNumberToObject(o, "ring", st.ring_bytes);
    cJSON_AddNumberToObject(o, "buffered", st.buffered);
    if (st.src == OTA_SRC_URL) {
        cJSON_AddStringToObject(o, "source", "url");
    } else if (st.src == OTA_SRC_PUSH) {
        cJSON_AddStringToObject(o, "source", "push");
    } else {
        cJSON_AddNullToObject(o, "source");
    }

    if (st.have) {
        cJSON *img = cJSON_AddObjectToObject(o, "image");
        cJSON_AddNumberToObject(img, "vendor_id", hdr.vendor_id);
        cJSON_AddNumberToObject(img, "product_id", hdr.product_id);
        cJSON_AddNumberToObject(img, "software_version", hdr.sw_version);
        cJSON_AddStringToObject(img, "software_version_string", hdr.sw_version_str);
        cJSON_AddNumberToObject(img, "size", hdr.total_size);
        if (hdr.release_notes_url[0]) {
            cJSON_AddStringToObject(img, "release_notes_url", hdr.release_notes_url);
        } else {
            cJSON_AddNullToObject(img, "release_notes_url");
        }
    } else {
        cJSON_AddNullToObject(o, "image");
    }

    if (err && err[0]) {
        cJSON_AddStringToObject(o, "error", err);
    } else {
        cJSON_AddNullToObject(o, "error");
    }

    char nid[17];
    if (has_target && target != 0) {
        fmt_node_id(target, nid);
        cJSON_AddStringToObject(o, "target", nid);
    } else {
        cJSON_AddNullToObject(o, "target");
    }

    if (st.need) {
        cJSON_AddNumberToObject(o, "need_offset", st.need_offset);
        cJSON_AddNumberToObject(o, "need_len", st.need_len);
    } else {
        cJSON_AddNullToObject(o, "need_offset");
        cJSON_AddNullToObject(o, "need_len");
    }
    cJSON_AddNumberToObject(o, "fetches", st.fetches);
    cJSON_AddNumberToObject(o, "fetch_errors", st.fetch_errors);
    cJSON_AddNumberToObject(o, "wait_stalls", stalls);

    if (xfer.phase != XFER_NONE) {
        cJSON *t = cJSON_AddObjectToObject(o, "transfer");
        fmt_node_id(xfer.node_id, nid);
        cJSON_AddStringToObject(t, "node_id", nid);
        cJSON_AddNumberToObject(t, "from_version", xfer.from_version);
        cJSON_AddNumberToObject(t, "to_version", xfer.to_version);
        cJSON_AddStringToObject(t, "to_version_string", xfer.to_version_str);
        if (dev_ver_known) {
            cJSON_AddNumberToObject(t, "device_version", dev_ver);
            cJSON_AddStringToObject(t, "device_version_string", dev_ver_str);
        } else {
            cJSON_AddNullToObject(t, "device_version");
            cJSON_AddNullToObject(t, "device_version_string");
        }
        cJSON_AddNumberToObject(t, "offset", xfer.offset);
        cJSON_AddNumberToObject(t, "size", xfer.size);
        cJSON_AddNumberToObject(t, "block_size", xfer.block_size);
        cJSON_AddNumberToObject(t, "started_s_ago", (double)((now - xfer.started_us) / 1000000));
        cJSON_AddNumberToObject(t, "progress_s_ago", (double)((now - xfer.progress_us) / 1000000));
        if (xfer.phase == XFER_DONE) {
            cJSON_AddNumberToObject(t, "status", 0);
        } else if (xfer.phase == XFER_FAILED) {
            cJSON_AddNumberToObject(t, "status", xfer.bdx_status ? xfer.bdx_status : 1);
        } else {
            cJSON_AddNullToObject(t, "status");
        }
    } else {
        cJSON_AddNullToObject(o, "transfer");
    }

    if (chk.state != CHK_IDLE) {
        static const char *const CHK_NAMES[] = { "idle", "checking", "done", "error" };
        cJSON *c = cJSON_AddObjectToObject(o, "check");
        cJSON_AddStringToObject(c, "state", CHK_NAMES[chk.state]);
        fmt_node_id(chk.node_id, nid);
        cJSON_AddStringToObject(c, "node_id", nid);
        cJSON_AddBoolToObject(c, "available", chk.available);
        if (chk.error[0]) {
            cJSON_AddStringToObject(c, "error", chk.error);
        } else {
            cJSON_AddNullToObject(c, "error");
        }
        if (chk.state == CHK_DONE && chk.available) {
            cJSON *cd = cJSON_AddObjectToObject(c, "candidate");
            cJSON_AddNumberToObject(cd, "vendor_id", chk.cand.vendor_id);
            cJSON_AddNumberToObject(cd, "product_id", chk.cand.product_id);
            cJSON_AddNumberToObject(cd, "software_version", chk.cand.sw_version);
            cJSON_AddStringToObject(cd, "software_version_string", chk.cand.sw_version_str);
            cJSON_AddNumberToObject(cd, "file_size", chk.cand.file_size);
            cJSON_AddStringToObject(cd, "ota_url", chk.cand.ota_url);
            if (chk.cand.release_notes_url[0]) {
                cJSON_AddStringToObject(cd, "release_notes_url", chk.cand.release_notes_url);
            } else {
                cJSON_AddNullToObject(cd, "release_notes_url");
            }
        } else {
            cJSON_AddNullToObject(c, "candidate");
        }
    } else {
        cJSON_AddNullToObject(o, "check");
    }

    cJSON_AddNumberToObject(o, "queries", queries);
    cJSON_AddNumberToObject(o, "refused", refused);
    if (last.seen) {
        cJSON *l = cJSON_AddObjectToObject(o, "last_query");
        fmt_node_id(last.node_id, nid);
        cJSON_AddStringToObject(l, "node_id", nid);
        cJSON_AddNumberToObject(l, "vendor_id", last.vendor_id);
        cJSON_AddNumberToObject(l, "product_id", last.product_id);
        cJSON_AddNumberToObject(l, "software_version", last.sw_version);
        cJSON_AddNumberToObject(l, "s_ago", (double)((now - last.at_us) / 1000000));
        cJSON_AddStringToObject(l, "answer", last.answer ? last.answer : "image offered");
    } else {
        cJSON_AddNullToObject(o, "last_query");
    }
    return o;
}

void thread_ota_add_device_json(cJSON *device, uint64_t node_id)
{
    node_info_t d = {};
    d.update_progress = -1;
    bool found        = false;
    portENTER_CRITICAL(&s_mux);
    const node_info_t *r = info_slot_locked(node_id, false);
    if (r) {
        d     = *r;
        found = true;
    }
    portEXIT_CRITICAL(&s_mux);

    const int64_t now = esp_timer_get_time();
    cJSON        *o   = cJSON_AddObjectToObject(device, "ota");
    cJSON_AddStringToObject(o, "protocol", "matter");
    if (found && d.sw_known) {
        cJSON_AddNumberToObject(o, "software_version", d.sw_version);
    } else {
        cJSON_AddNullToObject(o, "software_version");
    }
    if (found && d.sw_version_str[0]) {
        cJSON_AddStringToObject(o, "software_version_string", d.sw_version_str);
    } else {
        cJSON_AddNullToObject(o, "software_version_string");
    }
    if (found && d.hw_known) {
        cJSON_AddNumberToObject(o, "hw_version", d.hw_version);
    } else {
        cJSON_AddNullToObject(o, "hw_version");
    }
    if (found && d.has_requestor_known) {
        cJSON_AddBoolToObject(o, "has_requestor", d.has_requestor);
    } else {
        cJSON_AddNullToObject(o, "has_requestor");
    }
    if (found && d.update_possible_known) {
        cJSON_AddBoolToObject(o, "update_possible", d.update_possible);
    } else {
        cJSON_AddNullToObject(o, "update_possible");
    }
    static const char *const REQ_STATES[] = {
        "unknown", "idle", "querying", "delayed_on_query", "downloading",
        "applying", "delayed_on_apply", "rolling_back", "delayed_on_user_consent"
    };
    if (found && d.read_us != 0 && d.update_state < (sizeof(REQ_STATES) / sizeof(REQ_STATES[0]))) {
        cJSON_AddStringToObject(o, "update_state", REQ_STATES[d.update_state]);
    } else {
        cJSON_AddNullToObject(o, "update_state");
    }
    if (found && d.update_progress >= 0) {
        cJSON_AddNumberToObject(o, "update_progress", d.update_progress);
    } else {
        cJSON_AddNullToObject(o, "update_progress");
    }
    if (found && d.read_us != 0) {
        cJSON_AddNumberToObject(o, "read_s_ago", (double)((now - d.read_us) / 1000000));
    } else {
        cJSON_AddNullToObject(o, "read_s_ago");
    }
    if (found && d.queried_us != 0) {
        cJSON_AddNumberToObject(o, "queried_s_ago", (double)((now - d.queried_us) / 1000000));
    } else {
        cJSON_AddNullToObject(o, "queried_s_ago");
    }
}

} // extern "C"

#else /* !CONFIG_ZBC_THREAD */

namespace mctl {
void thread_ota_start() {}
void thread_ota_note_discovered(chip::NodeId, bool, bool, uint32_t, const char *, bool, uint16_t) {}
void thread_ota_on_node_awake(chip::NodeId, const chip::SessionHandle *, bool) {}
void thread_ota_note_node_removed(chip::NodeId) {}
} // namespace mctl

extern "C" {
void *thread_ota_provider_delegate(void) { return nullptr; }
const char *thread_ota_start_url(uint64_t, const char *, const zbc_mota_expect_t *) { return "Thread is not enabled"; }
const char *thread_ota_start_push(uint64_t, const uint8_t *, size_t, zbc_mota_hdr_t *) { return "Thread is not enabled"; }
esp_err_t thread_ota_handle_chunk(httpd_req_t *req, uint32_t) { return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Thread is not enabled"); }
void thread_ota_forget(void) {}
const char *thread_ota_set_target(uint64_t) { return "Thread is not enabled"; }
const char *thread_ota_notify(uint64_t) { return "Thread is not enabled"; }
const char *thread_ota_ask(uint64_t) { return "Thread is not enabled"; }
const char *thread_ota_check(uint64_t) { return "Thread is not enabled"; }
cJSON *thread_ota_status_json(void) { return cJSON_CreateNull(); }
void thread_ota_add_device_json(cJSON *device, uint64_t) { cJSON_AddNullToObject(device, "ota"); }
} // extern "C"

#endif /* CONFIG_ZBC_THREAD */
#endif /* !ZBC_HOST_TEST */
