#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "faultlog.h"
#include "pico/platform/sections.h"
#include <ctype.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "console.h"
#include "sdcard.h"

#define SD_SPI              spi1
#define SD_INIT_HZ          400000          // cards must be initialized at 400 kHz or less
#define SD_FAST_HZ          25000000        // SPI-mode maximum; gives 21 MHz with clk_peri at 126 MHz
                                            // (126 / 6). The next step up would be 31.5 MHz, over the limit.


#define INIT_TIMEOUT_MS     1000            // card power-up (ACMD41) limit
#define READ_TIMEOUT_MS     200
#define WRITE_TIMEOUT_MS    500

#define READ_DEFAULT        64
#define BENCH_DEFAULT_MB    2               // sdbench default size
#define BENCH_MAX_MB        64
#define BENCH_BLOCKS_PER_CMD 64             // sectors per CMD18 in the multi-block test (32 KB)
#define WRITE_MAX_BYTES     64              // limited in practice by the console line length

// SD commands (SPI mode)
#define CMD0        0                       // GO_IDLE_STATE: reset into SPI mode
#define CMD8        8                       // SEND_IF_COND: voltage check, SD v2 detect
#define CMD9        9                       // SEND_CSD: card size
#define CMD12       12                      // STOP_TRANSMISSION: ends a multi-block read
#define CMD16       16                      // SET_BLOCKLEN
#define CMD17       17                      // READ_SINGLE_BLOCK
#define CMD18       18                      // READ_MULTIPLE_BLOCK
#define CMD24       24                      // WRITE_BLOCK
#define CMD25       25                      // WRITE_MULTIPLE_BLOCK
#define ACMD23      (0x80 | 23)             // SET_WR_BLK_ERASE_COUNT: how many blocks a multi-block write will send
#define CMD55       55                      // APP_CMD: next command is an ACMD
#define CMD58       58                      // READ_OCR: capacity type
#define ACMD41      (0x80 | 41)             // SD_SEND_OP_COND: start initialization

#define R1_IDLE         0x01
#define TOKEN_START     0xFE                // start of a data block
#define TOKEN_MULTI     0xFC                // start of each block in a multi-block write
#define TOKEN_STOP      0xFD                // end of a multi-block write
#define DATA_ACCEPTED   0x05

typedef enum { CARD_NONE, CARD_SDV1, CARD_SDV2_SC, CARD_SDHC } card_type_t;

static card_type_t card = CARD_NONE;
static uint32_t    sectors = 0;
static uint32_t    fast_hz = 0;             // actual fast SPI clock
static uint32_t    sd_fast = SD_FAST_HZ;    // the clock asked for (Settings > Advanced can lower it)
static uint8_t     sector_buf[SD_SECTOR_SIZE];

// ---------------------------------------------------------------------------
// Low level
// ---------------------------------------------------------------------------

static inline void cs_low(void)  { gpio_put(SD_PIN_CS, 0); }
static inline void cs_high(void) { gpio_put(SD_PIN_CS, 1); }

static uint8_t xfer(uint8_t out) {
    uint8_t in;
    spi_write_read_blocking(SD_SPI, &out, &in, 1);
    return in;
}

// The card holds MISO low while busy; 0xFF means ready
static bool wait_ready(uint32_t timeout_ms) {
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    do {
        if (xfer(0xFF) == 0xFF) return true;
    } while (!time_reached(deadline));
    return false;
}

static void deselect(void) {
    cs_high();
    xfer(0xFF);                             // extra clocks so the card releases MISO
}

static bool select_card(void) {
    cs_low();
    xfer(0xFF);
    if (wait_ready(WRITE_TIMEOUT_MS)) return true;
    deselect();
    return false;
}

// Send a command and return its R1 response (0xFF = no response)
static uint8_t send_cmd(uint8_t cmd, uint32_t arg) {
    if (cmd & 0x80) {                       // ACMD: send CMD55 first
        cmd &= 0x7F;
        uint8_t r = send_cmd(CMD55, 0);
        if (r > R1_IDLE) return r;
    }

    if (cmd != CMD12) {                     // CMD12 interrupts a running read: no reselect
        deselect();
        if (!select_card()) return 0xFF;
    }

    // CRC only matters for CMD0 and CMD8 (checking is off in SPI mode afterwards)
    uint8_t crc = (cmd == CMD0) ? 0x95 : (cmd == CMD8) ? 0x87 : 0x01;
    uint8_t frame[6] = {
        (uint8_t)(0x40 | cmd),
        (uint8_t)(arg >> 24), (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg,
        crc,
    };
    spi_write_blocking(SD_SPI, frame, sizeof(frame));
    if (cmd == CMD12) xfer(0xFF);           // discard the stuff byte after CMD12

    uint8_t r = 0xFF;
    for (int i = 0; i < 10; i++) {          // response arrives within 8 bytes
        r = xfer(0xFF);
        if (!(r & 0x80)) break;
    }
    return r;
}

// Receive a data block (after CMD17 or CMD9)
static bool read_data(uint8_t *buf, size_t len) {
    absolute_time_t deadline = make_timeout_time_ms(READ_TIMEOUT_MS);
    uint8_t token;
    do {
        token = xfer(0xFF);
    } while (token == 0xFF && !time_reached(deadline));
    if (token != TOKEN_START) return false;

    spi_read_blocking(SD_SPI, 0xFF, buf, len);
    xfer(0xFF);                             // CRC, not checked
    xfer(0xFF);
    return true;
}

// The card has SPI1 to itself, so the speed only changes between init and data transfers
static uint cur_hz = 0;

static void bus_begin(uint hz) {
    faultlog_beat();                        // (a long run of card work is still a sign of life)
    if (hz != cur_hz) {
        spi_set_baudrate(SD_SPI, hz);
        cur_hz = hz;
    }
}

static void bus_end(void) { deselect(); }

static bool wait_acmd41(uint32_t arg) {
    absolute_time_t deadline = make_timeout_time_ms(INIT_TIMEOUT_MS);
    while (send_cmd(ACMD41, arg) != 0) {
        if (time_reached(deadline)) return false;
        sleep_ms(1);
    }
    return true;
}

// Card size in sectors from the CSD register
static uint32_t csd_sectors(const uint8_t *csd) {
    if ((csd[0] >> 6) == 1) {               // CSD version 2 (SDHC/SDXC)
        uint32_t c_size = ((uint32_t)(csd[7] & 0x3F) << 16) | ((uint32_t)csd[8] << 8) | csd[9];
        return (c_size + 1) * 1024;
    }
    // CSD version 1 (standard capacity)
    uint32_t read_bl_len = csd[5] & 0x0F;
    uint32_t c_size = ((uint32_t)(csd[6] & 0x03) << 10) | ((uint32_t)csd[7] << 2) | (csd[8] >> 6);
    uint32_t c_size_mult = ((csd[9] & 0x03) << 1) | (csd[10] >> 7);
    return (c_size + 1) << (c_size_mult + 2 + read_bl_len - 9);
}

static const char *card_name(card_type_t t) {
    switch (t) {
        case CARD_SDV1:    return "SD v1 (standard capacity)";
        case CARD_SDV2_SC: return "SD v2 (standard capacity)";
        case CARD_SDHC:    return "SDHC/SDXC";
        default:           return "none";
    }
}

// SDHC/SDXC cards are addressed by sector, older cards by byte
static uint32_t card_addr(uint32_t sector) {
    return (card == CARD_SDHC) ? sector : sector * SD_SECTOR_SIZE;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

static void init_pins_once(void) {
    static bool done = false;
    if (done) return;
    done = true;

    gpio_init(SD_PIN_CS);
    gpio_set_dir(SD_PIN_CS, GPIO_OUT);
    gpio_put(SD_PIN_CS, 1);

    gpio_init(SD_PIN_CD);
    gpio_set_dir(SD_PIN_CD, GPIO_IN);
    gpio_pull_up(SD_PIN_CD);

    spi_init(SD_SPI, SD_INIT_HZ);
    cur_hz = SD_INIT_HZ;
    spi_set_format(SD_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_set_function(SD_PIN_SCK,  GPIO_FUNC_SPI);
    gpio_set_function(SD_PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(SD_PIN_MISO, GPIO_FUNC_SPI);
    gpio_pull_up(SD_PIN_MISO);              // cards expect MISO pulled high when idle
}

bool sdcard_detect_switch(void) {
    init_pins_once();
    bool level = gpio_get(SD_PIN_CD);
    return SD_CD_ACTIVE_LOW ? !level : level;
}

static volatile uint32_t changes = 0;   // counts inits and removals (fs.c remounts on a change)
uint32_t sdcard_changes(void) { return changes; }

bool sdcard_init(void) {
    card = CARD_NONE;
    sectors = 0;
    changes++;

    init_pins_once();

    bus_begin(SD_INIT_HZ);
    cs_high();
    for (int i = 0; i < 10; i++) xfer(0xFF);    // 80 clocks with CS high to wake the card

    card_type_t type = CARD_NONE;
    uint8_t r = 0xFF;
    for (int i = 0; i < 10 && r != R1_IDLE; i++) {
        r = send_cmd(CMD0, 0);
    }

    if (r == R1_IDLE) {
        uint8_t ocr[4];
        if (send_cmd(CMD8, 0x1AA) == R1_IDLE) {
            // SD v2: check the card accepts our voltage and echoed the pattern
            spi_read_blocking(SD_SPI, 0xFF, ocr, 4);
            if (ocr[2] == 0x01 && ocr[3] == 0xAA && wait_acmd41(1u << 30) &&
                send_cmd(CMD58, 0) == 0) {
                spi_read_blocking(SD_SPI, 0xFF, ocr, 4);
                type = (ocr[0] & 0x40) ? CARD_SDHC : CARD_SDV2_SC;
            }
        } else if (wait_acmd41(0)) {
            type = CARD_SDV1;               // SD v1 (older, standard capacity)
        }

        // Standard-capacity cards: make sure blocks are 512 bytes
        if (type != CARD_NONE && type != CARD_SDHC && send_cmd(CMD16, SD_SECTOR_SIZE) != 0) {
            type = CARD_NONE;
        }
    }

    if (type != CARD_NONE) {
        card = type;
        fast_hz = spi_set_baudrate(SD_SPI, sd_fast);
        cur_hz = sd_fast;
        uint8_t csd[16];
        if (send_cmd(CMD9, 0) == 0 && read_data(csd, sizeof(csd))) {
            sectors = csd_sectors(csd);
        }
    }
    bus_end();

    if (card == CARD_NONE) {
        printf("\x1b[38;5;244mSD: no card%s\x1b[0m\n",
               sdcard_detect_switch() ? " (detect switch says one is inserted)" : "");
    } else {
        printf("\x1b[38;5;244mSD: %s, %lu MB, SPI %.2f MHz\x1b[0m\n",
               card_name(card), (unsigned long)(sectors / 2048), fast_hz / 1e6f);
    }
    return card != CARD_NONE;
}

bool sdcard_present(void) { return card != CARD_NONE; }

// Watch the card-detect switch (call often from the idle loop). The switch
// must read the same for SD_CD_DEBOUNCE_MS before a change counts; on insert
// the card gets SD_CD_SETTLE_MS more to power up before it is initialized.
#define SD_CD_DEBOUNCE_MS   50
#define SD_CD_SETTLE_MS     250

void sdcard_task(void) {
    static bool started = false, stable = false, pending_init = false;
    static bool last_raw;
    static uint32_t raw_since, insert_at;
    uint32_t now = to_ms_since_boot(get_absolute_time());
    bool raw = sdcard_detect_switch();

    if (!started) {                         // first call: take the switch as it is now
        started = true;
        stable = last_raw = raw;
        raw_since = now;
        return;
    }
    if (raw != last_raw) {
        last_raw = raw;
        raw_since = now;
    }
    if (raw != stable && now - raw_since >= SD_CD_DEBOUNCE_MS) {
        stable = raw;
        if (stable) {
            pending_init = true;
            insert_at = now;
        } else {
            pending_init = false;
            card = CARD_NONE;
            sectors = 0;
            changes++;
            printf("SD: card removed\n");
        }
    }
    if (pending_init && now - insert_at >= SD_CD_SETTLE_MS) {
        pending_init = false;
        printf("SD: card inserted\n");
        sdcard_init();                      // prints the card details, or "no card"
    }
}

uint32_t sdcard_sectors(void) { return sectors; }

static uint8_t __uninitialized_psram("sdcard") try_a[2 * SD_SECTOR_SIZE], try_b[2 * SD_SECTOR_SIZE];   // (a speed tried: internal RAM is scarce)

uint32_t sdcard_speed_hz(void) { return fast_hz ? fast_hz : sd_fast; }

// A new clock for reads and writes (0: the default), tried on the card if
// there's one (its first sectors read back, twice, the same); back to the
// old one if they weren't. The clock in use after.
uint32_t sdcard_set_speed(uint32_t hz, bool *ok) {
    if (!hz) hz = SD_FAST_HZ;
    uint32_t was = sd_fast;
    sd_fast = hz;
    *ok = true;
    if (card == CARD_NONE) return hz;               // (used when a card is put in)
    cur_hz = 0;                                     // (bus_begin sets it)
    bus_begin(sd_fast);
    fast_hz = spi_get_baudrate(SD_SPI);
    for (int t = 0; t < 2 && *ok; t++) {
        *ok = sdcard_read_sector(0, try_a) && sdcard_read_sector(1, try_a + SD_SECTOR_SIZE) &&
              sdcard_read_sectors(0, 2, try_b) && !memcmp(try_a, try_b, sizeof try_a);
    }
    if (!*ok) {
        sd_fast = was;
        cur_hz = 0;
        bus_begin(sd_fast);
        fast_hz = spi_get_baudrate(SD_SPI);
    }
    return fast_hz;
}

bool sdcard_read_sector(uint32_t sector, uint8_t *buf) {
    if (card == CARD_NONE || (sectors && sector >= sectors)) return false;
    bus_begin(sd_fast);
    bool ok = (send_cmd(CMD17, card_addr(sector)) == 0) && read_data(buf, SD_SECTOR_SIZE);
    bus_end();
    return ok;
}

// Read 'count' sectors with one READ_MULTIPLE_BLOCK command. stride is the step
// through buf per sector: SD_SECTOR_SIZE normally, 0 to reuse one sector buffer
// (the benchmark does this so it doesn't need a large buffer).
static bool read_blocks(uint32_t sector, uint32_t count, uint8_t *buf, size_t stride) {
    if (card == CARD_NONE || count == 0) return false;
    if (sectors && (sector >= sectors || count > sectors - sector)) return false;
    bus_begin(sd_fast);
    bool ok = (send_cmd(CMD18, card_addr(sector)) == 0);
    for (uint32_t i = 0; ok && i < count; i++) {
        ok = read_data(buf + i * stride, SD_SECTOR_SIZE);
    }
    send_cmd(CMD12, 0);                     // stop the stream (also after an error)
    wait_ready(READ_TIMEOUT_MS);            // card may hold MISO low briefly after stopping
    bus_end();
    return ok;
}

bool sdcard_read_sectors(uint32_t sector, uint32_t count, uint8_t *buf) {
    if (count == 1) return sdcard_read_sector(sector, buf);
    return read_blocks(sector, count, buf, SD_SECTOR_SIZE);
}

bool sdcard_write_sector(uint32_t sector, const uint8_t *buf) {
    if (card == CARD_NONE || (sectors && sector >= sectors)) return false;
    bus_begin(sd_fast);
    bool ok = false;
    if (send_cmd(CMD24, card_addr(sector)) == 0) {
        xfer(0xFF);
        xfer(TOKEN_START);
        spi_write_blocking(SD_SPI, buf, SD_SECTOR_SIZE);
        xfer(0xFF);                         // CRC, ignored in SPI mode
        xfer(0xFF);
        uint8_t resp = xfer(0xFF);
        ok = ((resp & 0x1F) == DATA_ACCEPTED) && wait_ready(WRITE_TIMEOUT_MS);
    }
    bus_end();
    return ok;
}

// Write 'count' consecutive sectors with one WRITE_MULTIPLE_BLOCK command.
// Much faster than one command per sector: the card is told how many are
// coming, so it can prepare the whole run at once.
bool sdcard_write_sectors(uint32_t sector, uint32_t count, const uint8_t *buf) {
    if (count == 0) return true;
    if (count == 1) return sdcard_write_sector(sector, buf);
    if (card == CARD_NONE) return false;
    if (sectors && (sector >= sectors || count > sectors - sector)) return false;
    bus_begin(sd_fast);
    send_cmd(ACMD23, count);                // a hint only: carry on whatever the card answers
    bool ok = false;
    if (send_cmd(CMD25, card_addr(sector)) == 0) {
        ok = true;
        for (uint32_t i = 0; ok && i < count; i++) {
            xfer(0xFF);
            xfer(TOKEN_MULTI);
            spi_write_blocking(SD_SPI, buf + (size_t)i * SD_SECTOR_SIZE, SD_SECTOR_SIZE);
            xfer(0xFF);                     // CRC, ignored in SPI mode
            xfer(0xFF);
            uint8_t resp = xfer(0xFF);
            ok = ((resp & 0x1F) == DATA_ACCEPTED) && wait_ready(WRITE_TIMEOUT_MS);
        }
        if (ok) {
            xfer(TOKEN_STOP);               // that was the last one
            xfer(0xFF);                     // the card needs one byte before it shows "busy"
            ok = wait_ready(WRITE_TIMEOUT_MS);
        } else {
            send_cmd(CMD12, 0);             // a block was refused: stop the write
            wait_ready(WRITE_TIMEOUT_MS);
        }
    }
    bus_end();
    return ok;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_usage(void) {
    printf("\n");
    printf("  sdread SECTOR [LEN]             Hex + ASCII of LEN bytes (%d, max %d)\n",
           READ_DEFAULT, SD_SECTOR_SIZE);
    printf("  sdwrite SECTOR OFFSET BYTES...  Write hex bytes into a sector, then verify\n");
    printf("  sdbench [MB]                    Read speed, single vs multi-block (%d MB)\n",
           BENCH_DEFAULT_MB);
    printf("  sdinit                          Detect/initialize the card again\n");
    printf("  sd                              This help and card details\n");
    printf("  Files: dir tree where find type copy move del md cd vol ... ('help files')\n");
    printf("\n");
    printf("  SECTOR, OFFSET and LEN are decimal, or hex with 0x (e.g. 0x800).\n");
    printf("  BYTES are hex, separated (DE AD BE EF) or run together (DEADBEEF).\n");
    printf("  " ANSI_BRED "sdwrite changes raw sectors and can corrupt a card's files." ANSI_RESET
           " Use a spare card.\n");
    printf("  Sector 0 (partition table) is protected.\n");
    printf("\n");
}

static void print_info(void) {
    printf("\n  Card   : %s\n", card_name(card));
    printf("  Detect : %s (GPIO%d)\n", sdcard_detect_switch() ? "inserted" : "empty", SD_PIN_CD);
    if (card != CARD_NONE) {
        printf("  Size   : %lu sectors (%lu MB)\n",
               (unsigned long)sectors, (unsigned long)(sectors / 2048));
        printf("  SPI    : %.2f MHz, SPI1 on GPIO MISO %d CS %d SCK %d MOSI %d\n",
               fast_hz / 1e6f, SD_PIN_MISO, SD_PIN_CS, SD_PIN_SCK, SD_PIN_MOSI);
    }
}

static bool parse_number(const char *s, uint32_t *out) {
    if (!s || !*s) return false;
    char *end;
    unsigned long v = strtoul(s, &end, 0);      // decimal, or hex with 0x
    if (end == s || *end) return false;
    *out = (uint32_t)v;
    return true;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)toupper((unsigned char)c);
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Parse hex bytes: "DE AD BE EF", "DEADBEEF", or a mix. Returns count, or -1 on error.
static int parse_hex_bytes(const char *s, uint8_t *out, int max) {
    int count = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;

        const char *tok = s;
        while (*s && *s != ' ') s++;
        int len = (int)(s - tok);
        if (len == 1) {
            int v = hex_digit(tok[0]);
            if (v < 0 || count >= max) return -1;
            out[count++] = (uint8_t)v;
        } else if (len % 2 == 0) {
            for (int i = 0; i < len; i += 2) {
                int hi = hex_digit(tok[i]), lo = hex_digit(tok[i + 1]);
                if (hi < 0 || lo < 0 || count >= max) return -1;
                out[count++] = (uint8_t)((hi << 4) | lo);
            }
        } else {
            return -1;                          // odd-length run: ambiguous
        }
    }
    return count;
}

static void dump(const uint8_t *data, int len) {
    for (int off = 0; off < len; off += 16) {
        int count = (len - off < 16) ? len - off : 16;
        printf("%03X: ", off);
        for (int i = 0; i < 16; i++) {
            if (i < count) printf("%02X%s", data[off + i], (i == 7) ? "  " : " ");
            else           printf("  %s", (i == 7) ? "  " : " ");
        }
        printf(" |");
        for (int i = 0; i < count; i++) {
            uint8_t b = data[off + i];
            putchar((b >= 0x20 && b < 0x7F) ? b : '.');
        }
        printf("|\n");
    }
}

static void cmd_sdread(const char *args) {
    char a1[16] = "", a2[16] = "";
    int n = sscanf(args, "%15s %15s", a1, a2);
    uint32_t sector, len = READ_DEFAULT;
    if (n < 1 || !parse_number(a1, &sector) || (n >= 2 && !parse_number(a2, &len))) {
        printf(ANSI_RED "Usage: sdread SECTOR [LEN]" ANSI_RESET "  (e.g. sdread 2048 512)\n");
        return;
    }
    if (len < 1) len = READ_DEFAULT;
    if (len > SD_SECTOR_SIZE) len = SD_SECTOR_SIZE;

    if (!sdcard_read_sector(sector, sector_buf)) {
        printf(ANSI_RED "Read failed at sector %lu" ANSI_RESET "\n", (unsigned long)sector);
        return;
    }
    printf("Sector %lu (0x%lX):\n", (unsigned long)sector, (unsigned long)sector);
    dump(sector_buf, (int)len);
}

static void cmd_sdwrite(const char *args) {
    char a1[16] = "", a2[16] = "";
    int consumed = 0;
    uint32_t sector, offset;
    if (sscanf(args, "%15s %15s%n", a1, a2, &consumed) < 2 ||
        !parse_number(a1, &sector) || !parse_number(a2, &offset)) {
        printf(ANSI_RED "Usage: sdwrite SECTOR OFFSET BYTES..." ANSI_RESET
               "  (e.g. sdwrite 2048 0 DE AD BE EF)\n");
        return;
    }
    if (sector == 0) {
        printf(ANSI_RED "Sector 0 holds the partition table; not writing it" ANSI_RESET "\n");
        return;
    }

    uint8_t data[WRITE_MAX_BYTES];
    int count = parse_hex_bytes(args + consumed, data, WRITE_MAX_BYTES);
    if (count <= 0) {
        printf(ANSI_RED "Give the bytes to write in hex" ANSI_RESET
               "  (e.g. DE AD BE EF or DEADBEEF)\n");
        return;
    }
    if (offset + (uint32_t)count > SD_SECTOR_SIZE) {
        printf(ANSI_RED "That would go past the end of the sector (offset %d max)" ANSI_RESET "\n",
               SD_SECTOR_SIZE - count);
        return;
    }

    // Read-modify-write: SD cards only write whole sectors
    if (!sdcard_read_sector(sector, sector_buf)) {
        printf(ANSI_RED "Read failed at sector %lu" ANSI_RESET "\n", (unsigned long)sector);
        return;
    }
    memcpy(&sector_buf[offset], data, (size_t)count);
    if (!sdcard_write_sector(sector, sector_buf)) {
        printf(ANSI_RED "Write failed" ANSI_RESET "\n");
        return;
    }

    if (!sdcard_read_sector(sector, sector_buf) ||
        memcmp(&sector_buf[offset], data, (size_t)count) != 0) {
        printf(ANSI_RED "Wrote %d byte%s, but verify FAILED" ANSI_RESET "\n",
               count, count == 1 ? "" : "s");
        return;
    }
    printf("Wrote %d byte%s at sector %lu offset %lu, " ANSI_BGREEN "verified" ANSI_RESET "\n",
           count, count == 1 ? "" : "s", (unsigned long)sector, (unsigned long)offset);
}

// Read benchmark: the same range read one sector per command, then many per command.
// Reads only, so it's safe on a card with files on it.
static void cmd_sdbench(const char *args) {
    uint32_t mb = BENCH_DEFAULT_MB;
    while (*args == ' ') args++;
    if (*args && (!parse_number(args, &mb) || mb < 1 || mb > BENCH_MAX_MB)) {
        printf(ANSI_RED "Usage: sdbench [MB]" ANSI_RESET " (1-%d, default %d)\n",
               BENCH_MAX_MB, BENCH_DEFAULT_MB);
        return;
    }
    uint32_t total = mb * 2048;             // sectors
    if (sectors && total > sectors) total = sectors;
    const float bytes = (float)total * SD_SECTOR_SIZE;

    printf("SD read benchmark: %lu MB from sector 0, SPI %.2f MHz\n",
           (unsigned long)(total / 2048), fast_hz / 1e6f);

    // 1. One sector per command (CMD17)
    absolute_time_t t0 = get_absolute_time();
    for (uint32_t s = 0; s < total; s++) {
        if (!sdcard_read_sector(s, sector_buf)) {
            printf(ANSI_RED "  Single-sector read failed at sector %lu" ANSI_RESET "\n", (unsigned long)s);
            return;
        }
    }
    float t_single = absolute_time_diff_us(t0, get_absolute_time()) / 1e6f;

    // 2. Many sectors per command (CMD18)
    t0 = get_absolute_time();
    for (uint32_t s = 0; s < total; s += BENCH_BLOCKS_PER_CMD) {
        uint32_t n = total - s < BENCH_BLOCKS_PER_CMD ? total - s : BENCH_BLOCKS_PER_CMD;
        if (!read_blocks(s, n, sector_buf, 0)) {
            printf(ANSI_RED "  Multi-block read failed at sector %lu" ANSI_RESET "\n", (unsigned long)s);
            return;
        }
    }
    float t_multi = absolute_time_diff_us(t0, get_absolute_time()) / 1e6f;

    printf("  Single-sector (CMD17) : %5.2f MB/s  (%.2f s)\n", bytes / t_single / 1e6f, t_single);
    printf("  Multi-block   (CMD18) : %5.2f MB/s  (%.2f s, %d sectors per command)\n",
           bytes / t_multi / 1e6f, t_multi, BENCH_BLOCKS_PER_CMD);
    printf("  SPI ceiling           : %5.2f MB/s  (%.2f MHz / 8 bits)\n",
           fast_hz / 8e6f, fast_hz / 1e6f);
}

static bool is_cmd(const char *line, const char *name, const char **args) {
    size_t n = strlen(name);
    if (strncmp(line, name, n) != 0 || (line[n] != '\0' && line[n] != ' ')) return false;
    *args = line + n;
    return true;
}

static bool need_card(void) {
    if (card != CARD_NONE) return true;
    printf(ANSI_RED "No SD card" ANSI_RESET " (insert one: it's detected automatically)\n");
    return false;
}

bool sdcard_handle(const char *line) {
    const char *args;
    if (is_cmd(line, "sdread", &args)) {
        if (need_card()) cmd_sdread(args);
    } else if (is_cmd(line, "sdwrite", &args)) {
        if (need_card()) cmd_sdwrite(args);
    } else if (is_cmd(line, "sdbench", &args)) {
        if (need_card()) cmd_sdbench(args);
    } else if (strcmp(line, "sdinit") == 0) {
        sdcard_init();
    } else if (strcmp(line, "sd") == 0) {
        print_info();
        print_usage();
    } else {
        return false;
    }
    return true;
}
