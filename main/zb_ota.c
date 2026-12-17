/* See zb_ota.h.
 *
 * The 16 KiB RAM ring, HTTP/HTTPS Range fetcher, browser push chunk receiver
 * and BLE-pairing heap hold live in ota_stream.c so Zigbee OTA and Thread OTA
 * share them without duplicating flash or competing for heap. This file owns
 * the Zigbee-specific ZCL OTA state: target IEEE, active transfer progress,
 * per-device version identity, sleepy wake-notifies, and /api/zigbee/ota JSON. */
#include "zb_ota.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "ota_stream.h"
#include "state_rev.h"

static const char *TAG = "zb_ota";

#define STALL_US OTA_STREAM_STALL_US

typedef enum {
    XFER_NONE = 0,
    XFER_SENDING,
    XFER_DONE,
} xfer_phase_t;

typedef struct {
    bool            used;
    uint8_t         ieee[ZBC_IEEE_LEN];
    zb_ota_device_t d;
} ident_t;

/* >>> host-test region: zota-wake <<< */
/* A notify for a device that sleeps, held until it is next heard from.
 *
 * A unicast to a sleepy device waits at its parent for about 7.7 s, and a
 * remote polls for it only when it has something of its own to send - so a
 * notify sent when somebody clicks in the browser has expired before they have
 * found the remote. It is sent again when a frame from the device arrives,
 * which is the moment it is awake and about to poll: at most once per
 * ZOTA_WAKE_GAP_US (a turning wheel is dozens of frames), until the device asks
 * or ZOTA_WAKE_ARM_US has passed. Pure: the caller holds the lock and the time. */
#define ZOTA_WAKE_ROWS   4
#define ZOTA_WAKE_ARM_US (10 * 60 * 1000000LL)
#define ZOTA_WAKE_GAP_US (10 * 1000000LL)

typedef struct {
    bool    used;
    bool    due;              /* heard: the work task is to send a notify */
    uint8_t ieee[ZBC_IEEE_LEN];
    int64_t until_us;
    int64_t last_sent_us;
    uint8_t notifies;         /* sent because it was heard, for the status */
} zota_wake_t;

static zota_wake_t *zota_wake_find(zota_wake_t *rows, size_t n, const uint8_t *ieee)
{
    for (size_t i = 0; i < n; i++) {
        if (rows[i].used && memcmp(rows[i].ieee, ieee, ZBC_IEEE_LEN) == 0) {
            return &rows[i];
        }
    }
    return NULL;
}

/* A notify was just sent directly: count it as the last one, so hearing the
 * device a moment later does not send a second on its heels. */
static void zota_wake_arm(zota_wake_t *rows, size_t n, const uint8_t *ieee, int64_t now)
{
    zota_wake_t *r = zota_wake_find(rows, n, ieee);
    for (size_t i = 0; !r && i < n; i++) {
        if (!rows[i].used || rows[i].until_us <= now) {
            r = &rows[i];
        }
    }
    if (!r) {
        /* All taken and running: the one closest to giving up anyway. */
        r = &rows[0];
        for (size_t i = 1; i < n; i++) {
            if (rows[i].until_us < r->until_us) {
                r = &rows[i];
            }
        }
    }
    memcpy(r->ieee, ieee, ZBC_IEEE_LEN);
    r->used         = true;
    r->due          = false;
    r->until_us     = now + ZOTA_WAKE_ARM_US;
    r->last_sent_us = now;
    r->notifies     = 0;
}

/* A frame from the device. True when a notify is now due. */
static bool zota_wake_heard(zota_wake_t *rows, size_t n, const uint8_t *ieee, int64_t now)
{
    zota_wake_t *r = zota_wake_find(rows, n, ieee);
    if (!r) {
        return false;
    }
    if (now >= r->until_us) {
        r->used = false;
        return false;
    }
    if (r->due || now - r->last_sent_us < ZOTA_WAKE_GAP_US) {
        return false;
    }
    r->due          = true;
    r->last_sent_us = now;
    if (r->notifies < UINT8_MAX) {
        r->notifies++;
    }
    return true;
}

/* One device a notify is due for, taken off the list of due ones. */
static bool zota_wake_take(zota_wake_t *rows, size_t n, uint8_t *ieee_out)
{
    for (size_t i = 0; i < n; i++) {
        if (rows[i].used && rows[i].due) {
            rows[i].due = false;
            memcpy(ieee_out, rows[i].ieee, ZBC_IEEE_LEN);
            return true;
        }
    }
    return false;
}

/* The device asked: what the notify was for has happened. */
static void zota_wake_clear(zota_wake_t *rows, size_t n, const uint8_t *ieee)
{
    zota_wake_t *r = zota_wake_find(rows, n, ieee);
    if (r) {
        r->used = false;
        r->due  = false;
    }
}
/* >>> end host-test region: zota-wake <<< */

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static zb_ota_cb_t s_on_data_ready;
static zb_ota_cb_t s_on_url_ready;

static zbc_ota_hdr_t    s_hdr;
static zbc_ota_expect_t s_expect;
static uint32_t         s_base_offset;
static uint32_t         s_wait_responses;
static char             s_probe_err[OTA_STREAM_ERR_MAX];

static bool    s_has_target;
static uint8_t s_target[ZBC_IEEE_LEN];

typedef struct {
    bool             has_target;
    uint8_t          target[ZBC_IEEE_LEN];
    zbc_ota_expect_t expect;
} start_req_t;

typedef struct {
    xfer_phase_t phase;
    uint8_t      ieee[ZBC_IEEE_LEN];
    uint16_t     short_addr;
    uint8_t      ep;
    uint32_t     from_version;
    uint32_t     to_version;
    uint32_t     offset;
    uint32_t     size;
    int64_t      started_us;
    int64_t      progress_us;
    uint8_t      status;
    uint8_t      next_log_pct;
} xfer_t;
static xfer_t s_xfer;

typedef struct {
    bool          seen;
    bool          ieee_known;
    uint8_t       ieee[ZBC_IEEE_LEN];
    uint16_t      short_addr;
    zbc_ota_qni_t q;
    int64_t       at_us;
    const char   *answer;
} last_query_t;
static last_query_t s_last;
static uint32_t     s_queries;
static uint32_t     s_refused;

static ident_t     s_ident[CONFIG_ZBC_MAX_DEVICES];
static zota_wake_t s_wake[ZOTA_WAKE_ROWS];
static uint32_t    s_wake_sent;
static uint32_t    s_wake_failed;

typedef struct {
    bool     seen;
    uint16_t short_addr;
    uint8_t  status;
    int64_t  at_us;
} notify_cnf_t;
static uint32_t     s_notify_delivered;
static uint32_t     s_notify_undelivered;
static notify_cnf_t s_notify_last;

/* ----------------------------------------------------- ota_stream hooks */

static void zb_stream_accepted(void *ctx)
{
    const start_req_t *req = (const start_req_t *)ctx;
    portENTER_CRITICAL(&s_mux);
    s_expect         = req->expect;
    s_base_offset    = 0;
    s_wait_responses = 0;
    s_probe_err[0]   = '\0';
    s_has_target     = req->has_target;
    if (req->has_target) {
        memcpy(s_target, req->target, ZBC_IEEE_LEN);
    }
    s_xfer.phase = XFER_NONE;
    portEXIT_CRITICAL(&s_mux);
}

static const char *zb_stream_parse_header(const uint8_t *buf, size_t have, uint32_t remote_total,
                                          uint32_t *base_offset_out, uint32_t *total_out, void *ctx)
{
    (void)ctx;
    zbc_ota_expect_t expect;
    portENTER_CRITICAL(&s_mux);
    expect = s_expect;
    portEXIT_CRITICAL(&s_mux);

    uint32_t      base_offset = 0;
    zbc_ota_hdr_t hdr         = { 0 };
    const char   *why         = zbc_ota_find_header(buf, have, remote_total, &base_offset, &hdr);
    if (!why) {
        why = zbc_ota_check_expected(&hdr, &expect);
    }
    if (why) {
        return why;
    }

    portENTER_CRITICAL(&s_mux);
    s_hdr         = hdr;
    s_base_offset = base_offset;
    portEXIT_CRITICAL(&s_mux);

    *base_offset_out = base_offset;
    *total_out       = hdr.total;
    return NULL;
}

static void zb_stream_url_ready(void *ctx, uint32_t pieces_buffered)
{
    (void)ctx;
    zbc_ota_hdr_t hdr;
    uint32_t      base_offset;
    bool          should_notify;
    zb_ota_cb_t   ready_cb;
    portENTER_CRITICAL(&s_mux);
    hdr           = s_hdr;
    base_offset   = s_base_offset;
    should_notify = s_has_target;
    ready_cb      = s_on_url_ready;
    s_probe_err[0] = '\0';
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "Streaming Zigbee image: manufacturer 0x%04x, type 0x%04x, version 0x%08" PRIx32 ", %" PRIu32
                  " bytes (wrapper %" PRIu32 " B, %" PRIu32 " KB buffered), '%s'",
             hdr.manuf_code, hdr.image_type, hdr.file_version, hdr.total, base_offset, pieces_buffered,
             hdr.hdr_string);
    if (should_notify && ready_cb) {
        ready_cb();
    }
}

static void zb_stream_data_ready(void)
{
    zb_ota_cb_t cb = s_on_data_ready;
    if (cb) {
        cb();
    }
}

static void zb_stream_probe_failed(const char *why)
{
    portENTER_CRITICAL(&s_mux);
    strlcpy(s_probe_err, why ? why : "download failed", sizeof(s_probe_err));
    portEXIT_CRITICAL(&s_mux);
}

static void zb_stream_evicted(void)
{
    portENTER_CRITICAL(&s_mux);
    s_has_target   = false;
    s_xfer.phase   = XFER_NONE;
    s_probe_err[0] = '\0';
    portEXIT_CRITICAL(&s_mux);
    zb_stream_data_ready();
}

static const ota_stream_ops_t s_stream_ops = {
    .on_accepted     = zb_stream_accepted,
    .parse_header    = zb_stream_parse_header,
    .on_url_ready    = zb_stream_url_ready,
    .on_data_ready   = zb_stream_data_ready,
    .on_probe_failed = zb_stream_probe_failed,
    .on_evicted      = zb_stream_evicted,
};

/* ------------------------------------------------------------------- init */

void zb_ota_set_callbacks(zb_ota_cb_t on_data_ready, zb_ota_cb_t on_url_ready)
{
    s_on_data_ready = on_data_ready;
    s_on_url_ready  = on_url_ready;
}

esp_err_t zb_ota_init(void)
{
    return ota_stream_init();
}

bool zb_ota_hold(void)
{
    return ota_stream_hold();
}

void zb_ota_unhold(void)
{
    ota_stream_unhold();
}

bool zb_ota_has_image(void)
{
    return ota_stream_has_image(OTA_OWNER_ZIGBEE);
}

/* ---------------------------------------------------------- session start */

const char *zb_ota_start_url(const char *url, const uint8_t *ieee, const zbc_ota_expect_t *expect)
{
    start_req_t req = { 0 };
    req.has_target  = ieee != NULL;
    if (ieee) {
        memcpy(req.target, ieee, ZBC_IEEE_LEN);
    }
    if (expect) {
        req.expect = *expect;
    }
    return ota_stream_start_url(OTA_OWNER_ZIGBEE, &s_stream_ops, url,
                                ZBC_OTA_WRAPPER_MAX + ZBC_OTA_HDR_MAX, &req);
}

const char *zb_ota_start_push(const uint8_t *hdr_bytes, size_t hdr_len, const uint8_t *ieee, zbc_ota_hdr_t *hdr_out)
{
    zbc_ota_hdr_t hdr;
    const char   *why = zbc_ota_header_check(hdr_bytes, hdr_len, 0, &hdr);
    if (why) {
        return why;
    }
    const char *no = ota_stream_start_push(OTA_OWNER_ZIGBEE, &s_stream_ops, hdr.total);
    if (no) {
        return no;
    }

    portENTER_CRITICAL(&s_mux);
    s_hdr            = hdr;
    s_base_offset    = 0;
    s_wait_responses = 0;
    s_probe_err[0]   = '\0';
    s_has_target     = ieee != NULL;
    if (ieee) {
        memcpy(s_target, ieee, ZBC_IEEE_LEN);
    }
    s_xfer.phase = XFER_NONE;
    portEXIT_CRITICAL(&s_mux);

    if (hdr_out) {
        *hdr_out = hdr;
    }
    ESP_LOGI(TAG, "Local Zigbee image stream: manufacturer 0x%04x, type 0x%04x, version 0x%08" PRIx32 ", %" PRIu32
                  " bytes, '%s'",
             hdr.manuf_code, hdr.image_type, hdr.file_version, hdr.total, hdr.hdr_string);
    zbc_state_bump();
    return NULL;
}

esp_err_t zb_ota_handle_chunk(httpd_req_t *req, uint32_t offset)
{
    return ota_stream_handle_chunk(OTA_OWNER_ZIGBEE, req, offset, zb_ota_status_json);
}

void zb_ota_forget(void)
{
    portENTER_CRITICAL(&s_mux);
    s_has_target   = false;
    s_xfer.phase   = XFER_NONE;
    s_probe_err[0] = '\0';
    portEXIT_CRITICAL(&s_mux);
    ota_stream_clear(OTA_OWNER_ZIGBEE);
    ESP_LOGI(TAG, "Zigbee device firmware stream cleared");
    zbc_state_bump();
}

/* ----------------------------------------------------------------- target */

void zb_ota_set_target(const uint8_t *ieee)
{
    bool stopped = false;
    portENTER_CRITICAL(&s_mux);
    s_has_target = ieee != NULL;
    if (ieee) {
        memcpy(s_target, ieee, ZBC_IEEE_LEN);
        if (!(s_xfer.phase == XFER_SENDING && memcmp(s_xfer.ieee, ieee, ZBC_IEEE_LEN) == 0)) {
            stopped      = s_xfer.phase == XFER_SENDING;
            s_xfer.phase = XFER_NONE;
        }
    } else if (s_xfer.phase == XFER_SENDING) {
        stopped      = true;
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
    if (stopped) {
        ota_stream_xfer_abort(OTA_OWNER_ZIGBEE);
    }
    zbc_state_bump();
}

bool zb_ota_target(uint8_t ieee_out[ZBC_IEEE_LEN])
{
    portENTER_CRITICAL(&s_mux);
    const bool has = s_has_target;
    if (has) {
        memcpy(ieee_out, s_target, ZBC_IEEE_LEN);
    }
    portEXIT_CRITICAL(&s_mux);
    return has;
}

/* --------------------------------------------------------------- identity */

static ident_t *ident_slot_locked(const uint8_t ieee[ZBC_IEEE_LEN], bool create)
{
    ident_t *free_row = NULL;
    ident_t *oldest   = NULL;
    for (size_t i = 0; i < sizeof(s_ident) / sizeof(s_ident[0]); i++) {
        ident_t *r = &s_ident[i];
        if (r->used && memcmp(r->ieee, ieee, ZBC_IEEE_LEN) == 0) {
            return r;
        }
        if (!r->used && !free_row) {
            free_row = r;
        }
        if (r->used && (!oldest || r->d.queried_us < oldest->d.queried_us)) {
            oldest = r;
        }
    }
    if (!create) {
        return NULL;
    }
    ident_t *r = free_row ? free_row : oldest;
    if (r) {
        memset(r, 0, sizeof(*r));
        r->used = true;
        memcpy(r->ieee, ieee, ZBC_IEEE_LEN);
    }
    return r;
}

void zb_ota_note_client(uint16_t short_addr, uint8_t ep)
{
    uint8_t ieee[ZBC_IEEE_LEN];
    if (!device_db_ieee_by_short(short_addr, ieee)) {
        return;
    }
    bool changed = false;
    portENTER_CRITICAL(&s_mux);
    ident_t *r = ident_slot_locked(ieee, true);
    if (r && r->d.ep != ep) {
        r->d.ep = ep;
        changed = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (changed) {
        zbc_state_bump();
    }
}

void zb_ota_note_query(uint16_t short_addr, uint8_t ep, const zbc_ota_qni_t *q)
{
    if (!q) {
        return;
    }
    uint8_t    ieee[ZBC_IEEE_LEN];
    const bool known   = device_db_ieee_by_short(short_addr, ieee);
    const bool have    = ota_stream_has_image(OTA_OWNER_ZIGBEE);
    bool       changed = false;
    portENTER_CRITICAL(&s_mux);
    s_queries++;
    s_last.seen       = true;
    s_last.ieee_known = known;
    if (known) {
        memcpy(s_last.ieee, ieee, ZBC_IEEE_LEN);
    }
    s_last.short_addr = short_addr;
    s_last.q          = *q;
    s_last.at_us      = esp_timer_get_time();
    s_last.answer     = (!have) ? "no image selected"
                        : (q->manuf_code != s_hdr.manuf_code || q->image_type != s_hdr.image_type)
                            ? "the image is for another manufacturer or model"
                            : "pending admission";
    if (known) {
        zota_wake_clear(s_wake, ZOTA_WAKE_ROWS, ieee);
    }
    ident_t *r = known ? ident_slot_locked(ieee, true) : NULL;
    if (r) {
        const zb_ota_device_t was = r->d;
        r->d.ep                   = ep;
        r->d.manuf_known          = true;
        r->d.manuf_code           = q->manuf_code;
        r->d.type_known           = true;
        r->d.image_type           = q->image_type;
        r->d.version_known        = true;
        r->d.file_version         = q->file_version;
        if (q->hw_present) {
            r->d.hw_known   = true;
            r->d.hw_version = q->hw_version;
        }
        r->d.queried_us = esp_timer_get_time();
        changed = was.queried_us == 0 || r->d.queried_us - was.queried_us > 2 * 1000000LL || was.ep != r->d.ep ||
                  !was.manuf_known || was.manuf_code != r->d.manuf_code || !was.type_known ||
                  was.image_type != r->d.image_type || !was.version_known || was.file_version != r->d.file_version ||
                  was.hw_known != r->d.hw_known || was.hw_version != r->d.hw_version;
    }
    portEXIT_CRITICAL(&s_mux);
    if (changed) {
        zbc_state_bump();
    }
}

void zb_ota_note_attr(uint16_t short_addr, uint8_t ep, uint16_t attr_id, uint32_t value)
{
    uint8_t ieee[ZBC_IEEE_LEN];
    if ((attr_id != 0x0002 && attr_id != 0x0007 && attr_id != 0x0008) || !device_db_ieee_by_short(short_addr, ieee)) {
        return;
    }
    if ((attr_id == 0x0002 && value == 0xFFFFFFFFu) || (attr_id != 0x0002 && value == 0xFFFFu)) {
        return;
    }
    bool changed = false;
    portENTER_CRITICAL(&s_mux);
    ident_t *r = ident_slot_locked(ieee, true);
    if (r) {
        const zb_ota_device_t was = r->d;
        if (r->d.ep == 0) {
            r->d.ep = ep;
        }
        if (attr_id == 0x0002) {
            r->d.version_known = true;
            r->d.file_version  = value;
        } else if (attr_id == 0x0007) {
            r->d.manuf_known = true;
            r->d.manuf_code  = (uint16_t)value;
        } else {
            r->d.type_known = true;
            r->d.image_type = (uint16_t)value;
        }
        changed = memcmp(&was, &r->d, sizeof(was)) != 0;
    }
    portEXIT_CRITICAL(&s_mux);
    if (changed) {
        zbc_state_bump();
    }
}

void zb_ota_wake_arm(const uint8_t ieee[ZBC_IEEE_LEN])
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    zota_wake_arm(s_wake, ZOTA_WAKE_ROWS, ieee, now);
    portEXIT_CRITICAL(&s_mux);
}

bool zb_ota_wake_heard(uint16_t short_addr)
{
    bool armed = false;
    portENTER_CRITICAL(&s_mux);
    for (size_t i = 0; i < ZOTA_WAKE_ROWS; i++) {
        armed |= s_wake[i].used;
    }
    portEXIT_CRITICAL(&s_mux);
    uint8_t ieee[ZBC_IEEE_LEN];
    if (!armed || !device_db_ieee_by_short(short_addr, ieee)) {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    const bool due = zota_wake_heard(s_wake, ZOTA_WAKE_ROWS, ieee, now);
    portEXIT_CRITICAL(&s_mux);
    return due;
}

bool zb_ota_wake_take(uint8_t ieee_out[ZBC_IEEE_LEN])
{
    portENTER_CRITICAL(&s_mux);
    const bool got = zota_wake_take(s_wake, ZOTA_WAKE_ROWS, ieee_out);
    portEXIT_CRITICAL(&s_mux);
    return got;
}

void zb_ota_notify_confirmed(uint16_t short_addr, uint8_t status)
{
    portENTER_CRITICAL(&s_mux);
    if (status == 0) {
        s_notify_delivered++;
    } else {
        s_notify_undelivered++;
    }
    s_notify_last = (notify_cnf_t){
        .seen       = true,
        .short_addr = short_addr,
        .status     = status,
        .at_us      = esp_timer_get_time(),
    };
    portEXIT_CRITICAL(&s_mux);
}

void zb_ota_wake_sent(bool ok)
{
    portENTER_CRITICAL(&s_mux);
    if (ok) {
        s_wake_sent++;
    } else {
        s_wake_failed++;
    }
    portEXIT_CRITICAL(&s_mux);
}

bool zb_ota_device_info(const uint8_t ieee[ZBC_IEEE_LEN], zb_ota_device_t *out)
{
    portENTER_CRITICAL(&s_mux);
    const ident_t *r = ident_slot_locked(ieee, false);
    if (r) {
        *out = r->d;
    }
    portEXIT_CRITICAL(&s_mux);
    return r != NULL;
}

/* --------------------------------------------------------------- transfer */

bool zb_ota_admit(uint16_t short_addr, uint8_t ep, const zbc_ota_qni_t *q, zbc_ota_hdr_t *hdr_out)
{
    uint8_t       ieee[ZBC_IEEE_LEN];
    const bool    known = device_db_ieee_by_short(short_addr, ieee);
    const bool    have  = ota_stream_has_image(OTA_OWNER_ZIGBEE);
    const int64_t now   = esp_timer_get_time();
    const char   *no    = NULL;
    zbc_ota_hdr_t hdr   = { 0 };

    portENTER_CRITICAL(&s_mux);
    const ident_t *who      = known ? ident_slot_locked(ieee, false) : NULL;
    const bool     hw_known = q->hw_present || (who && who->d.hw_known);
    const uint16_t hw       = q->hw_present ? q->hw_version : (who ? who->d.hw_version : 0);

    if (!have) {
        no = "no image ready";
    } else if (!s_has_target) {
        no = "no device has been chosen for the image";
    } else if (!known || memcmp(ieee, s_target, ZBC_IEEE_LEN) != 0) {
        no = "the image is for another device";
    } else if (q->manuf_code != s_hdr.manuf_code || q->image_type != s_hdr.image_type) {
        no = "the image is for another manufacturer or model";
    } else if (q->file_version == s_hdr.file_version) {
        no = "the device already runs this version";
    } else if (s_hdr.hw_range && hw_known && (hw < s_hdr.hw_min || hw > s_hdr.hw_max)) {
        no = "the image is for other hardware versions";
    }
    if (no) {
        s_refused++;
    } else {
        hdr = s_hdr;
        memset(&s_xfer, 0, sizeof(s_xfer));
        s_xfer.phase        = XFER_SENDING;
        memcpy(s_xfer.ieee, ieee, ZBC_IEEE_LEN);
        s_xfer.short_addr   = short_addr;
        s_xfer.ep           = ep;
        s_xfer.from_version = q->file_version;
        s_xfer.to_version   = s_hdr.file_version;
        s_xfer.size         = s_hdr.total;
        s_xfer.started_us   = now;
        s_xfer.progress_us  = now;
        s_xfer.status       = 0xFF;
        s_xfer.next_log_pct = 10;
    }
    s_last.seen       = true;
    s_last.ieee_known = known;
    if (known) {
        memcpy(s_last.ieee, ieee, ZBC_IEEE_LEN);
    }
    s_last.short_addr = short_addr;
    s_last.q          = *q;
    s_last.at_us      = now;
    s_last.answer     = no;
    portEXIT_CRITICAL(&s_mux);

    if (no) {
        ESP_LOGI(TAG, "0x%04x asked for firmware (manufacturer 0x%04x, type 0x%04x, version 0x%08" PRIx32 "): %s",
                 short_addr, q->manuf_code, q->image_type, q->file_version, no);
        return false;
    }
    if (hdr_out) {
        *hdr_out = hdr;
    }
    ota_stream_xfer_begin(OTA_OWNER_ZIGBEE);
    ESP_LOGW(TAG, "0x%04x starts downloading version 0x%08" PRIx32 " over 0x%08" PRIx32 " (%" PRIu32 " bytes)",
             short_addr, hdr.file_version, q->file_version, hdr.total);
    zbc_state_bump();
    ota_stream_kick_refill(OTA_OWNER_ZIGBEE, 0, false);
    return true;
}

zb_ota_blk_res_t zb_ota_read_block(uint16_t short_addr, const zbc_ota_ibr_t *req,
                                   uint8_t *buf, uint8_t *len_out, zbc_ota_hdr_t *hdr_out)
{
    if (!req || !buf || !len_out || !hdr_out) {
        return ZB_OTA_BLK_ABORT;
    }

    const uint32_t off  = req->file_offset;
    uint8_t        want = 0;
    zbc_ota_hdr_t  hdr  = { 0 };
    bool           ours = false;
    bool           eof  = false;

    portENTER_CRITICAL(&s_mux);
    ours = s_has_target && s_xfer.phase == XFER_SENDING &&
           s_xfer.short_addr == short_addr && req->manuf_code == s_hdr.manuf_code &&
           req->image_type == s_hdr.image_type && req->file_version == s_hdr.file_version;
    if (ours) {
        if (off >= s_hdr.total) {
            eof = true;
        } else {
            uint32_t cap = req->max_data_size;
            if (cap == 0 || cap > ZBC_OTA_MAX_BLOCK_DATA) {
                cap = ZBC_OTA_MAX_BLOCK_DATA;
            }
            const uint32_t rem = s_hdr.total - off;
            if (cap > rem) {
                cap = rem;
            }
            want               = (uint8_t)cap;
            hdr                = s_hdr;
            s_xfer.progress_us = esp_timer_get_time();
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (!ours) {
        return ZB_OTA_BLK_ABORT;
    }
    if (eof) {
        return ZB_OTA_BLK_NO_IMAGE;
    }

    const ota_read_res_t r = ota_stream_read(OTA_OWNER_ZIGBEE, off, buf, want);
    if (r == OTA_READ_WAIT) {
        return ZB_OTA_BLK_WAIT;
    }
    if (r == OTA_READ_EOF) {
        return ZB_OTA_BLK_NO_IMAGE;
    }
    if (r != OTA_READ_OK) {
        return ZB_OTA_BLK_ABORT;
    }

    uint8_t pct = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_xfer.phase == XFER_SENDING && s_xfer.short_addr == short_addr) {
        s_xfer.offset          = off;
        const uint32_t at      = off < s_xfer.size ? off : s_xfer.size;
        const uint32_t now_pct = s_xfer.size ? (uint32_t)((uint64_t)at * 100 / s_xfer.size) : 0;
        if (now_pct >= s_xfer.next_log_pct) {
            pct                 = (uint8_t)now_pct;
            s_xfer.next_log_pct = (uint8_t)((now_pct / 10 + 1) * 10);
        }
    }
    portEXIT_CRITICAL(&s_mux);

    *len_out = want;
    *hdr_out = hdr;
    if (pct) {
        ESP_LOGI(TAG, "0x%04x has %u %% of the image", short_addr, pct);
    }
    return ZB_OTA_BLK_OK;
}

void zb_ota_note_wait_sent(void)
{
    portENTER_CRITICAL(&s_mux);
    s_wait_responses++;
    portEXIT_CRITICAL(&s_mux);
}

bool zb_ota_note_end(uint16_t short_addr, const zbc_ota_uer_t *req, uint32_t *from_version, zbc_ota_hdr_t *hdr_out)
{
    if (!req) {
        return false;
    }
    const bool have = ota_stream_has_image(OTA_OWNER_ZIGBEE);
    portENTER_CRITICAL(&s_mux);
    const bool ours = s_xfer.phase == XFER_SENDING && s_xfer.short_addr == short_addr;
    const bool replay = !ours && req->status == ZBC_OTA_STATUS_SUCCESS &&
                        s_xfer.phase == XFER_DONE && s_xfer.status == ZBC_OTA_STATUS_SUCCESS &&
                        s_xfer.short_addr == short_addr && have &&
                        req->manuf_code == s_hdr.manuf_code && req->image_type == s_hdr.image_type &&
                        req->file_version == s_hdr.file_version;
    if (ours) {
        if (from_version) {
            *from_version = s_xfer.from_version;
        }
        if (hdr_out) {
            *hdr_out = s_hdr;
        }
        s_xfer.phase       = XFER_DONE;
        s_xfer.status      = req->status;
        s_xfer.progress_us = esp_timer_get_time();
        if (req->status == ZBC_OTA_STATUS_SUCCESS) {
            s_xfer.offset = s_xfer.size;
            s_has_target  = false;
        }
    } else if (replay) {
        if (from_version) {
            *from_version = s_xfer.from_version;
        }
        if (hdr_out) {
            *hdr_out = s_hdr;
        }
    }
    portEXIT_CRITICAL(&s_mux);

    if (ours) {
        if (req->status == ZBC_OTA_STATUS_SUCCESS) {
            ESP_LOGW(TAG, "0x%04x downloaded and verified the image and is switching to it", short_addr);
        } else {
            ESP_LOGW(TAG, "0x%04x ended the download with status 0x%02x", short_addr, req->status);
        }
        ota_stream_xfer_end(OTA_OWNER_ZIGBEE);
        zbc_state_bump();
    }
    return ours || replay;
}

/* ------------------------------------------------------------------- JSON */

static void add_ieee(cJSON *obj, const char *name, bool known, const uint8_t ieee[ZBC_IEEE_LEN])
{
    if (!known) {
        cJSON_AddNullToObject(obj, name);
        return;
    }
    char s[19];
    zbc_ieee_to_str(ieee, s);
    cJSON_AddStringToObject(obj, name, s);
}

static const char *state_name(const ota_stream_stats_t *st, const xfer_t *xfer, int64_t now)
{
    if (st->probing) {
        return "fetching";
    }
    if (xfer->phase == XFER_SENDING) {
        return (now - xfer->progress_us < STALL_US) ? "serving" : "stalled";
    }
    if (!st->have) {
        return "idle";
    }
    if (xfer->phase == XFER_DONE) {
        return xfer->status == ZBC_OTA_STATUS_SUCCESS ? "finished" : "failed";
    }
    return "ready";
}

cJSON *zb_ota_status_json(void)
{
    const int64_t now = esp_timer_get_time();

    portENTER_CRITICAL(&s_mux);
    const zbc_ota_hdr_t hdr        = s_hdr;
    const bool          has_target = s_has_target;
    uint8_t             target[ZBC_IEEE_LEN];
    memcpy(target, s_target, sizeof(target));
    const xfer_t       xfer          = s_xfer;
    const last_query_t last          = s_last;
    const uint32_t     queries       = s_queries;
    const uint32_t     refused       = s_refused;
    const uint32_t     waits         = s_wait_responses;
    zota_wake_t        wake[ZOTA_WAKE_ROWS];
    memcpy(wake, s_wake, sizeof(wake));
    const uint32_t     wake_sent     = s_wake_sent;
    const uint32_t     wake_failed   = s_wake_failed;
    const uint32_t     n_delivered   = s_notify_delivered;
    const uint32_t     n_undelivered = s_notify_undelivered;
    const notify_cnf_t n_last        = s_notify_last;
    char               probe_err[sizeof(s_probe_err)];
    memcpy(probe_err, s_probe_err, sizeof(probe_err));
    portEXIT_CRITICAL(&s_mux);

    ota_stream_stats_t st;
    const uint32_t     cursor = xfer.phase == XFER_SENDING ? xfer.offset : 0;
    ota_stream_get_stats(OTA_OWNER_ZIGBEE, cursor, &st);

    const char *state = state_name(&st, &xfer, now);
    const char *err   = st.error[0] ? st.error : probe_err;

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
        cJSON_AddNumberToObject(img, "manufacturer_code", hdr.manuf_code);
        cJSON_AddNumberToObject(img, "image_type", hdr.image_type);
        cJSON_AddNumberToObject(img, "file_version", hdr.file_version);
        cJSON_AddNumberToObject(img, "stack_version", hdr.stack_version);
        cJSON_AddNumberToObject(img, "size", hdr.total);
        cJSON_AddStringToObject(img, "header", hdr.hdr_string);
    } else {
        cJSON_AddNullToObject(o, "image");
    }
    if (err[0]) {
        cJSON_AddStringToObject(o, "error", err);
    } else {
        cJSON_AddNullToObject(o, "error");
    }
    add_ieee(o, "target", has_target, target);
    if (st.need) {
        cJSON_AddNumberToObject(o, "need_offset", st.need_offset);
        cJSON_AddNumberToObject(o, "need_len", st.need_len);
    } else {
        cJSON_AddNullToObject(o, "need_offset");
        cJSON_AddNullToObject(o, "need_len");
    }
    cJSON_AddNumberToObject(o, "fetches", st.fetches);
    cJSON_AddNumberToObject(o, "fetch_errors", st.fetch_errors);
    cJSON_AddNumberToObject(o, "wait_responses", waits);

    if (xfer.phase != XFER_NONE) {
        cJSON *t = cJSON_AddObjectToObject(o, "transfer");
        add_ieee(t, "ieee", true, xfer.ieee);
        cJSON_AddNumberToObject(t, "short_addr", xfer.short_addr);
        cJSON_AddNumberToObject(t, "from_version", xfer.from_version);
        cJSON_AddNumberToObject(t, "to_version", xfer.to_version);
        zb_ota_device_t now_info;
        if (zb_ota_device_info(xfer.ieee, &now_info) && now_info.version_known) {
            cJSON_AddNumberToObject(t, "device_version", now_info.file_version);
        } else {
            cJSON_AddNullToObject(t, "device_version");
        }
        cJSON_AddNumberToObject(t, "offset", xfer.offset);
        cJSON_AddNumberToObject(t, "size", xfer.size);
        cJSON_AddNumberToObject(t, "started_s_ago", (double)((now - xfer.started_us) / 1000000));
        cJSON_AddNumberToObject(t, "progress_s_ago", (double)((now - xfer.progress_us) / 1000000));
        if (xfer.phase == XFER_DONE) {
            cJSON_AddNumberToObject(t, "status", xfer.status);
        } else {
            cJSON_AddNullToObject(t, "status");
        }
    } else {
        cJSON_AddNullToObject(o, "transfer");
    }

    cJSON_AddNumberToObject(o, "queries", queries);
    cJSON_AddNumberToObject(o, "refused", refused);
    cJSON *w = cJSON_AddArrayToObject(o, "waiting");
    for (size_t i = 0; i < ZOTA_WAKE_ROWS; i++) {
        if (!wake[i].used || wake[i].until_us <= now) {
            continue;
        }
        cJSON *e = cJSON_CreateObject();
        add_ieee(e, "ieee", true, wake[i].ieee);
        cJSON_AddNumberToObject(e, "s_left", (double)((wake[i].until_us - now) / 1000000));
        cJSON_AddNumberToObject(e, "notifies", wake[i].notifies);
        cJSON_AddNumberToObject(e, "last_s_ago", (double)((now - wake[i].last_sent_us) / 1000000));
        cJSON_AddItemToArray(w, e);
    }
    cJSON_AddNumberToObject(o, "wake_notifies_sent", wake_sent);
    cJSON_AddNumberToObject(o, "wake_notifies_refused", wake_failed);
    cJSON_AddNumberToObject(o, "notifies_delivered", n_delivered);
    cJSON_AddNumberToObject(o, "notifies_undelivered", n_undelivered);
    if (n_last.seen) {
        cJSON *c = cJSON_AddObjectToObject(o, "last_notify");
        cJSON_AddNumberToObject(c, "short_addr", n_last.short_addr);
        cJSON_AddNumberToObject(c, "status", n_last.status);
        cJSON_AddNumberToObject(c, "s_ago", (double)((now - n_last.at_us) / 1000000));
    } else {
        cJSON_AddNullToObject(o, "last_notify");
    }
    if (last.seen) {
        cJSON *l = cJSON_AddObjectToObject(o, "last_query");
        add_ieee(l, "ieee", last.ieee_known, last.ieee);
        cJSON_AddNumberToObject(l, "short_addr", last.short_addr);
        cJSON_AddNumberToObject(l, "manufacturer_code", last.q.manuf_code);
        cJSON_AddNumberToObject(l, "image_type", last.q.image_type);
        cJSON_AddNumberToObject(l, "file_version", last.q.file_version);
        cJSON_AddNumberToObject(l, "s_ago", (double)((now - last.at_us) / 1000000));
        cJSON_AddStringToObject(l, "answer", last.answer ? last.answer : "image offered");
    } else {
        cJSON_AddNullToObject(o, "last_query");
    }
    return o;
}

void zb_ota_add_device_json(cJSON *device, const uint8_t ieee[ZBC_IEEE_LEN])
{
    zb_ota_device_t d;
    if (!zb_ota_device_info(ieee, &d)) {
        memset(&d, 0, sizeof(d));
    }
    cJSON *o = cJSON_AddObjectToObject(device, "ota");
#define ADD_OPT(name, known, value)                    \
    do {                                               \
        if (known) {                                   \
            cJSON_AddNumberToObject(o, name, (value)); \
        } else {                                       \
            cJSON_AddNullToObject(o, name);            \
        }                                              \
    } while (0)
    ADD_OPT("ep", d.ep != 0, d.ep);
    ADD_OPT("manufacturer_code", d.manuf_known, d.manuf_code);
    ADD_OPT("image_type", d.type_known, d.image_type);
    ADD_OPT("file_version", d.version_known, d.file_version);
    ADD_OPT("hw_version", d.hw_known, d.hw_version);
    ADD_OPT("queried_s_ago", d.queried_us != 0, (double)((esp_timer_get_time() - d.queried_us) / 1000000));
#undef ADD_OPT
}
