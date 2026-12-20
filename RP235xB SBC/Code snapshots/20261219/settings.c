// Board settings kept in the EEPROM: the W5500's SPI speed, the PSRAM's
// clock, and the network services started at power-on (see settings.h).

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "pico/stdlib.h"
#include "hardware/i2c.h"
#include "eeprom.h"
#include "i2cbus.h"
#include "settings.h"
#include "psramctl.h"
#include "console.h"
#include "telnetd.h"
#include "ftpd.h"
#include "httpd.h"
#include "sshd.h"
#include "sdcard.h"
#include "faultlog.h"
#include "net.h"
#include "w5500.h"
#include "hardware/watchdog.h"

#define REC_LEN     8
#define REC_VERSION 1

static uint8_t w5500_q;         // MHz x 4 (0 = default)
static uint8_t psram_speed;     // PSRAM_SPEED_*
static uint8_t start_mask;      // SVC_* bits: started at power-on
static uint8_t web_how;         // WEB_HOW_*: how the web server starts (0 read as HTTPS)

static uint8_t check_of(const uint8_t *r) {
    uint8_t c = 0xA5;
    for (int i = 0; i < REC_LEN - 1; i++) c ^= r[i];
    return c;
}

// A record read from the EEPROM: true if it's ours and intact
static bool parse(const uint8_t *r) {
    if (r[0] != 'B' || r[1] != 'S' || r[2] != REC_VERSION || r[7] != check_of(r)) return false;
    w5500_q = r[3];
    psram_speed = r[4] <= PSRAM_SPEED_RATED ? r[4] : PSRAM_SPEED_FAST;
    start_mask = r[5] & SVC_ALL;
    web_how = r[6] >= WEB_HOW_HTTP && r[6] <= WEB_HOW_BOTH ? r[6] : WEB_HOW_HTTPS;
    return true;
}

static bool save(void) {
    uint8_t r[REC_LEN] = { 'B', 'S', REC_VERSION, w5500_q, psram_speed, start_mask, web_how, 0 }, back[REC_LEN];
    r[7] = check_of(r);
    return eeprom_present() && eeprom_write(SETTINGS_EEPROM_ADDR, r, REC_LEN) &&
           eeprom_read(SETTINGS_EEPROM_ADDR, back, REC_LEN) && memcmp(r, back, REC_LEN) == 0;
}

// ---------------------------------------------------------------------------
// Advanced (Settings > Advanced): the SD card's speed, the hang watch, and a
// PSRAM speed on trial. One 8-byte record at ADV_EEPROM_ADDR:
//   'A' 'V' version(1) sd(index) hang(index) trial(ADV_TRIAL_*) good_psram check
// A new PSRAM speed is tried before it's kept: the old one is noted, and the
// board restarts. If that start-up doesn't get as far as being kept (a crash,
// a hang the watchdog ends, a restart, the power going off, or no answer in
// two minutes), the next start-up uses the old speed again.
// ---------------------------------------------------------------------------

#define ADV_EEPROM_ADDR 0x0E00          // 8 bytes (free space below the remote-control record at 0x0E18)
#define ADV_VERSION     1
#define TRIAL_MAGIC     0x54524941u     // "TRIA": this start-up began a trial (survives a watchdog restart)
#define TRIAL_ANSWER_MS 120000

static const uint32_t sd_speeds[ADV_SD_N] = { 21000000, 12600000, 8400000 };
static const uint8_t hang_secs[ADV_HANG_N] = { 0, 30, 60, 120 };

static uint8_t adv_sd, adv_hang, adv_trial, adv_good;
static bool trial_fell_back;            // this start-up used the old PSRAM speed (the trial failed)
static bool trial_pending;              // this start-up is the trial: to be kept or not
static absolute_time_t trial_deadline;
static uint32_t __uninitialized_ram(trial_boot);

static uint8_t adv_check(const uint8_t *r) { uint8_t c = 0x5A; for (int i = 0; i < 7; i++) c ^= r[i]; return c; }

static bool adv_parse(const uint8_t *r) {
    if (r[0] != 'A' || r[1] != 'V' || r[2] != ADV_VERSION || r[7] != adv_check(r)) return false;
    adv_sd = r[3] < ADV_SD_N ? r[3] : 0;
    adv_hang = r[4] < ADV_HANG_N ? r[4] : 0;
    adv_trial = r[5] <= ADV_TRIAL_BOOTED ? r[5] : ADV_TRIAL_NONE;
    adv_good = r[6] <= PSRAM_SPEED_RATED ? r[6] : PSRAM_SPEED_FAST;
    return true;
}

static bool adv_save(void) {
    uint8_t r[8] = { 'A', 'V', ADV_VERSION, adv_sd, adv_hang, adv_trial, adv_good, 0 }, back[8];
    r[7] = adv_check(r);
    return eeprom_present() && eeprom_write(ADV_EEPROM_ADDR, r, 8) && eeprom_read(ADV_EEPROM_ADDR, back, 8) && !memcmp(r, back, 8);
}

int  settings_sd_speed(void) { return adv_sd; }
uint32_t settings_sd_speed_hz(int index) { return sd_speeds[index >= 0 && index < ADV_SD_N ? index : 0]; }
int  settings_hang(void) { return adv_hang; }
int  settings_hang_seconds(int index) { return hang_secs[index >= 0 && index < ADV_HANG_N ? index : 0]; }

const char *settings_set_sd_speed(int index, uint32_t *actual) {
    if (index < 0 || index >= ADV_SD_N) return "no such speed";
    bool ok;
    *actual = sdcard_set_speed(sd_speeds[index], &ok);
    if (!ok) return "the card couldn't be read at that speed (the old one is kept)";
    uint8_t was = adv_sd;
    adv_sd = (uint8_t)index;
    if (adv_save()) return NULL;
    adv_sd = was;
    return "in use, but not saved (the EEPROM didn't take it)";
}

const char *settings_set_hang(int index) {
    if (index < 0 || index >= ADV_HANG_N) return "no such choice";
    uint8_t was = adv_hang;
    adv_hang = (uint8_t)index;
    if (!adv_save()) { adv_hang = was; return "the EEPROM didn't take it"; }
    faultlog_hang_set(hang_secs[adv_hang]);
    return NULL;
}

// The PSRAM speed tried: saved with the old one kept beside it, then the board restarts
const char *settings_psram_trial(int speed) {
    if (speed != PSRAM_SPEED_FAST && speed != PSRAM_SPEED_RATED) return "no such speed";
    uint8_t was_speed = psram_speed, was_trial = adv_trial, was_good = adv_good;
    adv_good = (uint8_t)psramctl_speed_in_use();
    adv_trial = ADV_TRIAL_NEW;
    if (!adv_save()) { adv_trial = was_trial; adv_good = was_good; return "the EEPROM didn't take it"; }
    psram_speed = (uint8_t)speed;
    if (!save()) { psram_speed = was_speed; adv_trial = was_trial; adv_good = was_good; adv_save(); return "the EEPROM didn't take it"; }
    trial_boot = 0;
    return NULL;
}

int  settings_trial_state(void) { return trial_pending ? ADV_TRIAL_STATE_ASK : trial_fell_back ? ADV_TRIAL_STATE_FELL_BACK : ADV_TRIAL_STATE_NONE; }
uint32_t settings_trial_ms_left(void) {
    if (!trial_pending) return 0;
    int64_t us = absolute_time_diff_us(get_absolute_time(), trial_deadline);
    return us > 0 ? (uint32_t)(us / 1000) : 0;
}
void settings_trial_seen(void) { trial_fell_back = false; }

void settings_trial_keep(void) {
    if (!trial_pending) return;
    trial_pending = false;
    adv_trial = ADV_TRIAL_NONE;
    adv_save();
    trial_boot = 0;
    faultlog_hang_trial(false);
    printf("The new PSRAM speed is kept.\n");
}

static void (*reboot_hook)(void);
void settings_set_reboot_hook(void (*fn)(void)) { reboot_hook = fn; }

// Back to the old speed (saved; used from the next start-up). restart: now,
// tidily, without waiting on anyone (no one answered)
void settings_trial_undo(bool restart) {
    if (!trial_pending) return;
    trial_pending = false;
    psram_speed = adv_good;
    save();
    adv_trial = ADV_TRIAL_NONE;
    adv_save();
    trial_boot = 0;
    faultlog_hang_trial(false);
    printf("The old PSRAM speed is back from the next start-up.\n");
    if (!restart) return;
    printf("Restarting...\n");
    if (reboot_hook) reboot_hook();
    sleep_ms(300);
    watchdog_reboot(0, 0, 10);
    for (;;) tight_loop_contents();
}

void settings_task(void) {
    if (trial_pending && time_reached(trial_deadline)) {
        printf("\nThe new PSRAM speed wasn't kept in time.\n");
        settings_trial_undo(true);
    }
}

void settings_init(void) {
    web_how = WEB_HOW_HTTPS;
    uint8_t r[REC_LEN];
    if (eeprom_present() && eeprom_read(SETTINGS_EEPROM_ADDR, r, REC_LEN)) parse(r);
    uint8_t a[8];
    if (eeprom_present() && eeprom_read(ADV_EEPROM_ADDR, a, 8)) adv_parse(a);
    if (trial_fell_back) {                      // (decided at the very start: the old speed is in use)
        psram_speed = adv_good;
        save();
        adv_trial = ADV_TRIAL_NONE;
        adv_save();
        trial_boot = 0;
        printf("\x1b[1;31mThe new PSRAM speed didn't work out: the old one is back.\x1b[0m\n");
    } else if (adv_trial == ADV_TRIAL_NEW) {   // this start-up is the trial: it's got this far
        adv_trial = ADV_TRIAL_BOOTED;
        adv_save();
        trial_pending = true;
        trial_deadline = make_timeout_time_ms(TRIAL_ANSWER_MS);
        faultlog_hang_trial(true);
        printf("\x1b[1;33mA new PSRAM speed is on trial: keep it with 'advanced keep' (or in shredx)\n"
               "within two minutes, or the old one comes back.\x1b[0m\n");
    }
    sdcard_set_speed(sd_speeds[adv_sd], &(bool){ false });     // (used when the card's set up)
    faultlog_hang_set(hang_secs[adv_hang]);
}

// Straight from the EEPROM on I2C0, before i2cbus_init() (which sets the bus up
// again afterward and prints its line). Uses the same pins and speed.
int settings_psram_speed_early(void) {
    i2c_init(i2c0, I2CBUS_BAUD_HZ);
    gpio_set_function(I2CBUS_PIN_SDA, GPIO_FUNC_I2C);
    gpio_set_function(I2CBUS_PIN_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(I2CBUS_PIN_SDA);
    gpio_pull_up(I2CBUS_PIN_SCL);
    uint8_t a[2] = { SETTINGS_EEPROM_ADDR >> 8, SETTINGS_EEPROM_ADDR & 0xFF }, r[REC_LEN];
    int speed = PSRAM_SPEED_FAST;
    if (i2c_write_timeout_us(i2c0, EEPROM_ADDR, a, 2, true, 2000) == 2 &&
        i2c_read_timeout_us(i2c0, EEPROM_ADDR, r, REC_LEN, false, 3000) == REC_LEN && parse(r))
        speed = psram_speed;
    // A speed on trial: the old one instead if a start-up with it has already
    // begun (this RAM survives a restart) or got going and wasn't kept
    uint8_t b[2] = { ADV_EEPROM_ADDR >> 8, ADV_EEPROM_ADDR & 0xFF }, v[8];
    if (i2c_write_timeout_us(i2c0, EEPROM_ADDR, b, 2, true, 2000) == 2 &&
        i2c_read_timeout_us(i2c0, EEPROM_ADDR, v, 8, false, 3000) == 8 && adv_parse(v) && adv_trial != ADV_TRIAL_NONE) {
        if (adv_trial == ADV_TRIAL_BOOTED || trial_boot == TRIAL_MAGIC) { trial_fell_back = true; return adv_good; }
        trial_boot = TRIAL_MAGIC;
        watchdog_enable(16000, true);           // (a hang from here: restarted; settings_init takes the watch over)
    }
    return speed;
}

int settings_psram_speed(void) { return psram_speed; }

bool settings_set_psram_speed(int speed) {
    if (speed != PSRAM_SPEED_FAST && speed != PSRAM_SPEED_RATED) return false;
    uint8_t was = psram_speed;
    psram_speed = (uint8_t)speed;
    if (save()) return true;
    psram_speed = was;
    return false;
}

uint32_t settings_w5500_hz(void) { return (uint32_t)w5500_q * 250000u; }

bool settings_set_w5500_hz(uint32_t hz) {
    uint32_t q = (hz + 125000u) / 250000u;
    if (q > 255) q = 255;
    uint8_t was = w5500_q;
    w5500_q = (uint8_t)q;
    if (save()) return true;
    w5500_q = was;
    return false;
}

// ---------------------------------------------------------------------------
// Network services at power-on
// ---------------------------------------------------------------------------

static const char *const svc_name[4] = { "telnet", "ftp", "web", "ssh" };

uint8_t settings_services(void) { return start_mask; }
int settings_web_how(void) { return web_how; }

const char *settings_set_service(int svc_bit, bool on) {
    if (on && svc_bit == SVC_TELNET && (start_mask & SVC_SSH))
        return "SSH starts at power-on, and telnet can't be on with it";
    if (on && svc_bit == SVC_SSH && (start_mask & SVC_TELNET))
        return "telnet starts at power-on, and SSH can't be on with it";
    uint8_t was = start_mask;
    start_mask = (uint8_t)(on ? start_mask | svc_bit : start_mask & ~svc_bit);
    if (save()) return NULL;
    start_mask = was;
    return "the EEPROM didn't take it";
}

bool settings_set_web_how(int how) {
    if (how < WEB_HOW_HTTP || how > WEB_HOW_BOTH) return false;
    uint8_t was = web_how;
    web_how = (uint8_t)how;
    if (save()) return true;
    web_how = was;
    return false;
}

const char *settings_web_command(void) {
    return web_how == WEB_HOW_HTTP ? "web on http" : web_how == WEB_HOW_BOTH ? "web on both" : "web on https";
}

// End of start-up, before \AUTOEXEC.BAT: start the ones chosen
void settings_start_services(void) {
    if (start_mask & SVC_SSH)    sshd_handle("ssh on");
    if (start_mask & SVC_TELNET) telnetd_handle("telnet on");
    if (start_mask & SVC_FTP)    ftpd_handle("ftp on");
    if (start_mask & SVC_WEB)    httpd_handle(settings_web_command());
}

// 'advanced': the trial of a new PSRAM speed ('advanced keep' / 'advanced undo')
static bool advanced_handle(const char *line) {
    const char *arg = line + 8;
    while (*arg == ' ') arg++;
    if (!strcmp(arg, "keep")) { if (trial_pending) settings_trial_keep(); else printf("Nothing is on trial.\n"); return true; }
    if (!strcmp(arg, "undo")) { if (trial_pending) { settings_trial_undo(false); printf("'reboot' to restart with it.\n"); } else printf("Nothing is on trial.\n"); return true; }
    if (!strncmp(arg, "sd", 2) && (arg[2] == ' ' || !arg[2])) {          // 'advanced sd 21|12.6|8.4'
        float mhz = arg[2] ? (float)atof(arg + 3) : 0;
        int pick = -1;
        for (int i = 0; i < ADV_SD_N; i++) if (mhz > 0 && fabsf(mhz - sd_speeds[i] / 1e6f) < 0.3f) pick = i;
        if (pick < 0) { printf("Usage: advanced sd 21|12.6|8.4    (MHz; 21 is the default and the fastest)\n"); return true; }
        uint32_t hz;
        const char *why = settings_set_sd_speed(pick, &hz);
        if (why) printf("Not changed: %s\n", why);
        else printf("SD card: %.1f MHz, saved\n", hz / 1e6);
        return true;
    }
    if (!strncmp(arg, "hang", 4) && (arg[4] == ' ' || !arg[4])) {      // 'advanced hang off|30|60|120'
        const char *v = arg[4] ? arg + 5 : "";
        int pick = -1;
        if (!strcmp(v, "off")) pick = 0;
        else for (int i = 1; i < ADV_HANG_N; i++) if (atoi(v) == hang_secs[i]) pick = i;
        if (pick < 0) { printf("Usage: advanced hang off|30|60|120    (seconds without a sign of life)\n"); return true; }
        const char *why = settings_set_hang(pick);
        if (why) printf("Not changed: %s\n", why);
        else printf(pick ? "Saved: the board restarts after %d seconds without a sign of life\n" : "Saved: off\n", hang_secs[pick]);
        return true;
    }
    if (!strcmp(arg, "reset")) {                    // the network, SD card and hang settings back to how they came
        uint32_t hz;
        const char *a = settings_set_sd_speed(0, &hz), *b = settings_set_hang(0);
        char res[100] = "no W5500";
        if (w5500_present()) net_spi_try(W5500_SPI_HZ, res, sizeof res);
        bool c = settings_set_w5500_hz(0);
        printf("SD card: %s\n", a ? a : "21 MHz (the default)");
        printf("Restart if hung: %s\n", b ? b : "off");
        printf("Network (W5500): %s%s\n", res, c ? ", saved" : " (not saved: the EEPROM didn't take it)");
        printf("(The PSRAM speed is left as it is: 'psram speed rated|fast' changes it.)\n");
        return true;
    }
    printf("SD card speed:   %.1f MHz\n", sdcard_speed_hz() / 1e6);
    printf("Restart if hung: %s\n", adv_hang ? "on" : "off");
    if (adv_hang) printf("                 after %d seconds without a sign of life\n", hang_secs[adv_hang]);
    if (trial_pending) printf("On trial: a new PSRAM speed (%lu s left): advanced keep / advanced undo\n",
                              (unsigned long)(settings_trial_ms_left() / 1000));
    printf("Change them here: advanced sd 21|12.6|8.4, advanced hang off|30|60|120,\n"
           "advanced reset (all but the PSRAM back to how they came), or in shredx:\n"
           "Settings > Advanced.\n");
    return true;
}

// 'autostart': which services start at power-on
bool settings_handle(const char *line) {
    if (!strncmp(line, "advanced", 8) && (line[8] == '\0' || line[8] == ' ')) return advanced_handle(line);
    if (strncmp(line, "autostart", 9) != 0 || (line[9] != '\0' && line[9] != ' ')) return false;
    const char *arg = line + 9;
    while (*arg == ' ') arg++;
    if (!*arg) {
        printf("Started at power-on (before \\AUTOEXEC.BAT):\n");
        for (int i = 0; i < 4; i++) {
            printf("  %-7s %s", svc_name[i], (start_mask & (1 << i)) ? "on" : "off");
            if (i == 2) printf(" (%s)", settings_web_command() + 7);
            printf("\n");
        }
        printf("Usage: autostart NAME on|off    NAME: telnet, ftp, web, ssh\n");
        printf("       autostart web http|https|both   how the web server starts\n");
        printf("Each still needs its password; shredx's Settings has the same.\n");
        return true;
    }
    char name[12] = "", val[12] = "";
    sscanf(arg, "%11s %11s", name, val);
    int bit = -1;
    for (int i = 0; i < 4; i++) if (strcmp(name, svc_name[i]) == 0) bit = 1 << i;
    if (bit < 0) { printf("autostart: telnet, ftp, web or ssh\n"); return true; }
    if (bit == SVC_WEB && (!strcmp(val, "http") || !strcmp(val, "https") || !strcmp(val, "both"))) {
        int how = !strcmp(val, "http") ? WEB_HOW_HTTP : !strcmp(val, "both") ? WEB_HOW_BOTH : WEB_HOW_HTTPS;
        printf(settings_set_web_how(how) ? "Saved: the web server starts as '%s'\n"
                                         : "Not saved: the EEPROM didn't take it ('%s')\n", settings_web_command());
        return true;
    }
    if (strcmp(val, "on") && strcmp(val, "off")) { printf("Usage: autostart %s on|off\n", name); return true; }
    const char *why = settings_set_service(bit, val[1] == 'n');
    if (why) printf("Not changed: %s\n", why);
    else printf("Saved: %s %s at power-on\n", name, val[1] == 'n' ? "starts" : "doesn't start");
    return true;
}
