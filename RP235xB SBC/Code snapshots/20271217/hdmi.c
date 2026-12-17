#include <math.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/i2c.h"
#include "console.h"
#include "gpioctl.h"
#include "video.h"
#include "hdmi.h"

#define DDC_I2C             i2c1
#define DDC_HZ              100000      // DDC standard speed
#define EDID_ADDR           0x50
#define EDID_BLOCK          128
#define EDID_BLOCKS_MAX     2           // base block + first extension (the CTA-861 one)
#define HPD_STABLE_MS       100         // HPD must hold this long to count
#define HPD_SETTLE_MS       200         // after connect, give the monitor time before reading EDID
#define EDID_BOOT_TRIES     3           // at start-up the monitor's EDID chip may not answer at once
#define EDID_BOOT_GAP_MS    50
#define EDID_POLL_MS        2000        // while there's no EDID, try again this often (also covers a missing HPD)

typedef struct {
    bool     valid;                     // header and base checksum OK
    char     maker[4];                  // 3-letter PNP ID
    uint16_t product;
    uint32_t serial;
    int      week, year;
    uint8_t  version, revision;
    char     name[14];                  // monitor name descriptor
    char     serial_text[14];
    int      width_cm, height_cm;
    int      pref_w, pref_h;            // first detailed timing (preferred mode)
    float    pref_hz;
    uint32_t pref_khz;
    bool     vga_60;                    // lists 640x480 at 60 Hz (established timing or VIC 1)
    int      range_vmin, range_vmax, range_hmin, range_hmax, range_mhz;   // 0 = not given
    uint8_t  ext_count;
    bool     cta;                       // has a CTA-861 extension
    bool     cta_checksum_ok;
    bool     hdmi;                      // HDMI vendor block present (else DVI only)
    bool     hdmi_forum;                // HDMI 2.x block present
    uint16_t phys_addr;                 // CEC physical address from the HDMI block
    bool     underscan, basic_audio, ycbcr444, ycbcr422;
    bool     lpcm;                      // LPCM audio listed
    int      lpcm_channels;
    uint8_t  lpcm_rates;                // bit 0 = 32 kHz, 1 = 44.1, 2 = 48, 3 = 88.2, 4 = 96, 5 = 176.4, 6 = 192
    uint8_t  vics[32];
    int      vic_count;
} edid_info_t;

static uint8_t     edid[EDID_BLOCK * EDID_BLOCKS_MAX];
static int         edid_len = 0;        // bytes read (0 = none)
static edid_info_t info;

static hdmi_mode_t mode = HDMI_MODE_DEFAULT;
static bool        hpd = false;         // debounced state
static bool        hpd_raw_last = false;
static absolute_time_t hpd_since;       // when the raw level last changed
static absolute_time_t edid_due;        // when to read the EDID after a connect
static bool        edid_pending = false;
static absolute_time_t edid_poll;      // next retry while no EDID has been read
static bool        started = false;

// ---------------------------------------------------------------------------
// EDID decoding (no hardware access)
// ---------------------------------------------------------------------------

static bool block_checksum_ok(const uint8_t *b) {
    uint8_t sum = 0;
    for (int i = 0; i < EDID_BLOCK; i++) sum += b[i];
    return sum == 0;
}

// Descriptor text: up to 13 characters, ended by 0x0A, padded with spaces
static void descriptor_text(char out[14], const uint8_t *d) {
    int n = 0;
    for (int i = 5; i < 18 && d[i] != 0x0A; i++) out[n++] = (d[i] >= 0x20 && d[i] < 0x7F) ? (char)d[i] : '?';
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = '\0';
}

static void parse_cta(const uint8_t *b, edid_info_t *e) {
    e->cta = true;
    e->cta_checksum_ok = block_checksum_ok(b);
    if (b[1] >= 2) {
        e->underscan   = b[3] & 0x80;
        e->basic_audio = b[3] & 0x40;
        e->ycbcr444    = b[3] & 0x20;
        e->ycbcr422    = b[3] & 0x10;
    }
    int end = b[2];                                 // where the detailed timings start
    if (end < 4 || end > EDID_BLOCK - 1) end = EDID_BLOCK - 1;
    for (int i = 4; i < end; ) {
        int tag = b[i] >> 5, len = b[i] & 0x1F;
        const uint8_t *d = &b[i + 1];
        if (i + 1 + len > end) break;
        if (tag == 1) {                             // audio: 3-byte short audio descriptors
            for (int k = 0; k + 2 < len; k += 3) {
                if (((d[k] >> 3) & 0x0F) == 1) {    // format 1 = LPCM
                    e->lpcm = true;
                    int ch = (d[k] & 7) + 1;
                    if (ch > e->lpcm_channels) e->lpcm_channels = ch;
                    e->lpcm_rates |= d[k + 1] & 0x7F;
                }
            }
        } else if (tag == 2) {                      // video: short video descriptors
            for (int k = 0; k < len; k++) {
                uint8_t v = d[k];
                uint8_t vic = (v >= 129 && v <= 192) ? (uint8_t)(v & 0x7F) : v;    // bit 7 = "native" for VICs 1-64
                if (vic == 1) e->vga_60 = true;
                if (e->vic_count < (int)sizeof e->vics) e->vics[e->vic_count++] = vic;
            }
        } else if (tag == 3 && len >= 3) {          // vendor-specific: IEEE OUI, little-endian
            uint32_t oui = d[0] | (d[1] << 8) | ((uint32_t)d[2] << 16);
            if (oui == 0x000C03) {                  // HDMI Licensing
                e->hdmi = true;
                if (len >= 5) e->phys_addr = (uint16_t)((d[3] << 8) | d[4]);
            } else if (oui == 0xC45DD8) {           // HDMI Forum (HDMI 2.x)
                e->hdmi_forum = true;
            }
        }
        i += 1 + len;
    }
}

static void edid_decode(const uint8_t *b, int len, edid_info_t *e) {
    static const uint8_t header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    memset(e, 0, sizeof *e);
    if (len < EDID_BLOCK || memcmp(b, header, 8) != 0 || !block_checksum_ok(b)) return;
    e->valid = true;

    uint16_t id = (uint16_t)((b[8] << 8) | b[9]);   // three 5-bit letters, 1 = 'A'
    e->maker[0] = (char)('@' + ((id >> 10) & 0x1F));
    e->maker[1] = (char)('@' + ((id >> 5) & 0x1F));
    e->maker[2] = (char)('@' + (id & 0x1F));
    e->product   = (uint16_t)(b[10] | (b[11] << 8));
    e->serial    = b[12] | (b[13] << 8) | ((uint32_t)b[14] << 16) | ((uint32_t)b[15] << 24);
    e->week      = b[16];
    e->year      = 1990 + b[17];
    e->version   = b[18];
    e->revision  = b[19];
    e->width_cm  = b[21];
    e->height_cm = b[22];
    e->vga_60    = b[35] & 0x20;                    // established timing: 640x480 @ 60 Hz
    e->ext_count = b[126];

    for (int i = 0; i < 4; i++) {                   // four 18-byte descriptors
        const uint8_t *d = &b[54 + 18 * i];
        uint16_t clk = (uint16_t)(d[0] | (d[1] << 8));
        if (clk) {                                  // detailed timing
            if (i == 0) {
                int ha = d[2] | ((d[4] & 0xF0) << 4), hb = d[3] | ((d[4] & 0x0F) << 8);
                int va = d[5] | ((d[7] & 0xF0) << 4), vb = d[6] | ((d[7] & 0x0F) << 8);
                e->pref_w = ha;
                e->pref_h = va;
                e->pref_khz = clk * 10u;
                if (ha + hb && va + vb) e->pref_hz = (float)clk * 10000.0f / (float)((ha + hb) * (va + vb));
            }
        } else if (d[3] == 0xFC) {
            descriptor_text(e->name, d);
        } else if (d[3] == 0xFF) {
            descriptor_text(e->serial_text, d);
        } else if (d[3] == 0xFD) {                  // range limits (offsets in byte 4 ignored: fine below 255)
            e->range_vmin = d[5]; e->range_vmax = d[6];
            e->range_hmin = d[7]; e->range_hmax = d[8];
            e->range_mhz  = d[9] * 10;
        }
    }

    for (int blk = 1; blk * EDID_BLOCK + EDID_BLOCK <= len && blk <= e->ext_count; blk++) {
        const uint8_t *x = &b[blk * EDID_BLOCK];
        if (x[0] == 0x02) parse_cta(x, e);          // CTA-861 extension
    }
}

// ---------------------------------------------------------------------------
// Hardware
// ---------------------------------------------------------------------------

static bool ddc_read(uint8_t offset, uint8_t *buf, size_t len) {
    if (i2c_write_timeout_us(DDC_I2C, EDID_ADDR, &offset, 1, true, 5000) != 1) return false;
    return i2c_read_timeout_us(DDC_I2C, EDID_ADDR, buf, len, false, 50000) == (int)len;
}

// Read the base block, and the first extension if there is one
static bool edid_read(void) {
    edid_len = 0;
    if (!ddc_read(0, edid, EDID_BLOCK)) {
        edid_decode(edid, 0, &info);
        return false;
    }
    edid_len = EDID_BLOCK;
    if (edid[126] >= 1 && ddc_read(EDID_BLOCK, edid + EDID_BLOCK, EDID_BLOCK)) edid_len = 2 * EDID_BLOCK;
    edid_decode(edid, edid_len, &info);
    return info.valid;
}

static bool want_hdmi(void) {
    if (mode == HDMI_MODE_HDMI) return true;
    if (mode == HDMI_MODE_DVI) return false;
    return info.valid && info.hdmi;                 // auto
}

static void apply_mode(void) {
    if (video_hdmi() != want_hdmi()) video_set_hdmi(want_hdmi());   // before video_init: just sets the start-up choice
}

static const char *mode_name(hdmi_mode_t m) {
    return m == HDMI_MODE_DVI ? "dvi" : m == HDMI_MODE_HDMI ? "hdmi" : "auto";
}

// Short description of the monitor: "DEL DELL U2515H (HDMI, native 2560x1440@60)"
static void monitor_text(char *buf, size_t n) {
    if (!info.valid) {
        snprintf(buf, n, "no EDID (%s)", edid_len ? "bad header or checksum" : "no answer on DDC");
        return;
    }
    snprintf(buf, n, "%s %s (%s, native %dx%d@%.0f%s)", info.maker,
             info.name[0] ? info.name : "(no name)", info.hdmi ? "HDMI" : "DVI only",
             info.pref_w, info.pref_h, info.pref_hz, info.vga_60 ? "" : "; no 640x480");
}

static void print_monitor_line(void) {
    char buf[96];
    monitor_text(buf, sizeof buf);
    printf("%s", buf);
}

static void connect_report(void) {
    edid_read();
    printf("HDMI: monitor connected: ");
    print_monitor_line();
    printf("\n");
    bool was = video_hdmi();
    apply_mode();
    if (video_hdmi() != was) printf("HDMI: now sending %s\n", video_hdmi() ? "HDMI" : "DVI");
}

static char startup_line[176];             // hdmi_init's summary, printed by hdmi_report()

void hdmi_report(void) {
    printf("%s", startup_line);
}

void hdmi_init(void) {
    gpio_init(PIN_HDMI_HPD);                        // U78 drives it; the pull-down covers U78 being unpowered
    gpio_set_dir(PIN_HDMI_HPD, GPIO_IN);
    gpio_pull_down(PIN_HDMI_HPD);

    i2c_init(DDC_I2C, DDC_HZ);
    gpio_set_function(PIN_HDMI_DDC_SDA, GPIO_FUNC_I2C);
    gpio_set_function(PIN_HDMI_DDC_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(PIN_HDMI_DDC_SDA);                 // weak; U78 does the real level shifting
    gpio_pull_up(PIN_HDMI_DDC_SCL);
    started = true;

    sleep_us(100);
    hpd = hpd_raw_last = gpio_get(PIN_HDMI_HPD);
    hpd_since = get_absolute_time();
    // Try the EDID even if HPD is low: a monitor answering on DDC is there
    bool have_edid = false;
    for (int i = 0; i < EDID_BOOT_TRIES && !have_edid; i++) {
        if (i) sleep_ms(EDID_BOOT_GAP_MS);
        have_edid = edid_read();
    }
    edid_poll = make_timeout_time_ms(EDID_POLL_MS);
    apply_mode();

    // One line if it fits the 80-column HDMI console, else the signal on a second line
    char what[112], tail[40];
    if (have_edid) monitor_text(what, sizeof what);
    else snprintf(what, sizeof what, hpd ? "monitor connected, no EDID" : "no monitor connected");
    if (have_edid && !hpd) strncat(what, " - but HPD reads low", sizeof what - strlen(what) - 1);
    snprintf(tail, sizeof tail, "sending %s (mode %s)", video_hdmi() ? "HDMI" : "DVI", mode_name(mode));
    if (strlen("HDMI: ") + strlen(what) + 2 + strlen(tail) <= 79)
        snprintf(startup_line, sizeof startup_line, "HDMI: %s; %s\n", what, tail);
    else
        snprintf(startup_line, sizeof startup_line, "HDMI: %s\n      %s\n", what, tail);
}

void hdmi_task(void) {
    if (!started) return;
    bool raw = gpio_get(PIN_HDMI_HPD);
    if (raw != hpd_raw_last) {
        hpd_raw_last = raw;
        hpd_since = get_absolute_time();
    } else if (raw != hpd && absolute_time_diff_us(hpd_since, get_absolute_time()) >= HPD_STABLE_MS * 1000) {
        hpd = raw;
        if (hpd) {
            // The 2 s EDID check may already have found it (and reported it):
            // no second message in that case
            edid_pending = !info.valid;
            edid_due = make_timeout_time_ms(HPD_SETTLE_MS);
        } else {
            edid_pending = false;
            memset(&info, 0, sizeof info);
            edid_len = 0;
            printf("HDMI: monitor disconnected\n");
            // Keep sending video: some monitors drop HPD in standby
        }
    }
    if (edid_pending && time_reached(edid_due)) {
        edid_pending = false;
        connect_report();
    } else if (!info.valid && time_reached(edid_poll)) {
        // No EDID yet (slow monitor at power-on, or plugged in without HPD
        // being seen): a NACK costs well under a millisecond, so keep trying
        edid_poll = make_timeout_time_ms(EDID_POLL_MS);
        if (edid_read()) {
            printf("HDMI: EDID read: ");
            print_monitor_line();
            printf("\n");
            bool was = video_hdmi();
            apply_mode();
            if (video_hdmi() != was) printf("HDMI: now sending %s\n", video_hdmi() ? "HDMI" : "DVI");
        }
    }
}

bool hdmi_connected(void) { return hpd; }

const char *hdmi_monitor_name(void) { return hpd && info.name[0] ? info.name : NULL; }
bool hdmi_signal_is_hdmi(void) { return want_hdmi(); }

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

// Read the EDID if none is stored yet (e.g. the monitor was connected while HPD can't be seen)
static void ensure_edid(void) {
    if (!info.valid) edid_read();
}

static void print_status(void) {
    ensure_edid();
    printf("Hot-plug    : %s (GPIO%d)\n", hpd ? ANSI_BGREEN "monitor connected" ANSI_RESET
                                              : ANSI_YELLOW "no monitor" ANSI_RESET, PIN_HDMI_HPD);
    printf("Signal      : %s, mode '%s'%s\n", video_hdmi() ? "HDMI (AVI + SPD InfoFrames)" : "DVI",
           mode_name(mode), mode == HDMI_MODE_AUTO ? " (HDMI if the EDID lists it)" : "");
    printf("Monitor     : ");
    if (hpd || edid_len) print_monitor_line();
    else printf("-");
    printf("\n");
    if (!hpd && info.valid)
        printf(ANSI_YELLOW "Monitor answers on DDC but HPD (GPIO%d) reads low: check the hot-plug path\n"
               "(connector pin 19 -> U78 HPD_B pin 10 -> HPD_A pin 4 -> GPIO%d)." ANSI_RESET "\n",
               PIN_HDMI_HPD, PIN_HDMI_HPD);
}

static void print_edid(void) {
    ensure_edid();
    if (!info.valid) {
        printf("No valid EDID (%s). Monitor connected? Try 'hdmi read'.\n",
               edid_len ? "bad header or checksum" : "no answer from 0x50 on DDC");
        return;
    }
    printf("Maker       : %s, product %04X, serial %lu%s%s\n", info.maker, info.product,
           (unsigned long)info.serial, info.serial_text[0] ? " / " : "", info.serial_text);
    printf("Name        : %s\n", info.name[0] ? info.name : "(none)");
    printf("Made        : week %d of %d; EDID %u.%u, %u extension block%s\n",
           info.week, info.year, info.version, info.revision, info.ext_count, info.ext_count == 1 ? "" : "s");
    if (info.width_cm && info.height_cm) {
        float diag = sqrtf((float)(info.width_cm * info.width_cm + info.height_cm * info.height_cm)) / 2.54f;
        printf("Size        : %d x %d cm (%.1f\")\n", info.width_cm, info.height_cm, diag);
    }
    printf("Preferred   : %dx%d @ %.2f Hz (%.2f MHz pixel clock)\n",
           info.pref_w, info.pref_h, info.pref_hz, info.pref_khz / 1000.0f);
    if (info.range_vmax)
        printf("Range       : %d-%d Hz vertical, %d-%d kHz horizontal, up to %d MHz\n",
               info.range_vmin, info.range_vmax, info.range_hmin, info.range_hmax, info.range_mhz);
    printf("640x480@60  : %s\n", info.vga_60 ? ANSI_BGREEN "listed" ANSI_RESET
                                             : ANSI_YELLOW "not listed (it may still work)" ANSI_RESET);
    if (!info.cta) {
        printf("Interface   : DVI only (no CTA-861 extension)\n");
        return;
    }
    printf("Interface   : %s%s%s\n", info.hdmi ? ANSI_BGREEN "HDMI" ANSI_RESET : "DVI only (no HDMI block)",
           info.hdmi_forum ? ", HDMI 2.x features" : "", info.cta_checksum_ok ? "" : ANSI_YELLOW " (extension checksum bad)" ANSI_RESET);
    if (info.hdmi)
        printf("CEC address : %u.%u.%u.%u\n", info.phys_addr >> 12, (info.phys_addr >> 8) & 15,
               (info.phys_addr >> 4) & 15, info.phys_addr & 15);
    printf("Color       : RGB%s%s%s\n", info.ycbcr444 ? ", YCbCr 4:4:4" : "", info.ycbcr422 ? ", YCbCr 4:2:2" : "",
           info.underscan ? "; underscans IT formats" : "");
    if (info.lpcm) {
        static const char *const rate[7] = { "32", "44.1", "48", "88.2", "96", "176.4", "192" };
        printf("Audio       : LPCM, up to %d channels, kHz:", info.lpcm_channels);
        for (int i = 0; i < 7; i++) if (info.lpcm_rates & (1u << i)) printf(" %s", rate[i]);
        printf("\n");
    } else {
        printf("Audio       : %s\n", info.basic_audio ? "basic audio" : "none listed");
    }
    if (info.vic_count) {
        printf("Video codes :");
        for (int i = 0; i < info.vic_count; i++) printf(" %u", info.vics[i]);
        printf("  (CTA-861 VICs; 1 = 640x480p60)\n");
    }
}

// 'hdmi hpd': is GPIO32 driven, and does it ever change?
static int read_with_pulls(bool up, bool down) {
    gpio_set_pulls(PIN_HDMI_HPD, up, down);
    sleep_ms(5);                                    // let a weak pull charge an undriven line
    return gpio_get(PIN_HDMI_HPD);
}

static void cmd_hpd(void) {
    printf("HPD check (GPIO%d, from U78 HPD_A pin 4; monitor %s on DDC)\n", PIN_HDMI_HPD,
           info.valid ? "answering" : "not answering");
    int down = read_with_pulls(false, true);
    int up   = read_with_pulls(true, false);
    int none = read_with_pulls(false, false);
    printf("  With pull-down : %d\n  With pull-up   : %d\n  No pull        : %d\n", down, up, none);
    if (down == 1 && up == 1)
        printf("  -> Driven high: HPD looks fine right now.\n");
    else if (down == 0 && up == 0)
        printf("  -> Driven low: U78 is outputting 'no hot-plug'. Check U78 pin 10 (HPD_B,\n"
               "     from connector pin 19: > 2 V with a monitor), pin 12 (CT_HPD, 3.3 V via\n"
               "     R17) and pin 13 (5V_OUT to connector pin 18, ~5 V).\n");
    else if (down == 0 && up == 1)
        printf("  -> Not driven (follows the pull): nothing reaches GPIO%d. Check the\n"
               "     HDMI_TX_HPD trace from U78 pin 4 to RP2350 pin 40, and both joints.\n", PIN_HDMI_HPD);
    else
        printf("  -> Odd result: reads opposite to the pulls. Check for a short on the line.\n");

    gpio_set_pulls(PIN_HDMI_HPD, false, true);      // back to normal (pull-down)
    printf("Watching GPIO%d for 15 s: unplug and replug the HDMI cable (any key stops)\n", PIN_HDMI_HPD);
    int last = gpio_get(PIN_HDMI_HPD), changes = 0;
    absolute_time_t t0 = get_absolute_time(), end = make_timeout_time_ms(15000);
    printf("  %5.1f s: %d\n", 0.0, last);
    while (!time_reached(end) && !console_key_pressed()) {
        int v = gpio_get(PIN_HDMI_HPD);
        if (v != last) {
            last = v;
            changes++;
            printf("  %5.1f s: %d\n", absolute_time_diff_us(t0, get_absolute_time()) / 1e6, v);
        }
        sleep_ms(1);
    }
    printf("%d change%s seen\n", changes, changes == 1 ? "" : "s");
}

static void print_raw(void) {
    ensure_edid();
    if (!edid_len) {
        printf("No EDID read yet\n");
        return;
    }
    for (int i = 0; i < edid_len; i += 16) {
        printf("%03X:", i);
        for (int k = 0; k < 16; k++) printf(" %02X", edid[i + k]);
        printf("  ");
        for (int k = 0; k < 16; k++) putchar(edid[i + k] >= 0x20 && edid[i + k] < 0x7F ? edid[i + k] : '.');
        printf("\n");
    }
}

static void print_hdmi_help(void) {
    printf("HDMI (hot-plug GPIO%d, DDC I2C1 on GPIO%d/%d):\n", PIN_HDMI_HPD, PIN_HDMI_DDC_SDA, PIN_HDMI_DDC_SCL);
    printf("  hdmi              Status: monitor, signal type\n");
    printf("  hdmi edid [raw]   The monitor's EDID, decoded (or as hex)\n");
    printf("  hdmi read         Read the EDID again\n");
    printf("  hdmi hpd          Check the hot-plug line (GPIO%d) and watch it for 15 s\n", PIN_HDMI_HPD);
    printf("  hdmi mode M       Signal: dvi, hdmi, or auto (HDMI if the EDID lists it);\n");
    printf("                    not saved (start-up: %s)\n", mode_name(HDMI_MODE_DEFAULT));
}

bool hdmi_handle(const char *line) {
    if (strncmp(line, "hdmi", 4) != 0 || (line[4] != '\0' && line[4] != ' ')) return false;
    const char *args = line + 4;
    while (*args == ' ') args++;

    if (*args == '\0') {
        print_status();
    } else if (strcmp(args, "edid") == 0) {
        print_edid();
    } else if (strcmp(args, "edid raw") == 0) {
        print_raw();
    } else if (strcmp(args, "hpd") == 0) {
        cmd_hpd();
    } else if (strcmp(args, "read") == 0) {
        bool ok = edid_read();
        printf("EDID: %s\n", ok ? "read" : "no valid EDID");
        if (ok) {
            printf("Monitor     : ");
            print_monitor_line();
            printf("\n");
        }
        apply_mode();
    } else if (strncmp(args, "mode", 4) == 0) {
        const char *m = args + 4;
        while (*m == ' ') m++;
        if (strcmp(m, "dvi") == 0)       mode = HDMI_MODE_DVI;
        else if (strcmp(m, "hdmi") == 0) mode = HDMI_MODE_HDMI;
        else if (strcmp(m, "auto") == 0) mode = HDMI_MODE_AUTO;
        else {
            printf("Mode is '%s'. Use: hdmi mode dvi | hdmi | auto\n", mode_name(mode));
            return true;
        }
        apply_mode();
        printf("Mode '%s': sending %s\n", mode_name(mode), video_hdmi() ? "HDMI" : "DVI");
        if (mode == HDMI_MODE_HDMI && !(info.valid && info.hdmi))
            printf(ANSI_YELLOW "The EDID doesn't list HDMI; if the picture goes, 'hdmi mode dvi' (or reset)." ANSI_RESET "\n");
    } else {
        print_hdmi_help();
    }
    return true;
}
