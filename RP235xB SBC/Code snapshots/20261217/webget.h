#ifndef WEBGET_H
#define WEBGET_H
// One web request at a time, HTTP or HTTPS, without waiting (webget.c). The
// same states and status are in shredos.h for programs (version 11).
#include <stdbool.h>
#include <stdint.h>

enum {
    WEBGET_IDLE, WEBGET_RESOLVE, WEBGET_CONNECT, WEBGET_TLS, WEBGET_SEND, WEBGET_HEAD,
    WEBGET_BODY,                    // the headers are in (status, type, length); webget_read() the rest
    WEBGET_DONE,                    // all of it read
    WEBGET_ERROR,                   // error says why
    WEBGET_CERT,                    // HTTPS: the certificate didn't check out (error and cert_why say why)
};

#define WEBGET_INSECURE 1           // go on even if the certificate doesn't check out

typedef struct {
    int      state;
    int      status;                // HTTP status (200, 301, 404...)
    int64_t  length;                // Content-Length, -1 if not said
    uint32_t received;              // body bytes read so far
    bool     https;
    uint32_t cert_flags;            // what failed (0: it checked out)
    char     content_type[64];
    char     location[512];         // a redirect's target, as the server gave it
    char     tls_info[72];          // "TLS 1.2, TLS-ECDHE-RSA-WITH-..." once connected
    char     cert_why[200];
    char     error[200];
} webget_status_t;

// method NULL: GET (POST if there's a body)
int  webget_start(const char *url, const char *method, const void *body, int body_len, const char *content_type, uint32_t flags);
int  webget_poll(webget_status_t *out);         // moves it along; the state
int  webget_read(void *buf, int max);           // body bytes: n, 0 (none now), -1 (the end, or an error)
void webget_close(void);
bool webget_handle(const char *line, void (*idle)(void));   // 'wget URL [FILE] [/i]'

#endif // WEBGET_H
