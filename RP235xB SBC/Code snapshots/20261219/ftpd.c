#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "fs.h"
#include "net.h"
#include "psramctl.h"
#include "pwstore.h"
#include "seclog.h"
#include "rtc.h"
#include "spibus.h"
#include "w5500.h"
#include "radio.h"
#include "ftpd.h"

#ifdef FTPD_HOST_TEST
#define FTP_PSRAM
#else
#define FTP_PSRAM   __uninitialized_psram("ftp")    // big buffers live in PSRAM: internal RAM is scarce
#endif

#define CTL                 FTP_SOCKET_CONTROL
#define DAT                 FTP_SOCKET_DATA
#define DATA_BUF            2048            // one send: two network packets, so the PC acknowledges at once
#define STORE_BUF           16384           // uploads are written to the card in pieces this big: long runs
                                            // of sectors go to the card in one command, which is much faster
#define VPATH_MAX           200             // a path as the client sees it
#define LOGIN_TRIES         3
#define DATA_CONNECT_MS     10000           // how long to wait for the client's data connection
#define FINISH_MS           5000            // ... and for the last data to be acknowledged
#define SLICE_US            15000           // most time one call spends on a transfer
#define POLL_IDLE_MS        50

typedef enum { ST_OFF, ST_LISTEN, ST_LOGIN, ST_READY } state_t;
typedef enum { OP_NONE, OP_LIST, OP_NLST, OP_RETR, OP_STOR } op_t;
typedef enum { PH_CONNECT, PH_TRANSFER, PH_FINISH } phase_t;
typedef enum { DM_NONE, DM_PASV, DM_PORT } dmode_t;

static state_t  state = ST_OFF;
static uint8_t  peer_ip[4];
static uint16_t peer_port;                  // the client's end of the control connection
static bool     log_on = false;             // 'ftp log on': show every command and reply on the consoles
static absolute_time_t next_poll, last_command;
static int      login_tries;
static bool     quitting;

static pwstore_t pw = { .name = "FTP", .tag = { 'F', 'P' }, .addr = FTP_EEPROM_ADDR };

// Control connection
static char     FTP_PSRAM line[320];
static size_t   line_len;
static bool     line_overflow;
static char     FTP_PSRAM ctl_out[768];     // replies waiting to go
static size_t   ctl_len, ctl_pos;

// Data connection and the transfer in progress
static dmode_t  dmode = DM_NONE;
static uint8_t  port_ip[4];
static uint16_t port_port;
static unsigned pasv_seq;
static op_t     op = OP_NONE;
static phase_t  phase;
static absolute_time_t op_deadline;
static uint32_t rest_offset;                // from REST, for the next RETR
static enum { LS_FOLDER, LS_ONE_FILE, LS_DONE } list_state;     // LIST: a folder, or one file's line
static bool     dir_open;
static uint32_t files_sent, files_received; // since the server started
static uint64_t bytes_sent, bytes_received;

static FIL      FTP_PSRAM file;
static DIR      FTP_PSRAM dir;
static FILINFO  FTP_PSRAM finfo;
static uint8_t  FTP_PSRAM dbuf[DATA_BUF];
static size_t   dlen, dpos;
static uint8_t  FTP_PSRAM sbuf[STORE_BUF];  // upload data waiting to be written to the card
static size_t   slen;
static char     FTP_PSRAM vcwd[VPATH_MAX];  // current folder, as the client sees it ("/", "/docs")
static char     FTP_PSRAM vpath[VPATH_MAX]; // the path a command names, likewise
static char     FTP_PSRAM rpath[VPATH_MAX + 16];    // ... and where that is on the card
static char     FTP_PSRAM rnfr[VPATH_MAX + 16];     // RNFR's file, waiting for RNTO
static bool     rnfr_set;

static const char *peer_text(void) {
    static char text[16];
    snprintf(text, sizeof text, "%u.%u.%u.%u", peer_ip[0], peer_ip[1], peer_ip[2], peer_ip[3]);
    return text;
}

// ---------------------------------------------------------------------------
// Replies on the control connection
// ---------------------------------------------------------------------------

static void ctl_flush(void) {
    while (ctl_pos < ctl_len) {
        size_t took = w5500_tcp_send(CTL, (const uint8_t *)ctl_out + ctl_pos, ctl_len - ctl_pos);
        if (took == 0) return;
        ctl_pos += took;
    }
    ctl_pos = ctl_len = 0;
}

static void ctl_text(const char *text) {
    size_t n = strlen(text);
    if (ctl_pos > 0 && ctl_pos == ctl_len) ctl_pos = ctl_len = 0;
    if (ctl_len + n > sizeof ctl_out) {         // no room: make some (the client should be reading)
        absolute_time_t limit = make_timeout_time_ms(500);
        while (ctl_pos < ctl_len && !time_reached(limit)) { ctl_flush(); sleep_ms(1); }
        if (ctl_pos < ctl_len) ctl_pos = ctl_len = 0;       // it isn't: drop what was waiting
    }
    if (n > sizeof ctl_out) n = sizeof ctl_out;
    memcpy(ctl_out + ctl_len, text, n);
    ctl_len += n;
}

static void reply(int code, const char *fmt, ...) {
    char buf[300];
    int n = snprintf(buf, sizeof buf, "%d ", code);
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf + n, sizeof buf - 3 - (size_t)n, fmt, args);
    va_end(args);
    if (log_on) console_notify(ANSI_GRAY "FTP > %s" ANSI_RESET "\n", buf);
    strcat(buf, "\r\n");
    ctl_text(buf);
}

// ---------------------------------------------------------------------------
// Paths: the client's "/" is FTP_ROOT on the card, and ".." can't climb out
// ---------------------------------------------------------------------------

// Work out the path 'arg' names (relative to the current folder unless it
// starts with a slash) into vpath, tidied: no "." or "..", no double slashes.
static bool resolve(const char *arg) {
    char parts[VPATH_MAX * 2 + 2];
    if (arg[0] == '/' || arg[0] == '\\') snprintf(parts, sizeof parts, "%s", arg);
    else snprintf(parts, sizeof parts, "%s/%s", vcwd, arg);

    size_t out = 0;
    vpath[0] = '\0';
    char *p = parts;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        char *name = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t n = (size_t)(p - name);
        if (n == 1 && name[0] == '.') continue;
        if (n == 2 && name[0] == '.' && name[1] == '.') {       // up one, but never above "/"
            while (out > 0 && vpath[out - 1] != '/') out--;
            if (out > 0) out--;
            vpath[out] = '\0';
            continue;
        }
        if (out + 1 + n >= VPATH_MAX) return false;
        vpath[out++] = '/';
        memcpy(vpath + out, name, n);
        out += n;
        vpath[out] = '\0';
    }
    if (out == 0) strcpy(vpath, "/");
    return true;
}

// vpath -> rpath (the real path on the card)
static void to_real(void) {
    if (vpath[0] == '/' && vpath[1] == '\0') strcpy(rpath, FTP_ROOT);
    else snprintf(rpath, sizeof rpath, "%s%s", FTP_ROOT, vpath);
}

// Resolve a command's argument to rpath; replies and returns false if it can't
static bool path_arg(const char *arg) {
    if (!fs_mounted()) { reply(550, "No SD card"); return false; }
    if (!resolve(arg)) { reply(553, "Path too long"); return false; }
    to_real();
    return true;
}

static bool is_root(void) { return vpath[0] == '/' && vpath[1] == '\0'; }

// ---------------------------------------------------------------------------
// Data connection
// ---------------------------------------------------------------------------

static void data_close(void) {
    w5500_tcp_disconnect(DAT);
    dmode = DM_NONE;
}

static void op_cleanup(void) {
    if (op == OP_RETR || op == OP_STOR) f_close(&file);
    if (dir_open) { f_closedir(&dir); dir_open = false; }
    op = OP_NONE;
    data_close();
}

static void op_fail(int code, const char *text) {
    op_cleanup();
    reply(code, "%s", text);
}

// Begin a transfer whose file or folder is already open
static void op_start(op_t what) {
    op = what;
    dlen = dpos = 0;
    slen = 0;
    if (dmode == DM_NONE) {
        // Neither PASV nor PORT was given. FTP's rule for that case: the data
        // goes to the address and port the control connection came from.
        memcpy(port_ip, peer_ip, 4);
        port_port = peer_port;
        dmode = DM_PORT;
    }
    reply(150, "Opening the data connection");
    if (dmode == DM_PORT) {
        ctl_flush();
        if (!w5500_tcp_connect(DAT, port_ip, port_port, FTP_PORT - 1, 3000)) {
            op_fail(425, "Can't connect to you for the data (a firewall? try passive mode)");
            return;
        }
        phase = PH_TRANSFER;
    } else {
        phase = PH_CONNECT;
        op_deadline = make_timeout_time_ms(DATA_CONNECT_MS);
    }
}

// One line of a folder listing, in the Unix "ls -l" style FTP clients expect
static size_t list_line(char *out, size_t max, const FILINFO *fi, bool names_only) {
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    if (names_only) return (size_t)snprintf(out, max, "%s\r\n", fi->fname);
    unsigned year = (fi->fdate >> 9) + 1980, mon = (fi->fdate >> 5) & 15, day = fi->fdate & 31;
    if (mon < 1 || mon > 12) mon = 1;
    if (day < 1) day = 1;
    char when[8];
    rtc_datetime_t now;
    // This year's files show the time; older ones the year (the usual "ls" rule)
    if (rtc_present() && !rtc_lost_power() && rtc_get(&now) && now.year == year)
        snprintf(when, sizeof when, "%02u:%02u", (unsigned)(fi->ftime >> 11), (unsigned)((fi->ftime >> 5) & 63));
    else
        snprintf(when, sizeof when, "%5u", year);
    bool d = (fi->fattrib & AM_DIR) != 0;
    return (size_t)snprintf(out, max, "%crw-r--r-- 1 shred shred %10llu %.3s %2u %s %s\r\n",
                            d ? 'd' : '-', (unsigned long long)(d ? 0 : fi->fsize),
                            months + (mon - 1) * 3, day, when, fi->fname);
}

// Put the next piece of outgoing data in dbuf. False = nothing more.
static bool fill_out(void) {
    dpos = 0;
    dlen = 0;
    if (op == OP_RETR) {
        UINT got = 0;
        if (f_read(&file, dbuf, DATA_BUF, &got) != FR_OK) return false;
        dlen = got;
        bytes_sent += got;
        return got > 0;
    }
    if (list_state == LS_ONE_FILE) {                // one file: finfo was filled when the command came
        list_state = LS_DONE;
        dlen = list_line((char *)dbuf, DATA_BUF, &finfo, op == OP_NLST);
        return true;
    }
    if (list_state == LS_DONE) return false;
    while (dlen + FF_LFN_BUF + 64 < DATA_BUF) {
        if (f_readdir(&dir, &finfo) != FR_OK || finfo.fname[0] == '\0') break;
        if (finfo.fattrib & (AM_HID | AM_SYS)) continue;
        dlen += list_line((char *)dbuf + dlen, DATA_BUF - dlen, &finfo, op == OP_NLST);
    }
    return dlen > 0;
}

static void op_done(void) {
    bool sent = (op != OP_STOR);
    if (op == OP_RETR) files_sent++;
    if (op == OP_STOR) files_received++;
    FRESULT r = FR_OK;
    if (op == OP_RETR || op == OP_STOR) r = f_close(&file);
    if (dir_open) { f_closedir(&dir); dir_open = false; }
    op = OP_NONE;
    data_close();
    if (!sent && r != FR_OK) reply(451, "The file could not be saved");
    else reply(226, "Transfer complete");
}

// Write the collected upload data to the card. False (and the transfer is
// ended) if the card refuses it.
static bool store_flush(void) {
    UINT put = 0;
    if (slen == 0) return true;
    FRESULT r = f_write(&file, sbuf, (UINT)slen, &put);
    bool ok = (r == FR_OK && put == slen);
    slen = 0;
    if (!ok) op_fail(452, "Write failed (card full?)");
    return ok;
}

// Work on the transfer for a short while
static void op_run(void) {
    uint8_t st = w5500_socket_status(DAT);
    if (phase == PH_CONNECT) {
        if (st == W5500_SOCK_ESTABLISHED) phase = PH_TRANSFER;
        else if (time_reached(op_deadline)) { op_fail(425, "No data connection arrived"); return; }
        else return;
    }
    absolute_time_t slice = make_timeout_time_us(SLICE_US);

    if (op == OP_STOR) {
        for (;;) {
            size_t got = w5500_tcp_recv(DAT, sbuf + slen, STORE_BUF - slen);
            if (got > 0) {
                slen += got;
                bytes_received += got;
                if (slen == STORE_BUF && !store_flush()) return;
            } else {
                st = w5500_socket_status(DAT);
                if (st != W5500_SOCK_ESTABLISHED) {             // the client has finished sending
                    if (w5500_tcp_available(DAT) > 0) continue; // ... but some is still in the chip
                    if (store_flush()) op_done();               // the last, partly filled piece
                    return;
                }
                return;                                         // nothing yet
            }
            if (time_reached(slice)) return;
        }
    }

    if (phase == PH_TRANSFER) {
        for (;;) {
            if (dpos < dlen) {
                size_t took = w5500_tcp_send(DAT, dbuf + dpos, dlen - dpos);
                if (took == 0) {
                    if (w5500_socket_status(DAT) != W5500_SOCK_ESTABLISHED) { op_fail(426, "Data connection closed"); return; }
                    return;                                     // the last piece hasn't been acknowledged yet
                }
                dpos += took;
            } else if (!fill_out()) {
                phase = PH_FINISH;
                op_deadline = make_timeout_time_ms(FINISH_MS);
                break;
            }
            if (time_reached(slice)) return;
        }
    }
    // PH_FINISH: the last piece must be acknowledged before the connection is closed
    if (!w5500_tcp_sending(DAT) || time_reached(op_deadline) ||
        w5500_socket_status(DAT) != W5500_SOCK_ESTABLISHED) op_done();
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

static void drop_client(const char *why);

static void cmd_pasv(bool extended) {
    uint8_t ip[4];
    uint16_t port = (uint16_t)(FTP_PASV_PORT_FIRST + (pasv_seq++ % 16));
    data_close();
    if (!w5500_tcp_listen(DAT, port)) { reply(425, "Can't open a data port"); return; }
    dmode = DM_PASV;
    w5500_get_ip(ip, NULL, NULL);
    if (extended) reply(229, "Entering Extended Passive Mode (|||%u|)", port);
    else reply(227, "Entering Passive Mode (%u,%u,%u,%u,%u,%u)", ip[0], ip[1], ip[2], ip[3], port >> 8, port & 255);
}

// PORT h1,h2,h3,h4,p1,p2  or  EPRT |1|h1.h2.h3.h4|port|
static void cmd_port(const char *arg, bool extended) {
    unsigned v[4], port = 0, hi = 0, lo = 0;
    bool ok;
    if (extended) {
        char d = arg[0];                            // the delimiter, normally '|'
        unsigned family = 0;
        char fmt[40];
        snprintf(fmt, sizeof fmt, "%c%%u%c%%u.%%u.%%u.%%u%c%%u%c", d, d, d, d);
        if (d && sscanf(arg + 1, "%u", &family) == 1 && family != 1) { reply(522, "Only IPv4 here: use (1)"); return; }
        ok = d && sscanf(arg, fmt, &family, &v[0], &v[1], &v[2], &v[3], &port) == 6;
    } else {
        ok = sscanf(arg, "%u,%u,%u,%u,%u,%u", &v[0], &v[1], &v[2], &v[3], &hi, &lo) == 6 && hi <= 255 && lo <= 255;
        port = hi << 8 | lo;
    }
    if (!ok || v[0] > 255 || v[1] > 255 || v[2] > 255 || v[3] > 255 || port == 0 || port > 65535) {
        reply(501, "Can't read that address");
        return;
    }
    // Data goes back to the machine that is connected, whatever address it
    // names: a PC behind address translation may give one the board can't
    // reach, and no other machine should be sent data
    data_close();
    memcpy(port_ip, peer_ip, 4);
    port_port = (uint16_t)port;
    dmode = DM_PORT;
    reply(200, "%s command successful", extended ? "EPRT" : "PORT");
}

static void cmd_list(const char *arg, bool names_only) {
    while (*arg == '-') {                           // "LIST -la": options mean nothing here
        while (*arg && *arg != ' ') arg++;
        while (*arg == ' ') arg++;
    }
    if (!path_arg(arg)) return;
    list_state = LS_FOLDER;
    FRESULT r = FR_OK;
    if (!is_root()) {
        r = f_stat(rpath, &finfo);
        if (r == FR_OK && !(finfo.fattrib & AM_DIR)) list_state = LS_ONE_FILE;
    }
    if (r == FR_OK && list_state == LS_FOLDER) {
        r = f_opendir(&dir, rpath);
        dir_open = (r == FR_OK);
    }
    if (r != FR_OK) { reply(550, "No such file or folder"); return; }
    op_start(names_only ? OP_NLST : OP_LIST);
}

static void cmd_retr(const char *arg) {
    if (!path_arg(arg)) return;
    if (f_stat(rpath, &finfo) != FR_OK || (finfo.fattrib & AM_DIR)) { reply(550, "No such file"); rest_offset = 0; return; }
    if (f_open(&file, rpath, FA_READ) != FR_OK) { reply(550, "Can't open the file"); rest_offset = 0; return; }
    if (rest_offset && f_lseek(&file, rest_offset) != FR_OK) { f_close(&file); reply(550, "Can't resume there"); rest_offset = 0; return; }
    rest_offset = 0;
    op_start(OP_RETR);
}

static void cmd_stor(const char *arg, bool append) {
    rest_offset = 0;
    if (!path_arg(arg)) return;
    if (is_root()) { reply(553, "A file name is needed"); return; }
    if (f_open(&file, rpath, FA_WRITE | (append ? FA_OPEN_APPEND : FA_CREATE_ALWAYS)) != FR_OK) {
        reply(553, "Can't create the file");
        return;
    }
    op_start(OP_STOR);
}

static void command(char *text) {
    char *arg = text;
    while (*arg && *arg != ' ') { *arg = (char)toupper((unsigned char)*arg); arg++; }
    if (*arg) *arg++ = '\0';
    while (*arg == ' ') arg++;
    const char *c = text;
    #define IS(name) (strcmp(c, name) == 0)
    if (log_on) console_notify(ANSI_GRAY "FTP < %s %s" ANSI_RESET "\n", c, strcmp(c, "PASS") == 0 ? "(hidden)" : arg);

    // ---- before logging in ----
    if (IS("QUIT")) { reply(221, "Goodbye"); quitting = true; return; }
    if (IS("NOOP")) { reply(200, "OK"); return; }
    if (IS("SYST")) { reply(215, "UNIX Type: L8"); return; }
    if (IS("FEAT")) {
        ctl_text("211-Features:\r\n SIZE\r\n MDTM\r\n REST STREAM\r\n PASV\r\n EPSV\r\n EPRT\r\n211 End\r\n");
        if (log_on) console_notify(ANSI_GRAY "FTP > 211 (feature list)" ANSI_RESET "\n");
        return;
    }
    if (IS("OPTS")) { reply(501, "Option not supported"); return; }
    if (IS("AUTH")) { reply(502, "No encryption: plain FTP only"); return; }
    if (IS("USER")) {
        if (strcasecmp(arg, "anonymous") == 0 || strcasecmp(arg, "ftp") == 0) reply(530, "Anonymous access is not allowed");
        else { state = ST_LOGIN; reply(331, "Password required"); }
        return;
    }
    if (IS("PASS")) {
        if (state == ST_READY) { reply(230, "Already logged in"); return; }
        if (pwstore_check(&pw, arg)) {
            state = ST_READY;
            strcpy(vcwd, "/");
            console_notify("FTP: %s logged in\n", peer_text());
            seclog(SEC_SIGNIN, "FTP: %s logged in", peer_text());
            reply(230, "Logged in. This is shred OS; / is the SD card's \\ftproot folder");
        } else {
            login_tries++;
            console_notify(ANSI_YELLOW "FTP: %s gave a wrong password (attempt %d of %d)" ANSI_RESET "\n",
                           peer_text(), login_tries, LOGIN_TRIES);
            seclog(SEC_FAIL, "FTP: %s gave a wrong password (attempt %d of %d)", peer_text(), login_tries, LOGIN_TRIES);
            if (login_tries >= LOGIN_TRIES) { reply(421, "Too many wrong passwords"); quitting = true; }
            else reply(530, "Wrong password");
        }
        memset(arg, 0, strlen(arg));
        return;
    }
    if (state != ST_READY) { reply(530, "Log in first (USER, then PASS)"); return; }

    // ---- logged in ----
    if (!IS("RNTO")) rnfr_set = false;
    if (IS("PWD") || IS("XPWD")) {
        reply(257, "\"%s\" is the current folder", vcwd);
    } else if (IS("CWD") || IS("XCWD") || IS("CDUP") || IS("XCUP")) {
        if (!path_arg((IS("CDUP") || IS("XCUP")) ? ".." : arg)) return;
        if (!is_root() && (f_stat(rpath, &finfo) != FR_OK || !(finfo.fattrib & AM_DIR))) { reply(550, "No such folder"); return; }
        strcpy(vcwd, vpath);
        reply(250, "Folder is now \"%s\"", vcwd);
    } else if (IS("TYPE")) {
        reply(200, "Type set (files are always sent as they are)");
    } else if (IS("MODE") || IS("STRU")) {
        if (toupper((unsigned char)arg[0]) == (IS("MODE") ? 'S' : 'F')) reply(200, "OK");
        else reply(504, "Not supported");
    } else if (IS("ALLO")) {
        reply(202, "No need");
    } else if (IS("PASV")) {
        cmd_pasv(false);
    } else if (IS("EPSV")) {
        cmd_pasv(true);
    } else if (IS("PORT")) {
        cmd_port(arg, false);
    } else if (IS("EPRT")) {
        cmd_port(arg, true);
    } else if (IS("LIST")) {
        cmd_list(arg, false);
    } else if (IS("NLST")) {
        cmd_list(arg, true);
    } else if (IS("RETR")) {
        cmd_retr(arg);
    } else if (IS("STOR")) {
        cmd_stor(arg, false);
    } else if (IS("APPE")) {
        cmd_stor(arg, true);
    } else if (IS("REST")) {
        rest_offset = (uint32_t)strtoul(arg, NULL, 10);
        reply(350, "Will start at byte %lu", (unsigned long)rest_offset);
    } else if (IS("SIZE") || IS("MDTM")) {
        if (!path_arg(arg)) return;
        if (is_root() || f_stat(rpath, &finfo) != FR_OK || (finfo.fattrib & AM_DIR)) { reply(550, "No such file"); return; }
        if (IS("SIZE")) reply(213, "%llu", (unsigned long long)finfo.fsize);
        else reply(213, "%04u%02u%02u%02u%02u%02u", (finfo.fdate >> 9) + 1980, (finfo.fdate >> 5) & 15, finfo.fdate & 31,
                   finfo.ftime >> 11, (finfo.ftime >> 5) & 63, (finfo.ftime & 31) * 2);
    } else if (IS("DELE")) {
        if (!path_arg(arg)) return;
        if (is_root() || f_stat(rpath, &finfo) != FR_OK || (finfo.fattrib & AM_DIR)) { reply(550, "No such file"); return; }
        if (f_unlink(rpath) == FR_OK) reply(250, "Deleted"); else reply(550, "Can't delete it");
    } else if (IS("RMD") || IS("XRMD")) {
        if (!path_arg(arg)) return;
        if (is_root() || f_stat(rpath, &finfo) != FR_OK || !(finfo.fattrib & AM_DIR)) { reply(550, "No such folder"); return; }
        if (f_unlink(rpath) == FR_OK) reply(250, "Folder removed"); else reply(550, "Can't remove it (is it empty?)");
    } else if (IS("MKD") || IS("XMKD")) {
        if (!path_arg(arg)) return;
        if (is_root()) { reply(550, "It already exists"); return; }
        if (f_mkdir(rpath) == FR_OK) reply(257, "\"%s\" created", vpath); else reply(550, "Can't create the folder");
    } else if (IS("RNFR")) {
        if (!path_arg(arg)) return;
        if (is_root() || f_stat(rpath, &finfo) != FR_OK) { reply(550, "No such file or folder"); return; }
        strcpy(rnfr, rpath);
        rnfr_set = true;
        reply(350, "Ready for the new name");
    } else if (IS("RNTO")) {
        if (!rnfr_set) { reply(503, "RNFR comes first"); return; }
        rnfr_set = false;
        if (!path_arg(arg)) return;
        if (is_root()) { reply(553, "A name is needed"); return; }
        if (f_rename(rnfr, rpath) == FR_OK) reply(250, "Renamed"); else reply(553, "Can't rename it");
    } else if (IS("ABOR")) {
        reply(226, "Nothing to stop");
    } else if (IS("STAT")) {
        reply(211, "shred OS FTP server, %s logged in", peer_text());
    } else if (IS("HELP")) {
        reply(214, "CWD PWD LIST NLST RETR STOR APPE DELE MKD RMD RNFR RNTO SIZE MDTM PASV PORT QUIT");
    } else {
        reply(502, "Command not supported");
    }
    #undef IS
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

static void start_listening(void) {
    if (w5500_present()) w5500_tcp_listen(CTL, FTP_PORT);
}

static void drop_client(const char *why) {
    bool was_in = (state == ST_READY);
    if (op != OP_NONE) op_cleanup(); else data_close();
    w5500_tcp_disconnect(CTL);
    state = ST_LISTEN;
    ctl_len = ctl_pos = 0;
    if (was_in) console_notify("FTP: %s disconnected%s%s\n", peer_text(), why ? ": " : "", why ? why : "");
    start_listening();
}

static void on_connect(void) {
    w5500_tcp_peer(CTL, peer_ip, &peer_port);
    if (log_on) console_notify(ANSI_GRAY "FTP: connection from %s port %u" ANSI_RESET "\n", peer_text(), peer_port);
    state = ST_LOGIN;
    line_len = 0;
    line_overflow = false;
    ctl_len = ctl_pos = 0;
    login_tries = 0;
    quitting = false;
    rnfr_set = false;
    rest_offset = 0;
    dmode = DM_NONE;
    op = OP_NONE;
    dir_open = false;
    strcpy(vcwd, "/");
    last_command = get_absolute_time();
    reply(220, "shred OS FTP server");
}

// Take in what the client has sent; run each complete line
static void receive(void) {
    uint8_t buf[64];
    while (op == OP_NONE && !quitting) {
        size_t got = w5500_tcp_recv(CTL, buf, sizeof buf);
        if (got == 0) return;
        for (size_t i = 0; i < got; i++) {
            char c = (char)buf[i];
            if (c == '\n') {
                line[line_len] = '\0';
                if (line_len > 0 && line[line_len - 1] == '\r') line[line_len - 1] = '\0';
                last_command = get_absolute_time();
                if (line_overflow) reply(500, "Line too long");
                else if (line[0] && op == OP_NONE && !quitting) command(line);
                line_len = 0;
                line_overflow = false;
            } else if ((uint8_t)c >= 0xF0) {
                // telnet control bytes (clients send them before ABOR): ignore
            } else if (line_len < sizeof line - 1) {
                line[line_len++] = c;
            } else {
                line_overflow = true;
            }
        }
    }
}

static bool can_use_bus(void) {
    return get_core_num() == 0 && !spibus_busy();
}

static void task(void) {
    uint8_t st = w5500_socket_status(CTL);
    if (state == ST_LISTEN) {
        next_poll = make_timeout_time_ms(POLL_IDLE_MS);
        if (st == W5500_SOCK_ESTABLISHED) on_connect();
        else if (st != W5500_SOCK_LISTEN) start_listening();    // closed (chip reset, failed connect): listen again
        return;
    }
    if (st != W5500_SOCK_ESTABLISHED) { drop_client(NULL); return; }

    ctl_flush();
    if (op != OP_NONE) {
        op_run();
        last_command = get_absolute_time();
    } else {
        receive();
    }
    ctl_flush();
    if (quitting && ctl_pos == ctl_len) {
        absolute_time_t limit = make_timeout_time_ms(300);      // let the goodbye be acknowledged
        while (w5500_tcp_sending(CTL) && !time_reached(limit)) sleep_ms(1);
        drop_client(login_tries >= LOGIN_TRIES ? "too many wrong passwords" : NULL);
        return;
    }
    if (absolute_time_diff_us(last_command, get_absolute_time()) > FTP_IDLE_MINUTES * 60LL * 1000000LL) {
        reply(421, "Idle too long");
        ctl_flush();
        drop_client("idle");
    }
}

void ftpd_task(void) {
    static bool busy = false;
    if (state == ST_OFF || busy || !can_use_bus()) return;
    if (state == ST_LISTEN && !time_reached(next_poll)) return;
    busy = true;
    task();
    busy = false;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void turn_on(void) {
    pwstore_load(&pw);
    if (!pwhash_selftest()) { printf(ANSI_RED "FTP not started: the password hashing self-test failed" ANSI_RESET "\n"); return; }
    if (!pw.set) {
        printf(ANSI_YELLOW "FTP not started: it needs a password." ANSI_RESET "\nSet one with 'ftp passwd', then 'ftp on'.\n");
        return;
    }
#ifndef FTPD_HOST_TEST
    if (!psramctl_ready()) { printf(ANSI_RED "FTP not started: it keeps its buffers in PSRAM, which wasn't found" ANSI_RESET "\n"); return; }
#endif
    bool folder = false;
    if (fs_mounted()) {
        FRESULT r = f_mkdir(FTP_ROOT);
        folder = (r == FR_OK || r == FR_EXIST);
    }
    if (state == ST_OFF && radio_socket() == FTP_SOCKET_DATA) {     // the radio has the data socket
        radio_stop();
        printf("(The radio stopped: FTP needs the network socket it was using.)\n");
    }
    if (state == ST_OFF) {
        seclog(SEC_CHANGE, "FTP server on (not encrypted)");
        state = ST_LISTEN;
        next_poll = get_absolute_time();
        start_listening();
    }
    printf("FTP server on, port %d, folder \\ftproot%s%s\n", FTP_PORT,
           folder ? "" : " (no SD card yet)", w5500_present() ? "" : " (no W5500 found yet)");
    printf(ANSI_YELLOW "Warning: FTP isn't secure. The password and the files cross the network\n"
           "unencrypted; use it only on a network you trust, and 'ftp off' when done." ANSI_RESET "\n");
}

static void turn_off(void) {
    if (state == ST_OFF) { printf("FTP server is off\n"); return; }
    if (state != ST_LISTEN) {
        reply(421, "Server turned off");
        ctl_flush();
        drop_client("server turned off");
    }
    w5500_socket_close(CTL);
    state = ST_OFF;
    printf("FTP server off\n");
    seclog(SEC_CHANGE, "FTP server off");
}

static void status(void) {
    pwstore_load(&pw);
    printf("FTP server   : ");
    switch (state) {
        case ST_OFF:    printf("off ('ftp on' starts it)\n"); break;
        case ST_LISTEN: printf(ANSI_BGREEN "on" ANSI_RESET ", port %d, no client%s\n", FTP_PORT,
                               net_ready() ? "" : " (the network has no address yet)"); break;
        case ST_LOGIN:  printf(ANSI_BGREEN "on" ANSI_RESET ", %s is logging in\n", peer_text()); break;
        case ST_READY:  printf(ANSI_BGREEN "on" ANSI_RESET ", %s logged in%s\n", peer_text(),
                               op == OP_RETR ? ", sending a file" : op == OP_STOR ? ", receiving a file" :
                               op != OP_NONE ? ", sending a listing" : ""); break;
    }
    if (!pwhash_selftest()) printf("Password     : " ANSI_RED "hashing self-test failed" ANSI_RESET " (FTP can't be used)\n");
    else if (pw.set) printf("Password     : set (salted hash, %lu iterations)\n", (unsigned long)pw.iterations);
    else printf("Password     : " ANSI_YELLOW "none" ANSI_RESET ": FTP won't start until 'ftp passwd' sets one\n");
    printf("User name    : any except \"anonymous\"\n");
    printf("Folder       : \\ftproot on the SD card (the client's \"/\")\n");
    printf("Sockets      : W5500 sockets %d (commands) and %d (data)\n", CTL, DAT);
    printf("Sent         : %lu file%s (%llu KB) since the server was turned on\n",
           (unsigned long)files_sent, files_sent == 1 ? "" : "s", (unsigned long long)(bytes_sent / 1024));
    printf("Received     : %lu file%s (%llu KB)\n",
           (unsigned long)files_received, files_received == 1 ? "" : "s", (unsigned long long)(bytes_received / 1024));
}

static void usage(void) {
    printf("Usage: ftp               status\n");
    printf("       ftp on            start the server on port %d (needs a password);\n", FTP_PORT);
    printf("                         put it in \\AUTOEXEC.BAT to start it at power-on\n");
    printf("       ftp off           stop it (a connected client is disconnected)\n");
    printf("       ftp kick          disconnect the client\n");
    printf("       ftp log on|off    show each FTP command and reply on the consoles\n");
    printf("       ftp passwd [N]    set or remove the password, kept as a salted hash\n");
    printf("                         in the EEPROM; N = hash iterations (default %d)\n", PWSTORE_ITERATIONS);
    printf("The client sees the SD card's \\ftproot folder. FTP isn't encrypted.\n");
}

// For 'security report'
bool ftpd_running(void) { return state != ST_OFF; }

uint32_t ftpd_iterations(void) {
    pwstore_load(&pw);
    return pw.set ? pw.iterations : 0;
}

// shredx's Settings: set or ("") remove the password; no password, no FTP
int ftpd_set_password(const char *text, char *msg, size_t n) {
    int r = pwstore_set(&pw, text, msg, n);
    if (r == PWSTORE_REMOVED && state != ST_OFF) turn_off();
    return r;
}

bool ftpd_handle(const char *cmd) {
    if (strncmp(cmd, "ftp", 3) != 0 || (cmd[3] != '\0' && cmd[3] != ' ')) return false;
    const char *arg = cmd + 3;
    while (*arg == ' ') arg++;
    if (*arg == '\0')                   status();
    else if (strcmp(arg, "on") == 0)    turn_on();
    else if (strcmp(arg, "off") == 0)   turn_off();
    else if (strncmp(arg, "passwd", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        const char *n = arg + 6;
        while (*n == ' ') n++;
        if (pwstore_command(&pw, "ftp", n) && state != ST_OFF) turn_off();     // no password, no FTP
    } else if (strcmp(arg, "log on") == 0 || strcmp(arg, "log off") == 0) {
        log_on = (arg[5] == 'n');
        printf("FTP log %s\n", log_on ? "on: every command and reply is shown here (passwords hidden)" : "off");
    } else if (strcmp(arg, "kick") == 0) {
        if (state != ST_LOGIN && state != ST_READY) printf("No client is connected\n");
        else {
            reply(421, "Disconnected by the console");
            ctl_flush();
            drop_client("kicked");
        }
    } else usage();
    return true;
}
