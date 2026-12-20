// 'security report': see security.h

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "remote.h"
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "fs.h"
#include "ftpd.h"
#include "httpd.h"
#include "login.h"
#include "net.h"
#include "rtc.h"
#include "seclog.h"
#include "telnetd.h"
#include "sshd.h"
#include "tls.h"
#include "w5500.h"
#include "security.h"

#ifdef SHRED_HOST
#define SEC_PSRAM
bool security_host_otp(uint32_t *critical, uint32_t *boot_flags0);     // the host test supplies these
#else
#include "hardware/regs/addressmap.h"
#include "hardware/regs/otp.h"
#include "hardware/regs/otp_data.h"
#include "pico/bootrom.h"
#include "psramctl.h"
#define SEC_PSRAM           __uninitialized_psram("security")   // internal RAM is scarce
#endif

#define GOOD_ITERATIONS     10000           // below this a password's hash is "light"
#define WRAP_COL            80
#define TEXT_COL            22              // where the descriptions start

// ---------------------------------------------------------------------------
// Output: to the console, and (during a report) a plain-text copy for the
// file in \Reports: no colors, Windows line endings
// ---------------------------------------------------------------------------

#define CAPTURE_MAX 16384
static char SEC_PSRAM capture[CAPTURE_MAX];
static int  capture_len;
static bool capturing;

static void capture_text(const char *t) {
    for (const char *p = t; *p && capture_len < CAPTURE_MAX - 2; p++) {
        if (*p == '\x1b') {                         // ESC [ ... letter: a color
            while (*p && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) p++;
            if (!*p) break;
            continue;
        }
        if (*p == '\n') capture[capture_len++] = '\r';
        capture[capture_len++] = *p;
    }
}

static int out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int out(const char *fmt, ...) {
    static char SEC_PSRAM text[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    fputs(text, stdout);
    if (capturing) capture_text(text);
    return n;
}

static int out_char(int c) {
    char t[2] = { (char)c, '\0' };
    out("%s", t);
    return c;
}

#define printf  out                                 // everything below prints through out()
#define putchar out_char

enum { OK, NOTE, WARN };
static int warns, notes, total_warns, total_notes;

// What \AUTOEXEC.BAT starts at power-on
static struct { bool read, telnet, ftp, web, ssh; char web_line[24]; } boot;

// Print text from column 'col' onwards, wrapping at word breaks
static void wrapped(int col, const char *text) {
    int at = col;
    const char *p = text;
    while (*p) {
        const char *w = p;
        while (*w && *w != ' ') w++;
        int len = (int)(w - p);
        if (at > col && at + 1 + len > WRAP_COL) {
            printf("\n%*s", col, "");
            at = col;
        } else if (at > col) {
            putchar(' ');
            at++;
        }
        printf("%.*s", len, p);
        at += len;
        p = w;
        while (*p == ' ') p++;
    }
    putchar('\n');
}

// One finding: its level, what it is about, what was found, and what to do
static void finding(int level, const char *topic, const char *what, const char *advice, ...) {
    static const char *const tag[] = { ANSI_BGREEN "OK  " ANSI_RESET, ANSI_BBLUE "NOTE" ANSI_RESET, ANSI_YELLOW "WARN" ANSI_RESET };
    if (level == WARN) warns++;
    if (level == NOTE) notes++;
    printf("  %s  %-14s", tag[level], topic);
    wrapped(TEXT_COL, what);
    if (advice) {
        char text[240];
        va_list ap;
        va_start(ap, advice);
        vsnprintf(text, sizeof text, advice, ap);
        va_end(ap);
        printf("%*s-> ", TEXT_COL - 3, "");
        wrapped(TEXT_COL, text);
    }
}

static void read_autoexec(void) {
    memset(&boot, 0, sizeof boot);
    static FIL SEC_PSRAM f;                         // off core 0's 4 KB stack
    if (!fs_mounted() || f_open(&f, "/AUTOEXEC.BAT", FA_READ) != FR_OK) return;
    boot.read = true;
    static char SEC_PSRAM text[2048];               // the start of the file is enough
    UINT got = 0;
    f_read(&f, text, sizeof text - 1, &got);
    f_close(&f);
    text[got] = '\0';
    for (char *line = text, *next; line && *line; line = next) {
        next = strpbrk(line, "\r\n");
        if (next) { *next++ = '\0'; }
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '@') p++;
        for (char *q = p; *q; q++) *q = (char)tolower((unsigned char)*q);
        char *e = p + strlen(p);
        while (e > p && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = '\0';
        if (strncmp(p, "telnet on", 9) == 0) boot.telnet = true;
        else if (strncmp(p, "ssh on", 6) == 0) boot.ssh = true;
        else if (strncmp(p, "ftp on", 6) == 0) boot.ftp = true;
        else if (strncmp(p, "web on", 6) == 0) { boot.web = true; snprintf(boot.web_line, sizeof boot.web_line, "%.23s", p); }
    }
}

static void check_password(const char *service, const char *cmd, uint32_t iterations) {
    char what[120];
    if (iterations == 0) return;                    // none: the service won't start, which is safe
    if (iterations >= GOOD_ITERATIONS) return;
    snprintf(what, sizeof what, "%s's password hash uses %lu iterations: a copy of the EEPROM can be guessed against quickly",
             service, (unsigned long)iterations);
    finding(NOTE, "Password", what, "'%s passwd %d' sets it again with more (logging in takes a little longer)", cmd, GOOD_ITERATIONS * 2);
}

static void check_telnet(void) {
    bool on = telnetd_running();
    if (!on && !boot.telnet) { finding(OK, "Telnet", "off", NULL); return; }
    finding(WARN, "Telnet", on ? "on, and not encrypted: the password and everything typed cross the network readable. "
                                 "After 3 wrong passwords a client can simply connect again."
                               : "off now, but \\AUTOEXEC.BAT turns it on at power-on",
            "'telnet off'%s; 'ssh on' gives the same console encrypted",
            boot.telnet ? ", and take 'telnet on' out of \\AUTOEXEC.BAT" : "");
}

static void check_ssh(void) {
    bool on = sshd_running();
    if (!on) { finding(OK, "SSH", boot.ssh ? "off now; \\AUTOEXEC.BAT starts it (encrypted)" : "off", NULL); return; }
    char what[160];
    snprintf(what, sizeof what, "on, encrypted (ChaCha20-Poly1305 or AES-GCM); password sign-in, 3 tries a connection. "
             "Host key %s", sshd_fingerprint());
    finding(OK, "SSH", what, NULL);
    finding(NOTE, "SSH files", "SFTP reaches the whole SD card, \\AUTOEXEC.BAT, \\CONFIG and programs included: "
                               "anyone with the SSH password can change what runs (each change is in the security log)", NULL);
}

static void check_ftp(void) {
    bool on = ftpd_running();
    if (!on && !boot.ftp) { finding(OK, "FTP", "off", NULL); return; }
    finding(WARN, "FTP", on ? "on, and not encrypted: the password and the files cross the network readable. "
                              "Wrong passwords aren't limited."
                            : "off now, but \\AUTOEXEC.BAT turns it on at power-on",
            "'ftp off' when you aren't moving files%s; the web Files tab over HTTPS can move them encrypted",
            boot.ftp ? ", and take 'ftp on' out of \\AUTOEXEC.BAT" : "");
}

static void check_web(void) {
    int m = httpd_mode();
    bool boot_plain = boot.web && !strstr(boot.web_line, "https");
    bool boot_both = boot.web && strstr(boot.web_line, "both");
    if (m == 0 && !boot.web) { finding(OK, "Web server", "off", NULL); return; }
    if (m == WEB_HTTP || (m == 0 && boot_plain && !boot_both)) {
        finding(WARN, "Web server", m ? "on with plain HTTP: the browser sends the web password with every request, readable on the network"
                                      : "off now, but \\AUTOEXEC.BAT starts it with plain HTTP",
                "'web on https' instead%s", boot.web ? ", and change \\AUTOEXEC.BAT to match" : "");
    } else if (m == (WEB_HTTP | WEB_HTTPS) || (m == 0 && boot_both)) {
        finding(WARN, "Web server", "HTTPS, but plain HTTP is still served on port 80, and the same password works there",
                "'web on https' once your bookmarks use https://%s", boot.web ? " (and in \\AUTOEXEC.BAT)" : "");
    } else {
        finding(OK, "Web server", m ? "HTTPS only (encrypted on core 1)" : "off now; \\AUTOEXEC.BAT starts it with HTTPS", NULL);
    }
    finding(NOTE, "File manager", "the web Files tab reaches the whole SD card, \\AUTOEXEC.BAT, \\CONFIG and programs "
                                  "included: anyone with the web password can change what runs", NULL);
    finding(NOTE, "Web sign-in", "a browser keeps sending the password until it is closed: there's no sign-out "
                                 "or time limit", "close the browser when you're done on a shared PC");
    if (remote_allowed())
        finding(NOTE, "Remote control", "on: with the web password, the Screen tab can use the HDMI screen's keyboard and "
                                        "mouse, a locked screen's included", "'web remote off' when it isn't needed");
    else finding(OK, "Remote control", "off", NULL);
}

static void check_cert(void) {
    tls_cert_status_t st;
    if (!tls_cert_status(&st)) { finding(WARN, "Certificate", "couldn't be checked (core 1 didn't answer)", NULL); return; }
    bool https = (httpd_mode() & WEB_HTTPS) || (boot.web && (strstr(boot.web_line, "https") || strstr(boot.web_line, "both")));
    if (!st.have_key) {
        if (https) finding(NOTE, "Certificate", "none yet", "'web on https' makes a key and a self-signed certificate");
        return;
    }
    if (!st.have_cert) {
        finding(WARN, "Certificate", "the key is there, but " TLS_CERT_FILE " is missing or doesn't match it", "'cert' shows why; 'cert new' starts again");
        return;
    }
    if (st.clock_set && st.days_left < 0) {
        finding(WARN, "Certificate", "expired: browsers refuse it", st.self_signed ? "'cert new' makes a new one" : "have your certificate authority sign a new one ('cert csr')");
    } else if (st.clock_set && st.days_left < 30) {
        char what[80];
        snprintf(what, sizeof what, "expires in %d days", st.days_left);
        finding(WARN, "Certificate", what, st.self_signed ? "'cert new' makes a new one (browsers will ask again)" : "have your certificate authority sign a new one ('cert csr')");
    } else if (!st.names_address) {
        finding(WARN, "Certificate", "it doesn't name the board's current address, so browsers will warn",
                st.self_signed ? "'web on https' again makes a new one for the address (or give the board a fixed address with 'net ip')"
                               : "use a name the certificate lists, or have a new one signed ('cert csr')");
    } else if (st.self_signed) {
        finding(NOTE, "Certificate", "self-signed: a browser can't tell it from an impostor's by itself",
                "the first time a browser asks, compare its fingerprint with 'cert'; or sign it with your own certificate authority ('cert csr')");
    } else {
        finding(OK, "Certificate", "signed by your certificate authority, and in date", NULL);
    }
}

// ---------------------------------------------------------------------------
// The chip's own protections (RP2350 OTP: written once, can't be undone)
// ---------------------------------------------------------------------------

#ifndef SHRED_HOST
// OTP_CRITICAL holds what CRIT1 set at power-on. BOOT_FLAGS0 is kept three
// times over (rows 0x48-0x4A); each bit is what two of the three copies say.
static bool read_otp(uint32_t *critical, uint32_t *boot_flags0) {
    *critical = *(volatile uint32_t *)(OTP_BASE + OTP_CRITICAL_OFFSET);
    uint32_t rows[3];
    otp_cmd_t cmd = { .flags = OTP_DATA_BOOT_FLAGS0_ROW };      // raw: 4 bytes a row, the low 24 bits
    if (rom_func_otp_access((uint8_t *)rows, sizeof rows, cmd) != BOOTROM_OK) return false;
    *boot_flags0 = ((rows[0] & rows[1]) | (rows[1] & rows[2]) | (rows[0] & rows[2])) & 0xFFFFFF;
    return true;
}
#define OTP_SECURE_BOOT     OTP_CRITICAL_SECURE_BOOT_ENABLE_BITS
#define OTP_DEBUG_OFF       OTP_CRITICAL_DEBUG_DISABLE_BITS
#define OTP_SDEBUG_OFF      OTP_CRITICAL_SECURE_DEBUG_DISABLE_BITS
#define OTP_GLITCH          OTP_CRITICAL_GLITCH_DETECTOR_ENABLE_BITS
#define OTP_NO_USB_MSD      OTP_DATA_BOOT_FLAGS0_DISABLE_BOOTSEL_USB_MSD_IFC_BITS
#define OTP_NO_USB_PICOBOOT OTP_DATA_BOOT_FLAGS0_DISABLE_BOOTSEL_USB_PICOBOOT_IFC_BITS
#define OTP_NO_UART_BOOT    OTP_DATA_BOOT_FLAGS0_DISABLE_BOOTSEL_UART_BOOT_BITS
#else
static bool read_otp(uint32_t *critical, uint32_t *boot_flags0) { return security_host_otp(critical, boot_flags0); }
#define OTP_SECURE_BOOT     0x01u
#define OTP_SDEBUG_OFF      0x02u
#define OTP_DEBUG_OFF       0x04u
#define OTP_GLITCH          0x10u
#define OTP_NO_USB_MSD      0x20000u
#define OTP_NO_USB_PICOBOOT 0x40000u
#define OTP_NO_UART_BOOT    0x80000u
#endif

static void check_chip(void) {
    uint32_t crit, flags;
    if (!read_otp(&crit, &flags)) {
        finding(NOTE, "Chip (OTP)", "its boot settings couldn't be read", NULL);
        return;
    }
    if (crit & OTP_SECURE_BOOT)
        finding(OK, "Secure boot", "on: the chip only runs firmware signed with your key", NULL);
    else
        finding(WARN, "Secure boot", "off: the chip runs any firmware, so someone with the board can load their own "
                                     "(and with it read the EEPROM, the card and the network)",
                "sign your builds and turn secure boot on in OTP; it can't be undone, so try it on a spare board first");
    bool usb_boot = !(flags & OTP_NO_USB_MSD) || !(flags & OTP_NO_USB_PICOBOOT);
    if (!usb_boot)
        finding(OK, "BOOTSEL", "USB boot is off", NULL);
    else
        finding((crit & OTP_SECURE_BOOT) ? NOTE : WARN, "BOOTSEL",
                (crit & OTP_SECURE_BOOT) ? "USB boot is on: with secure boot it only takes signed firmware, but picotool can still read the flash"
                                         : "USB boot is on: hold BOOTSEL at power-on and anyone can read the flash with picotool, or replace the firmware",
                "OTP BOOT_FLAGS0 can turn off the USB drive and PICOBOOT (keep a way to update, such as signed images)");
    if ((crit & OTP_DEBUG_OFF) && (crit & OTP_SDEBUG_OFF))
        finding(OK, "Debug (SWD)", "off", NULL);
    else
        finding(WARN, "Debug (SWD)", "on: a debug probe on SWCLK/SWDIO can read and change everything, the flash and RAM included",
                "OTP can turn it off (DEBUG_DISABLE), or leave it on but locked to a key; can't be undone");
    if (crit & OTP_GLITCH)
        finding(OK, "Glitch guard", "on: tampering with the supply or clock resets the chip", NULL);
    else
        finding(NOTE, "Glitch guard", "off: voltage or clock glitching could make the chip skip a check",
                "turn the glitch detectors on in OTP together with secure boot");
}

static void check_address(void) {
    if (!net_ready()) return;
    uint8_t ip[4];
    w5500_get_ip(ip, NULL, NULL);
    bool private_ip = ip[0] == 10 || (ip[0] == 172 && (ip[1] & 0xF0) == 16) || (ip[0] == 192 && ip[1] == 168) ||
                      ip[0] == 127 || (ip[0] == 169 && ip[1] == 254) || (ip[0] == 100 && (ip[1] & 0xC0) == 64);
    if (!private_ip)
        finding(WARN, "Address", "a public internet address: anyone on the internet can reach the board's services",
                "put it behind a router or firewall");
    else
        finding(NOTE, "Address", "private (local network only)",
                "don't forward router ports to it; a network of its own (a VLAN for devices) keeps it away from your PCs");
}

// ---------------------------------------------------------------------------
// Layout: a title, a heading per section, and a summary table
// ---------------------------------------------------------------------------

#define RULE_WIDTH  78
static struct { const char *name; int warns, notes; } parts[2];
static int nparts;

static void rule(char c) {
    printf("  ");
    for (int i = 0; i < RULE_WIDTH - 2; i++) putchar(c);
    putchar('\n');
}

static void section(const char *title) {
    printf("\n  " ANSI_BOLD ANSI_BCYAN "%s" ANSI_RESET "\n", title);
    rule('-');
    warns = notes = 0;
}

static void section_end(const char *name) {
    parts[nparts].name = name;
    parts[nparts].warns = warns;
    parts[nparts].notes = notes;
    nparts++;
    total_warns += warns;
    total_notes += notes;
}

// "3 warnings" in yellow (green when none), "2 notes" in blue, each padded to line up
static void counts(int w, int n) {
    char a[16], b[16];
    snprintf(a, sizeof a, "%d warning%s", w, w == 1 ? "" : "s");
    snprintf(b, sizeof b, "%d note%s", n, n == 1 ? "" : "s");
    printf("%s%-12s" ANSI_RESET "  " ANSI_BBLUE "%s" ANSI_RESET "\n", w ? ANSI_YELLOW : ANSI_BGREEN, a, b);
}

static void title(void) {
    rtc_datetime_t t;
    char when[32] = "";
    if (rtc_present() && !rtc_lost_power() && rtc_get(&t))
        snprintf(when, sizeof when, "%04u-%02u-%02u %02u:%02u", t.year, t.month, t.day, t.hour, t.minute);
    printf("\n  " ANSI_BOLD "SECURITY REPORT" ANSI_RESET);
    char right[64];
    int n = snprintf(right, sizeof right, "shred OS " CURRENT_BUILD_VERSION "%s%s", when[0] ? "  " : "", when);
    printf("%*s%s\n", RULE_WIDTH - 17 - n, "", right);
    rule('=');
}

static void summary(void) {
    printf("\n  " ANSI_BOLD ANSI_BCYAN "SUMMARY" ANSI_RESET "\n");
    rule('-');
    for (int i = 0; i < nparts; i++) {
        printf("  %-26s", parts[i].name);
        counts(parts[i].warns, parts[i].notes);
    }
    printf("  %-26s", "");
    for (int i = 0; i < 24; i++) putchar('-');
    putchar('\n');
    printf("  " ANSI_BOLD "%-26s" ANSI_RESET, "Total");
    counts(total_warns, total_notes);
    rule('=');
    if (total_warns) printf("  Work through the " ANSI_YELLOW "WARN" ANSI_RESET " lines first; each has a -> with what to do.\n");
    else             printf("  " ANSI_BGREEN "No warnings." ANSI_RESET " The notes are worth a look, but nothing needs fixing.\n");
}

static void report(void) {
    total_warns = total_notes = 0;
    nparts = 0;
    read_autoexec();
    title();

    section("FROM THE NETWORK");
    check_telnet();
    check_ssh();
    check_ftp();
    check_web();
    check_cert();
    check_password("Telnet", "telnet", telnetd_iterations());
    check_password("SSH", "ssh", sshd_iterations());
    check_password("FTP", "ftp", ftpd_iterations());
    check_password("Web", "web", httpd_iterations());
    check_address();
    static FILINFO SEC_PSRAM fi;
    if (fs_mounted() && f_stat("/CONFIG/SCHEDULE.CFG", &fi) == FR_OK && fi.fsize > 0)
        finding(NOTE, "Scheduler", "tasks run commands unattended", "'sched' lists them: check you know each one");
    bool clock_ok = rtc_present() && !rtc_lost_power();
    if (!clock_ok) finding(NOTE, "Clock", "not set: certificate dates and the times in messages can't be trusted",
                           "'ntp' sets it (put it in \\AUTOEXEC.BAT)");
    int failed = seclog_failures();
    if (failed) {
        char what[96];
        snprintf(what, sizeof what, "%d wrong password%s since start-up", failed, failed == 1 ? "" : "s");
        finding(failed >= 10 ? WARN : NOTE, "Sign-ins", what, "'security log' shows when, where from and for what");
    } else {
        finding(OK, "Sign-ins", "no wrong passwords since start-up", NULL);
    }
    long log_bytes, old_bytes;
    char oldest[24], what[160];
    if (seclog_status(&log_bytes, &old_bytes, oldest, sizeof oldest)) {
        snprintf(what, sizeof what, "%ld KB in \\Reports\\security.log%s; it keeps at most %d KB%s%s",
                 (log_bytes + 1023) / 1024, old_bytes ? " (and security.old)" : "", 2 * SECLOG_MAX_BYTES / 1024,
                 oldest[0] ? ", back to " : "", oldest);
        finding(OK, "Security log", what, NULL);
    } else {
        finding(NOTE, "Security log", "no SD card: events wait in memory (the last 32)", NULL);
    }
    if (!boot.read) printf("  " ANSI_GRAY "(no \\AUTOEXEC.BAT%s)" ANSI_RESET "\n", fs_mounted() ? "" : ": no SD card");
    section_end("From the network");

    section("WITH THE BOARD IN HAND");
    if (!login_enabled()) {
        finding(WARN, "Local login", "off: the USB serial port, the USB keyboard and the HDMI console give full control "
                                     "without a password", "'login passwd', then 'login on'");
    } else {
        finding(OK, "Local login", "on: the USB serial and HDMI consoles ask for the password", NULL);
        if (login_idle_minutes() == 0)
            finding(NOTE, "Idle lock", "off: a console left signed in stays open", "'login idle 15' locks it after 15 minutes without a key");
        check_password("Console", "login", login_iterations());
    }
    finding(NOTE, "SD card", "removable: on any PC, \\AUTOEXEC.BAT, the programs and \\CONFIG can be read or changed", NULL);
    finding(NOTE, "EEPROM", "the HTTPS key and the password hashes can be read from its I2C pins",
            "a secure element (ATECC608 or OPTIGA Trust M) on a future board revision keeps the key inside it");
    check_chip();
    section_end("With the board in hand");

    summary();
}

// ---------------------------------------------------------------------------
// The report's file, and the log
// ---------------------------------------------------------------------------

static FIL SEC_PSRAM rfile;

// \Reports\security-report-2026-12-15-2005.txt (-2, -3... if that minute
// already has one); without a set clock, security-report-undated-1.txt, ...
static bool save_report(char *name, size_t n) {
    if (!fs_mounted()) return false;
    f_mkdir(SECLOG_DIR);
    rtc_datetime_t t;
    bool dated = rtc_present() && !rtc_lost_power() && rtc_get(&t);
    static FILINFO SEC_PSRAM fi;
    for (int k = 1; k < 100; k++) {
        char suffix[8] = "";
        if (dated && k > 1) snprintf(suffix, sizeof suffix, "-%d", k);
        if (dated) snprintf(name, n, SECLOG_DIR "/security-report-%04u-%02u-%02u-%02u%02u%s.txt",
                            t.year, t.month, t.day, t.hour, t.minute, suffix);
        else       snprintf(name, n, SECLOG_DIR "/security-report-undated-%d.txt", k);
        if (f_stat(name, &fi) == FR_NO_FILE) break;
    }
    if (f_open(&rfile, name, FA_WRITE | FA_CREATE_NEW) != FR_OK) return false;
    UINT put;
    FRESULT r = f_write(&rfile, capture, (UINT)capture_len, &put);
    FRESULT c = f_close(&rfile);
    return r == FR_OK && c == FR_OK && put == (UINT)capture_len;
}

static void report_and_save(void) {
    capture_len = 0;
    capturing = true;
    report();
    capturing = false;
    char name[96];
    if (save_report(name, sizeof name)) {
        for (char *p = name; *p; p++) if (*p == '/') *p = '\\';
        printf("  " ANSI_GRAY "Saved to %s" ANSI_RESET "\n", name);
        seclog(SEC_REPORT, "security report: %d warning%s, %d note%s, saved as %s",
               total_warns, total_warns == 1 ? "" : "s", total_notes, total_notes == 1 ? "" : "s", name);
    } else {
        printf("  " ANSI_YELLOW "Not saved: %s" ANSI_RESET "\n", fs_mounted() ? "writing to the SD card failed" : "no SD card");
        seclog(SEC_REPORT, "security report: %d warnings, %d notes (not saved)", total_warns, total_notes);
    }
}

// The last 'want' lines of the log (wrong passwords in yellow)
static void show_log(int want) {
    bool written = seclog_flush();                  // what's queued goes in first
    if (!fs_mounted()) { printf("No SD card: the log can't be read (events wait in memory)\n"); return; }
    if (f_open(&rfile, SECLOG_FILE, FA_READ) != FR_OK) { printf("No security log yet (" SECLOG_FILE ")\n"); return; }
    FSIZE_t size = f_size(&rfile), from = size > CAPTURE_MAX - 1 ? size - (CAPTURE_MAX - 1) : 0;
    UINT got = 0;
    f_lseek(&rfile, from);
    f_read(&rfile, capture, CAPTURE_MAX - 1, &got);
    f_close(&rfile);
    capture[got] = '\0';
    // where each whole line starts (after a cut, the first part line is skipped)
    char *p = capture;
    if (from > 0) { char *nl = strchr(p, '\n'); p = nl ? nl + 1 : capture + got; }
    if (want > 500) want = 500;
    static int SEC_PSRAM starts[500];
    int count = 0;
    for (char *q = p; *q; ) {
        starts[count % want] = (int)(q - capture);
        count++;
        char *nl = strchr(q, '\n');
        if (!nl) break;
        q = nl + 1;
    }
    int first = count > want ? count - want : 0;
    for (int k = first; k < count; k++) {
        char *line = capture + starts[k % want];
        int len = 0;
        while (line[len] && line[len] != '\n' && line[len] != '\r') len++;
        if (!len) continue;
        bool fail = strstr(line, "  FAIL ") && strstr(line, "  FAIL ") < line + len;
        printf("%s%.*s%s\n", fail ? ANSI_YELLOW : "", len, line, fail ? ANSI_RESET : "");
    }
    printf(ANSI_GRAY "\\Reports\\security.log, %lu bytes%s" ANSI_RESET "\n", (unsigned long)size,
           written ? "" : " (some events not written yet)");
}

static void usage(void) {
    printf("Usage: security report   check the network services, passwords, HTTPS\n");
    printf("                         certificate and start-up settings, with advice;\n");
    printf("                         a copy is saved in \\Reports\n");
    printf("       security log [N]  the last N lines of the security log (default 20):\n");
    printf("                         sign-ins, wrong passwords, locks, changed settings\n");
}

bool security_handle(const char *line) {
    if (strncmp(line, "security", 8) != 0 || (line[8] != '\0' && line[8] != ' ')) return false;
    const char *arg = line + 8;
    while (*arg == ' ') arg++;
    if (strcmp(arg, "report") == 0) report_and_save();
    else if (strncmp(arg, "log", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ')) {
        int n = arg[3] ? atoi(arg + 4) : 20;
        show_log(n > 0 ? n : 20);
    } else usage();
    return true;
}
