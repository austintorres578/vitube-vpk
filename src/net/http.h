/* ViTube — small convenience layer over vita-https. */
#ifndef VITUBE_NET_HTTP_H
#define VITUBE_NET_HTTP_H

#include <stddef.h>

typedef struct {
    char *data;   /* NUL-terminated */
    size_t len;
    size_t cap;
} http_buf_t;

void http_buf_free(http_buf_t *buf);

/* Global API client (User-Agent of the YouTube Android app). Returns 0. */
int http_init(void);
void http_shutdown(void);
int http_connected(void);

/* All calls return 0 on success (any HTTP status), <0 on transport error.
 * *status receives the HTTP status code. extra_headers is a NULL-terminated
 * list of "Name: value" strings, may be NULL. Setting *cancel_flag = 1 from
 * another thread aborts the transfer (may be NULL). */
int http_post(const char *url, const char *content_type, const void *body,
              size_t body_len, const char *const *extra_headers,
              volatile int *cancel_flag, http_buf_t *out, long *status);
int http_get(const char *url, const char *const *extra_headers,
             volatile int *cancel_flag, http_buf_t *out, long *status);

/* Readable name for a transport error code returned by the calls above. */
/* GET for large files (the in-app updater): 5-minute ceiling, and aborts
 * only when the transfer stalls. */
int http_get_download(const char *url, volatile int *cancel_flag,
                      http_buf_t *out, long *status);

const char *http_error_string(int error);

/* Wi-Fi signal strength in percent, or -1 when unknown. */
int http_wifi_signal_percent(void);

/* URL-escape helper (returns malloc'd string; caller frees with free()). */
char *http_escape(const char *text);

#endif
