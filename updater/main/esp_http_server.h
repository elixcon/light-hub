/* Minimal drop-in subset of ESP-IDF's esp_http_server API for the updater.
 *
 * Replaces libesp_http_server.a + libhttp_parser.a (~22 KiB) with a small
 * blocking HTTP/1.1 server (httpd_mini.c) while keeping main/auth_http.c,
 * main/ota.c, and updater/main/updater_http.c untouched and shared.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HTTPD_MAX_URI_LEN       256
#define HTTPD_RESP_USE_STRLEN   (-1)

#define HTTPD_SOCK_ERR_FAIL     (-1)
#define HTTPD_SOCK_ERR_INVALID  (-2)
#define HTTPD_SOCK_ERR_TIMEOUT  (-3)

#define ESP_ERR_HTTPD_BASE          0xB000
#define ESP_ERR_HTTPD_INVALID_REQ   (ESP_ERR_HTTPD_BASE + 2)
#define ESP_ERR_HTTPD_RESULT_TRUNC  (ESP_ERR_HTTPD_BASE + 5)
#define ESP_ERR_HTTPD_RESP_SEND     (ESP_ERR_HTTPD_BASE + 7)

typedef enum {
    HTTP_GET = 1,
    HTTP_HEAD,
    HTTP_POST,
    HTTP_OTHER,
} httpd_method_t;

typedef enum {
    HTTPD_404_NOT_FOUND = 0,
} httpd_err_code_t;

typedef void *httpd_handle_t;

typedef struct httpd_req {
    httpd_handle_t handle;
    int            method;
    char           uri[HTTPD_MAX_URI_LEN + 1];
    size_t         content_len;
    void          *aux;
    void          *user_ctx;
} httpd_req_t;

typedef esp_err_t (*httpd_err_handler_func_t)(httpd_req_t *req, httpd_err_code_t error);

typedef struct {
    const char    *uri;
    httpd_method_t method;
    esp_err_t    (*handler)(httpd_req_t *r);
    void          *user_ctx;
} httpd_uri_t;

typedef struct {
    uint16_t server_port;
    uint16_t max_uri_handlers;
    bool     lru_purge_enable;
    size_t   stack_size;
    uint16_t recv_wait_timeout;
} httpd_config_t;

#define HTTPD_DEFAULT_CONFIG() { \
    .server_port       = 80,     \
    .max_uri_handlers  = 8,      \
    .lru_purge_enable  = false,  \
    .stack_size        = 4096,   \
    .recv_wait_timeout = 5,      \
}

esp_err_t httpd_start(httpd_handle_t *handle, const httpd_config_t *config);
esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri_handler);
esp_err_t httpd_register_err_handler(httpd_handle_t handle, httpd_err_code_t error,
                                     httpd_err_handler_func_t handler_fn);

esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *field, char *val, size_t val_size);
esp_err_t httpd_req_get_cookie_val(httpd_req_t *req, const char *cookie_name, char *val, size_t *val_size);
esp_err_t httpd_req_get_url_query_str(httpd_req_t *req, char *buf, size_t buf_len);
esp_err_t httpd_query_key_value(const char *qry_str, const char *key, char *val, size_t val_size);
int       httpd_req_recv(httpd_req_t *req, char *buf, size_t buf_len);

esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *status);
esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type);
esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *field, const char *value);
esp_err_t httpd_resp_send(httpd_req_t *req, const char *buf, ssize_t buf_len);
esp_err_t httpd_resp_sendstr(httpd_req_t *req, const char *str);

#ifdef __cplusplus
}
#endif
