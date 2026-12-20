// Login for the local consoles. See login.h.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "console.h"
#include "eeprom.h"
#include "pwstore.h"
#include "seclog.h"
#include "login.h"
#include "credstore.h"

static pwstore_t pw = { .name = "Console", .tag = { 'L', 'P' }, .addr = LOGIN_EEPROM_ADDR };

// Settings record: "LG", version 1, flags (bit 0: on), idle minutes, 2 spare, check
#define SET_LEN 8
static bool    loaded, on;
static uint8_t idle_min = LOGIN_IDLE_DEFAULT;
static int     wrong;
static absolute_time_t paused_until;

static uint8_t set_check(const uint8_t *r) {
    uint8_t c = 0xA5;
    for (int i = 0; i < SET_LEN - 1; i++) c ^= r[i];
    return c;
}

static void load(void) {
    if (loaded) return;
    loaded = true;
    uint8_t r[SET_LEN];
    if (eeprom_present() && eeprom_read(LOGIN_SET_ADDR, r, sizeof r) &&
        r[0] == 'L' && r[1] == 'G' && r[2] == 1 && r[SET_LEN - 1] == set_check(r)) {
        on = r[3] & 1;
        idle_min = r[4];
    }
    pwstore_load(&pw);
    if (on && !pw.set) on = false;          // no usable password: can't be on (or nobody could get in)
}

static bool save(void) {
    uint8_t r[SET_LEN] = { 'L', 'G', 1, (uint8_t)(on ? 1 : 0), idle_min, 0, 0, 0 }, back[SET_LEN];
    r[SET_LEN - 1] = set_check(r);
    return eeprom_present() && eeprom_write(LOGIN_SET_ADDR, r, sizeof r) &&
           eeprom_read(LOGIN_SET_ADDR, back, sizeof back) && memcmp(r, back, sizeof r) == 0;
}

bool     login_enabled(void)      { load(); return on; }
bool     login_lockable(int s)    { return s == CONSOLE_SERIAL || s == CONSOLE_LOCAL; }
uint32_t login_idle_ms(void)      { load(); return on ? (uint32_t)idle_min * 60000u : 0; }
bool     login_password_set(void) { load(); return pw.set; }
uint32_t login_iterations(void)   { load(); return pw.set ? pw.iterations : 0; }
int      login_idle_minutes(void) { load(); return idle_min; }

static const char *where(int session) {
    return session == CONSOLE_SERIAL ? "the USB serial console" : "the HDMI console";
}

int login_try(int session, const char *typed, int *wait_s) {
    load();
    *wait_s = 0;
    if (!time_reached(paused_until)) {
        *wait_s = (int)((absolute_time_diff_us(get_absolute_time(), paused_until) + 999999) / 1000000);
        return LOGIN_WAIT;
    }
    bool ok = pw.set && strlen(typed) <= PWSTORE_PASSWORD_MAX && pwstore_check(&pw, typed);
    if (ok) {
        wrong = 0;
        credstore_login(typed);                     // (unlocks the AI key, if one is stored)
        console_notify("Login: signed in on %s\n", where(session));
        seclog(SEC_SIGNIN, "Console: signed in on %s", where(session));
        return LOGIN_OK;
    }
    wrong++;
    seclog(SEC_FAIL, "Console: wrong password on %s (attempt %d of %d)", where(session), wrong, LOGIN_TRIES);
    console_notify(ANSI_YELLOW "Login: wrong password on %s (attempt %d of %d)" ANSI_RESET "\n",
                   where(session), wrong, LOGIN_TRIES);
    if (wrong >= LOGIN_TRIES) {
        wrong = 0;
        paused_until = make_timeout_time_ms(LOGIN_PAUSE_MS);
        console_notify(ANSI_YELLOW "Login: no passwords will be checked for %d seconds" ANSI_RESET "\n", LOGIN_PAUSE_MS / 1000);
        seclog(SEC_FAIL, "Console: too many wrong passwords, checks paused for %d seconds", LOGIN_PAUSE_MS / 1000);
        *wait_s = LOGIN_PAUSE_MS / 1000;
        return LOGIN_WAIT;
    }
    return LOGIN_WRONG;
}

// The console password, checked without signing anyone in (credstore.c)
bool login_check_password(const char *typed) {
    load();
    return pw.set && strlen(typed) <= PWSTORE_PASSWORD_MAX && pwstore_check(&pw, typed);
}

void login_start(void) {
    load();
#ifdef LOGIN_RECOVERY
    if (on) printf(ANSI_YELLOW "Login is on, but this is a LOGIN_RECOVERY build: the consoles stay unlocked\n"
                   "('login off' turns it off)" ANSI_RESET "\n");
    return;
#endif
    if (!on) return;
    console_lock(CONSOLE_SERIAL, NULL);             // the start-up messages come back after signing in
    console_lock(CONSOLE_LOCAL, NULL);
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

// Settings: set or remove the password (like 'login passwd'). Removing it
// turns the login off.
int login_set_password(const char *text, char *msg, size_t n) {
    load();
    int r = pwstore_set(&pw, text, msg, n);
    pwstore_load(&pw);
    if (r == PWSTORE_REMOVED && on) {
        on = false;
        save();
        for (int s = CONSOLE_SERIAL; s <= CONSOLE_LOCAL; s++) console_unlock(s);
        seclog(SEC_CHANGE, "Console login off (password removed)");
    }
    return r;
}

static void status(void) {
    load();
    printf("Console login: %s\n", on ? ANSI_BGREEN "on" ANSI_RESET " (USB serial and HDMI ask for the password)"
                                     : ANSI_YELLOW "off" ANSI_RESET " (anyone at the USB serial port or keyboard has full control)");
    if (pw.set) printf("Password     : set (salted hash, %lu iterations, in the EEPROM)\n", (unsigned long)pw.iterations);
    else        printf("Password     : none ('login passwd' sets one)\n");
    if (idle_min) printf("Idle lock    : after %u minute%s without a key\n", idle_min, idle_min == 1 ? "" : "s");
    else          printf("Idle lock    : off ('login idle MINUTES')\n");
    for (int s = CONSOLE_SERIAL; s <= CONSOLE_LOCAL; s++)
        if (console_is_locked(s)) printf("Locked now   : %s\n", where(s));
}

static void usage(void) {
    printf("Usage: login              show the setting\n");
    printf("       login passwd [N]   set or remove the console password (a salted\n");
    printf("                          hash in the EEPROM); N = hash iterations\n");
    printf("       login on | off     ask for it on the USB serial and HDMI consoles\n");
    printf("       login idle MIN     lock a console after MIN minutes without a key\n");
    printf("                          (0: never)\n");
    printf("       lock               lock this console now\n");
    printf("The setting is kept in the EEPROM, not on the SD card. Telnet and the web\n");
    printf("page have their own passwords.\n");
}

bool login_handle(const char *line) {
    if (strcmp(line, "lock") == 0) {
        load();
        int s = console_current_session();
        if (!pw.set) { printf("No console password yet: 'login passwd' sets one.\n"); return true; }
        if (!login_lockable(s)) { printf("Only the USB serial and HDMI consoles lock; this one has its own sign-in.\n"); return true; }
        console_lock(s, "Locked.");
        return true;
    }
    if (strncmp(line, "login", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) return false;
    const char *arg = line + 5;
    while (*arg == ' ') arg++;
    load();
    if (*arg == '\0') {
        status();
    } else if (strncmp(arg, "passwd", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        const char *n = arg + 6;
        while (*n == ' ') n++;
        bool removed = pwstore_command(&pw, "login", n);
        pwstore_load(&pw);
        if (removed && on) {
            on = false;
            save();
            seclog(SEC_CHANGE, "Console login off (password removed)");
            printf("Console login turned off (it has no password now).\n");
        }
    } else if (strcmp(arg, "on") == 0) {
        if (!pw.set) { printf(ANSI_YELLOW "Set a password first: 'login passwd'." ANSI_RESET "\n"); return true; }
        on = true;
        if (!save()) { on = false; printf(ANSI_RED "Couldn't save the setting in the EEPROM: login stays off" ANSI_RESET "\n"); return true; }
        seclog(SEC_CHANGE, "Console login on");
        printf("Console login on: the USB serial and HDMI consoles ask for the password at\n"
               "start-up%s, and after 'lock'.\n", idle_min ? " and when idle" : "");
        printf("Forgot it? Telnet or the web Console tab can still run 'login off'.\n");
        int me = console_current_session();
        for (int s = CONSOLE_SERIAL; s <= CONSOLE_LOCAL; s++)
            if (s != me) console_lock(s, NULL);         // the other local console locks now
    } else if (strcmp(arg, "off") == 0) {
        on = false;
        if (!save()) printf(ANSI_RED "Couldn't save the setting in the EEPROM" ANSI_RESET "\n");
        for (int s = CONSOLE_SERIAL; s <= CONSOLE_LOCAL; s++) console_unlock(s);
        seclog(SEC_CHANGE, "Console login off");
        printf(ANSI_YELLOW "Console login off: anyone at the USB serial port or keyboard has full control." ANSI_RESET "\n");
    } else if (strncmp(arg, "idle", 4) == 0 && (arg[4] == ' ' || arg[4] == '\0')) {
        char *end;
        long m = strtol(arg + 4, &end, 10);
        while (*end == ' ') end++;
        if (arg[4] == '\0' || *end || m < 0 || m > 240) { printf("Usage: login idle MINUTES   (0 to 240; 0 = never)\n"); return true; }
        idle_min = (uint8_t)m;
        if (!save()) { printf(ANSI_RED "Couldn't save the setting in the EEPROM" ANSI_RESET "\n"); return true; }
        seclog(SEC_CHANGE, "Console idle lock: %s", m ? "on" : "off");
        if (m) printf("A console locks after %ld minute%s without a key%s.\n", m, m == 1 ? "" : "s", on ? "" : " (once 'login on')");
        else   printf("Idle lock off.\n");
    } else {
        usage();
    }
    return true;
}
