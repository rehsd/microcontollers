// TLS for the web server, on core 1. See tls.h for how the work is split.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "eeprom.h"
#include "fs.h"
#include "rtc.h"
#include "w5500.h"
#include "net.h"
#include "tls.h"
#include "seclog.h"

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/oid.h"
#include "mbedtls/pem.h"
#include "mbedtls/pk.h"
#include "mbedtls/platform.h"
#include "mbedtls/sha256.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ssl_cache.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/x509_csr.h"
#ifdef MBEDTLS_MEMORY_BUFFER_ALLOC_C
#include "mbedtls/memory_buffer_alloc.h"
#endif

#ifdef SHRED_HOST
// The host test: core 1 is a thread, memory is ordinary memory
#define TLS_PSRAM
#define TLS_PSRAM_READY()   true
#define BARRIER()           __sync_synchronize()
#else
#include "hardware/sync.h"
#include "psramctl.h"
#include "app.h"
#define TLS_PSRAM           __uninitialized_psram("tls")    // internal RAM is scarce
#define TLS_PSRAM_READY()   psramctl_ready()
#define BARRIER()           __dmb()
#endif

#define HEAP_BYTES          (288 * 1024)    // Mbed TLS's memory: about 30 KB a connection, plus the cache, plus the client's roots
#define STACK_BYTES         12288           // core 1's work runs on this (its own stack is 4 KB); Mbed TLS needs under 6 KB
#define C_IN_BYTES          8192            // encrypted, from the network
#define C_OUT_BYTES         8192            // encrypted, to the network
#define P_IN_BYTES          4096            // plain, for the web server
#define P_OUT_BYTES         4096            // plain, from the web server
#define RECORD_ROOM         (MBEDTLS_SSL_OUT_CONTENT_LEN + 128)     // one record, sealed
#define FLIGHT_ROOM         6144            // the server's handshake messages, all at once
#define SLICE_US            4000            // most time one turn of core 1 spends on data
#define PEM_MAX             8192            // a certificate file (with its chain) or a key file
#define JOB_WAIT_MS         30000

// ---------------------------------------------------------------------------
// Byte rings: one writer, one reader, on different cores. head and tail only
// ever grow (they wrap at 2^32, which the subtraction handles).
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t *buf;
    uint32_t size;
    volatile uint32_t head, tail;           // head: the writer's; tail: the reader's
} ring_t;

static uint32_t ring_used(const ring_t *r) { uint32_t u = r->head - r->tail; BARRIER(); return u; }
static uint32_t ring_free(const ring_t *r) { return r->size - ring_used(r); }

static uint32_t ring_put(ring_t *r, const uint8_t *d, uint32_t n) {
    uint32_t room = ring_free(r);
    if (n > room) n = room;
    uint32_t at = r->head % r->size, first = r->size - at < n ? r->size - at : n;
    memcpy(r->buf + at, d, first);
    memcpy(r->buf, d + first, n - first);
    BARRIER();
    r->head += n;
    return n;
}

static uint32_t ring_peek(ring_t *r, uint8_t *d, uint32_t n) {
    uint32_t used = ring_used(r);
    if (n > used) n = used;
    uint32_t at = r->tail % r->size, first = r->size - at < n ? r->size - at : n;
    memcpy(d, r->buf + at, first);
    memcpy(d + first, r->buf, n - first);
    return n;
}

static void ring_skip(ring_t *r, uint32_t n) { BARRIER(); r->tail += n; }

static uint32_t ring_get(ring_t *r, uint8_t *d, uint32_t n) {
    n = ring_peek(r, d, n);
    ring_skip(r, n);
    return n;
}

// The reader's contiguous run of waiting bytes, and the writer's contiguous room
static uint8_t *ring_read_span(ring_t *r, uint32_t *n) {
    uint32_t used = ring_used(r), at = r->tail % r->size;
    *n = r->size - at < used ? r->size - at : used;
    return r->buf + at;
}
static uint8_t *ring_write_span(ring_t *r, uint32_t *n) {
    uint32_t room = ring_free(r), at = r->head % r->size;
    *n = r->size - at < room ? r->size - at : room;
    return r->buf + at;
}
static void ring_wrote(ring_t *r, uint32_t n) { BARRIER(); r->head += n; }

// ---------------------------------------------------------------------------
// State shared between the cores
// ---------------------------------------------------------------------------

enum { WANT_IDLE, WANT_RUN, WANT_CLOSE };

typedef struct {
    // written by core 0
    volatile uint32_t gen;                  // a new number for every connection (or to drop one)
    volatile uint8_t  want;
    // written by core 1
    volatile uint32_t ready_gen;            // the connection core 1 has set up; the rings are core 0's to use when this equals gen
    volatile uint8_t  state;
    volatile int      err;
    char              info[72];
    // the rings: c_in core 0 -> core 1, c_out core 1 -> core 0, p_in core 1 -> core 0, p_out core 0 -> core 1
    ring_t            c_in, c_out, p_in, p_out;
    // core 1's own
    bool              live;                 // ssl is set up
    volatile bool     pending;              // decrypted data is still inside Mbed TLS, waiting for room in p_in
    volatile bool     step_due;             // the handshake can go on without anything arriving (a client speaks first)
    mbedtls_ssl_context ssl;
} sess_t;

#define ALL_SESSIONS (TLS_SESSIONS + 1)       // the web server's, and the client's (TLS_CLIENT)
static sess_t TLS_PSRAM sess[ALL_SESSIONS];
static uint8_t TLS_PSRAM ring_mem[ALL_SESSIONS][C_IN_BYTES + C_OUT_BYTES + P_IN_BYTES + P_OUT_BYTES];
static bool rings_made;

// Mbed TLS's world: core 1 only
static mbedtls_entropy_context  TLS_PSRAM entropy;
static mbedtls_ctr_drbg_context TLS_PSRAM drbg;
static mbedtls_ssl_config       TLS_PSRAM conf;
static mbedtls_ssl_cache_context TLS_PSRAM cache;
static mbedtls_x509_crt         TLS_PSRAM crt;
static mbedtls_pk_context       TLS_PSRAM key;
static bool c1_ready;                       // the above are set up (the first job does it)
static bool conf_live;                      // conf, crt and key hold the engine's certificate

// The client (webget.c): its own settings, and the root certificates it trusts
static mbedtls_ssl_config       TLS_PSRAM cconf;
static mbedtls_x509_crt         TLS_PSRAM cacert;
static bool cconf_live, ca_loaded;          // (core 1's)
static int ca_count;
static volatile bool client_on;             // core 0: the client's session may run
static char TLS_PSRAM client_host[128];     // the name the certificate has to have
static volatile int client_today;           // days since 1970 (core 0 reads the clock; core 1 compares)
static volatile bool client_clock_set;
// What the checks found: the flags (MBEDTLS_X509_BADCERT_...), and about the certificates
static volatile uint32_t client_flags;
static char TLS_PSRAM client_subject[100], client_issuer[100], client_to[24];
#ifdef MBEDTLS_MEMORY_BUFFER_ALLOC_C
static uint8_t TLS_PSRAM heap[HEAP_BYTES];
#endif
static uint8_t TLS_PSRAM io_buf[2048];      // core 1's copy of a piece of plain text

static volatile bool engine_on;             // core 0: connections may be served
static bool (*volatile worker_has_work)(void);  // another user of core 1 (sshd.c)
static void (*volatile worker_step)(void);
static void (*idle_hook)(void);
void tls_set_idle_hook(void (*fn)(void)) { idle_hook = fn; }

// Core 1's stack, lent while there is work: core 0 allocates and frees it
static uint8_t *volatile c1_stack;
static volatile bool c1_allowed;            // core 0: core 1 may use the stack
static volatile bool c1_inside;             // core 1: it is using it

// ---------------------------------------------------------------------------
// Jobs: core 0 hands core 1 a function and waits for it
// ---------------------------------------------------------------------------

enum { JOB_IDLE, JOB_PENDING, JOB_DONE };
static volatile int job_state = JOB_IDLE;
static int (*job_fn)(void);
static volatile int job_ret;

// The job's inputs and outputs (static: a job core 0 gave up waiting for may still run)
typedef struct {
    // in
    bool     have_key;
    uint8_t  key[32];
    char    *pem;                           // a certificate file (NUL-terminated), or NULL
    size_t   pem_len;
    char    *key_pem;                       // 'cert install': the key file
    size_t   key_pem_len;
    uint8_t  ip[4];
    bool     have_ip;
    int      today;                         // days since 1970-01-01 (local date)
    bool     clock_set;
    bool     force_new;                     // 'cert new': a new key and certificate
    // out
    bool     key_made;                      // 'key' holds a new key to store
    bool     cert_made;                     // 'out' holds a new certificate to store
    char    *out;                           // PEM written by core 1
    size_t   out_len;
    char     msg[200];
    // what the certificate says
    bool     cert_ok, self_signed, names_address, mine;     // mine: one shred OS made itself
    int      days_left;
    char     subject[96], issuer[96], names[160], from[24], to[24], fingerprint[96];
} job_t;
static job_t TLS_PSRAM J;
static char TLS_PSRAM pem_buf[PEM_MAX + 1], TLS_PSRAM key_pem_buf[PEM_MAX + 1], TLS_PSRAM out_buf[PEM_MAX];

static bool stack_lend(void) {
    if (c1_stack) return true;
    uint8_t *s = malloc(STACK_BYTES);
    if (!s) return false;
    c1_stack = s;
    __atomic_store_n(&c1_allowed, true, __ATOMIC_SEQ_CST);
    return true;
}

static void stack_take_back(void) {
    if (!c1_stack || engine_on || client_on || worker_step || job_state == JOB_PENDING) return;
    __atomic_store_n(&c1_allowed, false, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&c1_inside, __ATOMIC_SEQ_CST)) tight_loop_contents();
    free(c1_stack);
    c1_stack = NULL;
}

// Run fn on core 1 and wait. Returns its result, or -1 if core 1 never got to it.
static int run_on_core1(int (*fn)(void)) {
    if (!stack_lend()) { snprintf(J.msg, sizeof J.msg, "not enough memory for core 1's stack"); return -1; }
    if (job_state == JOB_PENDING) { snprintf(J.msg, sizeof J.msg, "core 1 is still busy with the last job"); return -1; }
    J.msg[0] = '\0';
    job_fn = fn;
    BARRIER();
    __atomic_store_n(&job_state, JOB_PENDING, __ATOMIC_SEQ_CST);
    absolute_time_t limit = make_timeout_time_ms(JOB_WAIT_MS);
    while (__atomic_load_n(&job_state, __ATOMIC_SEQ_CST) != JOB_DONE) {
        if (time_reached(limit)) { snprintf(J.msg, sizeof J.msg, "core 1 didn't answer"); return -1; }
        if (idle_hook) idle_hook();
        else sleep_ms(1);
    }
    BARRIER();
    int r = job_ret;
    __atomic_store_n(&job_state, JOB_IDLE, __ATOMIC_SEQ_CST);
    stack_take_back();
    return r;
}

// ---------------------------------------------------------------------------
// Dates (the RTC keeps local time; certificates use UTC, so a new certificate
// starts a day early and can't look "not yet valid")
// ---------------------------------------------------------------------------

static int days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(int z, int *y, int *m, int *d) {
    z += 719468;
    int era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : -9);
    *y = yoe + era * 400 + (*m <= 2);
}

static void today(int *days, bool *set) {
    rtc_datetime_t t;
    *set = rtc_present() && !rtc_lost_power() && rtc_get(&t) && t.year >= 2024;
    *days = *set ? days_from_civil(t.year, t.month, t.day) : days_from_civil(2026, 1, 1);
}

// ---------------------------------------------------------------------------
// Core 1: Mbed TLS
// ---------------------------------------------------------------------------

static void say_err(const char *what, int ret) {
    char e[100];
    mbedtls_strerror(ret, e, sizeof e);
    snprintf(J.msg, sizeof J.msg, "%s: %s (-0x%04X)", what, e, (unsigned)-ret);
}

static int c1_setup(void) {
    if (c1_ready) return 0;
#ifdef MBEDTLS_MEMORY_BUFFER_ALLOC_C
    mbedtls_memory_buffer_alloc_init(heap, sizeof heap);
#endif
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    static const char pers[] = "shred OS TLS";
    int r = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, (const uint8_t *)pers, sizeof pers - 1);
    if (r) { say_err("random numbers", r); return r; }
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_init(&key);
    // The client's roots too: they're in PSRAM, which isn't cleared at start-up,
    // so until this they hold whatever the chip powered up with, and the first
    // HTTPS fetch (job_ca_reset) freed that as if it were a list of certificates
    mbedtls_x509_crt_init(&cacert);
    c1_ready = true;
    return 0;
}

// The key from its 32 bytes (the public half is worked out from it)
static int load_key(mbedtls_pk_context *pk, const uint8_t d[32]) {
    mbedtls_pk_free(pk);
    mbedtls_pk_init(pk);
    int r = mbedtls_pk_setup(pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (!r) r = mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*pk), d, 32);
    if (!r) r = mbedtls_ecp_keypair_calc_public(mbedtls_pk_ec(*pk), mbedtls_ctr_drbg_random, &drbg);
    if (r) say_err("reading the key", r);
    return r;
}

static int make_key(mbedtls_pk_context *pk, uint8_t d[32]) {
    mbedtls_pk_free(pk);
    mbedtls_pk_init(pk);
    size_t n = 0;
    int r = mbedtls_pk_setup(pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (!r) r = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*pk), mbedtls_ctr_drbg_random, &drbg);
    if (!r) r = mbedtls_ecp_write_key_ext(mbedtls_pk_ec(*pk), &n, d, 32);
    if (!r && n != 32) r = MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    if (r) say_err("making a key", r);
    return r;
}

// The names a certificate or request carries: DNS "shred" and the board's IP
static void san_list(mbedtls_x509_san_list *l, int *n) {
    static mbedtls_x509_san_list items[2];
    static uint8_t ip[4];
    memset(items, 0, sizeof items);
    items[0].node.type = MBEDTLS_X509_SAN_DNS_NAME;
    items[0].node.san.unstructured_name.p = (unsigned char *)TLS_HOST_NAME;
    items[0].node.san.unstructured_name.len = sizeof TLS_HOST_NAME - 1;
    *n = 1;
    if (J.have_ip) {
        memcpy(ip, J.ip, 4);
        items[0].next = &items[1];
        items[1].node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
        items[1].node.san.unstructured_name.p = ip;
        items[1].node.san.unstructured_name.len = 4;
        *n = 2;
    }
    *l = items[0];
}

#define SUBJECT_SELF    "CN=" TLS_HOST_NAME ",O=shred OS,OU=self-signed"

static int make_cert(mbedtls_pk_context *pk) {
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, pk);
    mbedtls_x509write_crt_set_issuer_key(&w, pk);
    uint8_t serial[16];
    int r = mbedtls_ctr_drbg_random(&drbg, serial, sizeof serial);
    serial[0] = (serial[0] & 0x7F) | 0x10;  // positive, and no leading zero
    char from[16], to[16];
    int y, m, d;
    civil_from_days(J.today - 1, &y, &m, &d);
    snprintf(from, sizeof from, "%04d%02d%02d000000", y, m, d);
    civil_from_days(J.today - 1 + TLS_CERT_DAYS, &y, &m, &d);
    snprintf(to, sizeof to, "%04d%02d%02d000000", y, m, d);
    mbedtls_x509_san_list first;
    int n;
    san_list(&first, &n);
    static const char server_auth[] = MBEDTLS_OID_SERVER_AUTH;
    mbedtls_asn1_sequence eku = { .buf = { .tag = MBEDTLS_ASN1_OID, .len = sizeof server_auth - 1,
                                           .p = (unsigned char *)server_auth }, .next = NULL };
    if (!r) r = mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof serial);
    if (!r) r = mbedtls_x509write_crt_set_validity(&w, from, to);
    if (!r) r = mbedtls_x509write_crt_set_subject_name(&w, SUBJECT_SELF);
    if (!r) r = mbedtls_x509write_crt_set_issuer_name(&w, SUBJECT_SELF);
    if (!r) r = mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1);
    if (!r) r = mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_DIGITAL_SIGNATURE);
    if (!r) r = mbedtls_x509write_crt_set_ext_key_usage(&w, &eku);
    if (!r) r = mbedtls_x509write_crt_set_subject_alternative_name(&w, &first);
    if (!r) r = mbedtls_x509write_crt_pem(&w, (unsigned char *)J.out, PEM_MAX, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_x509write_crt_free(&w);
    if (r) { say_err("making the certificate", r); return r; }
    J.out_len = strlen(J.out);
    J.cert_made = true;
    return 0;
}

static int make_csr(mbedtls_pk_context *pk) {
    mbedtls_x509write_csr w;
    mbedtls_x509write_csr_init(&w);
    mbedtls_x509write_csr_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_csr_set_key(&w, pk);
    mbedtls_x509_san_list first;
    int n;
    san_list(&first, &n);
    int r = mbedtls_x509write_csr_set_subject_name(&w, "CN=" TLS_HOST_NAME ",O=shred OS");
    if (!r) r = mbedtls_x509write_csr_set_key_usage(&w, MBEDTLS_X509_KU_DIGITAL_SIGNATURE);
    if (!r) r = mbedtls_x509write_csr_set_subject_alternative_name(&w, &first);
    if (!r) r = mbedtls_x509write_csr_pem(&w, (unsigned char *)J.out, PEM_MAX, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_x509write_csr_free(&w);
    if (r) { say_err("making the request", r); return r; }
    J.out_len = strlen(J.out);
    return 0;
}

static int x509_days(const mbedtls_x509_time *t) { return days_from_civil(t->year, t->mon, t->day); }

// Fill J's description of a parsed certificate (the first in the chain)
static void describe(const mbedtls_x509_crt *c) {
    mbedtls_x509_dn_gets(J.subject, sizeof J.subject, &c->subject);
    mbedtls_x509_dn_gets(J.issuer, sizeof J.issuer, &c->issuer);
    J.self_signed = c->issuer_raw.len == c->subject_raw.len &&
                    memcmp(c->issuer_raw.p, c->subject_raw.p, c->issuer_raw.len) == 0;
    J.mine = J.self_signed && strstr(J.subject, "OU=self-signed") && strstr(J.subject, "O=shred OS");
    snprintf(J.from, sizeof J.from, "%04d-%02d-%02d", c->valid_from.year, c->valid_from.mon, c->valid_from.day);
    snprintf(J.to, sizeof J.to, "%04d-%02d-%02d", c->valid_to.year, c->valid_to.mon, c->valid_to.day);
    J.days_left = x509_days(&c->valid_to) - J.today;
    J.names[0] = '\0';
    J.names_address = false;
    size_t o = 0;
    for (const mbedtls_x509_sequence *s = &c->subject_alt_names; s && s->buf.p; s = s->next) {
        mbedtls_x509_subject_alternative_name san;
        if (mbedtls_x509_parse_subject_alt_name(&s->buf, &san) != 0) continue;
        const mbedtls_x509_buf *b = &san.san.unstructured_name;
        if (san.type == MBEDTLS_X509_SAN_DNS_NAME)
            o += (size_t)snprintf(J.names + o, sizeof J.names - o, "%s%.*s", o ? ", " : "", (int)b->len, b->p);
        else if (san.type == MBEDTLS_X509_SAN_IP_ADDRESS && b->len == 4) {
            o += (size_t)snprintf(J.names + o, sizeof J.names - o, "%s%u.%u.%u.%u", o ? ", " : "", b->p[0], b->p[1], b->p[2], b->p[3]);
            if (J.have_ip && memcmp(b->p, J.ip, 4) == 0) J.names_address = true;
        }
        mbedtls_x509_free_subject_alt_name(&san);
        if (o >= sizeof J.names) { o = sizeof J.names - 1; break; }
    }
    if (!o) snprintf(J.names, sizeof J.names, "(none: browsers will refuse it)");
    uint8_t h[32];
    mbedtls_sha256(c->raw.p, c->raw.len, h, 0);
    for (int i = 0; i < 32; i++) snprintf(J.fingerprint + i * 3, sizeof J.fingerprint - (size_t)i * 3, "%02X%s", h[i], i < 31 ? ":" : "");
}

// Read J.pem into crt; check it belongs to 'key'. 0, or an error with J.msg set.
static int parse_cert(mbedtls_x509_crt *c, mbedtls_pk_context *pk) {
    mbedtls_x509_crt_free(c);
    mbedtls_x509_crt_init(c);
    int r = mbedtls_x509_crt_parse(c, (const unsigned char *)J.pem, J.pem_len + 1);
    if (r) { say_err("reading " TLS_CERT_FILE, r); return r; }
    describe(c);
    if (!mbedtls_pk_can_do(&c->pk, MBEDTLS_PK_ECDSA)) {
        snprintf(J.msg, sizeof J.msg, "the certificate isn't for an EC (P-256) key");
        return MBEDTLS_ERR_PK_TYPE_MISMATCH;
    }
    r = mbedtls_pk_check_pair(&c->pk, pk, mbedtls_ctr_drbg_random, &drbg);
    if (r) snprintf(J.msg, sizeof J.msg, "the certificate doesn't belong to the board's key");
    return r;
}

static void sessions_drop(void);
static void print_fingerprint(void);

// The engine's configuration, from crt and key
static int conf_build(void) {
    static const int suites[] = {
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
        0 };
    static const uint16_t groups[] = {
        MBEDTLS_SSL_IANA_TLS_GROUP_X25519, MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1,
        MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1, MBEDTLS_SSL_IANA_TLS_GROUP_NONE };
    if (conf_live) {
        mbedtls_ssl_config_free(&conf);
        mbedtls_ssl_cache_free(&cache);
        conf_live = false;
    }
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_cache_init(&cache);
    int r = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (r) { say_err("TLS set-up", r); return r; }
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_ssl_conf_min_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_ciphersuites(&conf, suites);
    mbedtls_ssl_conf_groups(&conf, groups);
    mbedtls_ssl_conf_session_cache(&conf, &cache, mbedtls_ssl_cache_get, mbedtls_ssl_cache_set);
    r = mbedtls_ssl_conf_own_cert(&conf, &crt, &key);
    if (r) { say_err("TLS set-up", r); return r; }
    conf_live = true;
    return 0;
}

// Job: get the key and certificate ready, making what is missing, and start
// serving with them. J.key / J.pem in; J.key_made, J.cert_made out.
static int job_start(void) {
    int r = c1_setup();
    if (r) return r;
    sessions_drop();
    J.key_made = J.cert_made = J.cert_ok = false;
    J.msg[0] = '\0';
    if (!J.have_key || J.force_new) {
        if ((r = make_key(&key, J.key))) return r;
        J.key_made = true;
    } else if ((r = load_key(&key, J.key))) {
        return r;
    }
    bool need_cert = J.key_made || !J.pem;
    if (!need_cert) {
        r = parse_cert(&crt, &key);
        if (r && J.mine) need_cert = true;          // our own, but for another key: make it again
        else if (r) return r;                        // someone's installed certificate: leave it alone
        else if (J.mine && J.have_ip && !J.names_address) {
            snprintf(J.msg, sizeof J.msg, "the board's address has changed: making a new self-signed certificate");
            need_cert = true;
        } else if (J.mine && J.days_left < 30) {
            snprintf(J.msg, sizeof J.msg, "the self-signed certificate %s: making a new one", J.days_left < 0 ? "has expired" : "expires soon");
            need_cert = true;
        }
    }
    if (need_cert) {
        if ((r = make_cert(&key))) return r;
        J.pem = J.out;
        J.pem_len = J.out_len;
        if ((r = parse_cert(&crt, &key))) return r;
    }
    if ((r = conf_build())) return r;
    J.cert_ok = true;
    return 0;
}

// Job: describe J.pem against J.key (for 'cert' and 'security report')
static int job_describe(void) {
    int r = c1_setup();
    if (r) return r;
    J.cert_ok = false;
    mbedtls_pk_context pk;
    mbedtls_x509_crt c;
    mbedtls_pk_init(&pk);
    mbedtls_x509_crt_init(&c);
    r = load_key(&pk, J.key);
    if (!r) r = parse_cert(&c, &pk);
    J.cert_ok = r == 0;
    mbedtls_x509_crt_free(&c);
    mbedtls_pk_free(&pk);
    return r;
}

// Job: 'cert install' - J.key_pem (and J.pem) in, J.key out
static int job_install(void) {
    int r = c1_setup();
    if (r) return r;
    mbedtls_pk_context pk;
    mbedtls_x509_crt c;
    mbedtls_pk_init(&pk);
    mbedtls_x509_crt_init(&c);
    r = mbedtls_pk_parse_key(&pk, (const unsigned char *)J.key_pem, J.key_pem_len + 1, NULL, 0, mbedtls_ctr_drbg_random, &drbg);
    if (r == MBEDTLS_ERR_PK_UNKNOWN_PK_ALG || r == MBEDTLS_ERR_PK_TYPE_MISMATCH)
        snprintf(J.msg, sizeof J.msg, "the key must be EC P-256 (RSA keys aren't supported):\n  openssl ecparam -genkey -name prime256v1");
    else if (r == MBEDTLS_ERR_PK_PASSWORD_REQUIRED || r == MBEDTLS_ERR_PEM_PASSWORD_REQUIRED ||
             r == MBEDTLS_ERR_PEM_FEATURE_UNAVAILABLE || r == MBEDTLS_ERR_PK_PASSWORD_MISMATCH)
        snprintf(J.msg, sizeof J.msg, "the key file is protected by a passphrase; save it without one:\n  openssl ec -in KEY -out BOARD.KEY");
    else if (r) say_err("reading " TLS_KEY_FILE " (an unencrypted PEM key)", r);
    else if (!mbedtls_pk_can_do(&pk, MBEDTLS_PK_ECKEY) || mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(pk)) != MBEDTLS_ECP_DP_SECP256R1) {
        snprintf(J.msg, sizeof J.msg, "the key must be EC P-256 (openssl ecparam -name prime256v1)");
        r = MBEDTLS_ERR_PK_TYPE_MISMATCH;
    } else {
        size_t n = 0;
        r = mbedtls_ecp_write_key_ext(mbedtls_pk_ec(pk), &n, J.key, 32);
        if (r || n != 32) { say_err("reading the key", r ? r : MBEDTLS_ERR_ECP_BAD_INPUT_DATA); r = r ? r : -1; }
    }
    if (!r) r = parse_cert(&c, &pk);
    J.cert_ok = r == 0;
    mbedtls_x509_crt_free(&c);
    mbedtls_pk_free(&pk);
    return r;
}

// Job: 'cert csr' - J.key in, J.out out
static int job_csr(void) {
    int r = c1_setup();
    if (r) return r;
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    r = load_key(&pk, J.key);
    if (!r) r = make_csr(&pk);
    mbedtls_pk_free(&pk);
    return r;
}

static int job_stop(void) {
    sessions_drop();
    if (conf_live) {
        mbedtls_ssl_config_free(&conf);
        mbedtls_ssl_cache_free(&cache);
        conf_live = false;
    }
    mbedtls_x509_crt_free(&crt);
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_free(&key);
    mbedtls_pk_init(&key);
    return 0;
}

// ---------------------------------------------------------------------------
// Core 1: the client's settings and roots
// ---------------------------------------------------------------------------

// Each certificate of the server's chain, from the top down: the dates (Mbed
// TLS has no clock here, so they're checked against the board's), and what
// to say about it if it isn't trusted
static int client_verify_cb(void *unused, mbedtls_x509_crt *c, int depth, uint32_t *flags) {
    (void)unused;
    if (client_clock_set) {
        int today_d = client_today;
        if (today_d > x509_days(&c->valid_to)) *flags |= MBEDTLS_X509_BADCERT_EXPIRED;
        if (today_d < x509_days(&c->valid_from)) *flags |= MBEDTLS_X509_BADCERT_FUTURE;
    }
    if (!client_issuer[0] || depth > 0) mbedtls_x509_dn_gets(client_issuer, sizeof client_issuer, &c->issuer);
    if (depth == 0) {
        mbedtls_x509_dn_gets(client_subject, sizeof client_subject, &c->subject);
        snprintf(client_to, sizeof client_to, "%04d-%02d-%02d", c->valid_to.year, c->valid_to.mon, c->valid_to.day);
    }
    client_flags |= *flags;
    return 0;
}

static int job_ca_reset(void) {
    int r = c1_setup();
    if (r) return r;
    mbedtls_x509_crt_free(&cacert);
    mbedtls_x509_crt_init(&cacert);
    ca_count = 0;
    ca_loaded = false;
    return 0;
}

static int job_ca_add(void) {                       // J.pem: one certificate
    int r = c1_setup();
    if (r) return r;
    r = mbedtls_x509_crt_parse(&cacert, (const uint8_t *)J.pem, J.pem_len + 1);
    if (r == 0) ca_count++;
    return r;
}

static int job_client_conf(void) {
    static const int suites[] = {
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,     // (ChaCha20 first: no AES hardware here)
        MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA384,
        0 };
    static const uint16_t groups[] = {
        MBEDTLS_SSL_IANA_TLS_GROUP_X25519, MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1,
        MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1, MBEDTLS_SSL_IANA_TLS_GROUP_NONE };
    int r = c1_setup();
    if (r) return r;
    if (cconf_live) { mbedtls_ssl_config_free(&cconf); cconf_live = false; }
    mbedtls_ssl_config_init(&cconf);
    r = mbedtls_ssl_config_defaults(&cconf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (r) { say_err("TLS client set-up", r); return r; }
    mbedtls_ssl_conf_rng(&cconf, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_ssl_conf_min_tls_version(&cconf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&cconf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_ciphersuites(&cconf, suites);
    mbedtls_ssl_conf_groups(&cconf, groups);
    mbedtls_ssl_conf_authmode(&cconf, MBEDTLS_SSL_VERIFY_OPTIONAL);    // (finished either way: webget.c decides)
    mbedtls_ssl_conf_ca_chain(&cconf, &cacert, NULL);
    mbedtls_ssl_conf_verify(&cconf, client_verify_cb, NULL);
    cconf_live = true;
    return 0;
}

// ---------------------------------------------------------------------------
// Core 1: the connections
// ---------------------------------------------------------------------------

static int bio_send(void *ctx, const unsigned char *d, size_t n) {
    sess_t *s = ctx;
    uint32_t took = ring_put(&s->c_out, d, (uint32_t)n);
    return took ? (int)took : MBEDTLS_ERR_SSL_WANT_WRITE;
}

static int bio_recv(void *ctx, unsigned char *d, size_t n) {
    sess_t *s = ctx;
    uint32_t got = ring_get(&s->c_in, d, (uint32_t)n);
    return got ? (int)got : MBEDTLS_ERR_SSL_WANT_READ;
}

static void sess_free(sess_t *s) {
    s->pending = false;
    if (s->live) {
        mbedtls_ssl_free(&s->ssl);
        s->live = false;
    }
}

static void sessions_drop(void) {                   // (the web server's)
    for (int i = 0; i < TLS_SESSIONS; i++) {
        sess_free(&sess[i]);
        sess[i].state = TLS_IDLE;
    }
}

static void fail(sess_t *s, int ret) {
    s->err = ret;
    s->state = TLS_FAILED;
    sess_free(s);
}

static void sess_step(sess_t *s, mbedtls_ssl_config *cf, absolute_time_t slice) {
    uint32_t g = s->gen;
    BARRIER();
    if (s->ready_gen != g) {                // a new connection (or the old one dropped)
        sess_free(s);
        s->c_in.head = s->c_in.tail = 0;
        s->c_out.head = s->c_out.tail = 0;
        s->p_in.head = s->p_in.tail = 0;
        s->p_out.head = s->p_out.tail = 0;
        s->err = 0;
        s->info[0] = '\0';
        s->state = TLS_IDLE;
        if (s->want != WANT_IDLE && cf) {
            mbedtls_ssl_init(&s->ssl);
            int r = mbedtls_ssl_setup(&s->ssl, cf);
            if (!r && s == &sess[TLS_CLIENT]) {     // the client: the name to ask for (SNI) and to check
                client_flags = 0;
                client_subject[0] = client_issuer[0] = client_to[0] = '\0';
                r = mbedtls_ssl_set_hostname(&s->ssl, client_host);
            }
            if (r) { mbedtls_ssl_free(&s->ssl); s->err = r; s->state = TLS_FAILED; }
            else {
                mbedtls_ssl_set_bio(&s->ssl, s, bio_send, bio_recv, NULL);
                s->live = true;
                s->state = TLS_HANDSHAKE;
                s->step_due = s == &sess[TLS_CLIENT];
            }
        }
        BARRIER();
        s->ready_gen = g;
        return;
    }
    if (!s->live) return;

    if (s->state == TLS_HANDSHAKE) {
        if (s->want == WANT_CLOSE) { s->state = TLS_CLOSED; sess_free(s); return; }
        if (ring_free(&s->c_out) < FLIGHT_ROOM) return;     // our messages must fit in one go
        int r = mbedtls_ssl_handshake(&s->ssl);
        s->step_due = r == MBEDTLS_ERR_SSL_WANT_WRITE;      // (WANT_READ: when something arrives)
        if (r == 0) {
            snprintf(s->info, sizeof s->info, "%s, %s", mbedtls_ssl_get_version(&s->ssl), mbedtls_ssl_get_ciphersuite(&s->ssl));
            if (s == &sess[TLS_CLIENT]) client_flags |= mbedtls_ssl_get_verify_result(&s->ssl);
            BARRIER();
            s->state = TLS_OPEN;
        } else if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            fail(s, r);
        }
        return;
    }

    if (s->state != TLS_OPEN) return;
    // In: decrypt what has arrived
    while (ring_free(&s->p_in) > 0 && !time_reached(slice)) {
        uint32_t room = ring_free(&s->p_in);
        if (room > sizeof io_buf) room = sizeof io_buf;
        int r = mbedtls_ssl_read(&s->ssl, io_buf, room);
        if (r > 0) { ring_put(&s->p_in, io_buf, (uint32_t)r); continue; }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) break;
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { s->state = TLS_CLOSED; sess_free(s); return; }
        fail(s, r);
        return;
    }
    // A record is decrypted whole, but handed on only as p_in has room: if
    // some of it is still inside Mbed TLS, come back for it as soon as core 0
    // makes room, even if nothing more arrives (the end of an upload)
    s->pending = mbedtls_ssl_get_bytes_avail(&s->ssl) > 0 || mbedtls_ssl_check_pending(&s->ssl);
    // Out: encrypt what the server has written, a record at a time
    while (ring_used(&s->p_out) > 0 && ring_free(&s->c_out) >= RECORD_ROOM && !time_reached(slice)) {
        uint32_t n = ring_peek(&s->p_out, io_buf, sizeof io_buf);
        int r = mbedtls_ssl_write(&s->ssl, io_buf, n);
        if (r > 0) { ring_skip(&s->p_out, (uint32_t)r); continue; }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) break;
        fail(s, r);
        return;
    }
    if (s->want == WANT_CLOSE && ring_used(&s->p_out) == 0 && ring_free(&s->c_out) >= 64) {
        mbedtls_ssl_close_notify(&s->ssl);
        s->state = TLS_CLOSED;
        sess_free(s);
    }
}

// Runs on core 1's borrowed stack
static void c1_body(void *unused) {
    (void)unused;
    if (__atomic_load_n(&job_state, __ATOMIC_SEQ_CST) == JOB_PENDING) {
        BARRIER();
        job_ret = job_fn();
        BARRIER();
        __atomic_store_n(&job_state, JOB_DONE, __ATOMIC_SEQ_CST);
    }
    void (*step)(void) = worker_step;
    bool (*has)(void) = worker_has_work;
    if (step && has && has()) step();
    absolute_time_t slice = make_timeout_time_us(SLICE_US);
    if (engine_on && conf_live) for (int i = 0; i < TLS_SESSIONS; i++) sess_step(&sess[i], &conf, slice);
    if (client_on && cconf_live) sess_step(&sess[TLS_CLIENT], &cconf, slice);
}

static bool c1_has_work(void) {
    if (__atomic_load_n(&job_state, __ATOMIC_SEQ_CST) == JOB_PENDING) return true;
    bool (*has)(void) = worker_has_work;
    if (has && worker_step && has()) return true;
    for (int i = 0; i < ALL_SESSIONS; i++) {
        if (i < TLS_SESSIONS ? !engine_on : !client_on) continue;
        sess_t *s = &sess[i];
        if (s->ready_gen != s->gen) return true;
        if (s->state == TLS_HANDSHAKE || s->state == TLS_OPEN) {
            if (ring_used(&s->c_in) || ring_used(&s->p_out) || s->want == WANT_CLOSE) return true;
            if (s->state == TLS_HANDSHAKE && s->step_due && ring_free(&s->c_out) >= FLIGHT_ROOM) return true;
            if (s->pending && ring_free(&s->p_in) > 0) return true;     // the rest of a record, now there's room
        }
    }
    return false;
}

// ---- Other users of core 1 (sshd.c) ----

void tls_core1_worker(bool (*has_work)(void), void (*step)(void)) {
    if (has_work && step) {
        if (!stack_lend()) return;
        worker_has_work = has_work;
        BARRIER();
        worker_step = step;
        return;
    }
    worker_step = NULL;
    worker_has_work = NULL;
    BARRIER();
    while (__atomic_load_n(&c1_inside, __ATOMIC_SEQ_CST)) {     // let it finish a step it may be in
        if (idle_hook) idle_hook();
        else tight_loop_contents();
    }
    stack_take_back();
}

int tls_core1_job(int (*fn)(void)) { return run_on_core1(fn); }
const char *tls_job_error(void)    { return J.msg; }
int tls_core1_setup(void)          { return c1_setup(); }
int tls_random(void *unused, unsigned char *out, size_t len) { (void)unused; return mbedtls_ctr_drbg_random(&drbg, out, len); }

void tls_core1_service(void) {
    if (!c1_has_work()) return;
    __atomic_store_n(&c1_inside, true, __ATOMIC_SEQ_CST);
    uint8_t *stack = c1_stack;
    if (__atomic_load_n(&c1_allowed, __ATOMIC_SEQ_CST) && stack) {
#ifdef SHRED_HOST
        c1_body(NULL);
#else
        app_call_on_stack(c1_body, NULL, stack + STACK_BYTES, stack);
#endif
    }
    __atomic_store_n(&c1_inside, false, __ATOMIC_SEQ_CST);
}

// ---------------------------------------------------------------------------
// Core 0: the connections
// ---------------------------------------------------------------------------

static void make_rings(void) {
    if (rings_made) return;
    for (int i = 0; i < ALL_SESSIONS; i++) {
        sess_t *s = &sess[i];
        uint8_t *m = ring_mem[i];
        s->c_in  = (ring_t){ m, C_IN_BYTES, 0, 0 };    m += C_IN_BYTES;
        s->c_out = (ring_t){ m, C_OUT_BYTES, 0, 0 };   m += C_OUT_BYTES;
        s->p_in  = (ring_t){ m, P_IN_BYTES, 0, 0 };    m += P_IN_BYTES;
        s->p_out = (ring_t){ m, P_OUT_BYTES, 0, 0 };
        s->gen = s->ready_gen = 0;
        s->want = WANT_IDLE;
        s->state = TLS_IDLE;
        s->live = false;
        s->pending = false;
    }
    rings_made = true;
}

static bool on_for(int s) { return s >= 0 && s < ALL_SESSIONS && (s < TLS_SESSIONS ? engine_on : client_on); }
static bool ours(int s) { return on_for(s) && sess[s].ready_gen == sess[s].gen; }

void tls_open(int s)  { if (!on_for(s)) return; sess[s].want = WANT_RUN; BARRIER(); sess[s].gen++; }
void tls_abort(int s) { if (s < 0 || s >= ALL_SESSIONS || !rings_made) return; sess[s].want = WANT_IDLE; BARRIER(); sess[s].gen++; }
void tls_close(int s) { if (s >= 0 && s < ALL_SESSIONS) sess[s].want = WANT_CLOSE; }

int tls_state(int s) {
    if (!on_for(s)) return TLS_FAILED;
    if (sess[s].ready_gen != sess[s].gen) return TLS_HANDSHAKE;     // core 1 hasn't set it up yet
    BARRIER();
    return sess[s].state;
}

#define SEND_ONE    1460                    // a full packet's data (Ethernet, TCP)
#define SEND_PAIR   (2 * SEND_ONE)
static uint8_t TLS_PSRAM gather[SEND_PAIR];

void tls_pump(int s, int sock) {
    if (!ours(s)) return;
    sess_t *x = &sess[s];
    for (int k = 0; k < 2; k++) {                   // in: from the socket to core 1
        size_t avail = w5500_tcp_available(sock);
        uint32_t room;
        uint8_t *p = ring_write_span(&x->c_in, &room);
        if (!avail || !room) break;
        size_t got = w5500_tcp_recv(sock, p, avail < room ? avail : room);
        if (!got) break;
        ring_wrote(&x->c_in, (uint32_t)got);
    }
    // Out: from core 1 to the socket, two full packets a send when there's
    // that much. The chip has one send out at a time, finished when the PC
    // acknowledges it, and a PC acknowledges a lone packet only after 40-200
    // ms; a record (just over 2 KB) sent as it came often ended in one.
    uint32_t avail = ring_used(&x->c_out);
    if (avail && !w5500_tcp_sending(sock)) {
        uint32_t most = w5500_tx_size(sock);
        if (most > SEND_PAIR) most = SEND_PAIR;
        bool more = ring_used(&x->p_out) > 0;       // core 1 is still encrypting more
        if (avail > SEND_ONE || !more || avail >= most) {
            uint32_t want = avail < most ? avail : most, n1;
            uint8_t *p = ring_read_span(&x->c_out, &n1);
            if (n1 >= want) {
                size_t took = w5500_tcp_send(sock, p, want);
                if (took) ring_skip(&x->c_out, (uint32_t)took);
            } else {                                // across the ring's end: gathered first
                memcpy(gather, p, n1);
                memcpy(gather + n1, x->c_out.buf, want - n1);
                size_t took = w5500_tcp_send(sock, gather, want);
                if (took) ring_skip(&x->c_out, (uint32_t)took);
            }
        }
    }
}

size_t tls_available(int s)                         { return ours(s) ? ring_used(&sess[s].p_in) : 0; }
size_t tls_read(int s, uint8_t *d, size_t max)      { return ours(s) ? ring_get(&sess[s].p_in, d, (uint32_t)max) : 0; }
size_t tls_write(int s, const uint8_t *d, size_t n) { return ours(s) && sess[s].state == TLS_OPEN ? ring_put(&sess[s].p_out, d, (uint32_t)n) : 0; }
bool   tls_flushed(int s)    { return !ours(s) || (ring_used(&sess[s].p_out) == 0 && ring_used(&sess[s].c_out) == 0); }
// Zero what was written (it's all been taken), so a secret in it (an API key
// in a request's header) doesn't stay in PSRAM. Core 0, the writer.
void   tls_scrub_sent(int s) {
    if (!ours(s) || ring_used(&sess[s].p_out) != 0 || !sess[s].p_out.buf) return;
    memset(sess[s].p_out.buf, 0, sess[s].p_out.size);
}
bool   tls_in_pending(int s) { return ours(s) && (ring_used(&sess[s].c_in) > 0 || ring_used(&sess[s].p_in) > 0 || sess[s].pending); }
const char *tls_info(int s)  { return ours(s) && sess[s].state == TLS_OPEN ? sess[s].info : ""; }

const char *tls_error(int s) {
    static char e[100];
    if (s < 0 || s >= ALL_SESSIONS) return "";
    int r = sess[s].err;
    if (s == TLS_CLIENT) {                          // (the other side is a server here)
        if (r == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) return "the server ended the handshake";
        if (r == MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE) return "no encryption in common with the server";
        if (r == MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION) return "the server only speaks TLS 1.3 or an old TLS (1.2 is what's here)";
        if (r == MBEDTLS_ERR_SSL_ALLOC_FAILED || r == MBEDTLS_ERR_X509_ALLOC_FAILED) return "out of memory for TLS";
        if (r == MBEDTLS_ERR_SSL_INVALID_RECORD || r == MBEDTLS_ERR_SSL_DECODE_ERROR) return "the server's reply isn't TLS";
        snprintf(e, sizeof e, "TLS error -0x%04X", (unsigned)-r);
        return e;
    }
    if (r == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) return "the browser ended the handshake (it doesn't trust the certificate yet?)";
    if (r == MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE) return "no encryption in common with the browser";
    if (r == MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION) return "the browser wants an older TLS than 1.2";
    if (r == MBEDTLS_ERR_SSL_INVALID_RECORD || r == MBEDTLS_ERR_SSL_DECODE_ERROR) return "not TLS (plain HTTP sent to the HTTPS port?)";
    snprintf(e, sizeof e, "error -0x%04X", (unsigned)-r);
    return e;
}

bool tls_running(void) { return engine_on; }

// ---------------------------------------------------------------------------
// Core 0: the client (webget.c)
// ---------------------------------------------------------------------------

static char TLS_PSRAM ca_buf[12288];        // the roots file, read a piece at a time
static WORD ca_date, ca_time;               // the file's when it was read (read again if it changes)
static FSIZE_t ca_size;

// The roots in TLS_CA_FILE, a certificate at a time (each its own job, so no big buffer)
static void load_roots(void) {
    static FILINFO fi;
    bool have = fs_mounted() && f_stat(TLS_CA_FILE, &fi) == FR_OK;
    if (ca_loaded && have && fi.fdate == ca_date && fi.ftime == ca_time && fi.fsize == ca_size) return;
    if (ca_loaded && !have && ca_count == 0) return;
    J.msg[0] = '\0';
    run_on_core1(job_ca_reset);
    ca_loaded = true;                               // (core 0 decides: tried, whether or not there was a file)
    if (!have) return;
    ca_date = fi.fdate;
    ca_time = fi.ftime;
    ca_size = fi.fsize;
    FIL f;
    if (f_open(&f, TLS_CA_FILE, FA_READ) != FR_OK) return;
    size_t have_n = 0;
    for (;;) {
        UINT got = 0;
        if (have_n < sizeof ca_buf - 1 && f_read(&f, ca_buf + have_n, (UINT)(sizeof ca_buf - 1 - have_n), &got) != FR_OK) break;
        have_n += got;
        ca_buf[have_n] = '\0';
        char *b = strstr(ca_buf, "-----BEGIN CERTIFICATE-----");
        char *e = b ? strstr(b, "-----END CERTIFICATE-----") : NULL;
        if (!b) { have_n = 0; if (!got) break; continue; }       // (nothing but notes so far)
        if (!e) {
            if (b != ca_buf) { have_n -= (size_t)(b - ca_buf); memmove(ca_buf, b, have_n); ca_buf[have_n] = '\0'; continue; }
            if (!got || have_n >= sizeof ca_buf - 1) break;     // (a certificate too big, or cut off)
            continue;
        }
        e += strlen("-----END CERTIFICATE-----");
        size_t len = (size_t)(e - b);
        if (len <= PEM_MAX) {
            memcpy(pem_buf, b, len);
            pem_buf[len] = '\0';
            J.pem = pem_buf;
            J.pem_len = len;
            run_on_core1(job_ca_add);                   // (one that doesn't parse is left out)
            J.pem = NULL;
        }
        have_n -= (size_t)(e - ca_buf);
        memmove(ca_buf, e, have_n);
        ca_buf[have_n] = '\0';
        if (idle_hook) idle_hook();
    }
    f_close(&f);
}

int tls_client_roots(void) { return ca_count; }

bool tls_client_begin(const char *host, char *why, size_t n) {
    if (!TLS_PSRAM_READY()) { snprintf(why, n, "HTTPS needs PSRAM"); return false; }
    make_rings();
    if (client_on) tls_client_end();
    load_roots();
    if (!cconf_live) {
        if (run_on_core1(job_client_conf) != 0) { snprintf(why, n, "TLS couldn't be set up%s%s", J.msg[0] ? ": " : "", J.msg); return false; }
    }
    // (after the jobs: each gives core 1's stack back when it's done, unless something is running)
    if (!stack_lend()) { snprintf(why, n, "not enough memory for core 1's stack"); return false; }
    snprintf(client_host, sizeof client_host, "%s", host);
    int d;
    bool set;
    today(&d, &set);
    client_today = d;
    client_clock_set = set;
    client_flags = 0;
    BARRIER();
    client_on = true;
    tls_open(TLS_CLIENT);
    return true;
}

void tls_client_end(void) {
    if (!client_on) return;
    tls_abort(TLS_CLIENT);
    absolute_time_t limit = make_timeout_time_ms(2000);     // core 1 lets go of it (its memory comes back)
    while (sess[TLS_CLIENT].ready_gen != sess[TLS_CLIENT].gen && !time_reached(limit)) {
        if (idle_hook) idle_hook();
        else tight_loop_contents();
    }
    client_on = false;
    BARRIER();
    stack_take_back();
}

uint32_t tls_client_check(char *why, size_t n) {
    uint32_t f = client_flags;
    why[0] = '\0';
    if (!f) return 0;
    if ((f & MBEDTLS_X509_BADCERT_NOT_TRUSTED) && !ca_count)
        snprintf(why, n, "there are no root certificates to check it against (\\CONFIG\\CACERTS.PEM is missing)");
    else if (f & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
        snprintf(why, n, "its certificate comes from %s, which isn't one of the %d roots in \\CONFIG\\CACERTS.PEM",
                 client_issuer, ca_count);
    else if (f & MBEDTLS_X509_BADCERT_CN_MISMATCH)
        snprintf(why, n, "its certificate is for %s, not %s", client_subject, client_host);
    else if (f & MBEDTLS_X509_BADCERT_EXPIRED)
        snprintf(why, n, "its certificate ran out on %s (or the board's clock is wrong)", client_to);
    else if (f & MBEDTLS_X509_BADCERT_FUTURE)
        snprintf(why, n, "its certificate isn't valid yet (or the board's clock is wrong)");
    else if (f & MBEDTLS_X509_BADCERT_REVOKED)
        snprintf(why, n, "its certificate was revoked");
    else snprintf(why, n, "its certificate didn't check out (0x%lX)", (unsigned long)f);
    return f;
}

// ---------------------------------------------------------------------------
// Core 0: the key record and the certificate file
// ---------------------------------------------------------------------------

// The key record: "TK", version 1, curve 1 (P-256), 32 key bytes, check byte
#define KEY_REC_LEN 37

static uint8_t rec_check(const uint8_t *r) {
    uint8_t c = 0x5A;
    for (int i = 0; i < KEY_REC_LEN - 1; i++) c ^= r[i];
    return c;
}

static bool key_read(uint8_t d[32]) {
    uint8_t r[KEY_REC_LEN];
    bool ok = eeprom_present() && eeprom_read(TLS_EEPROM_ADDR, r, sizeof r) &&
              r[0] == 'T' && r[1] == 'K' && r[2] == 1 && r[3] == 1 && r[KEY_REC_LEN - 1] == rec_check(r);
    if (ok) memcpy(d, r + 4, 32);
    memset(r, 0, sizeof r);
    return ok;
}

static bool key_write(const uint8_t d[32]) {
    uint8_t r[KEY_REC_LEN], back[KEY_REC_LEN];
    r[0] = 'T'; r[1] = 'K'; r[2] = 1; r[3] = 1;
    memcpy(r + 4, d, 32);
    r[KEY_REC_LEN - 1] = rec_check(r);
    bool ok = eeprom_present() && eeprom_write(TLS_EEPROM_ADDR, r, sizeof r) &&
              eeprom_read(TLS_EEPROM_ADDR, back, sizeof back) && memcmp(r, back, sizeof r) == 0;
    memset(r, 0, sizeof r);
    memset(back, 0, sizeof back);
    return ok;
}

// A whole text file into buf (NUL-terminated). Returns its length, or -1.
static FIL TLS_PSRAM f;                      // off core 0's 4 KB stack

static long file_read(const char *path, char *buf, size_t max) {
    if (!fs_mounted()) return -1;
    if (f_open(&f, path, FA_READ) != FR_OK) return -1;
    UINT got = 0;
    FRESULT r = f_size(&f) > max ? FR_DENIED : f_read(&f, buf, (UINT)max, &got);
    f_close(&f);
    if (r != FR_OK) return -1;
    buf[got] = '\0';
    return (long)got;
}

static bool file_write(const char *path, const char *text, size_t len) {
    if (!fs_mounted()) return false;
    f_mkdir(CONFIG_DIR);
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return false;
    UINT put = 0;
    FRESULT r = f_write(&f, text, (UINT)len, &put);
    FRESULT c = f_close(&f);
    return r == FR_OK && c == FR_OK && put == len;
}

// Overwrite a file with zeros, then delete it
static bool file_shred(const char *path) {
    if (f_open(&f, path, FA_WRITE | FA_OPEN_EXISTING) == FR_OK) {
        static const uint8_t zero[256];
        FSIZE_t left = f_size(&f);
        UINT put;
        while (left > 0) {
            UINT n = left > sizeof zero ? sizeof zero : (UINT)left;
            if (f_write(&f, zero, n, &put) != FR_OK || put != n) break;
            left -= n;
        }
        f_sync(&f);
        f_close(&f);
    }
    return f_unlink(path) == FR_OK;
}

// What every job needs: the address, today's date, the key, the certificate file
static void job_inputs(void) {
    memset(&J, 0, sizeof J);
    J.pem = NULL;
    J.out = out_buf;
    J.have_ip = net_ready();
    if (J.have_ip) w5500_get_ip(J.ip, NULL, NULL);
    today(&J.today, &J.clock_set);
    J.have_key = key_read(J.key);
    long n = file_read(TLS_CERT_FILE, pem_buf, PEM_MAX);
    if (n > 0) { J.pem = pem_buf; J.pem_len = (size_t)n; }
}

static void job_inputs_clear(void) { memset(J.key, 0, sizeof J.key); }

static void wait_network(void) {
    if (net_ready() || !w5500_present()) return;
    printf("Waiting for the network (the certificate names the board's address)...\n");
    absolute_time_t limit = make_timeout_time_ms(15000);
    while (!net_ready() && !time_reached(limit)) {
        if (idle_hook) idle_hook();
        else sleep_ms(5);
    }
}

bool tls_start(void) {
    if (!TLS_PSRAM_READY()) { printf(ANSI_RED "HTTPS needs PSRAM, which wasn't found" ANSI_RESET "\n"); return false; }
    if (!eeprom_present()) { printf(ANSI_RED "HTTPS needs the EEPROM (for the key), which wasn't found" ANSI_RESET "\n"); return false; }
    make_rings();
    wait_network();
    job_inputs();
    if (!J.have_key || !J.pem) printf("Making the board's HTTPS key and certificate (on core 1)...\n");
    engine_on = false;
    int r = run_on_core1(job_start);
    if (r == 0 && J.key_made && !key_write(J.key)) {
        snprintf(J.msg, sizeof J.msg, "the new key couldn't be stored in the EEPROM");
        r = -1;
    }
    if (r == 0 && J.cert_made && !file_write(TLS_CERT_FILE, J.out, J.out_len)) {
        printf(ANSI_YELLOW "The new certificate couldn't be saved as %s (no SD card?): it is used until power-off" ANSI_RESET "\n", TLS_CERT_FILE);
    }
    job_inputs_clear();
    if (r != 0) {
        printf(ANSI_RED "HTTPS not started: %s" ANSI_RESET "\n", J.msg[0] ? J.msg : "an error");
        if (strstr(J.msg, "doesn't belong") || strstr(J.msg, "reading " TLS_CERT_FILE))
            printf("'cert install' takes a certificate and its key; 'cert new' makes a fresh\nself-signed one.\n");
        run_on_core1(job_stop);
        return false;
    }
    if (J.msg[0]) printf("%s\n", J.msg);
    if (J.key_made) seclog(SEC_CHANGE, "HTTPS: new key made");
    if (J.cert_made) seclog(SEC_CHANGE, "HTTPS: new self-signed certificate for %s, SHA-256 %.23s...", J.names, J.fingerprint);
    if (J.cert_made) {
        printf("New self-signed certificate for %s.\n", J.names);
        print_fingerprint();
    }
    if (!J.clock_set && J.cert_made) printf(ANSI_YELLOW "The clock isn't set: the certificate's dates start 2026-01-01\n('ntp' sets the clock)" ANSI_RESET "\n");
    if (!J.mine && J.days_left < 0) printf(ANSI_YELLOW "The installed certificate expired on %s: browsers will refuse it" ANSI_RESET "\n", J.to);
    if (!J.mine && J.have_ip && !J.names_address) printf(ANSI_YELLOW "The certificate doesn't name this board's address: browsers will warn" ANSI_RESET "\n");
    for (int i = 0; i < TLS_SESSIONS; i++) tls_abort(i);
    if (!stack_lend()) { printf(ANSI_RED "HTTPS not started: not enough memory for core 1's stack" ANSI_RESET "\n"); return false; }
    BARRIER();
    engine_on = true;
    return true;
}

void tls_stop(void) {
    if (!engine_on) return;
    engine_on = false;
    for (int i = 0; i < TLS_SESSIONS; i++) tls_abort(i);
    run_on_core1(job_stop);
    stack_take_back();
}

bool tls_cert_status(tls_cert_status_t *st) {
    memset(st, 0, sizeof *st);
    job_inputs();
    st->have_key = J.have_key;
    st->clock_set = J.clock_set;
    if (!J.have_key || !J.pem) { job_inputs_clear(); return true; }
    int r = run_on_core1(job_describe);
    job_inputs_clear();
    if (r < 0 && !J.subject[0]) return false;
    st->have_cert = J.cert_ok;
    st->self_signed = J.self_signed;
    st->names_address = J.names_address;
    st->days_left = J.days_left;
    snprintf(st->fingerprint, sizeof st->fingerprint, "%s", J.fingerprint);
    return true;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static bool confirm(const char *question) {
    fflush(stdout);
    console_raw_write(question, (int)strlen(question));
    console_raw_write(" (y/n)? ", 8);
    int c;
    do { c = console_raw_getc(-1); } while (c != 'y' && c != 'Y' && c != 'n' && c != 'N' && c != 3 && c != '\r');
    bool yes = (c == 'y' || c == 'Y');
    console_raw_write(yes ? "y\r\n" : "n\r\n", 3);
    return yes;
}

static void print_fingerprint(void) {
    printf("Fingerprint  : %.47s\n               %s\n", J.fingerprint, J.fingerprint + 48);
}

static void cert_show(void) {
    job_inputs();
    if (!J.have_key) {
        printf("Key          : none yet ('web on https' or 'cert new' makes one)\n");
        job_inputs_clear();
        return;
    }
    printf("Key          : ECDSA P-256, in the EEPROM\n");
    if (!J.pem) {
        printf("Certificate  : none (%s); 'web on https' makes a self-signed one\n", TLS_CERT_FILE);
        job_inputs_clear();
        return;
    }
    int r = run_on_core1(job_describe);
    job_inputs_clear();
    if (r != 0 && !J.subject[0]) { printf(ANSI_RED "Certificate  : %s" ANSI_RESET "\n", J.msg); return; }
    printf("Certificate  : %s%s\n", TLS_CERT_FILE, J.mine ? " (self-signed by shred OS)" : J.self_signed ? " (self-signed)" : "");
    printf("Subject      : %s\n", J.subject);
    if (!J.self_signed) printf("Issued by    : %s\n", J.issuer);
    printf("Names        : %s\n", J.names);
    printf("Valid        : %s to %s", J.from, J.to);
    if (!J.clock_set) printf(" (the clock isn't set: can't tell how long is left)\n");
    else if (J.days_left < 0) printf(ANSI_RED " - expired %d days ago" ANSI_RESET "\n", -J.days_left);
    else if (J.days_left < 30) printf(ANSI_YELLOW " - %d days left" ANSI_RESET "\n", J.days_left);
    else printf(" - %d days left\n", J.days_left);
    print_fingerprint();
    if (r != 0) printf(ANSI_RED "Problem      : %s" ANSI_RESET "\n", J.msg);
    else if (J.have_ip && !J.names_address)
        printf(ANSI_YELLOW "Note         : it doesn't name this board's address (%u.%u.%u.%u)" ANSI_RESET "\n", J.ip[0], J.ip[1], J.ip[2], J.ip[3]);
    printf("HTTPS        : %s\n", engine_on ? "on" : "off");
}

// After the key or certificate changed: serve with the new ones
static void restart_if_on(void) {
    if (!engine_on) return;
    printf("Restarting HTTPS with it (open pages reconnect)...\n");
    tls_start();
}

static void cert_new(void) {
    if (!eeprom_present()) { printf(ANSI_RED "No EEPROM: nowhere to keep the key" ANSI_RESET "\n"); return; }
    if (key_read(J.key) && !confirm("Replace the key? Browsers that trust the old certificate will warn")) return;
    make_rings();
    wait_network();
    job_inputs();
    J.force_new = true;
    printf("Making a new key and self-signed certificate (on core 1)...\n");
    bool was_on = engine_on;
    engine_on = false;
    int r = run_on_core1(job_start);
    if (r == 0 && !key_write(J.key)) { snprintf(J.msg, sizeof J.msg, "the key couldn't be stored in the EEPROM"); r = -1; }
    if (r == 0 && !file_write(TLS_CERT_FILE, J.out, J.out_len)) { snprintf(J.msg, sizeof J.msg, "couldn't write %s", TLS_CERT_FILE); r = -1; }
    job_inputs_clear();
    run_on_core1(job_stop);
    if (r != 0) { printf(ANSI_RED "Failed: %s" ANSI_RESET "\n", J.msg); if (was_on) tls_start(); return; }
    seclog(SEC_CHANGE, "HTTPS: 'cert new' made a new key and self-signed certificate for %s", J.names);
    printf("Done. Names: %s\n", J.names);
    print_fingerprint();
    if (!J.have_ip) printf(ANSI_YELLOW "No network address yet: 'web on https' adds it to the certificate later" ANSI_RESET "\n");
    if (!J.clock_set) printf(ANSI_YELLOW "The clock isn't set: the certificate's dates start 2026-01-01\n('ntp' sets the clock)" ANSI_RESET "\n");
    if (was_on) { engine_on = false; tls_start(); }
}

static void cert_install(void) {
    if (!fs_mounted()) { printf(ANSI_RED "No SD card" ANSI_RESET "\n"); return; }
    if (!eeprom_present()) { printf(ANSI_RED "No EEPROM: nowhere to keep the key" ANSI_RESET "\n"); return; }
    job_inputs();
    if (!J.pem) { printf("Put the certificate in %s and its key in %s first.\n", TLS_CERT_FILE, TLS_KEY_FILE); job_inputs_clear(); return; }
    long n = file_read(TLS_KEY_FILE, key_pem_buf, PEM_MAX);
    if (n <= 0) { printf("No key file: put the certificate's key in %s.\n", TLS_KEY_FILE); job_inputs_clear(); return; }
    J.key_pem = key_pem_buf;
    J.key_pem_len = (size_t)n;
    int r = run_on_core1(job_install);
    memset(key_pem_buf, 0, sizeof key_pem_buf);
    if (r != 0) { printf(ANSI_RED "Not installed: %s" ANSI_RESET "\n", J.msg); job_inputs_clear(); return; }
    printf("Certificate  : %s\nIssued by    : %s\nNames        : %s\nValid        : %s to %s\n", J.subject, J.issuer, J.names, J.from, J.to);
    if (J.have_ip && !J.names_address)
        printf(ANSI_YELLOW "It doesn't name this board's address (%u.%u.%u.%u): browsers will warn unless you use a name it lists" ANSI_RESET "\n",
               J.ip[0], J.ip[1], J.ip[2], J.ip[3]);
    if (J.clock_set && J.days_left < 0) printf(ANSI_YELLOW "It has expired" ANSI_RESET "\n");
    bool stored = key_write(J.key);
    job_inputs_clear();
    if (!stored) { printf(ANSI_RED "The key couldn't be stored in the EEPROM: nothing changed" ANSI_RESET "\n"); return; }
    printf("Key stored in the EEPROM.\n");
    seclog(SEC_CHANGE, "HTTPS: 'cert install' installed a certificate issued by %s for %s", J.issuer, J.names);
    if (file_shred(TLS_KEY_FILE)) printf("%s overwritten and deleted from the card.\n", TLS_KEY_FILE);
    else printf(ANSI_YELLOW "Couldn't delete %s: delete it yourself" ANSI_RESET "\n", TLS_KEY_FILE);
    print_fingerprint();
    restart_if_on();
}

static void cert_csr(void) {
    if (!fs_mounted()) { printf(ANSI_RED "No SD card" ANSI_RESET "\n"); return; }
    job_inputs();
    if (!J.have_key) { printf("No key yet: 'cert new' (or 'web on https') makes one.\n"); job_inputs_clear(); return; }
    wait_network();
    J.have_ip = net_ready();
    if (J.have_ip) w5500_get_ip(J.ip, NULL, NULL);
    int r = run_on_core1(job_csr);
    job_inputs_clear();
    if (r != 0) { printf(ANSI_RED "Failed: %s" ANSI_RESET "\n", J.msg); return; }
    if (!file_write(TLS_CSR_FILE, J.out, J.out_len)) { printf(ANSI_RED "Couldn't write %s" ANSI_RESET "\n", TLS_CSR_FILE); return; }
    seclog(SEC_CHANGE, "HTTPS: 'cert csr' wrote a certificate request");
    printf("Wrote %s (CN=%s", TLS_CSR_FILE, TLS_HOST_NAME);
    if (J.have_ip) printf(", IP %u.%u.%u.%u", J.ip[0], J.ip[1], J.ip[2], J.ip[3]);
    printf("). The key stays on the board.\n");
    printf("Have your certificate authority sign it, for example:\n");
    printf("  openssl x509 -req -in BOARD.CSR -CA ca.crt -CAkey ca.key -CAcreateserial\n");
    printf("    -days 825 -copy_extensions copy -out BOARD.CRT\n");
    printf("then copy BOARD.CRT to \\config and 'cert use'.\n");
}

// 'cert use': a certificate signed for the board's own key (after 'cert csr')
static void cert_use(void) {
    job_inputs();
    if (!J.have_key) { printf("No key yet.\n"); job_inputs_clear(); return; }
    if (!J.pem) { printf("Copy the signed certificate to %s first.\n", TLS_CERT_FILE); job_inputs_clear(); return; }
    int r = run_on_core1(job_describe);
    job_inputs_clear();
    if (r != 0) { printf(ANSI_RED "Can't use it: %s" ANSI_RESET "\n", J.msg); return; }
    printf("%s matches the board's key.\nSubject      : %s\nIssued by    : %s\nNames        : %s\n", TLS_CERT_FILE, J.subject, J.issuer, J.names);
    seclog(SEC_CHANGE, "HTTPS: 'cert use' took a certificate issued by %s for %s", J.issuer, J.names);
    print_fingerprint();
    restart_if_on();
}

static void usage(void) {
    printf("Usage: cert              show the board's HTTPS key and certificate\n");
    printf("       cert new          make a new key and self-signed certificate\n");
    printf("       cert install      take a certificate and its key made on a PC:\n");
    printf("                         %s and %s (P-256, PEM);\n", TLS_CERT_FILE, TLS_KEY_FILE);
    printf("                         the key moves to the EEPROM, and the key file is\n");
    printf("                         deleted\n");
    printf("       cert csr          write %s, a request for your certificate\n", TLS_CSR_FILE);
    printf("                         authority to sign (the key never leaves the board)\n");
    printf("       cert use          start using a signed %s (after 'cert csr')\n", TLS_CERT_FILE);
    printf("The key is made and used on core 1; 'web on https' starts the HTTPS server.\n");
}

bool tls_handle(const char *line) {
    if (strncmp(line, "cert", 4) != 0 || (line[4] != '\0' && line[4] != ' ')) return false;
    const char *arg = line + 4;
    while (*arg == ' ') arg++;
    if (*arg == '\0')                      cert_show();
    else if (strcmp(arg, "new") == 0)      cert_new();
    else if (strcmp(arg, "install") == 0)  cert_install();
    else if (strcmp(arg, "csr") == 0)      cert_csr();
    else if (strcmp(arg, "use") == 0)      cert_use();
    else usage();
    return true;
}
