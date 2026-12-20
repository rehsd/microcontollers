// SFTP version 3 file server for sshd.c. See sftp.h.
//
// Packets: uint32 length, byte type, uint32 request id, then the request's
// fields. Requests are handled one at a time, in order. WRITE's data is taken
// as it arrives and written a piece at a time (so a request of any size is
// fine); READ's reply is read from the card a piece at a time straight into
// the outgoing bytes. Anything else must be whole before it is handled.

#include <stdio.h>
#include <string.h>
#include "ff.h"
#include "fs.h"
#include "ntp.h"
#include "seclog.h"
#include "sftp.h"

#ifdef SHRED_HOST
#define SFTP_PSRAM
#else
#include "pico/stdlib.h"
#include "psramctl.h"
#define SFTP_PSRAM      __uninitialized_psram("sftp")
#endif

#define REQ_MAX         4096            // the longest request other than WRITE
#define REPLY_MAX       8192            // the longest reply (a batch of folder entries)
#define PIECE           4096            // card I/O per step
#define READ_MAX        32768           // the most data in one READ reply (shorter is allowed)

enum {
    FXP_INIT = 1, FXP_VERSION = 2, FXP_OPEN = 3, FXP_CLOSE = 4, FXP_READ = 5, FXP_WRITE = 6,
    FXP_LSTAT = 7, FXP_FSTAT = 8, FXP_SETSTAT = 9, FXP_FSETSTAT = 10, FXP_OPENDIR = 11,
    FXP_READDIR = 12, FXP_REMOVE = 13, FXP_MKDIR = 14, FXP_RMDIR = 15, FXP_REALPATH = 16,
    FXP_STAT = 17, FXP_RENAME = 18, FXP_READLINK = 19, FXP_SYMLINK = 20,
    FXP_STATUS = 101, FXP_HANDLE = 102, FXP_DATA = 103, FXP_NAME = 104, FXP_ATTRS = 105,
    FXP_EXTENDED = 200,
};
enum { FX_OK, FX_EOF, FX_NO_SUCH_FILE, FX_PERMISSION_DENIED, FX_FAILURE, FX_BAD_MESSAGE,
       FX_NO_CONNECTION, FX_CONNECTION_LOST, FX_OP_UNSUPPORTED };
#define ATTR_SIZE       0x01
#define ATTR_UIDGID     0x02
#define ATTR_PERM       0x04
#define ATTR_TIME       0x08
#define ATTR_EXTENDED   0x80000000u
#define PF_READ 0x01
#define PF_WRITE 0x02
#define PF_APPEND 0x04
#define PF_CREAT 0x08
#define PF_TRUNC 0x10
#define PF_EXCL 0x20

typedef struct {
    uint8_t  kind;                      // 0 free, 1 file, 2 folder
    uint16_t gen;
    bool     wrote, append, set_time;
    uint32_t mtime;                     // set_time: the date to give it when closed (UTC)
    FSIZE_t  written, read;
    char     path[FF_MAX_LFN + 2];
    FIL      f;
    DIR      d;
} handle_t;

typedef struct {
    bool     live, inited;
    char     who[56];
    handle_t h[SFTP_HANDLES];
    uint16_t next_gen;
    // a request in progress
    enum { OP_NONE, OP_WRITE, OP_READ, OP_SKIP } op;
    uint32_t id, remaining;
    int      slot;
    const char *skip_why;               // OP_SKIP: what to say when it has gone by
    FRESULT  err;
    // what was done
    uint32_t files_in, files_out;
    uint64_t bytes_in, bytes_out;
} sess_t;

static sess_t SFTP_PSRAM S[SFTP_SESSIONS];
static uint8_t SFTP_PSRAM req[REQ_MAX], SFTP_PSRAM rep[REPLY_MAX], SFTP_PSRAM buf[PIECE];
static FILINFO SFTP_PSRAM fi;
// Paths being worked on (off core 0's small stack; the server never runs inside itself)
#define PATHLEN         (FF_MAX_LFN + 2)
static char SFTP_PSRAM path_a[PATHLEN], SFTP_PSRAM path_b[PATHLEN];

// ---------------------------------------------------------------------------
// Reading requests and writing replies
// ---------------------------------------------------------------------------

typedef struct { const uint8_t *p; size_t n; bool bad; } rd_t;

static uint32_t rd_u32(rd_t *r) {
    if (r->n < 4) { r->bad = true; r->n = 0; return 0; }
    uint32_t v = (uint32_t)r->p[0] << 24 | (uint32_t)r->p[1] << 16 | (uint32_t)r->p[2] << 8 | r->p[3];
    r->p += 4; r->n -= 4;
    return v;
}
static uint64_t rd_u64(rd_t *r) { uint64_t hi = rd_u32(r); return hi << 32 | rd_u32(r); }
static const uint8_t *rd_str(rd_t *r, size_t *len) {
    uint32_t n = rd_u32(r);
    if (r->bad || n > r->n) { r->bad = true; r->n = 0; *len = 0; return (const uint8_t *)""; }
    const uint8_t *s = r->p;
    r->p += n; r->n -= n;
    *len = n;
    return s;
}

typedef struct { uint8_t *p; size_t n, cap; bool over; } wr_t;
static void wr_bytes(wr_t *w, const void *d, size_t n) { if (w->n + n > w->cap) { w->over = true; return; } memcpy(w->p + w->n, d, n); w->n += n; }
static void wr_u8(wr_t *w, uint8_t v) { wr_bytes(w, &v, 1); }
static void wr_u32(wr_t *w, uint32_t v) { uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; wr_bytes(w, b, 4); }
static void wr_u64(wr_t *w, uint64_t v) { wr_u32(w, (uint32_t)(v >> 32)); wr_u32(w, (uint32_t)v); }
static void wr_str(wr_t *w, const void *d, size_t n) { wr_u32(w, (uint32_t)n); wr_bytes(w, d, n); }
static void wr_cstr(wr_t *w, const char *s) { wr_str(w, s, strlen(s)); }

// A reply: length, type, id; the caller adds the rest, then send()
static wr_t start(uint8_t type, uint32_t id) {
    wr_t w = { rep, 0, sizeof rep, false };
    wr_u32(&w, 0);
    wr_u8(&w, type);
    wr_u32(&w, id);
    return w;
}
static void send(const sftp_io_t *io, wr_t *w) {
    uint32_t len = (uint32_t)w->n - 4;
    rep[0] = (uint8_t)(len >> 24); rep[1] = (uint8_t)(len >> 16); rep[2] = (uint8_t)(len >> 8); rep[3] = (uint8_t)len;
    io->put(io->ctx, rep, (uint32_t)w->n);
}

static void status(const sftp_io_t *io, uint32_t id, uint32_t code, const char *msg) {
    static const char *const text[] = { "OK", "End of file", "No such file", "Permission denied", "Failure",
                                        "Bad message", "No connection", "Connection lost", "Not supported" };
    wr_t w = start(FXP_STATUS, id);
    wr_u32(&w, code);
    wr_cstr(&w, msg ? msg : code <= FX_OP_UNSUPPORTED ? text[code] : "Failure");
    wr_cstr(&w, "en");
    send(io, &w);
}

// A FatFs result as an SFTP status
static void status_fr(const sftp_io_t *io, uint32_t id, FRESULT r) {
    switch (r) {
        case FR_OK:             status(io, id, FX_OK, NULL); break;
        case FR_NO_FILE:
        case FR_NO_PATH:
        case FR_INVALID_NAME:   status(io, id, FX_NO_SUCH_FILE, NULL); break;
        case FR_DENIED:         status(io, id, FX_PERMISSION_DENIED, "Denied (read-only, a folder that isn't empty, or the card is full)"); break;
        case FR_WRITE_PROTECTED: status(io, id, FX_PERMISSION_DENIED, "The SD card is write-protected"); break;
        case FR_EXIST:          status(io, id, FX_FAILURE, "It already exists"); break;
        case FR_NOT_READY:
        case FR_NOT_ENABLED:
        case FR_NO_FILESYSTEM:  status(io, id, FX_FAILURE, "No SD card"); break;
        default: {
            char m[40];
            snprintf(m, sizeof m, "SD card error %d", (int)r);
            status(io, id, FX_FAILURE, m);
        }
    }
}

// ---------------------------------------------------------------------------
// Paths: the client's "/a/b/../c" as FatFs's "/a/c"
// ---------------------------------------------------------------------------

static bool norm_path(const uint8_t *in, size_t n, char *out, size_t cap) {
    size_t o = 0;
    out[o++] = '/';
    size_t i = 0;
    while (i < n) {
        while (i < n && in[i] == '/') i++;
        size_t j = i;
        while (j < n && in[j] != '/') j++;
        size_t len = j - i;
        if (len == 0) break;
        if (memchr(in + i, 0, len) || memchr(in + i, '\\', len)) return false;
        if (len == 1 && in[i] == '.') { i = j; continue; }
        if (len == 2 && in[i] == '.' && in[i + 1] == '.') {
            while (o > 1 && out[o - 1] != '/') o--;     // drop the last part
            if (o > 1) o--;                             // and its '/'
            i = j;
            continue;
        }
        if (o > 1) { if (o + 1 >= cap) return false; out[o++] = '/'; }
        if (o + len >= cap) return false;
        memcpy(out + o, in + i, len);
        o += len;
        i = j;
    }
    out[o] = '\0';
    return true;
}

static bool path_arg(rd_t *r, char *out, size_t cap) {
    size_t n;
    const uint8_t *p = rd_str(r, &n);
    return !r->bad && norm_path(p, n, out, cap);
}

// ---------------------------------------------------------------------------
// Attributes
// ---------------------------------------------------------------------------

static int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return (int64_t)era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
static void civil_from_days(int64_t z, int *y, int *m, int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int doe = (int)(z - era * 146097);
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : -9);
    *y = (int)(yoe + era * 400) + (*m <= 2);
}

// A FAT date and time (local) as Unix time
static uint32_t fat_to_unix(WORD date, WORD time) {
    if (date == 0) return 0;
    int64_t local = days_from_civil(1980 + (date >> 9), (date >> 5) & 15, date & 31) * 86400 +
                    (time >> 11) * 3600 + ((time >> 5) & 63) * 60 + (time & 31) * 2;
    int64_t t = ntp_local_to_utc(local);
    return t < 0 ? 0 : (uint32_t)t;
}

static void unix_to_fat(uint32_t utc, WORD *date, WORD *time) {
    int64_t local = ntp_utc_to_local(utc);
    int y, m, d;
    civil_from_days(local / 86400, &y, &m, &d);
    int s = (int)(local % 86400);
    if (y < 1980) { y = 1980; m = 1; d = 1; s = 0; }
    if (y > 2107) { y = 2107; m = 12; d = 31; s = 86399; }
    *date = (WORD)((y - 1980) << 9 | m << 5 | d);
    *time = (WORD)((s / 3600) << 11 | ((s / 60) % 60) << 5 | (s % 60) / 2);
}

static bool is_root(const char *p) { return p[0] == '/' && p[1] == '\0'; }

static void wr_attrs(wr_t *w, const FILINFO *f) {
    bool dir = f->fattrib & AM_DIR;
    uint32_t t = fat_to_unix(f->fdate, f->ftime);
    wr_u32(w, ATTR_SIZE | ATTR_PERM | ATTR_TIME);
    wr_u64(w, dir ? 0 : (uint64_t)f->fsize);
    wr_u32(w, dir ? 040755 : (f->fattrib & AM_RDO) ? 0100444 : 0100644);
    wr_u32(w, t);
    wr_u32(w, t);
}

// stat, with the card's top folder (which FatFs can't stat) as a folder
static FRESULT stat_path(const char *p, FILINFO *f) {
    if (is_root(p)) {
        memset(f, 0, sizeof *f);
        f->fattrib = AM_DIR;
        return fs_mounted() ? FR_OK : FR_NOT_READY;
    }
    return f_stat(p, f);
}

// The attributes a client sent: what it asks to change
typedef struct { uint32_t flags; uint64_t size; uint32_t mtime; } attrs_t;

static attrs_t rd_attrs(rd_t *r) {
    attrs_t a = { 0, 0, 0 };
    a.flags = rd_u32(r);
    if (a.flags & ATTR_SIZE) a.size = rd_u64(r);
    if (a.flags & ATTR_UIDGID) { rd_u32(r); rd_u32(r); }
    if (a.flags & ATTR_PERM) rd_u32(r);
    if (a.flags & ATTR_TIME) { rd_u32(r); a.mtime = rd_u32(r); }
    if (a.flags & ATTR_EXTENDED) {
        uint32_t k = rd_u32(r);
        for (uint32_t i = 0; i < k && !r->bad; i++) { size_t n; rd_str(r, &n); rd_str(r, &n); }
    }
    return a;
}

static FRESULT set_time(const char *path, uint32_t mtime) {
    static FILINFO SFTP_PSRAM t;                            // (its long name buffer is big for core 0's stack)
    memset(&t, 0, sizeof t);
    unix_to_fat(mtime, &t.fdate, &t.ftime);
    return f_utime(path, &t);
}

// The "ls -l" line older clients show
static void longname(char *out, size_t cap, const FILINFO *f) {
    static const char *const mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    bool dir = f->fattrib & AM_DIR;
    int m = (f->fdate >> 5) & 15;
    snprintf(out, cap, "%s    1 shred    shred    %10llu %s %2d %02d:%02d %s",
             dir ? "drwxr-xr-x" : (f->fattrib & AM_RDO) ? "-r--r--r--" : "-rw-r--r--",
             dir ? 0ULL : (unsigned long long)f->fsize, mon[(m >= 1 && m <= 12) ? m - 1 : 0],
             f->fdate & 31, f->ftime >> 11, (f->ftime >> 5) & 63, f->fname);
}

// ---------------------------------------------------------------------------
// Handles: 4 bytes, 'h', the slot, and a number so an old one isn't reused
// ---------------------------------------------------------------------------

static int new_handle(sess_t *s, uint8_t kind, const char *path) {
    for (int i = 0; i < SFTP_HANDLES; i++) {
        handle_t *h = &s->h[i];
        if (h->kind) continue;
        memset(h, 0, offsetof(handle_t, f));
        h->kind = kind;
        h->gen = ++s->next_gen;
        snprintf(h->path, sizeof h->path, "%s", path);
        return i;
    }
    return -1;
}

static void wr_handle(wr_t *w, sess_t *s, int i) {
    uint8_t b[4] = { 'h', (uint8_t)i, (uint8_t)s->h[i].gen, (uint8_t)(s->h[i].gen >> 8) };
    wr_str(w, b, 4);
}

static int find_handle(sess_t *s, rd_t *r, uint8_t kind) {
    size_t n;
    const uint8_t *b = rd_str(r, &n);
    if (r->bad || n != 4 || b[0] != 'h' || b[1] >= SFTP_HANDLES) return -1;
    handle_t *h = &s->h[b[1]];
    if (!h->kind || (kind && h->kind != kind) || h->gen != (uint16_t)(b[2] | b[3] << 8)) return -1;
    return b[1];
}

static void fmt_bytes(char *out, size_t cap, uint64_t n) {
    if (n < 1024) snprintf(out, cap, "%llu bytes", (unsigned long long)n);
    else if (n < 1024 * 1024) snprintf(out, cap, "%llu KB", (unsigned long long)((n + 512) / 1024));
    else snprintf(out, cap, "%llu.%llu MB", (unsigned long long)(n / 1048576), (unsigned long long)((n % 1048576) * 10 / 1048576));
}

static FRESULT close_handle(sess_t *s, int i) {
    handle_t *h = &s->h[i];
    FRESULT r = FR_OK;
    if (h->kind == 1) {
        r = f_close(&h->f);
        if (h->wrote) {
            if (r == FR_OK && h->set_time) set_time(h->path, h->mtime);
            char b[24];
            fmt_bytes(b, sizeof b, (uint64_t)h->written);
            seclog(SEC_FILE, "SFTP: %s wrote %s (%s)", s->who, h->path, b);
            s->files_in++;
        } else if (h->read) {
            s->files_out++;
        }
    } else if (h->kind == 2) {
        r = f_closedir(&h->d);
    }
    h->kind = 0;
    return r;
}

// ---------------------------------------------------------------------------
// The requests
// ---------------------------------------------------------------------------

static void do_open(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r) {
    char *path = path_a;
    if (!path_arg(r, path, PATHLEN)) { status(io, id, FX_NO_SUCH_FILE, "Bad file name"); return; }
    uint32_t pf = rd_u32(r);
    rd_attrs(r);
    if (r->bad) { status(io, id, FX_BAD_MESSAGE, NULL); return; }
    BYTE mode = 0;
    if (pf & PF_READ) mode |= FA_READ;
    if (pf & (PF_WRITE | PF_APPEND)) mode |= FA_WRITE;
    if (pf & PF_CREAT) mode |= (pf & PF_EXCL) ? FA_CREATE_NEW : (pf & PF_TRUNC) ? FA_CREATE_ALWAYS : FA_OPEN_ALWAYS;
    else if (pf & PF_TRUNC) mode |= FA_CREATE_ALWAYS;       // truncating an existing file
    if (!(mode & (FA_READ | FA_WRITE))) mode |= FA_READ;
    if (is_root(path)) { status(io, id, FX_FAILURE, "That's a folder"); return; }
    if (!(pf & PF_CREAT) && (pf & PF_TRUNC) && f_stat(path, &fi) != FR_OK) { status(io, id, FX_NO_SUCH_FILE, NULL); return; }
    int i = new_handle(s, 1, path);
    if (i < 0) { status(io, id, FX_FAILURE, "Too many open files"); return; }
    FRESULT fr = f_open(&s->h[i].f, path, mode);
    if (fr == FR_NO_FILE && f_stat(path, &fi) == FR_OK && (fi.fattrib & AM_DIR)) fr = FR_DENIED;
    if (fr != FR_OK) { s->h[i].kind = 0; status_fr(io, id, fr); return; }
    s->h[i].append = pf & PF_APPEND;
    if (mode & FA_WRITE && (mode & (FA_CREATE_ALWAYS | FA_CREATE_NEW))) s->h[i].wrote = true;    // a new or emptied file counts as written
    wr_t w = start(FXP_HANDLE, id);
    wr_handle(&w, s, i);
    send(io, &w);
}

static void do_read(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r) {
    int i = find_handle(s, r, 1);
    uint64_t off = rd_u64(r);
    uint32_t len = rd_u32(r);
    if (r->bad) { status(io, id, FX_BAD_MESSAGE, NULL); return; }
    if (i < 0) { status(io, id, FX_FAILURE, "Bad handle"); return; }
    handle_t *h = &s->h[i];
    FSIZE_t size = f_size(&h->f);
    if (off >= size) { status(io, id, FX_EOF, NULL); return; }
    if (len > READ_MAX) len = READ_MAX;                     // shorter is allowed: the client asks for the rest
    if (len > size - off) len = (uint32_t)(size - off);
    FRESULT fr = f_lseek(&h->f, (FSIZE_t)off);
    if (fr != FR_OK) { status_fr(io, id, fr); return; }
    // The header now; the data follows, a piece at a time
    wr_t w = start(FXP_DATA, id);
    wr_u32(&w, len);
    uint32_t total = (uint32_t)w.n - 4 + len;
    rep[0] = (uint8_t)(total >> 24); rep[1] = (uint8_t)(total >> 16); rep[2] = (uint8_t)(total >> 8); rep[3] = (uint8_t)total;
    io->put(io->ctx, rep, (uint32_t)w.n);
    s->op = OP_READ;
    s->slot = i;
    s->remaining = len;
}

// WRITE's header has arrived (its data hasn't been taken yet)
static void begin_write(sess_t *s, uint32_t id, rd_t *r, uint32_t data_len) {
    s->op = OP_WRITE;
    s->id = id;
    s->remaining = data_len;
    s->err = FR_OK;
    int i = find_handle(s, r, 1);
    uint64_t off = rd_u64(r);
    s->slot = i;
    if (i < 0) { s->err = FR_INVALID_OBJECT; return; }
    handle_t *h = &s->h[i];
    s->err = f_lseek(&h->f, h->append ? f_size(&h->f) : (FSIZE_t)off);
}

static void do_stat(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r, bool by_handle) {
    (void)s;
    char *path = path_a;
    FRESULT fr;
    if (by_handle) {
        int i = find_handle(s, r, 0);
        if (i < 0) { status(io, id, FX_FAILURE, "Bad handle"); return; }
        snprintf(path, PATHLEN, "%s", s->h[i].path);
        fr = stat_path(path, &fi);
        if (fr == FR_OK && s->h[i].kind == 1) fi.fsize = f_size(&s->h[i].f);   // as it is now, while open
        if (fr == FR_NO_FILE && s->h[i].kind == 1) {                            // just made, not yet on the card
            memset(&fi, 0, sizeof fi);
            fi.fsize = f_size(&s->h[i].f);
            fr = FR_OK;
        }
    } else {
        if (!path_arg(r, path, PATHLEN)) { status(io, id, FX_NO_SUCH_FILE, NULL); return; }
        fr = stat_path(path, &fi);
    }
    if (fr != FR_OK) { status_fr(io, id, fr); return; }
    wr_t w = start(FXP_ATTRS, id);
    wr_attrs(&w, &fi);
    send(io, &w);
}

static void do_setstat(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r, bool by_handle) {
    char *path = path_a;
    int i = -1;
    if (by_handle) {
        i = find_handle(s, r, 0);
        if (i < 0) { status(io, id, FX_FAILURE, "Bad handle"); return; }
        snprintf(path, PATHLEN, "%s", s->h[i].path);
    } else if (!path_arg(r, path, PATHLEN)) { status(io, id, FX_NO_SUCH_FILE, NULL); return; }
    attrs_t a = rd_attrs(r);
    if (r->bad) { status(io, id, FX_BAD_MESSAGE, NULL); return; }
    FRESULT fr = FR_OK;
    if (a.flags & ATTR_SIZE) {                              // a new length
        if (i >= 0 && s->h[i].kind == 1) {
            FSIZE_t at = f_tell(&s->h[i].f);
            fr = f_lseek(&s->h[i].f, (FSIZE_t)a.size);
            if (fr == FR_OK && a.size < f_size(&s->h[i].f)) fr = f_truncate(&s->h[i].f);
            if (fr == FR_OK) { s->h[i].wrote = true; f_lseek(&s->h[i].f, at); }
        } else if (!is_root(path)) {
            static FIL SFTP_PSRAM tf;
            fr = f_open(&tf, path, FA_WRITE | FA_OPEN_EXISTING);
            if (fr == FR_OK) {
                fr = f_lseek(&tf, (FSIZE_t)a.size);
                if (fr == FR_OK && a.size < f_size(&tf)) fr = f_truncate(&tf);
                FRESULT c = f_close(&tf);
                if (fr == FR_OK) fr = c;
            }
        }
    }
    if (fr == FR_OK && (a.flags & ATTR_TIME) && !is_root(path)) {
        if (i >= 0 && s->h[i].kind == 1) {                  // open: closing would stamp it with now, so later
            s->h[i].set_time = true;
            s->h[i].mtime = a.mtime;
        } else {
            fr = set_time(path, a.mtime);
        }
    }
    status_fr(io, id, fr);                                  // permissions and owners: FAT has none; ignored
}

static void do_opendir(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r) {
    char *path = path_a;
    if (!path_arg(r, path, PATHLEN)) { status(io, id, FX_NO_SUCH_FILE, NULL); return; }
    int i = new_handle(s, 2, path);
    if (i < 0) { status(io, id, FX_FAILURE, "Too many open folders"); return; }
    FRESULT fr = f_opendir(&s->h[i].d, path);
    if (fr != FR_OK) { s->h[i].kind = 0; status_fr(io, id, fr); return; }
    wr_t w = start(FXP_HANDLE, id);
    wr_handle(&w, s, i);
    send(io, &w);
}

static void do_readdir(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r) {
    int i = find_handle(s, r, 2);
    if (i < 0) { status(io, id, FX_FAILURE, "Bad handle"); return; }
    wr_t w = start(FXP_NAME, id);
    size_t count_at = w.n;
    wr_u32(&w, 0);
    uint32_t count = 0;
    static char ln[FF_MAX_LFN + 80];
    while (w.n < REPLY_MAX - (2 * FF_MAX_LFN + 160) && count < 64) {
        FRESULT fr = f_readdir(&s->h[i].d, &fi);
        if (fr != FR_OK) { if (!count) { status_fr(io, id, fr); return; } break; }
        if (fi.fname[0] == '\0') break;
        wr_cstr(&w, fi.fname);
        longname(ln, sizeof ln, &fi);
        wr_cstr(&w, ln);
        wr_attrs(&w, &fi);
        count++;
    }
    if (!count) { status(io, id, FX_EOF, NULL); return; }
    rep[count_at] = (uint8_t)(count >> 24); rep[count_at + 1] = (uint8_t)(count >> 16);
    rep[count_at + 2] = (uint8_t)(count >> 8); rep[count_at + 3] = (uint8_t)count;
    send(io, &w);
}

static void do_realpath(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r) {
    (void)s;
    char *path = path_a;
    if (!path_arg(r, path, PATHLEN)) { status(io, id, FX_NO_SUCH_FILE, NULL); return; }
    wr_t w = start(FXP_NAME, id);
    wr_u32(&w, 1);
    wr_cstr(&w, path);
    wr_cstr(&w, path);
    wr_u32(&w, 0);                                          // no attributes
    send(io, &w);
}

static void do_change(sess_t *s, const sftp_io_t *io, uint32_t id, rd_t *r, uint8_t type) {
    char *path = path_a, *to = path_b;
    if (!path_arg(r, path, PATHLEN)) { status(io, id, FX_NO_SUCH_FILE, NULL); return; }
    if (is_root(path)) { status(io, id, FX_PERMISSION_DENIED, "Not the card's top folder"); return; }
    FRESULT fr;
    switch (type) {
        case FXP_REMOVE:
            fr = f_stat(path, &fi);
            if (fr == FR_OK && (fi.fattrib & AM_DIR)) { status(io, id, FX_FAILURE, "That's a folder (rmdir removes folders)"); return; }
            if (fr == FR_OK) fr = f_unlink(path);
            if (fr == FR_OK) seclog(SEC_FILE, "SFTP: %s removed %s", s->who, path);
            break;
        case FXP_RMDIR:
            fr = f_stat(path, &fi);
            if (fr == FR_OK && !(fi.fattrib & AM_DIR)) { status(io, id, FX_FAILURE, "Not a folder"); return; }
            if (fr == FR_OK) fr = f_unlink(path);
            if (fr == FR_OK) seclog(SEC_FILE, "SFTP: %s removed the folder %s", s->who, path);
            break;
        case FXP_MKDIR:
            rd_attrs(r);
            fr = f_mkdir(path);
            if (fr == FR_OK) seclog(SEC_FILE, "SFTP: %s made the folder %s", s->who, path);
            break;
        default:                                            // FXP_RENAME
            if (!path_arg(r, to, PATHLEN)) { status(io, id, FX_NO_SUCH_FILE, NULL); return; }
            fr = f_rename(path, to);
            if (fr == FR_OK) seclog(SEC_FILE, "SFTP: %s renamed %s to %s", s->who, path, to);
            break;
    }
    status_fr(io, id, fr);
}

// One whole request (in req)
static bool handle(sess_t *s, const sftp_io_t *io, uint32_t len) {
    uint8_t type = req[4];
    rd_t r = { req + 5, len - 1, false };
    if (type == FXP_INIT) {
        wr_t w = { rep, 0, sizeof rep, false };
        wr_u32(&w, 0);
        wr_u8(&w, FXP_VERSION);
        wr_u32(&w, 3);
        send(io, &w);
        s->inited = true;
        return true;
    }
    uint32_t id = rd_u32(&r);
    if (r.bad || !s->inited) return false;
    if (!fs_mounted() && type != FXP_CLOSE && type != FXP_REALPATH) { status(io, id, FX_FAILURE, "No SD card"); return true; }
    switch (type) {
        case FXP_OPEN:     do_open(s, io, id, &r); break;
        case FXP_CLOSE: {
            int i = find_handle(s, &r, 0);
            if (i < 0) status(io, id, FX_FAILURE, "Bad handle");
            else status_fr(io, id, close_handle(s, i));
            break;
        }
        case FXP_READ:     do_read(s, io, id, &r); break;
        case FXP_LSTAT:
        case FXP_STAT:     do_stat(s, io, id, &r, false); break;
        case FXP_FSTAT:    do_stat(s, io, id, &r, true); break;
        case FXP_SETSTAT:  do_setstat(s, io, id, &r, false); break;
        case FXP_FSETSTAT: do_setstat(s, io, id, &r, true); break;
        case FXP_OPENDIR:  do_opendir(s, io, id, &r); break;
        case FXP_READDIR:  do_readdir(s, io, id, &r); break;
        case FXP_REALPATH: do_realpath(s, io, id, &r); break;
        case FXP_REMOVE: case FXP_MKDIR: case FXP_RMDIR: case FXP_RENAME:
                           do_change(s, io, id, &r, type); break;
        case FXP_READLINK:
        case FXP_SYMLINK:  status(io, id, FX_OP_UNSUPPORTED, "The SD card has no links"); break;
        default:           status(io, id, FX_OP_UNSUPPORTED, NULL); break;
    }
    return true;
}

// ---------------------------------------------------------------------------
// The session
// ---------------------------------------------------------------------------

void sftp_begin(int n, const char *who) {
    if (n < 0 || n >= SFTP_SESSIONS) return;
    sess_t *s = &S[n];
    memset(s, 0, offsetof(sess_t, h));
    for (int i = 0; i < SFTP_HANDLES; i++) s->h[i].kind = 0;
    s->live = true;
    s->op = OP_NONE;
    s->files_in = s->files_out = 0;
    s->bytes_in = s->bytes_out = 0;
    snprintf(s->who, sizeof s->who, "%s", who);
}

void sftp_end(int n, char *summary, size_t len) {
    if (summary && len) summary[0] = '\0';
    if (n < 0 || n >= SFTP_SESSIONS || !S[n].live) return;
    sess_t *s = &S[n];
    for (int i = 0; i < SFTP_HANDLES; i++) if (s->h[i].kind) close_handle(s, i);
    s->live = false;
    if (summary && len) {                   // "2 files written (1.2 MB), 1 read (300 KB)"
        char a[24], b[24];
        size_t o = 0;
        if (s->files_in) {
            fmt_bytes(a, sizeof a, s->bytes_in);
            o += (size_t)snprintf(summary, len, "%lu file%s written (%s)", (unsigned long)s->files_in, s->files_in == 1 ? "" : "s", a);
        }
        if (s->files_out && o < len) {
            fmt_bytes(b, sizeof b, s->bytes_out);
            if (o) snprintf(summary + o, len - o, ", %lu read (%s)", (unsigned long)s->files_out, b);
            else snprintf(summary, len, "%lu file%s read (%s)", (unsigned long)s->files_out, s->files_out == 1 ? "" : "s", b);
        }
    }
}

bool sftp_step(int n, const sftp_io_t *io, bool *fatal) {
    *fatal = false;
    if (n < 0 || n >= SFTP_SESSIONS || !S[n].live) return false;
    sess_t *s = &S[n];

    if (s->op == OP_WRITE) {                                // WRITE's data, as it arrives
        uint32_t k = io->avail(io->ctx);
        if (k > s->remaining) k = s->remaining;
        if (k > PIECE) k = PIECE;
        if (!k) return false;
        io->peek(io->ctx, buf, k);
        io->skip(io->ctx, k);
        if (s->err == FR_OK) {
            handle_t *h = &s->h[s->slot];
            UINT put = 0;
            s->err = f_write(&h->f, buf, k, &put);
            if (s->err == FR_OK && put < k) s->err = FR_DENIED;            // the card is full
            h->wrote = true;
            h->written += put;
            s->bytes_in += put;
        }
        s->remaining -= k;
        if (s->remaining == 0) {
            if (s->err == FR_INVALID_OBJECT) status(io, s->id, FX_FAILURE, "Bad handle");
            else if (s->err == FR_DENIED) status(io, s->id, FX_FAILURE, "The SD card is full");
            else status_fr(io, s->id, s->err);
            s->op = OP_NONE;
        }
        return true;
    }
    if (s->op == OP_READ) {                                 // READ's data, as there's room for it
        uint32_t k = s->remaining < PIECE ? s->remaining : PIECE;
        if (io->room(io->ctx) < k) return false;
        handle_t *h = &s->h[s->slot];
        UINT got = 0;
        if (f_read(&h->f, buf, k, &got) != FR_OK) got = 0;
        if (got < k) memset(buf + got, 0, k - got);         // (the length was promised in the header)
        io->put(io->ctx, buf, k);
        h->read += k;
        s->bytes_out += k;
        s->remaining -= k;
        if (s->remaining == 0) s->op = OP_NONE;
        return true;
    }
    if (s->op == OP_SKIP) {                                 // a request too long to handle: let it go by
        uint32_t k = io->avail(io->ctx);
        if (k > s->remaining) k = s->remaining;
        if (!k) return false;
        io->skip(io->ctx, k);
        s->remaining -= k;
        if (s->remaining == 0) {
            status(io, s->id, s->skip_why ? FX_FAILURE : FX_BAD_MESSAGE, s->skip_why ? s->skip_why : "Request too long");
            s->op = OP_NONE;
        }
        return true;
    }

    // The next request
    uint32_t avail = io->avail(io->ctx);
    if (avail < 9) return false;
    uint8_t hd[64];
    uint32_t got = io->peek(io->ctx, hd, avail < sizeof hd ? avail : sizeof hd);
    uint32_t len = (uint32_t)hd[0] << 24 | (uint32_t)hd[1] << 16 | (uint32_t)hd[2] << 8 | hd[3];
    uint8_t type = hd[4];
    uint32_t id = (uint32_t)hd[5] << 24 | (uint32_t)hd[6] << 16 | (uint32_t)hd[7] << 8 | hd[8];
    if (len < 5 || len > 16u * 1024 * 1024) { *fatal = true; return false; }
    if (io->room(io->ctx) < REPLY_MAX + 64) return false;   // a reply must fit when it's made

    if (type == FXP_WRITE && s->inited) {
        if (got < 13) return false;
        uint32_t hlen = (uint32_t)hd[9] << 24 | (uint32_t)hd[10] << 16 | (uint32_t)hd[11] << 8 | hd[12];
        if (hlen > 32) { *fatal = true; return false; }
        uint32_t head = 4 + 1 + 4 + 4 + hlen + 8 + 4;
        if (got < head) return false;
        rd_t r = { hd + 9, head - 9, false };
        rd_t rh = r;
        size_t hn;
        rd_str(&rh, &hn);
        rd_u64(&rh);
        uint32_t data_len = rd_u32(&rh);
        if (rh.bad || 4 + len != head + data_len) { *fatal = true; return false; }
        io->skip(io->ctx, head);
        if (!fs_mounted()) {
            s->op = OP_SKIP; s->id = id; s->remaining = data_len; s->skip_why = "No SD card";
            if (!data_len) { status(io, id, FX_FAILURE, s->skip_why); s->op = OP_NONE; }
            return true;
        }
        begin_write(s, id, &r, data_len);
        if (data_len == 0) {
            status_fr(io, id, s->err == FR_INVALID_OBJECT ? FR_INT_ERR : s->err);
            s->op = OP_NONE;
        }
        return true;
    }
    if (len + 4 > REQ_MAX) {                                // nothing but WRITE is ever this long
        io->skip(io->ctx, got < 9 ? got : 9);
        s->op = OP_SKIP;
        s->id = id;
        s->skip_why = NULL;
        s->remaining = len + 4 - 9;
        return true;
    }
    if (avail < len + 4) return false;
    io->peek(io->ctx, req, len + 4);
    io->skip(io->ctx, len + 4);
    if (!handle(s, io, len)) { *fatal = true; return false; }
    return true;
}
