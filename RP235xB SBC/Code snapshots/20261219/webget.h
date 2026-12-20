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
// The same, with a stored credential (credstore.c: "groq") added as an
// Authorization header, if it may go to this site over HTTPS; the caller
// never sees it, and it's wiped from memory once sent
int  webget_start_cred(const char *url, const char *method, const void *body, int body_len, const char *content_type,
                       uint32_t flags, const char *credential);
// The same, with header lines of the caller's own added ("Cookie: a=1\r\n
// If-None-Match: \"x\"\r\n"): each "Name: value" and ending CRLF; not
// Host, Content-Length, Content-Type, Transfer-Encoding, Connection or
// Authorization. A request carrying a Cookie is wiped from memory once sent.
int  webget_start_extra(const char *url, const char *method, const void *body, int body_len, const char *content_type,
                        uint32_t flags, const char *extra);
// A header of the reply (once the state is WEBGET_BODY or past it): the
// index-th one (from 0) with that name, into out. Its length, or -1 if none
int  webget_header(const char *name, int index, char *out, int n);
int  webget_poll(webget_status_t *out);         // moves it along; the state
int  webget_read(void *buf, int max);           // body bytes: n, 0 (none now), -1 (the end, or an error)
void webget_close(void);
bool webget_in_use(void);
uint32_t webget_generation(void);           // goes up with each webget_start: whose request it is                   // a request is under way (not idle, done or failed)
bool webget_handle(const char *line, void (*idle)(void));   // 'wget URL [FILE] [/i]'

#endif // WEBGET_H
