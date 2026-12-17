// Board settings kept in the EEPROM: the W5500's SPI speed, the PSRAM's
// clock, and the network services started at power-on (see settings.h).

#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/i2c.h"
#include "eeprom.h"
#include "i2cbus.h"
#include "settings.h"
#include "console.h"
#include "telnetd.h"
#include "ftpd.h"
#include "httpd.h"
#include "sshd.h"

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

void settings_init(void) {
    web_how = WEB_HOW_HTTPS;
    uint8_t r[REC_LEN];
    if (eeprom_present() && eeprom_read(SETTINGS_EEPROM_ADDR, r, REC_LEN)) parse(r);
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
    if (i2c_write_timeout_us(i2c0, EEPROM_ADDR, a, 2, true, 2000) == 2 &&
        i2c_read_timeout_us(i2c0, EEPROM_ADDR, r, REC_LEN, false, 3000) == REC_LEN && parse(r))
        return psram_speed;
    return PSRAM_SPEED_FAST;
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

// 'autostart': which services start at power-on
bool settings_handle(const char *line) {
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
