/* See zb_ota.h. */
#include "zb_ota.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "heap_watch.h"
#include "state_rev.h"

static const char *TAG = "zb_ota";

/* A device that has asked for no block in this long has given up, or lost its
 * parent. Nothing is cancelled, and a device that resumes carries on, but the
 * ring's memory is given back (buf_release), and the transfer no longer stands
 * in the way of a new stream or a pairing. */
#define STALL_US        (120 * 1000000LL)
#define IDLE_CHECK_US   (30 * 1000000LL)

#define URL_MAX_LEN         512u
#define ETAG_MAX_LEN        80u
#define FETCH_STACK_SIZE    8192u
#define FETCH_TASK_PRIO     3
#define FETCH_TIMEOUT_MS    15000
#define FETCH_MAX_REDIRECTS 5
#define FETCH_MAX_RETRIES   5
/* A TLS handshake takes 36 KB for part of a second (measured), and the rest of
 * the hub goes on meanwhile. A page being answered can have some of it for a
 * moment, so a fetch waits this long for it before it counts as failed. */
#define FETCH_MIN_HEAP      44000u
#define FETCH_HEAP_WAIT_MS  5000

typedef enum {
    XFER_NONE = 0,
    XFER_SENDING,
    XFER_DONE,
} xfer_phase_t;

typedef enum {
    SRC_NONE = 0,
    SRC_URL,
    SRC_PUSH,
} src_kind_t;

typedef struct {
    bool            used;
    uint8_t         ieee[ZBC_IEEE_LEN];
    zb_ota_device_t d;
} ident_t;

/* >>> host-test region: zota-ring <<< */
/* Direct-mapped ring of 1 KiB pieces in RAM.
 *
 * Piece `p` of the image (bytes [p * 1024, (p + 1) * 1024)) always lives in slot
 * `p % ZOTA_SLOTS`. The piece behind the device's read cursor is never
 * overwritten, since a device asks again for a block whose answer it missed. A
 * refill starts with ZOTA_PREFETCH_LOW pieces left: it takes a TLS handshake,
 * some seconds, and a fast device reads about 1.5 KB in each. Pure: the caller
 * holds the lock and moves the bytes. */
#define ZOTA_PIECE_SIZE    1024u
#define ZOTA_SLOTS         16u
#define ZOTA_RING_BYTES    (ZOTA_SLOTS * ZOTA_PIECE_SIZE)
#define ZOTA_KEEP_BEHIND   1u
#define ZOTA_PREFETCH_LOW  6u

typedef struct {
    bool     valid;
    uint32_t piece;
    uint16_t valid_len;
} zota_slot_t;

typedef struct {
    uint32_t    total_size;
    zota_slot_t slots[ZOTA_SLOTS];
} zota_ring_t;

static uint32_t zota_ring_total_pieces(uint32_t total_size)
{
    if (total_size == 0) {
        return 0;
    }
    return (total_size - 1u) / ZOTA_PIECE_SIZE + 1u;
}

static uint16_t zota_ring_expected_len(uint32_t total_size, uint32_t piece)
{
    const uint32_t total_pcs = zota_ring_total_pieces(total_size);
    if (piece >= total_pcs) {
        return 0;
    }
    const uint32_t rem = total_size - piece * ZOTA_PIECE_SIZE;
    return rem >= ZOTA_PIECE_SIZE ? (uint16_t)ZOTA_PIECE_SIZE : (uint16_t)rem;
}

static void zota_ring_reset(zota_ring_t *r, uint32_t total_size)
{
    memset(r, 0, sizeof(*r));
    r->total_size = total_size;
}

static bool zota_ring_slot_complete(const zota_ring_t *r, uint32_t piece)
{
    const uint16_t exp = zota_ring_expected_len(r->total_size, piece);
    if (exp == 0) {
        return false;
    }
    const zota_slot_t *sl = &r->slots[piece % ZOTA_SLOTS];
    return sl->valid && sl->piece == piece && sl->valid_len >= exp;
}

static void zota_ring_commit(zota_ring_t *r, uint32_t piece, uint16_t valid_len)
{
    zota_slot_t *sl = &r->slots[piece % ZOTA_SLOTS];
    sl->valid       = valid_len > 0;
    sl->piece       = piece;
    sl->valid_len   = valid_len;
}

/* True iff every byte of [offset, offset + len) is currently in the ring. */
static bool zota_ring_has(const zota_ring_t *r, uint32_t offset, uint32_t len)
{
    if (r->total_size == 0 || len == 0 || offset >= r->total_size || len > r->total_size - offset) {
        return false;
    }
    const uint32_t first_pc = offset / ZOTA_PIECE_SIZE;
    const uint32_t last_pc  = (offset + len - 1u) / ZOTA_PIECE_SIZE;
    for (uint32_t s = first_pc; s <= last_pc; s++) {
        const zota_slot_t *sl = &r->slots[s % ZOTA_SLOTS];
        if (!sl->valid || sl->piece != s) {
            return false;
        }
        const uint32_t need = (s == last_pc) ? (((offset + len - 1u) % ZOTA_PIECE_SIZE) + 1u) : ZOTA_PIECE_SIZE;
        if (sl->valid_len < need) {
            return false;
        }
    }
    return true;
}

/* Contiguous cached bytes available from `cursor_offset` onward. */
static uint32_t zota_ring_buffered_ahead(const zota_ring_t *r, uint32_t cursor_offset)
{
    if (r->total_size == 0 || cursor_offset >= r->total_size) {
        return 0;
    }
    const uint32_t total_pcs = zota_ring_total_pieces(r->total_size);
    const uint32_t cur_pc    = cursor_offset / ZOTA_PIECE_SIZE;
    uint32_t       s         = cur_pc;
    while (s < total_pcs && s - cur_pc < ZOTA_SLOTS && zota_ring_slot_complete(r, s)) {
        s++;
    }
    if (s == cur_pc) {
        return 0;
    }
    uint32_t end_byte = s * ZOTA_PIECE_SIZE;
    if (end_byte > r->total_size || s == total_pcs) {
        end_byte = r->total_size;
    }
    return end_byte > cursor_offset ? end_byte - cursor_offset : 0;
}

/* Plans the next contiguous run of missing pieces [start, end) starting at
 * or ahead of `cursor_offset`, never overwriting the trailing keep-behind slot.
 * Returns true if a fetch/push should run now. */
static bool zota_ring_plan(const zota_ring_t *r, uint32_t cursor_offset, bool force,
                           uint32_t *start_pc, uint32_t *end_pc)
{
    if (r->total_size == 0 || cursor_offset >= r->total_size) {
        return false;
    }
    const uint32_t total_pcs = zota_ring_total_pieces(r->total_size);
    const uint32_t cur_pc    = cursor_offset / ZOTA_PIECE_SIZE;
    const uint32_t keep      = total_pcs <= ZOTA_SLOTS ? 0u : ZOTA_KEEP_BEHIND;
    const uint32_t window    = ZOTA_SLOTS - keep;
    uint32_t       limit     = cur_pc + window;
    if (limit > total_pcs) {
        limit = total_pcs;
    }
    uint32_t first_miss = cur_pc;
    while (first_miss < limit && zota_ring_slot_complete(r, first_miss)) {
        first_miss++;
    }
    if (first_miss >= limit) {
        return false;
    }
    const uint32_t ahead = first_miss - cur_pc;
    if (!force && ahead > ZOTA_PREFETCH_LOW) {
        return false;
    }
    uint32_t stop = first_miss + 1u;
    while (stop < limit && !zota_ring_slot_complete(r, stop)) {
        stop++;
    }
    *start_pc = first_miss;
    *end_pc   = stop;
    return true;
}
/* >>> end host-test region: zota-ring <<< */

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

static portMUX_TYPE       s_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_idle_timer;

static zb_ota_cb_t s_on_data_ready;
static zb_ota_cb_t s_on_url_ready;

/* Active stream / ring state. `s_gen` increments on every new session or
 * forget, so an in-flight HTTP fetch detects cancellation immediately. */
static uint32_t        s_gen;
static bool            s_have;
static bool            s_probing;       /* initial URL probe in progress */
static src_kind_t      s_src;
static zbc_ota_hdr_t   s_hdr;
static zota_ring_t     s_ring;
static char            s_url[URL_MAX_LEN];
static uint32_t        s_base_offset;
static uint32_t        s_remote_total;
static char            s_etag[ETAG_MAX_LEN];
static zb_ota_expect_t s_expect;
static char            s_error[128];

/* On-demand URL fetcher task state (zero task/TLS heap while idle). */
static bool     s_fetch_running;
static bool     s_refill_pending;
static uint32_t s_refill_cursor;
static bool     s_refill_force;
static uint32_t s_fetches;
static uint32_t s_fetch_errors;
static uint32_t s_wait_responses;

/* Push-mode window requested from browser (NULL in JSON when not needed). */
static bool     s_need;
static uint32_t s_need_offset;
static uint32_t s_need_len;

static bool    s_has_target;
static uint8_t s_target[ZBC_IEEE_LEN];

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

/* ---------------------------------------------------------------- helpers */

static bool xfer_busy_locked(int64_t now)
{
    return s_xfer.phase == XFER_SENDING && now - s_xfer.progress_us < STALL_US;
}

static bool gen_matches(uint32_t gen)
{
    portENTER_CRITICAL(&s_mux);
    const bool ok = s_gen == gen;
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

static void notify_data_ready(void)
{
    zb_ota_cb_t cb = s_on_data_ready;
    if (cb) {
        cb();
    }
}

/* Recomputes s_need_offset/s_need_len in push mode. Caller holds s_mux. */
static bool update_push_need_locked(uint32_t cursor_offset, bool force)
{
    const bool     was_need = s_need;
    const uint32_t was_off  = s_need_offset;
    uint32_t       s0 = 0, s1 = 0;
    if (s_have && s_src == SRC_PUSH && zota_ring_plan(&s_ring, cursor_offset, force, &s0, &s1)) {
        const uint32_t off = s0 * ZOTA_PIECE_SIZE;
        uint32_t       end = s1 * ZOTA_PIECE_SIZE;
        if (end > s_hdr.total) {
            end = s_hdr.total;
        }
        s_need        = true;
        s_need_offset = off;
        s_need_len    = end - off;
    } else {
        s_need        = false;
        s_need_offset = 0;
        s_need_len    = 0;
    }
    return s_need != was_need || (s_need && s_need_offset != was_off);
}

/* >>> host-test region: zota-buf <<< */
/* The ring's memory, and who may have it.
 *
 * Each piece has a buffer of its own, there only from when the piece arrives
 * until the device has read past it. So the ring is nearly empty when it is
 * refilled, which is when the TLS handshake needs 36 KB of heap next to it. All
 * of it is given back when the transfer has ended, when the stream is dropped,
 * and when the device has asked for nothing in STALL_US. The stream itself
 * stays, and what was in the ring can be fetched again, so a device that asks
 * later is only made to wait for it.
 *
 * A pairing over Bluetooth needs most of the heap, and so does a download over
 * TLS, so the two never run together: zb_ota_hold refuses a pairing while a
 * device is being sent firmware, and while one holds the heap no fetch starts,
 * no memory is kept and every new stream is refused. A device that asks for a
 * block meanwhile is told to wait. */
static uint8_t *s_data[ZOTA_SLOTS];   /* set where s_ring's slot is valid */
static int64_t  s_used_us;            /* when a piece was last put in or read */
static bool     s_hold;               /* a pairing has the heap */

static uint32_t buf_held_locked(void)
{
    uint32_t n = 0;
    for (size_t i = 0; i < ZOTA_SLOTS; i++) {
        n += s_data[i] != NULL;
    }
    return n;
}

/* Empties the ring. What it held goes to `old`, for buf_free outside s_mux. */
static void buf_take_locked(uint8_t *old[ZOTA_SLOTS])
{
    memcpy(old, s_data, sizeof(s_data));
    memset(s_data, 0, sizeof(s_data));
    zota_ring_reset(&s_ring, s_ring.total_size);
    /* Nothing to push until the device asks again: see kick_refill. */
    s_need        = false;
    s_need_offset = 0;
    s_need_len    = 0;
}

static void buf_free(uint8_t *old[ZOTA_SLOTS])
{
    for (size_t i = 0; i < ZOTA_SLOTS; i++) {
        free(old[i]);
    }
}

/* Puts one piece into the ring. `data` is a heap buffer of `len` bytes and the
 * ring's from here on; on false - the stream has changed - still the caller's. */
static bool commit_piece(uint32_t gen, uint32_t piece, uint8_t *data, uint16_t len)
{
    if (!data || len == 0 || len > ZOTA_PIECE_SIZE) {
        return false;
    }
    uint8_t *old = NULL;
    portENTER_CRITICAL(&s_mux);
    const bool ok = s_gen == gen && !s_hold;
    if (ok) {
        old                        = s_data[piece % ZOTA_SLOTS];
        s_data[piece % ZOTA_SLOTS] = data;
        s_used_us                  = esp_timer_get_time();
        zota_ring_commit(&s_ring, piece, len);
    }
    portEXIT_CRITICAL(&s_mux);
    free(old);
    if (ok) {
        notify_data_ready();
    }
    return ok;
}

/* Copies [off, off + len) out, if all of it is there. */
static bool buf_read_locked(uint32_t off, uint8_t *out, uint32_t len)
{
    s_used_us = esp_timer_get_time();
    if (!zota_ring_has(&s_ring, off, len)) {
        return false;
    }
    while (len > 0) {
        const uint32_t at   = off % ZOTA_PIECE_SIZE;
        const uint32_t take = len < ZOTA_PIECE_SIZE - at ? len : ZOTA_PIECE_SIZE - at;
        memcpy(out, s_data[off / ZOTA_PIECE_SIZE % ZOTA_SLOTS] + at, take);
        out += take;
        off += take;
        len -= take;
    }
    return true;
}

/* The device reads at `off`: takes out the piece it is done with, the one in
 * front of those kept for a block it asks for again. For the caller to free. */
static uint8_t *buf_pass_locked(uint32_t off)
{
    const uint32_t cur = off / ZOTA_PIECE_SIZE;
    if (cur <= ZOTA_KEEP_BEHIND) {
        return NULL;
    }
    const uint32_t gone = cur - ZOTA_KEEP_BEHIND - 1u;
    zota_slot_t   *sl   = &s_ring.slots[gone % ZOTA_SLOTS];
    if (!sl->valid || sl->piece != gone) {
        return NULL;
    }
    uint8_t *old              = s_data[gone % ZOTA_SLOTS];
    s_data[gone % ZOTA_SLOTS] = NULL;
    sl->valid                 = false;
    return old;
}

/* Gives the memory back once nobody reads the ring. Not under a fetch, which is
 * filling it. */
static void buf_release(void)
{
    uint8_t      *old[ZOTA_SLOTS] = { 0 };
    const int64_t now             = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    if (!s_fetch_running && buf_held_locked() > 0 &&
        (s_xfer.phase == XFER_DONE || now - s_used_us >= STALL_US)) {
        buf_take_locked(old);
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);
}

/* The one place that lets a fetch task start: true when the caller is to create
 * it. Checked together with s_hold, so a pairing cannot begin in between. */
static bool fetch_may_start(void)
{
    portENTER_CRITICAL(&s_mux);
    const bool go = !s_fetch_running && !s_hold;
    if (go) {
        s_fetch_running = true;
    }
    portEXIT_CRITICAL(&s_mux);
    return go;
}

bool zb_ota_hold(void)
{
    uint8_t      *old[ZOTA_SLOTS] = { 0 };
    const int64_t now             = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    const bool ok = !s_probing && !s_fetch_running && !xfer_busy_locked(now);
    if (ok) {
        s_hold = true;
        buf_take_locked(old);
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);
    return ok;
}

void zb_ota_unhold(void)
{
    portENTER_CRITICAL(&s_mux);
    s_hold = false;
    portEXIT_CRITICAL(&s_mux);
}
/* >>> end host-test region: zota-buf <<< */

/* ----------------------------------------------------- HTTP Range fetcher */

typedef struct {
    bool     has_cr;
    uint32_t cr_start;
    uint32_t cr_end;
    uint32_t cr_total;
    char     etag[ETAG_MAX_LEN];
} http_hdr_ctx_t;

static esp_err_t http_event_cb(esp_http_client_event_t *evt)
{
    http_hdr_ctx_t *ctx = (http_hdr_ctx_t *)evt->user_data;
    if (!ctx || evt->event_id != HTTP_EVENT_ON_HEADER || !evt->header_key || !evt->header_value) {
        return ESP_OK;
    }
    if (strcasecmp(evt->header_key, "Content-Range") == 0) {
        ctx->has_cr = zbc_ota_parse_content_range(evt->header_value, &ctx->cr_start, &ctx->cr_end, &ctx->cr_total);
    } else if (strcasecmp(evt->header_key, "ETag") == 0) {
        strlcpy(ctx->etag, evt->header_value, sizeof(ctx->etag));
    }
    return ESP_OK;
}

/* Opens `client` with a Range header and follows up to FETCH_MAX_REDIRECTS
 * redirects. The caller keeps the original URL in `s_url` rather than caching
 * esp_http_client_get_url() (which strips query strings and breaks signed CDN
 * redirect targets such as GitHub release assets). */
static esp_err_t open_range_request(esp_http_client_handle_t client, uint32_t range_start, uint32_t range_end,
                                    http_hdr_ctx_t *hctx, int *status_out, int64_t *content_len_out)
{
    char range_val[48];
    snprintf(range_val, sizeof(range_val), "bytes=%" PRIu32 "-%" PRIu32, range_start, range_end);
    esp_http_client_set_header(client, "Range", range_val);
    esp_http_client_set_header(client, "Accept-Encoding", "identity");

    for (int hop = 0; hop <= FETCH_MAX_REDIRECTS; hop++) {
        memset(hctx, 0, sizeof(*hctx));
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            return err;
        }
        const int64_t clen = esp_http_client_fetch_headers(client);
        if (clen < 0 && esp_http_client_is_chunked_response(client) == false) {
            esp_http_client_close(client);
            return ESP_FAIL;
        }
        const int status = esp_http_client_get_status_code(client);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            esp_http_client_close(client);
            if (hop == FETCH_MAX_REDIRECTS) {
                return ESP_ERR_HTTP_MAX_REDIRECT;
            }
            err = esp_http_client_set_redirection(client);
            if (err != ESP_OK) {
                return err;
            }
            continue;
        }
        *status_out      = status;
        *content_len_out = clen;
        return ESP_OK;
    }
    return ESP_ERR_HTTP_MAX_REDIRECT;
}

static esp_http_client_handle_t make_http_client(const char *url, http_hdr_ctx_t *hctx)
{
    esp_http_client_config_t cfg = {
        .url                   = url,
        .method                = HTTP_METHOD_GET,
        .timeout_ms            = FETCH_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .max_redirection_count = FETCH_MAX_REDIRECTS,
        .buffer_size           = 2048,
        .buffer_size_tx        = 1024,
        .event_handler         = http_event_cb,
        .user_data             = hctx,
        .crt_bundle_attach     = esp_crt_bundle_attach,
    };
    return esp_http_client_init(&cfg);
}

/* Reads exactly `want` bytes (or until EOF/error/cancel) from an open client. */
static int read_chunk(esp_http_client_handle_t client, uint32_t gen, uint8_t *buf, size_t want)
{
    size_t got = 0;
    while (got < want) {
        if (!gen_matches(gen)) {
            return -2;
        }
        int r = esp_http_client_read(client, (char *)(buf + got), (int)(want - got));
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                break;
            }
            return -1;
        }
        got += (size_t)r;
    }
    return (int)got;
}

/* Waits until the heap has room for a TLS handshake. Returns why not, or NULL. */
static const char *fetch_memory(uint32_t gen)
{
    for (int waited = 0;; waited += 500) {
        const size_t have = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (have >= FETCH_MIN_HEAP) {
            return NULL;
        }
        if (waited >= FETCH_HEAP_WAIT_MS) {
            ESP_LOGW(TAG, "Low heap (%u B): no firmware download now", (unsigned)have);
            return "not enough memory for the download";
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        if (!gen_matches(gen)) {
            return "cancelled";
        }
    }
}

static const char *check_expected(const zbc_ota_hdr_t *hdr, uint32_t remote_total, const zb_ota_expect_t *e)
{
    if (!e) {
        return NULL;
    }
    if (e->has_manuf && hdr->manuf_code != e->manuf_code) {
        return "the file is for another manufacturer than the index says";
    }
    if (e->has_type && hdr->image_type != e->image_type) {
        return "the file is for another image type than the index says";
    }
    if (e->has_version && hdr->file_version != e->file_version) {
        return "the file is another version than the index says";
    }
    if (e->has_file_size && remote_total != 0 && remote_total != e->file_size) {
        return "the download size differs from what the index says";
    }
    return NULL;
}

/* Initial URL probe + prefetch of the start of the image. Returns NULL on success,
 * or a human-readable error message. */
static const char *probe_url(uint32_t gen, char *err_buf, size_t err_cap)
{
    /* Only one zb_ota_fetch task runs at a time; keep URL copy off the TLS stack. */
    static char     url[URL_MAX_LEN];
    zb_ota_expect_t expect;
    portENTER_CRITICAL(&s_mux);
    if (s_gen != gen) {
        portEXIT_CRITICAL(&s_mux);
        return "cancelled";
    }
    memcpy(url, s_url, sizeof(url));
    expect = s_expect;
    portEXIT_CRITICAL(&s_mux);

    const char *no = fetch_memory(gen);
    if (no) {
        return no;
    }

    http_hdr_ctx_t           hctx   = { 0 };
    esp_http_client_handle_t client = make_http_client(url, &hctx);
    if (!client) {
        return "out of memory starting HTTP client";
    }

    int     status = 0;
    int64_t clen   = 0;
    /* One ring full, of which a vendor wrapper can be up to 4 KiB. */
    esp_err_t err = open_range_request(client, 0, ZOTA_RING_BYTES - 1u, &hctx, &status, &clen);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        snprintf(err_buf, err_cap, "could not reach firmware server (%s)", esp_err_to_name(err));
        return err_buf;
    }

    uint32_t remote_total = 0;
    uint32_t body_len     = 0;
    if (status == 206) {
        if (!hctx.has_cr || hctx.cr_start != 0) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return "invalid Content-Range header from firmware server";
        }
        remote_total = hctx.cr_total;
        body_len     = hctx.cr_end - hctx.cr_start + 1u;
    } else if (status == 200) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return "the server does not support HTTP Range requests";
    } else {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(err_buf, err_cap, "firmware server answered HTTP %d", status);
        return err_buf;
    }

    /* Read up to 4096 + ZBC_OTA_HDR_MAX bytes to find and validate the header. */
    const size_t head_cap  = ZBC_OTA_WRAPPER_MAX + ZBC_OTA_HDR_MAX;
    const size_t head_want = body_len < head_cap ? body_len : head_cap;
    uint8_t     *head_buf  = malloc(head_cap);
    if (!head_buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return "out of memory buffering firmware header";
    }

    const int head_got = read_chunk(client, gen, head_buf, head_want);
    if (head_got < 0 || (size_t)head_got < ZBC_OTA_HDR_MIN) {
        free(head_buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return head_got == -2 ? "cancelled" : "connection dropped while reading firmware header";
    }

    uint32_t      base_offset = 0;
    zbc_ota_hdr_t hdr         = { 0 };
    const char   *why         = zbc_ota_find_header(head_buf, (size_t)head_got, remote_total, &base_offset, &hdr);
    if (!why) {
        why = check_expected(&hdr, remote_total, &expect);
    }
    if (why) {
        free(head_buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return why;
    }

    /* Initialise the ring with the verified header before committing pieces. */
    portENTER_CRITICAL(&s_mux);
    if (s_gen != gen) {
        portEXIT_CRITICAL(&s_mux);
        free(head_buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return "cancelled";
    }
    strlcpy(s_etag, hctx.etag, sizeof(s_etag));
    s_base_offset  = base_offset;
    s_remote_total = remote_total;
    s_hdr          = hdr;
    zota_ring_reset(&s_ring, hdr.total);
    portEXIT_CRITICAL(&s_mux);

    /* The image starts at base_offset, so its first pieces are in head_buf. */
    const char *fail   = NULL;
    uint32_t    pos    = base_offset;
    uint32_t    pieces = 0;
    while (!fail) {
        const uint16_t len = zota_ring_expected_len(hdr.total, pieces);
        if (len == 0 || pos + len > body_len) {
            break;
        }
        uint8_t       *pc   = malloc(len);
        const uint32_t left = pos < (uint32_t)head_got ? (uint32_t)head_got - pos : 0;
        const uint32_t have = left < len ? left : len;
        if (!pc) {
            fail = "out of memory buffering firmware";
            break;
        }
        memcpy(pc, head_buf + pos, have);
        if (have < len && read_chunk(client, gen, pc + have, len - have) != (int)(len - have)) {
            fail = "connection dropped while reading the start of the image";
        } else if (!commit_piece(gen, pieces, pc, len)) {
            fail = "cancelled";
        } else {
            pc   = NULL;
            pos += len;
            pieces++;
        }
        free(pc);
    }
    free(head_buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (fail) {
        return fail;
    }
    if (pieces == 0) {
        return "the first download was too short";
    }

    bool        should_notify = false;
    zb_ota_cb_t ready_cb      = NULL;
    portENTER_CRITICAL(&s_mux);
    if (s_gen == gen) {
        s_probing     = false;
        s_have        = true;
        s_fetches++;
        s_error[0]    = '\0';
        should_notify = s_has_target;
        ready_cb      = s_on_url_ready;
    }
    portEXIT_CRITICAL(&s_mux);

    ESP_LOGI(TAG, "Streaming Zigbee image: manufacturer 0x%04x, type 0x%04x, version 0x%08" PRIx32 ", %" PRIu32
                  " bytes (wrapper %" PRIu32 " B, %" PRIu32 " KB buffered), '%s'",
             hdr.manuf_code, hdr.image_type, hdr.file_version, hdr.total, base_offset, pieces, hdr.hdr_string);
    zbc_state_bump();
    if (should_notify && ready_cb) {
        ready_cb();
    }
    return NULL;
}

/* Fetches pieces [start_pc, end_pc) via a single HTTP Range GET. */
static const char *fetch_range(uint32_t gen, uint32_t start_pc, uint32_t end_pc,
                                       char *err_buf, size_t err_cap)
{
    static char url[URL_MAX_LEN];
    char        want_etag[ETAG_MAX_LEN];
    uint32_t base_offset, total_size, remote_total;
    portENTER_CRITICAL(&s_mux);
    if (s_gen != gen || !s_have || s_src != SRC_URL) {
        portEXIT_CRITICAL(&s_mux);
        return "cancelled";
    }
    memcpy(url, s_url, sizeof(url));
    memcpy(want_etag, s_etag, sizeof(want_etag));
    base_offset  = s_base_offset;
    total_size   = s_hdr.total;
    remote_total = s_remote_total;
    portEXIT_CRITICAL(&s_mux);

    const char *no = fetch_memory(gen);
    if (no) {
        return no;
    }

    const uint32_t log_start = start_pc * ZOTA_PIECE_SIZE;
    uint32_t       log_end   = end_pc * ZOTA_PIECE_SIZE;
    if (log_end > total_size) {
        log_end = total_size;
    }
    if (log_start >= log_end) {
        return NULL;
    }
    const uint32_t http_start = base_offset + log_start;
    const uint32_t http_end   = base_offset + log_end - 1u;

    http_hdr_ctx_t           hctx   = { 0 };
    esp_http_client_handle_t client = make_http_client(url, &hctx);
    if (!client) {
        return "out of memory starting HTTP client";
    }

    int       status = 0;
    int64_t   clen   = 0;
    esp_err_t err    = open_range_request(client, http_start, http_end, &hctx, &status, &clen);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        snprintf(err_buf, err_cap, "HTTP Range request failed (%s)", esp_err_to_name(err));
        return err_buf;
    }
    if (status != 206 || !hctx.has_cr || hctx.cr_start != http_start || hctx.cr_end != http_end ||
        (remote_total != 0 && hctx.cr_total != remote_total)) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        snprintf(err_buf, err_cap, "unexpected HTTP %d / Content-Range for offset %" PRIu32, status, log_start);
        return err_buf;
    }
    if (want_etag[0] && hctx.etag[0] && strcmp(want_etag, hctx.etag) != 0) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return "remote firmware file changed during transfer (ETag mismatch)";
    }

    const char *fail_why = NULL;
    for (uint32_t pc = start_pc; pc < end_pc; pc++) {
        const uint16_t exp = zota_ring_expected_len(total_size, pc);
        if (exp == 0) {
            break;
        }
        uint8_t *data = malloc(exp);
        if (!data) {
            fail_why = "out of memory buffering firmware";
            break;
        }
        const int r = read_chunk(client, gen, data, exp);
        if (r != (int)exp) {
            fail_why = r == -2 ? "cancelled" : "connection dropped during Range fetch";
        } else if (!commit_piece(gen, pc, data, exp)) {
            fail_why = "cancelled";
        }
        if (fail_why) {
            free(data);
            break;
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!fail_why) {
        portENTER_CRITICAL(&s_mux);
        if (s_gen == gen) {
            s_fetches++;
            s_error[0] = '\0';
        }
        portEXIT_CRITICAL(&s_mux);
    }
    return fail_why;
}

static void fetch_task(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    char     err_buf[sizeof(s_error)];

    for (;;) {
        heap_watch_mark("ota_fetch", gen);

        /* Phase 1: initial probe, if needed. */
        bool need_probe = false;
        portENTER_CRITICAL(&s_mux);
        need_probe = (s_gen == gen && s_probing && s_src == SRC_URL);
        portEXIT_CRITICAL(&s_mux);

        if (need_probe) {
            const char *why = probe_url(gen, err_buf, sizeof(err_buf));
            if (why && gen_matches(gen)) {
                ESP_LOGE(TAG, "Zigbee OTA URL probe failed: %s", why);
                uint8_t *old[ZOTA_SLOTS] = { 0 };
                portENTER_CRITICAL(&s_mux);
                if (s_gen == gen) {
                    buf_take_locked(old);
                    s_probing = false;
                    s_have    = false;
                    s_src     = SRC_NONE;
                    s_fetch_errors++;
                    strlcpy(s_error, why, sizeof(s_error));
                }
                portEXIT_CRITICAL(&s_mux);
                buf_free(old);
                zbc_state_bump();
                goto check_next;
            }
        }

        /* Phase 2: drain any pending refill requests, with backoff on transient errors. */
        int retries = 0;
        for (;;) {
            uint32_t s0 = 0, s1 = 0;
            bool     have_work = false;
            portENTER_CRITICAL(&s_mux);
            if (s_gen == gen && s_have && s_src == SRC_URL && s_refill_pending) {
                const uint32_t cursor = s_refill_cursor;
                const bool     force  = s_refill_force;
                s_refill_pending      = false;
                s_refill_force        = false;
                have_work             = zota_ring_plan(&s_ring, cursor, force, &s0, &s1);
            }
            portEXIT_CRITICAL(&s_mux);
            if (!have_work) {
                break;
            }
            const char *why = fetch_range(gen, s0, s1, err_buf, sizeof(err_buf));
            if (!why) {
                retries = 0;
                continue;
            }
            if (!gen_matches(gen)) {
                break;
            }
            ESP_LOGW(TAG, "OTA Range fetch [%" PRIu32 "..%" PRIu32 ") failed (%d/%d): %s",
                     s0, s1, retries + 1, FETCH_MAX_RETRIES, why);
            portENTER_CRITICAL(&s_mux);
            if (s_gen == gen) {
                s_fetch_errors++;
                strlcpy(s_error, why, sizeof(s_error));
            }
            portEXIT_CRITICAL(&s_mux);
            zbc_state_bump();
            if (++retries >= FETCH_MAX_RETRIES) {
                break;
            }
            const uint32_t delay_ms = (uint32_t)(2000u << (retries - 1 > 2 ? 2 : retries - 1));
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
            portENTER_CRITICAL(&s_mux);
            if (s_gen == gen && s_have && s_src == SRC_URL) {
                s_refill_pending = true;
                s_refill_force   = true;
            }
            portEXIT_CRITICAL(&s_mux);
        }

    check_next:
        /* Before exiting, atomically check whether a newer session or refill
         * arrived while we were finishing up, so no wakeup can be missed. */
        bool keep_going = false;
        portENTER_CRITICAL(&s_mux);
        if (s_src == SRC_URL && (s_probing || (s_have && s_refill_pending))) {
            gen        = s_gen;
            keep_going = true;
        } else {
            s_fetch_running = false;
        }
        portEXIT_CRITICAL(&s_mux);
        if (!keep_going) {
            break;
        }
    }
    vTaskDelete(NULL);
}

static bool start_fetch_task(uint32_t gen)
{
    if (!fetch_may_start()) {
        return true;
    }
    if (xTaskCreate(fetch_task, "zb_ota_fetch", FETCH_STACK_SIZE, (void *)(uintptr_t)gen,
                    FETCH_TASK_PRIO, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_mux);
        s_fetch_running = false;
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGE(TAG, "Could not spawn zb_ota_fetch task");
        return false;
    }
    return true;
}

/* Has the ring refilled from `cursor_offset` on, if it is due. Not while a
 * pairing has the heap: the device asks again every few seconds. */
static void kick_refill(uint32_t cursor_offset, bool force)
{
    uint32_t   gen   = 0;
    bool       spawn = false;
    bool       bump  = false;
    portENTER_CRITICAL(&s_mux);
    if (s_hold) {
        /* Nothing now. */
    } else if (s_have && s_src == SRC_URL) {
        uint32_t s0, s1;
        if (zota_ring_plan(&s_ring, cursor_offset, force, &s0, &s1)) {
            s_refill_pending = true;
            s_refill_cursor  = cursor_offset;
            s_refill_force   = s_refill_force || force;
            gen              = s_gen;
            spawn            = !s_fetch_running;
        }
    } else if (s_have && s_src == SRC_PUSH) {
        bump = update_push_need_locked(cursor_offset, force);
    }
    portEXIT_CRITICAL(&s_mux);

    if (spawn) {
        start_fetch_task(gen);
    }
    if (bump) {
        zbc_state_bump();
    }
}

/* ------------------------------------------------------------------- init */

void zb_ota_set_callbacks(zb_ota_cb_t on_data_ready, zb_ota_cb_t on_url_ready)
{
    s_on_data_ready = on_data_ready;
    s_on_url_ready  = on_url_ready;
}

bool zb_ota_has_image(void)
{
    portENTER_CRITICAL(&s_mux);
    const bool ok = s_have;
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

static void idle_timer_cb(void *arg)
{
    (void)arg;
    buf_release();
}

esp_err_t zb_ota_init(void)
{
    const esp_timer_create_args_t args = {
        .callback              = idle_timer_cb,
        .name                  = "zb_ota_idle",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&args, &s_idle_timer);
    return err == ESP_OK ? esp_timer_start_periodic(s_idle_timer, IDLE_CHECK_US) : err;
}

/* ---------------------------------------------------------- session start */

#define PAIRING_NOW "a Matter device is being paired right now; try again when that is done"

static bool url_is_valid(const char *url)
{
    if (!url) {
        return false;
    }
    const size_t len = strlen(url);
    if (len < 10 || len >= URL_MAX_LEN) {
        return false;
    }
    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        const uint8_t c = (uint8_t)url[i];
        if (c <= 0x20 || c >= 0x7F) {
            return false;
        }
    }
    return true;
}

const char *zb_ota_start_url(const char *url, const uint8_t *ieee, const zb_ota_expect_t *expect)
{
    if (!url_is_valid(url)) {
        return "url must be a valid http:// or https:// address";
    }
    const int64_t now = esp_timer_get_time();
    uint32_t      gen = 0;
    const char   *no  = NULL;
    uint8_t      *old[ZOTA_SLOTS] = { 0 };

    portENTER_CRITICAL(&s_mux);
    if (s_hold) {
        no = PAIRING_NOW;
    } else if (s_probing) {
        no = "another firmware URL is being fetched right now";
    } else if (xfer_busy_locked(now)) {
        no = "a device is downloading firmware right now";
    } else {
        s_gen++;
        gen              = s_gen;
        s_have           = false;
        s_probing        = true;
        s_src            = SRC_URL;
        s_base_offset    = 0;
        s_remote_total   = 0;
        s_etag[0]        = '\0';
        s_error[0]       = '\0';
        s_refill_pending = false;
        s_refill_force   = false;
        s_fetches        = 0;
        s_fetch_errors   = 0;
        s_wait_responses = 0;
        strlcpy(s_url, url, sizeof(s_url));
        if (expect) {
            s_expect = *expect;
        } else {
            memset(&s_expect, 0, sizeof(s_expect));
        }
        buf_take_locked(old);
        zota_ring_reset(&s_ring, 0);
        s_has_target = ieee != NULL;
        if (ieee) {
            memcpy(s_target, ieee, ZBC_IEEE_LEN);
        }
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);

    if (no) {
        return no;
    }
    zbc_state_bump();
    if (!start_fetch_task(gen)) {
        zb_ota_forget();
        return "not enough memory to start the download";
    }
    return NULL;
}

const char *zb_ota_start_push(const uint8_t *hdr_bytes, size_t hdr_len, const uint8_t *ieee, zbc_ota_hdr_t *hdr_out)
{
    zbc_ota_hdr_t hdr;
    const char   *why = zbc_ota_header_check(hdr_bytes, hdr_len, 0, &hdr);
    if (why) {
        return why;
    }
    const int64_t now = esp_timer_get_time();
    const char   *no  = NULL;
    uint8_t      *old[ZOTA_SLOTS] = { 0 };

    portENTER_CRITICAL(&s_mux);
    if (s_hold) {
        no = PAIRING_NOW;
    } else if (s_probing) {
        no = "a firmware URL is being fetched right now";
    } else if (xfer_busy_locked(now)) {
        no = "a device is downloading firmware right now";
    } else {
        s_gen++;
        s_have           = true;
        s_probing        = false;
        s_src            = SRC_PUSH;
        s_hdr            = hdr;
        s_url[0]         = '\0';
        s_base_offset    = 0;
        s_remote_total   = hdr.total;
        s_etag[0]        = '\0';
        s_error[0]       = '\0';
        s_refill_pending = false;
        s_refill_force   = false;
        s_fetches        = 0;
        s_fetch_errors   = 0;
        s_wait_responses = 0;
        buf_take_locked(old);
        zota_ring_reset(&s_ring, hdr.total);
        update_push_need_locked(0, true);
        s_has_target = ieee != NULL;
        if (ieee) {
            memcpy(s_target, ieee, ZBC_IEEE_LEN);
        }
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);

    if (no) {
        return no;
    }
    if (hdr_out) {
        *hdr_out = hdr;
    }
    ESP_LOGI(TAG, "Local Zigbee image stream: manufacturer 0x%04x, type 0x%04x, version 0x%08" PRIx32 ", %" PRIu32
                  " bytes, '%s'",
             hdr.manuf_code, hdr.image_type, hdr.file_version, hdr.total, hdr.hdr_string);
    zbc_state_bump();
    return NULL;
}

static esp_err_t reply_json(httpd_req_t *req, const char *status, cJSON *root)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

static esp_err_t reply_err(httpd_req_t *req, const char *status, const char *why)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", why);
    return reply_json(req, status, root);
}

esp_err_t zb_ota_handle_chunk(httpd_req_t *req, uint32_t offset)
{
    uint32_t gen = 0, total = 0;
    bool     ok  = false;
    portENTER_CRITICAL(&s_mux);
    const bool held = s_hold;
    if (s_have && s_src == SRC_PUSH) {
        gen   = s_gen;
        total = s_hdr.total;
        ok    = true;
    }
    portEXIT_CRITICAL(&s_mux);

    if (!ok) {
        return reply_err(req, "409 Conflict", "no local file stream is active");
    }
    if (held) {
        return reply_err(req, "409 Conflict", PAIRING_NOW);
    }
    if (offset % ZOTA_PIECE_SIZE != 0 || offset >= total) {
        return reply_err(req, "400 Bad Request", "chunk offset must be 1024-byte aligned within the image");
    }
    const size_t body_len = req->content_len;
    if (body_len == 0 || body_len > ZOTA_RING_BYTES || body_len > total - offset) {
        return reply_err(req, "400 Bad Request", "invalid chunk length");
    }
    if ((offset + body_len < total) && (body_len % ZOTA_PIECE_SIZE != 0)) {
        return reply_err(req, "400 Bad Request", "non-final chunk length must be a multiple of 1024 bytes");
    }

    uint32_t      piece    = offset / ZOTA_PIECE_SIZE;
    size_t        rem      = body_len;
    const char   *fail     = NULL;
    int           timeouts = 0;
    const int64_t deadline = esp_timer_get_time() + 30 * 1000000LL;
    while (rem > 0) {
        const size_t want = rem >= ZOTA_PIECE_SIZE ? ZOTA_PIECE_SIZE : rem;
        size_t       got  = 0;
        uint8_t     *data = malloc(want);
        if (!data) {
            return reply_err(req, "500 Internal Server Error", "out of memory");
        }
        while (got < want) {
            int r = httpd_req_recv(req, (char *)(data + got), want - got);
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3 && esp_timer_get_time() < deadline) {
                continue;
            }
            if (r > 0 && esp_timer_get_time() >= deadline) {
                r = HTTPD_SOCK_ERR_TIMEOUT;
            }
            if (r <= 0) {
                fail = (r == HTTPD_SOCK_ERR_TIMEOUT)
                    ? "chunk upload timed out"
                    : "connection dropped during chunk upload";
                break;
            }
            got += (size_t)r;
        }
        if (!fail && !commit_piece(gen, piece, data, (uint16_t)want)) {
            fail = "stream cancelled";
        }
        if (fail) {
            free(data);
            break;
        }
        piece++;
        rem -= want;
    }

    if (fail) {
        return reply_err(req, "400 Bad Request", fail);
    }

    portENTER_CRITICAL(&s_mux);
    if (s_gen == gen) {
        s_fetches++;
        const uint32_t cursor = s_xfer.phase == XFER_SENDING ? s_xfer.offset : 0;
        update_push_need_locked(cursor, false);
    }
    portEXIT_CRITICAL(&s_mux);
    zbc_state_bump();
    return reply_json(req, "200 OK", zb_ota_status_json());
}

void zb_ota_forget(void)
{
    uint8_t *old[ZOTA_SLOTS] = { 0 };
    portENTER_CRITICAL(&s_mux);
    buf_take_locked(old);
    s_gen++;
    s_have           = false;
    s_probing        = false;
    s_src            = SRC_NONE;
    s_url[0]         = '\0';
    s_etag[0]        = '\0';
    s_error[0]       = '\0';
    s_has_target     = false;
    s_refill_pending = false;
    s_refill_force   = false;
    zota_ring_reset(&s_ring, 0);
    s_xfer.phase = XFER_NONE;
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);
    ESP_LOGI(TAG, "Zigbee device firmware stream cleared");
    zbc_state_bump();
    if (s_on_data_ready) {
        s_on_data_ready();
    }
}

/* ----------------------------------------------------------------- target */

void zb_ota_set_target(const uint8_t *ieee)
{
    portENTER_CRITICAL(&s_mux);
    s_has_target = ieee != NULL;
    if (ieee) {
        memcpy(s_target, ieee, ZBC_IEEE_LEN);
        if (!(s_xfer.phase == XFER_SENDING && memcmp(s_xfer.ieee, ieee, ZBC_IEEE_LEN) == 0)) {
            s_xfer.phase = XFER_NONE;
        }
    } else if (s_xfer.phase == XFER_SENDING) {
        /* Clearing target stops the active transfer: the device will get ABORT. */
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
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
    s_last.answer     = (!s_have) ? "no image selected"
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
    const int64_t now   = esp_timer_get_time();
    const char   *no    = NULL;
    zbc_ota_hdr_t hdr   = { 0 };

    portENTER_CRITICAL(&s_mux);
    const ident_t *who      = known ? ident_slot_locked(ieee, false) : NULL;
    const bool     hw_known = q->hw_present || (who && who->d.hw_known);
    const uint16_t hw       = q->hw_present ? q->hw_version : (who ? who->d.hw_version : 0);

    if (!s_have || s_probing) {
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
    ESP_LOGW(TAG, "0x%04x starts downloading version 0x%08" PRIx32 " over 0x%08" PRIx32 " (%" PRIu32 " bytes)",
             short_addr, hdr.file_version, q->file_version, hdr.total);
    zbc_state_bump();
    /* Have the start there: the ring may have been given back since the probe. */
    kick_refill(0, false);
    return true;
}

zb_ota_blk_res_t zb_ota_read_block(uint16_t short_addr, const zbc_ota_ibr_t *req,
                                   uint8_t *buf, uint8_t *len_out, zbc_ota_hdr_t *hdr_out)
{
    if (!req || !buf || !len_out || !hdr_out) {
        return ZB_OTA_BLK_ABORT;
    }

    zb_ota_blk_res_t res  = ZB_OTA_BLK_ABORT;
    uint8_t          want = 0;
    uint8_t          pct  = 0;
    zbc_ota_hdr_t    hdr  = { 0 };
    uint8_t         *old  = NULL;
    const uint32_t   off  = req->file_offset;

    portENTER_CRITICAL(&s_mux);
    const bool ours = s_have && !s_probing && s_has_target && s_xfer.phase == XFER_SENDING &&
                      s_xfer.short_addr == short_addr && req->manuf_code == s_hdr.manuf_code &&
                      req->image_type == s_hdr.image_type && req->file_version == s_hdr.file_version;
    if (!ours) {
        res = ZB_OTA_BLK_ABORT;
    } else if (off >= s_hdr.total) {
        res = ZB_OTA_BLK_NO_IMAGE;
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
        if (buf_read_locked(off, buf, want)) {
            res           = ZB_OTA_BLK_OK;
            old           = buf_pass_locked(off);
            s_xfer.offset = off;
            const uint32_t at      = off < s_xfer.size ? off : s_xfer.size;
            const uint32_t now_pct = s_xfer.size ? (uint32_t)((uint64_t)at * 100 / s_xfer.size) : 0;
            if (now_pct >= s_xfer.next_log_pct) {
                pct                 = (uint8_t)now_pct;
                s_xfer.next_log_pct = (uint8_t)((now_pct / 10 + 1) * 10);
            }
        } else {
            res = ZB_OTA_BLK_WAIT;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    free(old);

    if (res == ZB_OTA_BLK_OK) {
        *len_out = want;
        *hdr_out = hdr;
        if (pct) {
            ESP_LOGI(TAG, "0x%04x has %u %% of the image", short_addr, pct);
        }
        /* Proactive background prefetch when buffered lookahead reaches low water. */
        kick_refill(off + want, false);
    } else if (res == ZB_OTA_BLK_WAIT) {
        /* Cache miss: wake fetcher immediately at the exact requested offset. */
        kick_refill(off, true);
    }
    return res;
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
    portENTER_CRITICAL(&s_mux);
    const bool ours = s_xfer.phase == XFER_SENDING && s_xfer.short_addr == short_addr;
    const bool replay = !ours && req->status == ZBC_OTA_STATUS_SUCCESS &&
                        s_xfer.phase == XFER_DONE && s_xfer.status == ZBC_OTA_STATUS_SUCCESS &&
                        s_xfer.short_addr == short_addr && s_have &&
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
        s_refill_pending   = false;
        s_need             = false;
        s_need_offset      = 0;
        s_need_len         = 0;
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
        buf_release();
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

static const char *state_name_locked(int64_t now)
{
    if (s_probing) {
        return "fetching";
    }
    if (s_xfer.phase == XFER_SENDING) {
        return xfer_busy_locked(now) ? "serving" : "stalled";
    }
    if (!s_have) {
        return "idle";
    }
    if (s_xfer.phase == XFER_DONE) {
        return s_xfer.status == ZBC_OTA_STATUS_SUCCESS ? "finished" : "failed";
    }
    return "ready";
}

cJSON *zb_ota_status_json(void)
{
    const int64_t now = esp_timer_get_time();

    portENTER_CRITICAL(&s_mux);
    const char         *state      = state_name_locked(now);
    const bool          have       = s_have && !s_probing;
    const src_kind_t    src        = s_src;
    const zbc_ota_hdr_t hdr        = s_hdr;
    const bool          has_target = s_has_target;
    uint8_t             target[ZBC_IEEE_LEN];
    memcpy(target, s_target, sizeof(target));
    const xfer_t       xfer      = s_xfer;
    const last_query_t last      = s_last;
    const uint32_t     queries   = s_queries;
    const uint32_t     refused   = s_refused;
    const uint32_t     fetches   = s_fetches;
    const uint32_t     ferrs     = s_fetch_errors;
    const uint32_t     waits     = s_wait_responses;
    const bool         need      = s_need;
    const uint32_t     need_off  = s_need_offset;
    const uint32_t     need_len  = s_need_len;
    const uint32_t     ring_sz   = buf_held_locked() * ZOTA_PIECE_SIZE;
    const uint32_t     cursor    = xfer.phase == XFER_SENDING ? xfer.offset : 0;
    const uint32_t     buffered  = have ? zota_ring_buffered_ahead(&s_ring, cursor) : 0;
    zota_wake_t        wake[ZOTA_WAKE_ROWS];
    memcpy(wake, s_wake, sizeof(wake));
    const uint32_t     wake_sent     = s_wake_sent;
    const uint32_t     wake_failed   = s_wake_failed;
    const uint32_t     n_delivered   = s_notify_delivered;
    const uint32_t     n_undelivered = s_notify_undelivered;
    const notify_cnf_t n_last        = s_notify_last;
    char               error[sizeof(s_error)];
    memcpy(error, s_error, sizeof(error));
    portEXIT_CRITICAL(&s_mux);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", state);
    cJSON_AddNumberToObject(o, "ring", ring_sz);
    cJSON_AddNumberToObject(o, "buffered", buffered);
    if (src == SRC_URL) {
        cJSON_AddStringToObject(o, "source", "url");
    } else if (src == SRC_PUSH) {
        cJSON_AddStringToObject(o, "source", "push");
    } else {
        cJSON_AddNullToObject(o, "source");
    }
    if (have) {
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
    if (error[0]) {
        cJSON_AddStringToObject(o, "error", error);
    } else {
        cJSON_AddNullToObject(o, "error");
    }
    add_ieee(o, "target", has_target, target);
    if (need) {
        cJSON_AddNumberToObject(o, "need_offset", need_off);
        cJSON_AddNumberToObject(o, "need_len", need_len);
    } else {
        cJSON_AddNullToObject(o, "need_offset");
        cJSON_AddNullToObject(o, "need_len");
    }
    cJSON_AddNumberToObject(o, "fetches", fetches);
    cJSON_AddNumberToObject(o, "fetch_errors", ferrs);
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
