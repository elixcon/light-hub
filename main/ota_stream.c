/* See ota_stream.h. */
#include "ota_stream.h"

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
#include "zb_ota_file.h"

static const char *TAG = "ota_stream";

#define STALL_US            OTA_STREAM_STALL_US
#define IDLE_CHECK_US       (30 * 1000000LL)

#define URL_MAX_LEN         OTA_STREAM_URL_MAX
#define ETAG_MAX_LEN        80u
#define FETCH_STACK_SIZE    6656u
#define FETCH_TASK_PRIO     3
#define FETCH_TIMEOUT_MS    15000
#define FETCH_MAX_REDIRECTS 5
#define FETCH_MAX_RETRIES   5
/* A TLS handshake takes 36 KB for part of a second (measured), and the rest of
 * the hub goes on meanwhile. A page being answered can have some of it for a
 * moment, so a fetch waits this long for it before it counts as failed. */
#define FETCH_MIN_HEAP      44000u
#define FETCH_HEAP_WAIT_MS  5000

#define PAIRING_NOW "a Matter device is being paired right now; try again when that is done"

typedef enum {
    XFER_NONE = 0,
    XFER_SENDING,
    XFER_DONE,
} xfer_phase_t;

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

static portMUX_TYPE       s_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_idle_timer;

static ota_owner_t             s_owner;
static const ota_stream_ops_t *s_ops;
static void                   *s_hdr_ctx;
static size_t                  s_head_cap;

static uint32_t    s_gen;
static bool        s_have;
static bool        s_probing;
static bool        s_seq200;
static ota_src_t   s_src;
static uint32_t    s_total_size;
static zota_ring_t s_ring;
static char        s_url[URL_MAX_LEN];
static uint32_t    s_base_offset;
static uint32_t    s_remote_total;
static char        s_etag[ETAG_MAX_LEN];
static char        s_error[OTA_STREAM_ERR_MAX];

static bool             s_fetch_running;
static TaskHandle_t     s_fetch_task;
static bool             s_oneshot_running;
static ota_oneshot_fn_t s_oneshot_fn;
static void            *s_oneshot_ctx;

static void wake_fetch_task(void)
{
    TaskHandle_t h = NULL;
    portENTER_CRITICAL(&s_mux);
    h = s_fetch_task;
    portEXIT_CRITICAL(&s_mux);
    if (h) {
        xTaskNotifyGive(h);
    }
}

static bool     s_refill_pending;
static uint32_t s_refill_cursor;
static bool     s_refill_force;
static uint32_t s_fetches;
static uint32_t s_fetch_errors;

static bool     s_need;
static uint32_t s_need_offset;
static uint32_t s_need_len;

static struct {
    xfer_phase_t phase;
    uint32_t     cursor;
    int64_t      progress_us;
} s_xfer;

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
    void (*cb)(void) = NULL;
    portENTER_CRITICAL(&s_mux);
    if (s_ops) {
        cb = s_ops->on_data_ready;
    }
    portEXIT_CRITICAL(&s_mux);
    if (cb) {
        cb();
    }
}

/* Compact refill plan for kept-open HTTP 200 sequential streams: keeps at most
 * ~5 KiB in the ring (vs 16 KiB for Range fetches) so TLS 1.3 + CHIP PacketBuffer
 * pool + Wi-Fi RX stay comfortably above 20 KiB free heap. */
static bool plan_refill_locked(uint32_t cursor_offset, bool force, uint32_t *start_pc, uint32_t *end_pc)
{
    if (!s_seq200) {
        return zota_ring_plan(&s_ring, cursor_offset, force, start_pc, end_pc);
    }
    if (s_ring.total_size == 0 || cursor_offset >= s_ring.total_size) {
        return false;
    }
    const uint32_t total_pcs = zota_ring_total_pieces(s_ring.total_size);
    const uint32_t cur_pc    = cursor_offset / ZOTA_PIECE_SIZE;
    const uint32_t ahead     = zota_ring_buffered_ahead(&s_ring, cursor_offset);
    if (!force && ahead > 2u * ZOTA_PIECE_SIZE) {
        return false;
    }
    uint32_t want_end = cur_pc + 4u;
    if (want_end > total_pcs) {
        want_end = total_pcs;
    }
    uint32_t first = cur_pc;
    while (first < want_end && zota_ring_slot_complete(&s_ring, first)) {
        first++;
    }
    if (first >= want_end) {
        return false;
    }
    *start_pc = first;
    *end_pc   = want_end;
    return true;
}

static bool update_push_need_locked(uint32_t cursor_offset, bool force)
{
    const bool     was_need = s_need;
    const uint32_t was_off  = s_need_offset;
    uint32_t       s0 = 0, s1 = 0;
    if (s_have && s_src == OTA_SRC_PUSH && zota_ring_plan(&s_ring, cursor_offset, force, &s0, &s1)) {
        const uint32_t off = s0 * ZOTA_PIECE_SIZE;
        uint32_t       end = s1 * ZOTA_PIECE_SIZE;
        if (end > s_total_size) {
            end = s_total_size;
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
 * TLS, so the two never run together: ota_stream_hold refuses a pairing while a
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

bool ota_stream_hold(void)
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

void ota_stream_unhold(void)
{
    portENTER_CRITICAL(&s_mux);
    s_hold = false;
    portEXIT_CRITICAL(&s_mux);
}
/* >>> end host-test region: zota-buf <<< */

bool ota_stream_is_held(void)
{
    portENTER_CRITICAL(&s_mux);
    const bool h = s_hold;
    portEXIT_CRITICAL(&s_mux);
    return h;
}

/* >>> host-test region: ota-redir <<< */
bool ota_stream_redirect_allowed(bool orig_https, const char *location)
{
    if (!orig_https) {
        return true;
    }
    if (!location || !location[0]) {
        return true;
    }
    /* Relative redirects (starting with '/' or no scheme) keep the original https scheme. */
    if (location[0] == '/') {
        return location[1] != '/'; /* reject scheme-relative "//..." unless explicit https */
    }
    return strncasecmp(location, "https://", 8) == 0;
}
/* >>> end host-test region: ota-redir <<< */

/* ----------------------------------------------------- HTTP Range fetcher */

typedef struct {
    bool     has_cr;
    uint32_t cr_start;
    uint32_t cr_end;
    uint32_t cr_total;
    char     etag[ETAG_MAX_LEN];
    char     location[URL_MAX_LEN];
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
    } else if (strcasecmp(evt->header_key, "Location") == 0) {
        strlcpy(ctx->location, evt->header_value, sizeof(ctx->location));
    }
    return ESP_OK;
}

static esp_err_t open_range_request(esp_http_client_handle_t client, bool orig_https,
                                    uint32_t range_start, uint32_t range_end,
                                    http_hdr_ctx_t *hctx, int *status_out, int64_t *content_len_out,
                                    bool *downgraded_out)
{
    char range_val[48];
    snprintf(range_val, sizeof(range_val), "bytes=%" PRIu32 "-%" PRIu32, range_start, range_end);
    esp_http_client_set_header(client, "Range", range_val);
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    if (downgraded_out) {
        *downgraded_out = false;
    }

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
            if (!ota_stream_redirect_allowed(orig_https, hctx->location)) {
                if (downgraded_out) {
                    *downgraded_out = true;
                }
                return ESP_ERR_INVALID_STATE;
            }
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
        .buffer_size           = 512,
        .buffer_size_tx        = 512,
        .event_handler         = http_event_cb,
        .user_data             = hctx,
        .crt_bundle_attach     = esp_crt_bundle_attach,
    };
    return esp_http_client_init(&cfg);
}

static int read_chunk(esp_http_client_handle_t client, uint32_t gen, uint8_t *buf, size_t want)
{
    size_t got    = 0;
    int    eagain = 0;
    while (got < want) {
        if (!gen_matches(gen)) {
            return -2;
        }
        int r = esp_http_client_read(client, (char *)(buf + got), (int)(want - got));
        if (r == -ESP_ERR_HTTP_EAGAIN && ++eagain <= 3) {
            continue;
        }
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                break;
            }
            return -1;
        }
        eagain = 0;
        got += (size_t)r;
    }
    return (int)got;
}

static const char *fetch_memory(bool check_gen, uint32_t gen)
{
    for (int waited = 0;; waited += 500) {
        const size_t have    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (have >= FETCH_MIN_HEAP && largest >= 20000u) {
            return NULL;
        }
        if (waited >= FETCH_HEAP_WAIT_MS) {
            ESP_LOGW(TAG, "Low heap (%u B free, %u B largest): no firmware download now",
                     (unsigned)have, (unsigned)largest);
            return "not enough memory for the download";
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        if (check_gen && !gen_matches(gen)) {
            return "cancelled";
        }
    }
}

static const char *probe_url(uint32_t gen, char *err_buf, size_t err_cap)
{
    static char             url[URL_MAX_LEN];
    const ota_stream_ops_t *ops      = NULL;
    void                   *hdr_ctx  = NULL;
    size_t                  head_cap = 0;

    portENTER_CRITICAL(&s_mux);
    if (s_gen != gen || !s_ops || !s_ops->parse_header) {
        portEXIT_CRITICAL(&s_mux);
        return "cancelled";
    }
    memcpy(url, s_url, sizeof(url));
    ops      = s_ops;
    hdr_ctx  = s_hdr_ctx;
    head_cap = s_head_cap;
    portEXIT_CRITICAL(&s_mux);

    if (head_cap == 0 || head_cap > ZOTA_RING_BYTES) {
        head_cap = ZOTA_RING_BYTES;
    }

    const char *no = fetch_memory(true, gen);
    if (no) {
        return no;
    }

    const bool               orig_https = strncmp(url, "https://", 8) == 0;
    http_hdr_ctx_t          *hctx       = calloc(1, sizeof(http_hdr_ctx_t));
    if (!hctx) {
        return "out of memory starting HTTP client";
    }
    esp_http_client_handle_t client = make_http_client(url, hctx);
    if (!client) {
        free(hctx);
        return "out of memory starting HTTP client";
    }

    int     status     = 0;
    int64_t clen       = 0;
    bool    downgraded = false;
    esp_err_t err      = open_range_request(client, orig_https, 0, ZOTA_RING_BYTES - 1u,
                                            hctx, &status, &clen, &downgraded);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        free(hctx);
        if (downgraded) {
            return "firmware server redirected from HTTPS to HTTP";
        }
        snprintf(err_buf, err_cap, "could not reach firmware server (%s)", esp_err_to_name(err));
        return err_buf;
    }

    uint32_t remote_total = 0;
    uint32_t body_len     = 0;
    bool     is_seq200    = false;
    if (status == 206) {
        if (!hctx->has_cr || hctx->cr_start != 0) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            free(hctx);
            return "invalid Content-Range header from firmware server";
        }
        remote_total = hctx->cr_total;
        body_len     = hctx->cr_end - hctx->cr_start + 1u;
    } else if (status == 200) {
        /* Some Matter OTA CDNs (including IKEA's Cloudflare edge on
         * ota.matter.ikea.com) ignore Range and answer 200 OK with the full
         * Content-Length. Read only the first 4 KiB during probe and stream
         * sequentially in small 4 KiB windows during transfer. */
        if (clen <= 0 || clen > (int64_t)UINT32_MAX) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            free(hctx);
            return "firmware server returned HTTP 200 without a valid Content-Length";
        }
        is_seq200    = true;
        remote_total = (uint32_t)clen;
        const uint32_t probe_cap = 4u * ZOTA_PIECE_SIZE;
        body_len                 = remote_total < probe_cap ? remote_total : probe_cap;
    } else {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        free(hctx);
        snprintf(err_buf, err_cap, "firmware server answered HTTP %d", status);
        return err_buf;
    }

    char etag[ETAG_MAX_LEN];
    strlcpy(etag, hctx->etag, sizeof(etag));
    free(hctx);

    const size_t head_want = body_len < head_cap ? body_len : head_cap;
    uint8_t     *head_buf  = malloc(head_want > 0 ? head_want : 1u);
    if (!head_buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return "out of memory buffering firmware header";
    }

    const int head_got = read_chunk(client, gen, head_buf, head_want);
    if (head_got <= 0) {
        free(head_buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return head_got == -2 ? "cancelled" : "connection dropped while reading firmware header";
    }

    uint32_t    base_offset = 0;
    uint32_t    total_size  = 0;
    const char *why         = ops->parse_header(head_buf, (size_t)head_got, remote_total,
                                                &base_offset, &total_size, hdr_ctx);
    if (why || total_size == 0) {
        free(head_buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return why ? why : "invalid firmware header";
    }

    portENTER_CRITICAL(&s_mux);
    if (s_gen != gen) {
        portEXIT_CRITICAL(&s_mux);
        free(head_buf);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return "cancelled";
    }
    strlcpy(s_etag, etag, sizeof(s_etag));
    s_seq200       = is_seq200;
    s_base_offset  = base_offset;
    s_remote_total = remote_total;
    s_total_size   = total_size;
    zota_ring_reset(&s_ring, total_size);
    portEXIT_CRITICAL(&s_mux);

    const char *fail   = NULL;
    uint32_t    pos    = base_offset;
    uint32_t    pieces = 0;
    while (!fail) {
        const uint16_t len = zota_ring_expected_len(total_size, pieces);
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

    bool ready_ok = false;
    portENTER_CRITICAL(&s_mux);
    if (s_gen == gen) {
        s_probing  = false;
        s_have     = true;
        s_fetches++;
        s_error[0] = '\0';
        ready_ok   = true;
    }
    portEXIT_CRITICAL(&s_mux);

    zbc_state_bump();
    if (ready_ok && ops->on_url_ready) {
        ops->on_url_ready(hdr_ctx, pieces);
    }
    return NULL;
}

/* Kept-open HTTP 200 stream state (used only when the server ignores Range
 * requests, e.g. ota.matter.ikea.com). Lives on fetch_task's stack and is
 * closed on EOF, generation change, transfer end, hold, or 30 s idle. */
typedef struct {
    esp_http_client_handle_t client;
    http_hdr_ctx_t          *hctx;
    uint32_t                 gen;
    uint32_t                 pos;
    uint32_t                 total;
} stream_conn_t;

static void stream_conn_close(stream_conn_t *sc)
{
    if (sc->client) {
        esp_http_client_close(sc->client);
        esp_http_client_cleanup(sc->client);
    }
    free(sc->hctx);
    memset(sc, 0, sizeof(*sc));
}

static int skip_bytes(esp_http_client_handle_t client, uint32_t gen, uint32_t count, uint32_t *skipped_out)
{
    uint8_t  sink[256];
    uint32_t done = 0;
    while (done < count) {
        const size_t want = (count - done) > sizeof(sink) ? sizeof(sink) : (size_t)(count - done);
        const int    r    = read_chunk(client, gen, sink, want);
        if (r != (int)want) {
            if (skipped_out) {
                *skipped_out = done;
            }
            return r == -2 ? -2 : -1;
        }
        done += (uint32_t)r;
        if ((done & 0x3FFFu) == 0) {
            vTaskDelay(1);
        }
    }
    if (skipped_out) {
        *skipped_out = done;
    }
    return 0;
}

static const char *fetch_range(uint32_t gen, uint32_t start_pc, uint32_t end_pc,
                               stream_conn_t *sc, char *err_buf, size_t err_cap)
{
    static char url[URL_MAX_LEN];
    char        want_etag[ETAG_MAX_LEN];
    uint32_t    base_offset, total_size, remote_total;
    portENTER_CRITICAL(&s_mux);
    if (s_gen != gen || !s_have || s_src != OTA_SRC_URL) {
        portEXIT_CRITICAL(&s_mux);
        return "cancelled";
    }
    memcpy(url, s_url, sizeof(url));
    memcpy(want_etag, s_etag, sizeof(want_etag));
    base_offset  = s_base_offset;
    total_size   = s_total_size;
    remote_total = s_remote_total;
    portEXIT_CRITICAL(&s_mux);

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

    /* Fast path: reuse an open HTTP 200 sequential stream already at <= http_start. */
    bool reused = false;
    if (sc->client && sc->gen == gen && sc->pos <= http_start) {
        reused = true;
    } else if (sc->client) {
        stream_conn_close(sc);
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        esp_http_client_handle_t client = NULL;
        http_hdr_ctx_t          *hctx   = NULL;
        bool                     keep   = false;

        if (reused && attempt == 0) {
            client = sc->client;
            keep   = true;
            if (http_start > sc->pos) {
                const int sr = skip_bytes(client, gen, http_start - sc->pos, NULL);
                if (sr == -2) {
                    stream_conn_close(sc);
                    return "cancelled";
                }
                if (sr < 0) {
                    /* Idle 200 stream closed by server: reopen cleanly on next attempt. */
                    stream_conn_close(sc);
                    reused = false;
                    continue;
                }
                sc->pos = http_start;
            }
        } else {
            const char *no = fetch_memory(true, gen);
            if (no) {
                return no;
            }
            const bool orig_https = strncmp(url, "https://", 8) == 0;
            hctx                  = calloc(1, sizeof(http_hdr_ctx_t));
            if (!hctx) {
                return "out of memory starting HTTP client";
            }
            client = make_http_client(url, hctx);
            if (!client) {
                free(hctx);
                return "out of memory starting HTTP client";
            }

            int       status     = 0;
            int64_t   clen       = 0;
            bool      downgraded = false;
            esp_err_t err        = open_range_request(client, orig_https, http_start, http_end,
                                                      hctx, &status, &clen, &downgraded);
            if (err != ESP_OK) {
                esp_http_client_cleanup(client);
                free(hctx);
                if (downgraded) {
                    return "firmware server redirected from HTTPS to HTTP";
                }
                snprintf(err_buf, err_cap, "HTTP Range request failed (%s)", esp_err_to_name(err));
                return err_buf;
            }
            const bool ok_etag = !want_etag[0] || !hctx->etag[0] || strcmp(want_etag, hctx->etag) == 0;
            if (!ok_etag) {
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                free(hctx);
                return "remote firmware file changed during transfer (ETag mismatch)";
            }

            if (status == 206) {
                const bool ok_cr = hctx->has_cr && hctx->cr_start == http_start &&
                                   hctx->cr_end == http_end &&
                                   (remote_total == 0 || hctx->cr_total == remote_total);
                free(hctx);
                hctx = NULL;
                if (!ok_cr) {
                    esp_http_client_close(client);
                    esp_http_client_cleanup(client);
                    snprintf(err_buf, err_cap, "unexpected HTTP 206 Content-Range for offset %" PRIu32, log_start);
                    return err_buf;
                }
            } else if (status == 200 && clen > 0 && clen <= (int64_t)UINT32_MAX &&
                       (remote_total == 0 || (uint32_t)clen == remote_total) &&
                       http_end < (uint32_t)clen) {
                sc->client = client;
                sc->hctx   = hctx;
                sc->gen    = gen;
                sc->pos    = 0;
                sc->total  = (uint32_t)clen;
                keep       = true;
                if (http_start > 0) {
                    uint32_t  skipped = 0;
                    const int sr      = skip_bytes(client, gen, http_start, &skipped);
                    if (sr != 0) {
                        stream_conn_close(sc);
                        if (sr == -2) {
                            return "cancelled";
                        }
                        snprintf(err_buf, err_cap, "connection dropped skipping at %" PRIu32 "/%" PRIu32 " (free %u)",
                                 skipped, http_start, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
                        return err_buf;
                    }
                    sc->pos = http_start;
                }
            } else {
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                free(hctx);
                snprintf(err_buf, err_cap, "unexpected HTTP %d / Content-Range for offset %" PRIu32, status, log_start);
                return err_buf;
            }
        }

        const char *fail_why = NULL;
        uint32_t    pc       = start_pc;
        for (; pc < end_pc; pc++) {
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
                fail_why = r == -2 ? "cancelled" : "connection dropped during firmware fetch";
            } else {
                if (keep) {
                    sc->pos += (uint32_t)exp;
                }
                if (!commit_piece(gen, pc, data, exp)) {
                    fail_why = "cancelled";
                }
            }
            if (fail_why) {
                free(data);
                break;
            }
        }

        if (keep) {
            if (fail_why) {
                const bool retry_reopen = reused && attempt == 0 && pc == start_pc &&
                                          strcmp(fail_why, "cancelled") != 0 &&
                                          strcmp(fail_why, "out of memory buffering firmware") != 0;
                stream_conn_close(sc);
                if (retry_reopen) {
                    reused = false;
                    continue;
                }
            } else if (sc->pos >= sc->total) {
                stream_conn_close(sc);
            }
        } else {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
        }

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
    return "connection dropped during firmware fetch";
}

static void fetch_task(void *arg)
{
    uint32_t      gen = (uint32_t)(uintptr_t)arg;
    char          err_buf[sizeof(s_error)];
    stream_conn_t sc = { 0 };

    portENTER_CRITICAL(&s_mux);
    s_fetch_task = xTaskGetCurrentTaskHandle();
    portEXIT_CRITICAL(&s_mux);

    for (;;) {
        ota_oneshot_fn_t oneshot_fn  = NULL;
        void            *oneshot_ctx = NULL;
        portENTER_CRITICAL(&s_mux);
        if (s_oneshot_running) {
            oneshot_fn  = s_oneshot_fn;
            oneshot_ctx = s_oneshot_ctx;
            s_oneshot_fn  = NULL;
            s_oneshot_ctx = NULL;
        }
        portEXIT_CRITICAL(&s_mux);

        if (oneshot_fn) {
            stream_conn_close(&sc);
            heap_watch_mark("ota_dcl", 0);
            (void)fetch_memory(false, 0);
            oneshot_fn(oneshot_ctx);
            portENTER_CRITICAL(&s_mux);
            s_oneshot_running = false;
            portEXIT_CRITICAL(&s_mux);
            goto check_next;
        }

        heap_watch_mark("ota_fetch", gen);

        bool                    need_probe = false;
        const ota_stream_ops_t *ops        = NULL;
        portENTER_CRITICAL(&s_mux);
        need_probe = (s_gen == gen && s_probing && s_src == OTA_SRC_URL);
        ops        = s_ops;
        portEXIT_CRITICAL(&s_mux);

        if (need_probe) {
            stream_conn_close(&sc);
            const char *why = probe_url(gen, err_buf, sizeof(err_buf));
            if (why && gen_matches(gen)) {
                ESP_LOGE(TAG, "OTA URL probe failed: %s", why);
                uint8_t *old[ZOTA_SLOTS] = { 0 };
                portENTER_CRITICAL(&s_mux);
                if (s_gen == gen) {
                    buf_take_locked(old);
                    s_probing = false;
                    s_have    = false;
                    s_src     = OTA_SRC_NONE;
                    s_fetch_errors++;
                    strlcpy(s_error, why, sizeof(s_error));
                }
                portEXIT_CRITICAL(&s_mux);
                buf_free(old);
                if (ops && ops->on_probe_failed) {
                    ops->on_probe_failed(why);
                }
                zbc_state_bump();
                goto check_next;
            }
        }

        int retries = 0;
        for (;;) {
            uint32_t s0 = 0, s1 = 0;
            bool     have_work = false;
            portENTER_CRITICAL(&s_mux);
            if (s_gen == gen && s_have && s_src == OTA_SRC_URL && s_refill_pending) {
                const uint32_t cursor = s_refill_cursor;
                const bool     force  = s_refill_force;
                s_refill_pending      = false;
                s_refill_force        = false;
                have_work             = plan_refill_locked(cursor, force, &s0, &s1);
            }
            portEXIT_CRITICAL(&s_mux);
            if (!have_work) {
                break;
            }
            const char *why = fetch_range(gen, s0, s1, &sc, err_buf, sizeof(err_buf));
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
            if (s_gen == gen && s_have && s_src == OTA_SRC_URL) {
                s_refill_pending = true;
                s_refill_force   = true;
            }
            portEXIT_CRITICAL(&s_mux);
        }

    check_next:
        if (sc.client) {
            bool park = false;
            portENTER_CRITICAL(&s_mux);
            park = (sc.gen == s_gen && s_have && s_src == OTA_SRC_URL && !s_hold &&
                    s_xfer.phase == XFER_SENDING && !s_oneshot_running &&
                    !s_probing && !s_refill_pending);
            portEXIT_CRITICAL(&s_mux);
            if (park) {
                if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30000)) == 0) {
                    /* Idle 30 s without a refill request: release the socket & TLS RAM. */
                    stream_conn_close(&sc);
                }
            } else {
                bool still_same = false;
                portENTER_CRITICAL(&s_mux);
                still_same = (sc.gen == s_gen && s_have && s_src == OTA_SRC_URL && !s_hold &&
                              !s_oneshot_running && !s_probing && s_xfer.phase == XFER_SENDING);
                portEXIT_CRITICAL(&s_mux);
                if (!still_same) {
                    stream_conn_close(&sc);
                }
            }
        }

        bool keep_going = false;
        portENTER_CRITICAL(&s_mux);
        if (s_oneshot_running && s_oneshot_fn) {
            keep_going = true;
        } else if (s_src == OTA_SRC_URL && (s_probing || (s_have && s_refill_pending))) {
            gen        = s_gen;
            keep_going = true;
        } else if (sc.client) {
            /* Keep parked while the HTTP 200 stream stays open for an active transfer. */
            keep_going = true;
        } else {
            s_fetch_running = false;
            s_fetch_task    = NULL;
        }
        portEXIT_CRITICAL(&s_mux);
        if (!keep_going) {
            break;
        }
    }
    stream_conn_close(&sc);
    buf_release();
    ESP_LOGI(TAG, "ota_fetch exiting (stack unused %u B, heap free %u B)",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    vTaskDelete(NULL);
}

static bool start_fetch_task(uint32_t gen)
{
    if (!fetch_may_start()) {
        return true;
    }
    if (xTaskCreate(fetch_task, "ota_fetch", FETCH_STACK_SIZE, (void *)(uintptr_t)gen,
                    FETCH_TASK_PRIO, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_mux);
        s_fetch_running = false;
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGE(TAG, "Could not spawn ota_fetch task");
        return false;
    }
    return true;
}

static void idle_timer_cb(void *arg)
{
    (void)arg;
    buf_release();
}

esp_err_t ota_stream_init(void)
{
    if (s_idle_timer) {
        return ESP_OK;
    }
    const esp_timer_create_args_t args = {
        .callback              = idle_timer_cb,
        .name                  = "ota_stream_idle",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&args, &s_idle_timer);
    return err == ESP_OK ? esp_timer_start_periodic(s_idle_timer, IDLE_CHECK_US) : err;
}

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

static const char *busy_reason_locked(ota_owner_t owner, int64_t now)
{
    if (s_hold) {
        return PAIRING_NOW;
    }
    if (s_oneshot_running) {
        return "an update check is running right now; try again in a moment";
    }
    if (s_probing) {
        return "another firmware URL is being fetched right now";
    }
    if (xfer_busy_locked(now)) {
        if (s_owner != owner && s_owner == OTA_OWNER_ZIGBEE) {
            return "a Zigbee device is downloading firmware right now";
        }
        if (s_owner != owner && s_owner == OTA_OWNER_THREAD) {
            return "a Thread device is downloading firmware right now";
        }
        return "a device is downloading firmware right now";
    }
    return NULL;
}

const char *ota_stream_start_url(ota_owner_t owner, const ota_stream_ops_t *ops,
                                 const char *url, size_t head_cap, void *hdr_ctx)
{
    if (owner == OTA_OWNER_NONE || !ops || !ops->parse_header) {
        return "internal OTA stream error";
    }
    if (!url_is_valid(url)) {
        return "url must be a valid http:// or https:// address";
    }
    const int64_t now            = esp_timer_get_time();
    uint32_t      gen            = 0;
    const char   *no             = NULL;
    uint8_t      *old[ZOTA_SLOTS] = { 0 };
    void        (*evict_cb)(void) = NULL;

    portENTER_CRITICAL(&s_mux);
    no = busy_reason_locked(owner, now);
    if (!no) {
        if (s_owner != OTA_OWNER_NONE && s_owner != owner && s_ops) {
            evict_cb = s_ops->on_evicted;
        }
        s_owner          = owner;
        s_ops            = ops;
        s_hdr_ctx        = hdr_ctx;
        s_head_cap       = head_cap;
        s_gen++;
        gen              = s_gen;
        s_have           = false;
        s_probing        = true;
        s_seq200         = false;
        s_src            = OTA_SRC_URL;
        s_total_size     = 0;
        s_base_offset    = 0;
        s_remote_total   = 0;
        s_etag[0]        = '\0';
        s_error[0]       = '\0';
        s_refill_pending = false;
        s_refill_force   = false;
        s_fetches        = 0;
        s_fetch_errors   = 0;
        buf_take_locked(old);
        zota_ring_reset(&s_ring, 0);
        strlcpy(s_url, url, sizeof(s_url));
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);

    if (no) {
        return no;
    }
    if (evict_cb) {
        evict_cb();
    }
    if (ops->on_accepted) {
        ops->on_accepted(hdr_ctx);
    }
    zbc_state_bump();
    if (!start_fetch_task(gen)) {
        ota_stream_clear(owner);
        return "not enough memory to start the download";
    }
    wake_fetch_task();
    return NULL;
}

const char *ota_stream_start_push(ota_owner_t owner, const ota_stream_ops_t *ops, uint32_t total_size)
{
    if (owner == OTA_OWNER_NONE || !ops || total_size == 0) {
        return "invalid local firmware stream";
    }
    const int64_t now             = esp_timer_get_time();
    const char   *no              = NULL;
    uint8_t      *old[ZOTA_SLOTS] = { 0 };
    void        (*evict_cb)(void) = NULL;

    portENTER_CRITICAL(&s_mux);
    no = busy_reason_locked(owner, now);
    if (!no) {
        if (s_owner != OTA_OWNER_NONE && s_owner != owner && s_ops) {
            evict_cb = s_ops->on_evicted;
        }
        s_owner          = owner;
        s_ops            = ops;
        s_hdr_ctx        = NULL;
        s_head_cap       = 0;
        s_gen++;
        s_have           = true;
        s_probing        = false;
        s_seq200         = false;
        s_src            = OTA_SRC_PUSH;
        s_total_size     = total_size;
        s_url[0]         = '\0';
        s_base_offset    = 0;
        s_remote_total   = total_size;
        s_etag[0]        = '\0';
        s_error[0]       = '\0';
        s_refill_pending = false;
        s_refill_force   = false;
        s_fetches        = 0;
        s_fetch_errors   = 0;
        buf_take_locked(old);
        zota_ring_reset(&s_ring, total_size);
        update_push_need_locked(0, true);
        s_xfer.phase = XFER_NONE;
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);

    if (no) {
        return no;
    }
    if (evict_cb) {
        evict_cb();
    }
    zbc_state_bump();
    return NULL;
}

const char *ota_stream_run_oneshot(ota_owner_t owner, ota_oneshot_fn_t fn, void *ctx)
{
    if (!fn) {
        return "invalid job";
    }
    const int64_t now = esp_timer_get_time();
    const char   *no  = NULL;
    uint32_t      gen = 0;

    portENTER_CRITICAL(&s_mux);
    no = busy_reason_locked(owner, now);
    if (!no && s_fetch_running) {
        no = "a firmware fetch is running right now; try again in a moment";
    }
    if (!no) {
        s_fetch_running   = true;
        s_oneshot_running = true;
        s_oneshot_fn      = fn;
        s_oneshot_ctx     = ctx;
        gen               = s_gen;
    }
    portEXIT_CRITICAL(&s_mux);

    if (no) {
        return no;
    }
    if (xTaskCreate(fetch_task, "ota_fetch", FETCH_STACK_SIZE, (void *)(uintptr_t)gen,
                    FETCH_TASK_PRIO, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_mux);
        s_fetch_running   = false;
        s_oneshot_running = false;
        s_oneshot_fn      = NULL;
        s_oneshot_ctx     = NULL;
        portEXIT_CRITICAL(&s_mux);
        return "not enough memory to check for updates";
    }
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

esp_err_t ota_stream_handle_chunk(ota_owner_t owner, httpd_req_t *req, uint32_t offset,
                                  cJSON *(*status_json)(void))
{
    uint32_t gen = 0, total = 0;
    bool     ok  = false;
    portENTER_CRITICAL(&s_mux);
    const bool held = s_hold;
    if (s_owner == owner && s_have && s_src == OTA_SRC_PUSH) {
        gen   = s_gen;
        total = s_total_size;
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
        const uint32_t cursor = s_xfer.phase == XFER_SENDING ? s_xfer.cursor : 0;
        update_push_need_locked(cursor, false);
    }
    portEXIT_CRITICAL(&s_mux);
    zbc_state_bump();
    return reply_json(req, "200 OK", status_json ? status_json() : cJSON_CreateObject());
}

void ota_stream_kick_refill(ota_owner_t owner, uint32_t cursor_offset, bool force)
{
    uint32_t gen   = 0;
    bool     spawn = false;
    bool     bump  = false;
    portENTER_CRITICAL(&s_mux);
    if (s_hold || s_owner != owner) {
        /* Nothing now. */
    } else if (s_have && s_src == OTA_SRC_URL) {
        uint32_t s0, s1;
        if (plan_refill_locked(cursor_offset, force, &s0, &s1)) {
            s_refill_pending = true;
            s_refill_cursor  = cursor_offset;
            s_refill_force   = s_refill_force || force;
            gen              = s_gen;
            spawn            = !s_fetch_running;
        }
    } else if (s_have && s_src == OTA_SRC_PUSH) {
        bump = update_push_need_locked(cursor_offset, force);
    }
    portEXIT_CRITICAL(&s_mux);

    if (spawn) {
        start_fetch_task(gen);
    } else if (gen != 0) {
        wake_fetch_task();
    }
    if (bump) {
        zbc_state_bump();
    }
}

ota_read_res_t ota_stream_read(ota_owner_t owner, uint32_t offset, uint8_t *out, uint32_t len)
{
    if (!out || len == 0) {
        return OTA_READ_ABORT;
    }
    ota_read_res_t res = OTA_READ_ABORT;
    uint8_t       *old = NULL;

    portENTER_CRITICAL(&s_mux);
    if (s_owner != owner || !s_have || s_probing) {
        res = OTA_READ_ABORT;
    } else if (offset >= s_total_size) {
        res = OTA_READ_EOF;
    } else {
        s_xfer.progress_us = esp_timer_get_time();
        if (buf_read_locked(offset, out, len)) {
            res           = OTA_READ_OK;
            old           = buf_pass_locked(offset);
            s_xfer.cursor = offset;
        } else {
            res = OTA_READ_WAIT;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    free(old);

    if (res == OTA_READ_OK) {
        ota_stream_kick_refill(owner, offset + len, false);
    } else if (res == OTA_READ_WAIT) {
        ota_stream_kick_refill(owner, offset, true);
    }
    return res;
}

void ota_stream_xfer_begin(ota_owner_t owner)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    if (s_owner == owner) {
        s_xfer.phase       = XFER_SENDING;
        s_xfer.cursor      = 0;
        s_xfer.progress_us = now;
    }
    portEXIT_CRITICAL(&s_mux);
}

void ota_stream_xfer_end(ota_owner_t owner)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    if (s_owner == owner) {
        s_xfer.phase       = XFER_DONE;
        s_xfer.progress_us = now;
        s_refill_pending   = false;
        s_need             = false;
        s_need_offset      = 0;
        s_need_len         = 0;
    }
    portEXIT_CRITICAL(&s_mux);
    wake_fetch_task();
    buf_release();
}

void ota_stream_xfer_abort(ota_owner_t owner)
{
    portENTER_CRITICAL(&s_mux);
    if (s_owner == owner) {
        s_xfer.phase     = XFER_NONE;
        s_refill_pending = false;
        s_need           = false;
        s_need_offset    = 0;
        s_need_len       = 0;
    }
    portEXIT_CRITICAL(&s_mux);
    wake_fetch_task();
    buf_release();
}

bool ota_stream_xfer_busy(ota_owner_t owner, int64_t now)
{
    portENTER_CRITICAL(&s_mux);
    const bool busy = s_owner == owner && xfer_busy_locked(now);
    portEXIT_CRITICAL(&s_mux);
    return busy;
}

void ota_stream_release_buf(ota_owner_t owner)
{
    uint8_t *old[ZOTA_SLOTS] = { 0 };
    portENTER_CRITICAL(&s_mux);
    if (s_owner == owner && !s_fetch_running && buf_held_locked() > 0) {
        buf_take_locked(old);
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);
}

void ota_stream_clear(ota_owner_t owner)
{
    uint8_t *old[ZOTA_SLOTS] = { 0 };
    void (*ready_cb)(void)   = NULL;
    bool cleared             = false;

    portENTER_CRITICAL(&s_mux);
    if (s_owner == owner) {
        if (s_ops) {
            ready_cb = s_ops->on_data_ready;
        }
        buf_take_locked(old);
        s_gen++;
        s_owner          = OTA_OWNER_NONE;
        s_ops            = NULL;
        s_hdr_ctx        = NULL;
        s_have           = false;
        s_probing        = false;
        s_seq200         = false;
        s_src            = OTA_SRC_NONE;
        s_total_size     = 0;
        s_url[0]         = '\0';
        s_etag[0]        = '\0';
        s_error[0]       = '\0';
        s_refill_pending = false;
        s_refill_force   = false;
        zota_ring_reset(&s_ring, 0);
        s_xfer.phase     = XFER_NONE;
        cleared          = true;
    }
    portEXIT_CRITICAL(&s_mux);
    buf_free(old);
    if (cleared) {
        wake_fetch_task();
        zbc_state_bump();
        if (ready_cb) {
            ready_cb();
        }
    }
}

bool ota_stream_has_image(ota_owner_t owner)
{
    portENTER_CRITICAL(&s_mux);
    const bool ok = s_owner == owner && s_have && !s_probing;
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

bool ota_stream_is_probing(ota_owner_t owner)
{
    portENTER_CRITICAL(&s_mux);
    const bool p = s_owner == owner && s_probing;
    portEXIT_CRITICAL(&s_mux);
    return p;
}

void ota_stream_get_stats(ota_owner_t owner, uint32_t cursor_offset, ota_stream_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    portENTER_CRITICAL(&s_mux);
    if (s_owner == owner) {
        out->owned        = true;
        out->have         = s_have && !s_probing;
        out->probing      = s_probing;
        out->src          = s_src;
        out->total_size   = s_total_size;
        out->ring_bytes   = buf_held_locked() * ZOTA_PIECE_SIZE;
        out->buffered     = out->have ? zota_ring_buffered_ahead(&s_ring, cursor_offset) : 0;
        out->need         = s_need;
        out->need_offset  = s_need_offset;
        out->need_len     = s_need_len;
        out->fetches      = s_fetches;
        out->fetch_errors = s_fetch_errors;
        strlcpy(out->error, s_error, sizeof(out->error));
    }
    portEXIT_CRITICAL(&s_mux);
}
