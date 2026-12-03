#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "console.h"
#include "lcd.h"
#include "sdcard.h"

#define SD_SPI              spi1
#define SD_INIT_HZ          400000          // cards must be initialized at 400 kHz or less
// #define SD_FAST_HZ          25000000        // SPI-mode maximum for standard cards
// #define SD_FAST_HZ          12500000        // 25 MHz is too fast over jumper wires
// #define SD_FAST_HZ          15750000        // 25 MHz is too fast over jumper wires
#define SD_FAST_HZ          21000000        // 25 MHz is too fast over jumper wires


#define INIT_TIMEOUT_MS     1000            // card power-up (ACMD41) limit
#define READ_TIMEOUT_MS     200
#define WRITE_TIMEOUT_MS    500

#define READ_DEFAULT        64
#define WRITE_MAX_BYTES     64              // limited in practice by the console line length

// SD commands (SPI mode)
#define CMD0        0                       // GO_IDLE_STATE: reset into SPI mode
#define CMD8        8                       // SEND_IF_COND: voltage check, SD v2 detect
#define CMD9        9                       // SEND_CSD: card size
#define CMD16       16                      // SET_BLOCKLEN
#define CMD17       17                      // READ_SINGLE_BLOCK
#define CMD24       24                      // WRITE_BLOCK
#define CMD55       55                      // APP_CMD: next command is an ACMD
#define CMD58       58                      // READ_OCR: capacity type
#define ACMD41      (0x80 | 41)             // SD_SEND_OP_COND: start initialization

#define R1_IDLE         0x01
#define TOKEN_START     0xFE                // start of a data block
#define DATA_ACCEPTED   0x05

typedef enum { CARD_NONE, CARD_SDV1, CARD_SDV2_SC, CARD_SDHC } card_type_t;

static card_type_t card = CARD_NONE;
static uint32_t    sectors = 0;
static uint32_t    fast_hz = 0;             // actual fast SPI clock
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

    deselect();
    if (!select_card()) return 0xFF;

    // CRC only matters for CMD0 and CMD8 (checking is off in SPI mode afterwards)
    uint8_t crc = (cmd == CMD0) ? 0x95 : (cmd == CMD8) ? 0x87 : 0x01;
    uint8_t frame[6] = {
        (uint8_t)(0x40 | cmd),
        (uint8_t)(arg >> 24), (uint8_t)(arg >> 16), (uint8_t)(arg >> 8), (uint8_t)arg,
        crc,
    };
    spi_write_blocking(SD_SPI, frame, sizeof(frame));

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

// The LCD shares SPI1: switch to the card's speed, and back to the LCD's after
static void bus_begin(uint hz) { spi_set_baudrate(SD_SPI, hz); }

static void bus_end(void) {
    deselect();
    spi_set_baudrate(SD_SPI, LCD_SPI_HZ);
}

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

void sdcard_init_pins(void) {
    gpio_init(SD_PIN_CS);
    gpio_set_dir(SD_PIN_CS, GPIO_OUT);
    gpio_put(SD_PIN_CS, 1);
}

bool sdcard_init(void) {
    card = CARD_NONE;
    sectors = 0;

    sdcard_init_pins();
    gpio_set_function(SD_PIN_MISO, GPIO_FUNC_SPI);
    gpio_pull_up(SD_PIN_MISO);              // cards expect MISO pulled high when idle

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
        fast_hz = spi_set_baudrate(SD_SPI, SD_FAST_HZ);
        uint8_t csd[16];
        if (send_cmd(CMD9, 0) == 0 && read_data(csd, sizeof(csd))) {
            sectors = csd_sectors(csd);
        }
    }
    bus_end();

    if (card == CARD_NONE) {
        printf("\x1b[38;5;244mSD: no card\x1b[0m\n");
    } else {
        printf("\x1b[38;5;244mSD: %s, %lu MB, SPI %.2f MHz\x1b[0m\n",
               card_name(card), (unsigned long)(sectors / 2048), fast_hz / 1e6f);
    }
    return card != CARD_NONE;
}

bool sdcard_present(void) { return card != CARD_NONE; }

uint32_t sdcard_sectors(void) { return sectors; }

bool sdcard_read_sector(uint32_t sector, uint8_t *buf) {
    if (card == CARD_NONE || (sectors && sector >= sectors)) return false;
    bus_begin(SD_FAST_HZ);
    bool ok = (send_cmd(CMD17, card_addr(sector)) == 0) && read_data(buf, SD_SECTOR_SIZE);
    bus_end();
    return ok;
}

bool sdcard_write_sector(uint32_t sector, const uint8_t *buf) {
    if (card == CARD_NONE || (sectors && sector >= sectors)) return false;
    bus_begin(SD_FAST_HZ);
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

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_usage(void) {
    printf("\n");
    printf("  sdread SECTOR [LEN]              Hex + ASCII dump of the first LEN bytes (default %d, max %d)\n",
           READ_DEFAULT, SD_SECTOR_SIZE);
    printf("  sdwrite SECTOR OFFSET BYTES...   Write hex bytes into a sector, then verify\n");
    printf("  sdinit                           Detect/initialize the card (after inserting one)\n");
    printf("  sd                               This help and card details\n");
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
    if (card != CARD_NONE) {
        printf("  Size   : %lu sectors (%lu MB)\n",
               (unsigned long)sectors, (unsigned long)(sectors / 2048));
        printf("  SPI    : %.2f MHz (shared SPI1, CS GPIO%d, MISO GPIO%d)\n",
               fast_hz / 1e6f, SD_PIN_CS, SD_PIN_MISO);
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

static bool is_cmd(const char *line, const char *name, const char **args) {
    size_t n = strlen(name);
    if (strncmp(line, name, n) != 0 || (line[n] != '\0' && line[n] != ' ')) return false;
    *args = line + n;
    return true;
}

static bool need_card(void) {
    if (card != CARD_NONE) return true;
    printf(ANSI_RED "No SD card" ANSI_RESET " (insert one, then 'sdinit')\n");
    return false;
}

bool sdcard_handle(const char *line) {
    const char *args;
    if (is_cmd(line, "sdread", &args)) {
        if (need_card()) cmd_sdread(args);
    } else if (is_cmd(line, "sdwrite", &args)) {
        if (need_card()) cmd_sdwrite(args);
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
