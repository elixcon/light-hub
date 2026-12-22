#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "auth.h"
#include "auth_http.h"

uint16_t auth_http_presented_key(httpd_req_t *req, bool *from_cookie, char *canon)
{
    char   buf[64];
    size_t len = sizeof(buf);
    if (from_cookie) {
        *from_cookie = false;
    }
    if (httpd_req_get_cookie_val(req, AUTH_COOKIE, buf, &len) == ESP_OK) {
        const uint16_t id = auth_check(buf);
        if (id) {
            if (from_cookie) {
                *from_cookie = true;
            }
            if (canon) {
                auth_normalize(buf, canon);
            }
            return id;
        }
    }
    if (httpd_req_get_hdr_value_str(req, "Authorization", buf, sizeof(buf)) == ESP_OK &&
        strncasecmp(buf, "Bearer ", 7) == 0) {
        const uint16_t id = auth_check(buf + 7);
        if (id && canon) {
            auth_normalize(buf + 7, canon);
        }
        return id;
    }
    return 0;
}

void auth_http_set_cookie(httpd_req_t *req, char *buf, size_t cap, const char *canon)
{
    if (canon) {
        snprintf(buf, cap, AUTH_COOKIE "=%s; Path=/; Max-Age=315360000; HttpOnly; SameSite=Strict", canon);
    } else {
        snprintf(buf, cap, AUTH_COOKIE "=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    }
    httpd_resp_set_hdr(req, "Set-Cookie", buf);
}

/* Whether a request may come from where it says it does. A browser names the
 * page behind every cross-origin POST, PATCH, DELETE and WebSocket in Origin,
 * and a page elsewhere - any web site somebody on this network happens to
 * open - can send a form whose text/plain body is valid JSON. With no key
 * stored (open, setup, failsafe) nothing else would stop it from resetting the
 * box. curl and scripts send no Origin and are not a browser's to protect. */
bool http_same_origin(httpd_req_t *req)
{
    char            origin[96], host[64];
    const esp_err_t oe = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (oe == ESP_ERR_NOT_FOUND) {
        return true;
    }
    /* Anything else but a whole value is refused, and before origin is read:
     * the argument and request errors return without writing it at all. */
    if (oe != ESP_OK) {
        return false;
    }
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    const char *o = strstr(origin, "://");   /* "null", too long or malformed: not ours */
    return o && strcasecmp(o + 3, host) == 0;
}

/* >>> host-test region: host-local <<< */
/* A name on the internet can be pointed at an address in this network once its page has
 * loaded (DNS rebinding). To the browser that page and the hub are then one site, so
 * http_same_origin passes, and without a key nothing else would stop it. The Host header
 * still carries the name. So only what a stranger cannot register is taken: an address, a
 * name without a dot, and the suffixes routers and mDNS use. */
static bool host_is_local(const char *host)
{
    static const char *const SUFFIXES[] = {
        ".local", ".lan", ".home", ".home.arpa", ".internal", ".localdomain", ".fritz.box",
    };
    if (host[0] == '[') {
        return true;               /* an IPv6 address */
    }
    size_t len = strcspn(host, ":");
    if (len > 0 && host[len - 1] == '.') {
        len--;                     /* the root's dot */
    }
    if (len == 0) {
        return false;
    }
    if (strspn(host, "0123456789.") >= len || !memchr(host, '.', len)) {
        return true;
    }
    for (size_t i = 0; i < sizeof(SUFFIXES) / sizeof(SUFFIXES[0]); i++) {
        const size_t n = strlen(SUFFIXES[i]);
        if (len > n && strncasecmp(host + len - n, SUFFIXES[i], n) == 0) {
            return true;
        }
    }
    return false;
}
/* >>> end host-test region: host-local <<< */

bool http_host_is_local(httpd_req_t *req)
{
    char            host[96];
    const esp_err_t err = httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    /* No browser leaves it out. One too long to read is a name, and not one of ours. */
    return err == ESP_ERR_NOT_FOUND || (err == ESP_OK && host_is_local(host));
}
