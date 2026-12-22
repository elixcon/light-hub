/* Minimal blocking HTTP/1.1 server for the updater.
 *
 * Serves one request per TCP connection and closes it (Connection: close), so
 * idle keep-alive sockets from browsers can never stall the single server task
 * or hold a slot during an OTA handover.
 */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

#include "esp_http_server.h"

static const char *TAG = "httpd_mini";

/* >>> host-test region: httpd-mini <<< */
#define HTTPD_MINI_MAX_HDR_BUF  4096
#define HTTPD_MINI_MAX_RESP_HDR 8
#define HTTPD_MINI_MAX_ROUTES   12

typedef enum {
    HM_PARSE_OK = 0,
    HM_PARSE_BAD_REQ,
    HM_PARSE_URI_TOO_LONG,
    HM_PARSE_LENGTH_REQ,
} hm_parse_res_t;

typedef struct {
    int         method;
    char        uri[HTTPD_MAX_URI_LEN + 1];
    size_t      path_len;
    size_t      content_len;
    bool        expect_continue;
    const char *hdrs;
    size_t      hdrs_len;
} hm_parsed_t;

/* Finds the end of HTTP headers ("\r\n\r\n"). Returns offset right after the
 * blank line, or 0 if not present yet. */
static size_t hm_find_hdr_end(const char *buf, size_t len)
{
    if (len < 4) {
        return 0;
    }
    for (size_t i = 0; i + 4 <= len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return i + 4;
        }
    }
    return 0;
}

static bool hm_ieq_n(const char *a, size_t alen, const char *b)
{
    size_t blen = strlen(b);
    if (alen != blen) {
        return false;
    }
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static void hm_trim_ows(const char **p, size_t *len)
{
    while (*len > 0 && (**p == ' ' || **p == '\t')) {
        (*p)++;
        (*len)--;
    }
    while (*len > 0 && ((*p)[*len - 1] == ' ' || (*p)[*len - 1] == '\t')) {
        (*len)--;
    }
}

/* One header line. `name` is NULL for a line with no colon in it. */
typedef struct {
    const char *name;
    size_t      nlen;
    const char *val;      /* without the spaces around it */
    size_t      vlen;
} hm_line_t;

/* The line at `*pos`, moving `*pos` on to the next. False at the end. */
static bool hm_next_line(const char *hdrs, size_t hdrs_len, size_t *pos, hm_line_t *out)
{
    if (*pos >= hdrs_len) {
        return false;
    }
    size_t end = *pos;
    while (end + 1 < hdrs_len && !(hdrs[end] == '\r' && hdrs[end + 1] == '\n')) {
        end++;
    }
    const char  *line  = hdrs + *pos;
    const size_t len   = end - *pos;
    const char  *colon = memchr(line, ':', len);
    *pos               = (end + 2 <= hdrs_len) ? end + 2 : hdrs_len;
    *out               = (hm_line_t){ 0 };
    if (colon) {
        out->name = line;
        out->nlen = (size_t)(colon - line);
        out->val  = colon + 1;
        out->vlen = len - out->nlen - 1;
        hm_trim_ows(&out->val, &out->vlen);
    }
    return true;
}

/* Looks up header `field` (case-insensitive) inside `hdrs[0..hdrs_len)`.
 * Returns 0 on match, 1 if absent, -1 if present but truncated (without
 * writing partial data, as auth_http.c's http_same_origin relies on). */
static int hm_find_hdr(const char *hdrs, size_t hdrs_len, const char *field,
                       char *val, size_t val_size)
{
    size_t    pos = 0;
    hm_line_t l;
    while (hm_next_line(hdrs, hdrs_len, &pos, &l)) {
        if (!l.name || !hm_ieq_n(l.name, l.nlen, field)) {
            continue;
        }
        if (l.vlen + 1 > val_size) {
            return -1;
        }
        memcpy(val, l.val, l.vlen);
        val[l.vlen] = '\0';
        return 0;
    }
    return 1;
}

/* Finds cookie `name` across all Cookie: headers.
 * Returns 0 on match, 1 if absent, -1 if truncated (*val_size updated to needed). */
static int hm_find_cookie(const char *hdrs, size_t hdrs_len, const char *name,
                          char *val, size_t *val_size)
{
    const size_t nlen = strlen(name);
    size_t       pos  = 0;
    hm_line_t    l;
    while (hm_next_line(hdrs, hdrs_len, &pos, &l)) {
        if (!l.name || !hm_ieq_n(l.name, l.nlen, "Cookie")) {
            continue;
        }
        const char *p   = l.val;
        const char *end = l.val + l.vlen;
        while (p < end) {
            const char *semi = memchr(p, ';', (size_t)(end - p));
            const char *seg  = p;
            size_t      slen = semi ? (size_t)(semi - p) : (size_t)(end - p);
            p                = semi ? semi + 1 : end;

            hm_trim_ows(&seg, &slen);
            const char *eq = memchr(seg, '=', slen);
            if (!eq) {
                continue;
            }
            const char *k    = seg;
            size_t      klen = (size_t)(eq - seg);
            hm_trim_ows(&k, &klen);
            if (klen != nlen || memcmp(k, name, nlen) != 0) {
                continue;
            }
            const char *v    = eq + 1;
            size_t      vlen = slen - (size_t)(eq - seg) - 1;
            hm_trim_ows(&v, &vlen);
            if (vlen + 1 > *val_size) {
                *val_size = vlen + 1;
                return -1;
            }
            memcpy(val, v, vlen);
            val[vlen] = '\0';
            *val_size = vlen + 1;
            return 0;
        }
    }
    return 1;
}

static int hm_query_str(const char *uri, char *buf, size_t buf_len)
{
    const char *q = strchr(uri, '?');
    if (!q) {
        return 1;
    }
    q++;
    size_t len = strlen(q);
    if (len + 1 > buf_len) {
        return -1;
    }
    memcpy(buf, q, len + 1);
    return 0;
}

static int hm_query_val(const char *qry, const char *key, char *val, size_t val_size)
{
    const size_t klen = strlen(key);
    const char  *p    = qry;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t      len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq  = memchr(p, '=', len);
        if (eq && (size_t)(eq - p) == klen && memcmp(p, key, klen) == 0) {
            const char *v    = eq + 1;
            size_t      vlen = len - klen - 1;
            if (vlen + 1 > val_size) {
                return -1;
            }
            memcpy(val, v, vlen);
            val[vlen] = '\0';
            return 0;
        }
        p = amp ? amp + 1 : p + len;
    }
    return 1;
}

/* Parses an HTTP/1.x request head (`buf[0..hdr_end)` ending with "\r\n\r\n"). */
static hm_parse_res_t hm_parse_request(const char *buf, size_t hdr_end, hm_parsed_t *out)
{
    memset(out, 0, sizeof(*out));
    if (hdr_end < 16) {
        return HM_PARSE_BAD_REQ;
    }

    size_t rl_end = 0;
    while (rl_end + 1 < hdr_end && !(buf[rl_end] == '\r' && buf[rl_end + 1] == '\n')) {
        rl_end++;
    }
    if (rl_end + 2 > hdr_end) {
        return HM_PARSE_BAD_REQ;
    }

    const char *sp1 = memchr(buf, ' ', rl_end);
    if (!sp1 || sp1 == buf) {
        return HM_PARSE_BAD_REQ;
    }
    const size_t mlen = (size_t)(sp1 - buf);
    if (mlen == 3 && memcmp(buf, "GET", 3) == 0) {
        out->method = HTTP_GET;
    } else if (mlen == 4 && memcmp(buf, "POST", 4) == 0) {
        out->method = HTTP_POST;
    } else if (mlen == 4 && memcmp(buf, "HEAD", 4) == 0) {
        out->method = HTTP_HEAD;
    } else {
        out->method = HTTP_OTHER;
    }

    const char *uri_start = sp1 + 1;
    const char *sp2       = memchr(uri_start, ' ', rl_end - (size_t)(uri_start - buf));
    if (!sp2 || sp2 == uri_start) {
        return HM_PARSE_BAD_REQ;
    }
    const char  *ver      = sp2 + 1;
    const size_t ver_len  = rl_end - (size_t)(ver - buf);
    if (ver_len != 8 || memcmp(ver, "HTTP/1.", 7) != 0 || (ver[7] != '0' && ver[7] != '1')) {
        return HM_PARSE_BAD_REQ;
    }

    const size_t uri_len = (size_t)(sp2 - uri_start);
    if (uri_len > HTTPD_MAX_URI_LEN) {
        return HM_PARSE_URI_TOO_LONG;
    }
    memcpy(out->uri, uri_start, uri_len);
    out->uri[uri_len] = '\0';
    const char *q     = strchr(out->uri, '?');
    out->path_len     = q ? (size_t)(q - out->uri) : uri_len;

    /* Header lines lie between first "\r\n" and the final "\r\n" of "\r\n\r\n". */
    out->hdrs     = buf + rl_end + 2;
    out->hdrs_len = (hdr_end >= rl_end + 4) ? (hdr_end - rl_end - 4) : 0;

    /* Scan Content-Length, Transfer-Encoding, and Expect. */
    bool      have_cl = false;
    size_t    pos     = 0;
    hm_line_t l;
    while (hm_next_line(out->hdrs, out->hdrs_len, &pos, &l)) {
        if (!l.name) {
            return HM_PARSE_BAD_REQ;
        }
        if (hm_ieq_n(l.name, l.nlen, "Content-Length")) {
            if (l.vlen == 0) {
                return HM_PARSE_BAD_REQ;
            }
            unsigned long cl = 0;
            for (size_t i = 0; i < l.vlen; i++) {
                if (l.val[i] < '0' || l.val[i] > '9') {
                    return HM_PARSE_BAD_REQ;
                }
                if (cl > ((unsigned long)INT_MAX - (unsigned long)(l.val[i] - '0')) / 10ul) {
                    return HM_PARSE_BAD_REQ;
                }
                cl = cl * 10ul + (unsigned long)(l.val[i] - '0');
            }
            if (have_cl && out->content_len != (size_t)cl) {
                return HM_PARSE_BAD_REQ;
            }
            out->content_len = (size_t)cl;
            have_cl          = true;
        } else if (hm_ieq_n(l.name, l.nlen, "Transfer-Encoding")) {
            return HM_PARSE_LENGTH_REQ;
        } else if (hm_ieq_n(l.name, l.nlen, "Expect")) {
            if (hm_ieq_n(l.val, l.vlen, "100-continue")) {
                out->expect_continue = true;
            }
        }
    }
    return HM_PARSE_OK;
}
/* >>> end host-test region: httpd-mini <<< */

typedef struct {
    const char *field;
    const char *value;
} hm_hdr_t;

typedef struct {
    int          fd;
    hm_parsed_t  parsed;
    const char  *pre_buf;
    size_t       pre_len;
    size_t       body_left;
    bool         expect_continue;
    const char  *status;
    const char  *type;
    hm_hdr_t     resp_hdrs[HTTPD_MINI_MAX_RESP_HDR];
    int          n_resp_hdrs;
    bool         sent;
} hm_req_aux_t;

typedef struct {
    int                      listen_fd;
    uint16_t                 recv_wait_timeout;
    httpd_uri_t              routes[HTTPD_MINI_MAX_ROUTES];
    int                      n_routes;
    httpd_err_handler_func_t err_404;
    portMUX_TYPE             mux;
} hm_server_t;

static bool send_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(fd, p, n, 0);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (w == 0) {
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

static void send_simple(int fd, const char *status, const char *body)
{
    const size_t blen = strlen(body);
    char         head[192];
    int          n = snprintf(head, sizeof(head),
                              "HTTP/1.1 %s\r\nContent-Type: text/plain\r\n"
                              "Content-Length: %u\r\nConnection: close\r\n\r\n",
                              status, (unsigned)blen);
    if (n > 0 && (size_t)n < sizeof(head) && send_all(fd, head, (size_t)n) && blen > 0) {
        send_all(fd, body, blen);
    }
}

/* What the esp_http_server calls answer for a lookup above. */
static esp_err_t hm_lookup_err(int r)
{
    return r == 0 ? ESP_OK : r < 0 ? ESP_ERR_HTTPD_RESULT_TRUNC : ESP_ERR_NOT_FOUND;
}

esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *field, char *val, size_t val_size)
{
    if (!req || !req->aux || !field || !val || val_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const hm_req_aux_t *a = req->aux;
    return hm_lookup_err(hm_find_hdr(a->parsed.hdrs, a->parsed.hdrs_len, field, val, val_size));
}

esp_err_t httpd_req_get_cookie_val(httpd_req_t *req, const char *cookie_name, char *val, size_t *val_size)
{
    if (!req || !req->aux || !cookie_name || !val || !val_size || *val_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const hm_req_aux_t *a = req->aux;
    return hm_lookup_err(hm_find_cookie(a->parsed.hdrs, a->parsed.hdrs_len, cookie_name, val, val_size));
}

esp_err_t httpd_req_get_url_query_str(httpd_req_t *req, char *buf, size_t buf_len)
{
    if (!req || !buf || buf_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return hm_lookup_err(hm_query_str(req->uri, buf, buf_len));
}

esp_err_t httpd_query_key_value(const char *qry_str, const char *key, char *val, size_t val_size)
{
    if (!qry_str || !key || !val || val_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return hm_lookup_err(hm_query_val(qry_str, key, val, val_size));
}

int httpd_req_recv(httpd_req_t *req, char *buf, size_t buf_len)
{
    if (!req || !req->aux || !buf) {
        return HTTPD_SOCK_ERR_INVALID;
    }
    hm_req_aux_t *a = req->aux;
    if (a->body_left == 0 || buf_len == 0) {
        return 0;
    }
    if (a->expect_continue) {
        a->expect_continue = false;
        static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
        send_all(a->fd, cont, sizeof(cont) - 1);
    }
    size_t want = buf_len < a->body_left ? buf_len : a->body_left;
    if (a->pre_len > 0) {
        size_t take = want < a->pre_len ? want : a->pre_len;
        memcpy(buf, a->pre_buf, take);
        a->pre_buf   += take;
        a->pre_len   -= take;
        a->body_left -= take;
        return (int)take;
    }
    for (;;) {
        ssize_t n = recv(a->fd, buf, want, 0);
        if (n > 0) {
            a->body_left -= (size_t)n;
            return (int)n;
        }
        if (n == 0) {
            return 0;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return HTTPD_SOCK_ERR_TIMEOUT;
        }
        return HTTPD_SOCK_ERR_FAIL;
    }
}

esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *status)
{
    if (!req || !req->aux || !status) {
        return ESP_ERR_INVALID_ARG;
    }
    ((hm_req_aux_t *)req->aux)->status = status;
    return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type)
{
    if (!req || !req->aux || !type) {
        return ESP_ERR_INVALID_ARG;
    }
    ((hm_req_aux_t *)req->aux)->type = type;
    return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *field, const char *value)
{
    if (!req || !req->aux || !field || !value) {
        return ESP_ERR_INVALID_ARG;
    }
    hm_req_aux_t *a = req->aux;
    for (int i = 0; i < a->n_resp_hdrs; i++) {
        if (strcasecmp(a->resp_hdrs[i].field, field) == 0) {
            a->resp_hdrs[i].value = value;
            return ESP_OK;
        }
    }
    if (a->n_resp_hdrs >= HTTPD_MINI_MAX_RESP_HDR) {
        return ESP_ERR_NO_MEM;
    }
    a->resp_hdrs[a->n_resp_hdrs++] = (hm_hdr_t){ .field = field, .value = value };
    return ESP_OK;
}

esp_err_t httpd_resp_send(httpd_req_t *req, const char *buf, ssize_t buf_len)
{
    if (!req || !req->aux) {
        return ESP_ERR_INVALID_ARG;
    }
    hm_req_aux_t *a   = req->aux;
    size_t        len = 0;
    if (buf_len == HTTPD_RESP_USE_STRLEN) {
        len = buf ? strlen(buf) : 0;
    } else if (buf_len > 0) {
        len = (size_t)buf_len;
    }

    char head[512];
    int  pos = snprintf(head, sizeof(head), "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n",
                        a->status ? a->status : "200 OK",
                        a->type ? a->type : "text/html",
                        (unsigned)len);
    if (pos < 0 || (size_t)pos >= sizeof(head)) {
        return ESP_ERR_HTTPD_RESP_SEND;
    }
    bool has_conn = false;
    for (int i = 0; i < a->n_resp_hdrs; i++) {
        if (strcasecmp(a->resp_hdrs[i].field, "Connection") == 0) {
            has_conn = true;
        }
        int n = snprintf(head + pos, sizeof(head) - (size_t)pos, "%s: %s\r\n",
                         a->resp_hdrs[i].field, a->resp_hdrs[i].value);
        if (n < 0 || (size_t)(pos + n) >= sizeof(head)) {
            return ESP_ERR_HTTPD_RESP_SEND;
        }
        pos += n;
    }
    const char *tail     = has_conn ? "\r\n" : "Connection: close\r\n\r\n";
    size_t      tail_len = strlen(tail);
    if ((size_t)pos + tail_len >= sizeof(head)) {
        return ESP_ERR_HTTPD_RESP_SEND;
    }
    memcpy(head + pos, tail, tail_len);
    pos += (int)tail_len;

    a->sent = true;
    if (!send_all(a->fd, head, (size_t)pos)) {
        return ESP_ERR_HTTPD_RESP_SEND;
    }
    if (len > 0 && buf && req->method != HTTP_HEAD && !send_all(a->fd, buf, len)) {
        return ESP_ERR_HTTPD_RESP_SEND;
    }
    return ESP_OK;
}

esp_err_t httpd_resp_sendstr(httpd_req_t *req, const char *str)
{
    return httpd_resp_send(req, str, HTTPD_RESP_USE_STRLEN);
}

/* Takes in what the client is still sending after its answer. Closed with bytes unread,
 * the connection is reset, and a reset can overtake the answer: an upload refused at its
 * first block would read as a dropped connection, without the reason. Bounded, since
 * nobody else is served meanwhile. */
static void take_rest(int fd, size_t left, char *buf, size_t cap)
{
    if (left == 0) {
        return;
    }
    const struct timeval brief = { .tv_sec = 2 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &brief, sizeof(brief));
    shutdown(fd, SHUT_WR);
    const int64_t deadline = esp_timer_get_time() + 20 * 1000000LL;
    while (left > 0 && esp_timer_get_time() < deadline) {
        const ssize_t n = recv(fd, buf, left < cap ? left : cap, 0);
        if (n <= 0) {
            break;
        }
        left -= (size_t)n;
    }
}

static void handle_client(hm_server_t *srv, int fd, char *hdr_buf)
{
    /* Short timeout for receiving request headers so speculative idle sockets
     * opened by browsers do not hold the single server task. */
    struct timeval tv_hdr = { .tv_sec = 5, .tv_usec = 0 };
    struct timeval tv_snd = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_hdr, sizeof(tv_hdr));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof(tv_snd));

    const int64_t deadline = esp_timer_get_time() + 10 * 1000000LL;
    size_t        got      = 0;
    size_t        hdr_end  = 0;

    while (!hdr_end) {
        if (got >= HTTPD_MINI_MAX_HDR_BUF) {
            send_simple(fd, "431 Request Header Fields Too Large", "headers too large");
            return;
        }
        ssize_t n = recv(fd, hdr_buf + got, HTTPD_MINI_MAX_HDR_BUF - got, 0);
        if (n <= 0) {
            return;
        }
        got    += (size_t)n;
        hdr_end = hm_find_hdr_end(hdr_buf, got);
        if (!hdr_end && esp_timer_get_time() >= deadline) {
            return;
        }
    }

    hm_req_aux_t aux = { .fd = fd };
    hm_parse_res_t pr = hm_parse_request(hdr_buf, hdr_end, &aux.parsed);
    if (pr == HM_PARSE_URI_TOO_LONG) {
        send_simple(fd, "414 URI Too Long", "uri too long");
        return;
    }
    if (pr == HM_PARSE_LENGTH_REQ) {
        send_simple(fd, "411 Length Required", "Content-Length required");
        return;
    }
    if (pr != HM_PARSE_OK) {
        send_simple(fd, "400 Bad Request", "bad request");
        return;
    }

    aux.pre_buf         = hdr_buf + hdr_end;
    aux.pre_len         = got - hdr_end;
    aux.body_left       = aux.parsed.content_len;
    aux.expect_continue = aux.parsed.expect_continue;

    /* Switch to the configured upload receive timeout before running handlers. */
    struct timeval tv_body = { .tv_sec = srv->recv_wait_timeout, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_body, sizeof(tv_body));

    httpd_req_t req = {
        .handle      = srv,
        .method      = aux.parsed.method,
        .content_len = aux.parsed.content_len,
        .aux         = &aux,
    };
    memcpy(req.uri, aux.parsed.uri, sizeof(req.uri));

    httpd_uri_t              matched     = { 0 };
    bool                     path_exists = false;
    httpd_err_handler_func_t err_404     = NULL;

    portENTER_CRITICAL(&srv->mux);
    err_404 = srv->err_404;
    for (int i = 0; i < srv->n_routes; i++) {
        if (strlen(srv->routes[i].uri) == aux.parsed.path_len &&
            memcmp(srv->routes[i].uri, aux.parsed.uri, aux.parsed.path_len) == 0) {
            path_exists = true;
            if ((int)srv->routes[i].method == req.method) {
                matched = srv->routes[i];
                break;
            }
        }
    }
    portEXIT_CRITICAL(&srv->mux);

    if (matched.handler) {
        req.user_ctx = matched.user_ctx;
        matched.handler(&req);
    } else if (path_exists) {
        send_simple(fd, "405 Method Not Allowed", "method not allowed");
        aux.sent = true;
    } else if (err_404) {
        err_404(&req, HTTPD_404_NOT_FOUND);
    } else {
        send_simple(fd, "404 Not Found", "not found");
        aux.sent = true;
    }

    if (!aux.sent) {
        send_simple(fd, "500 Internal Server Error", "internal error");
    }
    /* What came with the headers has been read off the socket already. */
    take_rest(fd, aux.body_left > aux.pre_len ? aux.body_left - aux.pre_len : 0, hdr_buf, HTTPD_MINI_MAX_HDR_BUF);
}

static void httpd_task(void *arg)
{
    hm_server_t *srv     = arg;
    char        *hdr_buf = malloc(HTTPD_MINI_MAX_HDR_BUF);
    if (!hdr_buf) {
        ESP_LOGE(TAG, "Out of memory for HTTP header buffer");
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        int fd = accept(srv->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        handle_client(srv, fd, hdr_buf);
        close(fd);
    }
}

esp_err_t httpd_start(httpd_handle_t *handle, const httpd_config_t *config)
{
    if (!handle || !config) {
        return ESP_ERR_INVALID_ARG;
    }
    hm_server_t *srv = calloc(1, sizeof(*srv));
    if (!srv) {
        return ESP_ERR_NO_MEM;
    }
    srv->mux               = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    srv->recv_wait_timeout = config->recv_wait_timeout ? config->recv_wait_timeout : 5;

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        free(srv);
        return ESP_FAIL;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(config->server_port ? config->server_port : 80),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 4) < 0) {
        ESP_LOGE(TAG, "Cannot listen on TCP/%u (errno %d)", config->server_port, errno);
        close(fd);
        free(srv);
        return ESP_FAIL;
    }
    srv->listen_fd = fd;

    size_t stack = config->stack_size ? config->stack_size : 4096;
    if (xTaskCreate(httpd_task, "httpd_mini", stack, srv, 5, NULL) != pdPASS) {
        close(fd);
        free(srv);
        return ESP_ERR_NO_MEM;
    }
    *handle = srv;
    return ESP_OK;
}

esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri_handler)
{
    if (!handle || !uri_handler || !uri_handler->uri || !uri_handler->handler) {
        return ESP_ERR_INVALID_ARG;
    }
    hm_server_t *srv = handle;
    esp_err_t    err = ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&srv->mux);
    if (srv->n_routes < HTTPD_MINI_MAX_ROUTES) {
        srv->routes[srv->n_routes++] = *uri_handler;
        err                          = ESP_OK;
    }
    portEXIT_CRITICAL(&srv->mux);
    return err;
}

esp_err_t httpd_register_err_handler(httpd_handle_t handle, httpd_err_code_t error,
                                     httpd_err_handler_func_t handler_fn)
{
    if (!handle || error != HTTPD_404_NOT_FOUND) {
        return ESP_ERR_INVALID_ARG;
    }
    hm_server_t *srv = handle;
    portENTER_CRITICAL(&srv->mux);
    srv->err_404 = handler_fn;
    portEXIT_CRITICAL(&srv->mux);
    return ESP_OK;
}
