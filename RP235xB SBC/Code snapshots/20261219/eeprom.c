#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "console.h"
#include "i2cbus.h"
#include "eeprom.h"

#define WRITE_TIMEOUT_MS    20          // datasheet max write cycle is 5-10 ms
#define READ_DEFAULT        64
#define WRITE_MAX_BYTES     64          // limited in practice by the console line length

static bool present = false;

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

bool eeprom_init(void) {
    present = i2cbus_probe(EEPROM_ADDR);
    printf("\x1b[38;5;244mEEPROM: %s at 0x%02X (using %d bytes)\x1b[0m\n",
           present ? "found" : "none", EEPROM_ADDR, EEPROM_SIZE);
    return present;
}

bool eeprom_present(void) { return present; }

// After a write, the EEPROM ignores the bus until its internal write finishes.
// Poll until it answers again ("acknowledge polling").
static bool wait_ready(void) {
    absolute_time_t deadline = make_timeout_time_ms(WRITE_TIMEOUT_MS);
    while (!time_reached(deadline)) {
        if (i2cbus_probe(EEPROM_ADDR)) return true;
    }
    return false;
}

bool eeprom_read(uint16_t addr, uint8_t *data, size_t len) {
    if (!present || len == 0 || (size_t)addr + len > EEPROM_SIZE) return false;
    return eeprom_read_any(addr, data, len);
}

bool eeprom_write(uint16_t addr, const uint8_t *data, size_t len) {
    if (!present || len == 0 || (size_t)addr + len > EEPROM_SIZE) return false;
    return eeprom_write_any(addr, data, len);
}

// Anywhere in a chip of up to 64 KB (two address bytes): for finding the
// chip's real size and for backups (eebackup.c). Writes go in 32-byte pages,
// which suit every size (larger chips have 64- or 128-byte pages).
bool eeprom_read_any(uint32_t addr, uint8_t *data, size_t len) {
    if (!present || len == 0 || addr + len > 65536) return false;
    uint8_t a[2] = { (uint8_t)(addr >> 8), (uint8_t)(addr & 0xFF) };
    return i2cbus_write_read(EEPROM_ADDR, a, 2, data, len);
}

bool eeprom_write_any(uint32_t addr, const uint8_t *data, size_t len) {
    if (!present || len == 0 || addr + len > 65536) return false;

    while (len) {
        // Bytes left in this 32-byte page: a write must not cross a page boundary
        size_t room = EEPROM_PAGE_SIZE - (addr % EEPROM_PAGE_SIZE);
        size_t n = (len < room) ? len : room;

        uint8_t buf[2 + EEPROM_PAGE_SIZE];
        buf[0] = (uint8_t)(addr >> 8);
        buf[1] = (uint8_t)(addr & 0xFF);
        memcpy(&buf[2], data, n);

        if (!i2cbus_write(EEPROM_ADDR, buf, n + 2)) return false;
        if (!wait_ready()) return false;

        addr += (uint32_t)n;
        data += n;
        len  -= n;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void print_usage(void) {
    printf("\n");
    printf("  eeread ADDR [LEN]      Hex + ASCII dump of LEN bytes (default %d)\n", READ_DEFAULT);
    printf("  eewrite ADDR BYTES...  Write hex bytes, then read back to verify\n");
    printf("  eeprom                 This help\n");
    printf("  eeprom size            The chip's real size (it can be bigger than 4 KB)\n");
    printf("  eeprom backup [FILE]   The whole chip to a password-encrypted file\n"
           "                         (default \\EEPROM-YYYYMMDD.EEB)\n");
    printf("  eeprom restore FILE    Put a backup back, on this chip or a bigger one\n");
    printf("\n");
    printf("  ADDR is hex (000-%03X). LEN is decimal. BYTES are hex, either separated\n",
           EEPROM_SIZE - 1);
    printf("  (eewrite 100 DE AD BE EF) or run together (eewrite 100 DEADBEEF).\n");
    printf("  AT24C32 at 0x%02X: %d bytes, %d-byte pages, ~1 million writes per byte.\n",
           EEPROM_ADDR, EEPROM_SIZE, EEPROM_PAGE_SIZE);
    printf("  Backups are encrypted (AES-256, a key from the password with PBKDF2):\n"
           "  the EEPROM holds the board's HTTPS and SSH keys and its password hashes.\n"
           "  To move to a bigger chip: backup, power off, swap the chip, restore.\n");
    printf("\n");
}

static bool parse_eeprom_addr(const char *s, uint16_t *out) {
    if (!s || !*s) return false;
    char *end;
    unsigned long v = strtoul(s, &end, 16);
    if (end == s || *end || v >= EEPROM_SIZE) return false;
    *out = (uint16_t)v;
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

        // One token: an even number of digits is a run of bytes; a single digit is one byte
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
            return -1;                                  // odd-length run: ambiguous
        }
    }
    return count;
}

static void cmd_eeread(const char *args) {
    char a1[16] = "", a2[16] = "";
    int n = sscanf(args, "%15s %15s", a1, a2);
    uint16_t addr;
    if (n < 1 || !parse_eeprom_addr(a1, &addr)) {
        printf(ANSI_RED "Usage: eeread ADDR [LEN]" ANSI_RESET "  (ADDR hex 000-%03X)\n", EEPROM_SIZE - 1);
        return;
    }
    int len = (n >= 2) ? atoi(a2) : READ_DEFAULT;
    if (len < 1) len = READ_DEFAULT;
    if (addr + len > EEPROM_SIZE) len = EEPROM_SIZE - addr;     // stop at the end

    for (int off = 0; off < len; off += 16) {
        int count = (len - off < 16) ? len - off : 16;
        uint8_t bytes[16];
        if (!eeprom_read((uint16_t)(addr + off), bytes, (size_t)count)) {
            printf(ANSI_RED "Read failed at %03X" ANSI_RESET "\n", addr + off);
            return;
        }
        printf("%03X: ", addr + off);
        for (int i = 0; i < 16; i++) {
            if (i < count) printf("%02X%s", bytes[i], (i == 7) ? "  " : " ");
            else           printf("  %s", (i == 7) ? "  " : " ");
        }
        printf(" |");
        for (int i = 0; i < count; i++) {
            putchar((bytes[i] >= 0x20 && bytes[i] < 0x7F) ? bytes[i] : '.');
        }
        printf("|\n");
    }
}

static void cmd_eewrite(const char *args) {
    while (*args == ' ') args++;
    char a1[16] = "";
    int consumed = 0;
    uint16_t addr;
    if (sscanf(args, "%15s%n", a1, &consumed) < 1 || !parse_eeprom_addr(a1, &addr)) {
        printf(ANSI_RED "Usage: eewrite ADDR BYTES..." ANSI_RESET
               "  (e.g. eewrite 100 DE AD BE EF)\n");
        return;
    }

    uint8_t data[WRITE_MAX_BYTES];
    int count = parse_hex_bytes(args + consumed, data, WRITE_MAX_BYTES);
    if (count <= 0) {
        printf(ANSI_RED "Give the bytes to write in hex" ANSI_RESET
               "  (e.g. DE AD BE EF or DEADBEEF)\n");
        return;
    }
    if (addr + count > EEPROM_SIZE) {
        printf(ANSI_RED "That would go past the end of the EEPROM (%03X)" ANSI_RESET "\n",
               EEPROM_SIZE - 1);
        return;
    }

    if (!eeprom_write(addr, data, (size_t)count)) {
        printf(ANSI_RED "Write failed" ANSI_RESET "\n");
        return;
    }

    uint8_t check[WRITE_MAX_BYTES];
    if (!eeprom_read(addr, check, (size_t)count) || memcmp(data, check, (size_t)count) != 0) {
        printf(ANSI_RED "Wrote %d byte%s at %03X, but verify FAILED" ANSI_RESET "\n",
               count, count == 1 ? "" : "s", addr);
        return;
    }
    printf("Wrote %d byte%s at %03X, " ANSI_BGREEN "verified" ANSI_RESET "\n",
           count, count == 1 ? "" : "s", addr);
}

bool eeprom_handle(const char *line) {
    const char *args;
    if (strncmp(line, "eeread", 6) == 0 && (line[6] == '\0' || line[6] == ' ')) {
        args = line + 6;
        if (present) cmd_eeread(args);
    } else if (strncmp(line, "eewrite", 7) == 0 && (line[7] == '\0' || line[7] == ' ')) {
        args = line + 7;
        if (present) cmd_eewrite(args);
    } else if (strcmp(line, "eeprom") == 0) {
        print_usage();
        return true;
    } else {
        return false;
    }

    if (!present) {
        printf(ANSI_RED "No EEPROM found" ANSI_RESET " (AT24C32 at 0x%02X; try 'i2cscan')\n", EEPROM_ADDR);
    }
    return true;
}
