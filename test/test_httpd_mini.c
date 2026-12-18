/* The updater's minimal HTTP/1.1 request, header, cookie, and query parser
 * (updater/main/httpd_mini.c). Lifted rather than copied: see test/Makefile. */
#include <ctype.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define HTTPD_MAX_URI_LEN 256
typedef enum {
    HTTP_GET = 1,
    HTTP_HEAD,
    HTTP_POST,
    HTTP_OTHER,
} httpd_method_t;

#include "httpd-mini.inc"

static int failures;
static int checks;

#define CHECK(cond, ...)               \
    do {                               \
        checks++;                      \
        if (!(cond)) {                 \
            printf("\n  %s: ", #cond); \
            printf(__VA_ARGS__);       \
            failures++;                \
        }                              \
    } while (0)

int main(void)
{
    /* 1. Header end detection + leftover body bytes */
    const char *raw =
        "POST /update?foo=1&variant=any&bar=2 HTTP/1.1\r\n"
        "Host: zigbee.local\r\n"
        "Origin: http://zigbee.local\r\n"
        "content-type:   multipart/form-data; boundary=abc123  \r\n"
        "Expect: 100-Continue\r\n"
        "Cookie: other=1; my_zbc_key=WRONG; zbc_key=K7M2Q9XH4TR3WZP6NBVA; tail=x\r\n"
        "Content-Length: 42\r\n"
        "\r\n"
        "BODY-START";
    const size_t hend = hm_find_hdr_end(raw, strlen(raw));
    CHECK(hend > 0 && strcmp(raw + hend, "BODY-START") == 0, "finds \\r\\n\\r\\n leaving body intact\n");
    CHECK(hm_find_hdr_end("GET / HTTP/1.1\r\nHost: x\r\n", 25) == 0, "incomplete headers return 0\n");

    /* 2. Request parsing */
    hm_parsed_t p;
    CHECK(hm_parse_request(raw, hend, &p) == HM_PARSE_OK, "valid POST parses\n");
    CHECK(p.method == HTTP_POST, "method POST\n");
    CHECK(strcmp(p.uri, "/update?foo=1&variant=any&bar=2") == 0, "full URI preserved\n");
    CHECK(p.path_len == 7 && memcmp(p.uri, "/update", p.path_len) == 0, "path split before ?\n");
    CHECK(p.content_len == 42, "Content-Length=42\n");
    CHECK(p.expect_continue, "Expect: 100-continue detected case-insensitively\n");

    /* 3. Header lookup: case-insensitive, OWS trimmed, truncation leaves buf untouched */
    char val[64];
    CHECK(hm_find_hdr(p.hdrs, p.hdrs_len, "Content-Type", val, sizeof(val)) == 0 &&
              strcmp(val, "multipart/form-data; boundary=abc123") == 0,
          "header lookup trims OWS\n");
    CHECK(hm_find_hdr(p.hdrs, p.hdrs_len, "X-Missing", val, sizeof(val)) == 1, "missing header returns 1\n");
    strcpy(val, "UNTOUCHED");
    CHECK(hm_find_hdr(p.hdrs, p.hdrs_len, "Origin", val, 8) == -1 && strcmp(val, "UNTOUCHED") == 0,
          "truncated header returns -1 without writing partial data\n");

    /* 4. Cookie lookup: skips prefix match, trims, handles multiple Cookie headers & truncation */
    size_t clen = sizeof(val);
    CHECK(hm_find_cookie(p.hdrs, p.hdrs_len, "zbc_key", val, &clen) == 0 &&
              strcmp(val, "K7M2Q9XH4TR3WZP6NBVA") == 0 && clen == 21,
          "exact cookie found (got '%s' len %zu)\n", val, clen);
    clen = sizeof(val);
    CHECK(hm_find_cookie(p.hdrs, p.hdrs_len, "absent", val, &clen) == 1, "absent cookie returns 1\n");
    clen = 5;
    CHECK(hm_find_cookie(p.hdrs, p.hdrs_len, "zbc_key", val, &clen) == -1 && clen == 21,
          "truncated cookie returns -1 and required length\n");

    const char *multi_ck =
        "GET /api/status HTTP/1.1\r\n"
        "Cookie: a=1\r\n"
        "Cookie: zbc_key=SECOND\r\n"
        "\r\n";
    CHECK(hm_parse_request(multi_ck, strlen(multi_ck), &p) == HM_PARSE_OK, "multi-Cookie parses\n");
    clen = sizeof(val);
    CHECK(hm_find_cookie(p.hdrs, p.hdrs_len, "zbc_key", val, &clen) == 0 && strcmp(val, "SECOND") == 0,
          "finds cookie in second Cookie header\n");

    /* 5. Query string & value */
    char qry[64];
    CHECK(hm_query_str("/update?foo=1&variant=any&bar=2", qry, sizeof(qry)) == 0 &&
              strcmp(qry, "foo=1&variant=any&bar=2") == 0,
          "query string extracted\n");
    CHECK(hm_query_str("/update", qry, sizeof(qry)) == 1, "no query string returns 1\n");
    CHECK(hm_query_val(qry, "variant", val, sizeof(val)) == 0 && strcmp(val, "any") == 0,
          "query param extracted\n");
    CHECK(hm_query_val("myvariant=any", "variant", val, sizeof(val)) == 1,
          "prefix-matching query key ignored\n");
    CHECK(hm_query_val("variant=toolongvalue", "variant", val, 4) == -1,
          "truncated query value returns -1\n");

    /* 6. Malformed requests & edge cases */
    const char *chunked = "POST /update HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    CHECK(hm_parse_request(chunked, strlen(chunked), &p) == HM_PARSE_LENGTH_REQ,
          "chunked Transfer-Encoding returns LENGTH_REQ\n");

    const char *dup_cl = "POST /update HTTP/1.1\r\nContent-Length: 10\r\nContent-Length: 20\r\n\r\n";
    CHECK(hm_parse_request(dup_cl, strlen(dup_cl), &p) == HM_PARSE_BAD_REQ,
          "conflicting Content-Length rejected\n");

    const char *bad_cl = "POST /update HTTP/1.1\r\nContent-Length: 12x\r\n\r\n";
    CHECK(hm_parse_request(bad_cl, strlen(bad_cl), &p) == HM_PARSE_BAD_REQ,
          "non-numeric Content-Length rejected\n");

    const char *overflow_cl = "POST /update HTTP/1.1\r\nContent-Length: 999999999999\r\n\r\n";
    CHECK(hm_parse_request(overflow_cl, strlen(overflow_cl), &p) == HM_PARSE_BAD_REQ,
          "overflow Content-Length rejected\n");

    const char *bad_ver = "GET / HTTP/2.0\r\n\r\n";
    CHECK(hm_parse_request(bad_ver, strlen(bad_ver), &p) == HM_PARSE_BAD_REQ,
          "HTTP/2.0 rejected\n");

    char long_req[400];
    memcpy(long_req, "GET /", 5);
    memset(long_req + 5, 'a', 260);
    memcpy(long_req + 265, " HTTP/1.1\r\n\r\n", 14);
    CHECK(hm_parse_request(long_req, 278, &p) == HM_PARSE_URI_TOO_LONG,
          "URI > 256 bytes returns URI_TOO_LONG\n");

    const char *del_req = "DELETE /api/status HTTP/1.0\r\n\r\n";
    CHECK(hm_parse_request(del_req, strlen(del_req), &p) == HM_PARSE_OK && p.method == HTTP_OTHER,
          "unknown method parsed as HTTP_OTHER\n");

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
