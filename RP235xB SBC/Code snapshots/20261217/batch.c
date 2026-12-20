#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "fs.h"
#include "batch.h"

#define BATCH_LINE_MAX  128         // the console's own limit

static FIL  file;
static bool running = false;        // one batch file at a time (no nesting)
static char line[BATCH_LINE_MAX];
static char path_buf[160];

static bool word_is(const char *s, const char *word) {
    size_t n = strlen(word);
    return strncasecmp(s, word, n) == 0 && (s[n] == '\0' || s[n] == ' ');
}

// Next line of the file, without its line ending, leading/trailing spaces
// removed. False at the end. Lines too long are cut.
static char rd_buf[128];
static UINT rd_got, rd_pos;

static bool next_line(void) {
    size_t n = 0;
    bool any = false;
    for (;;) {
        if (rd_pos == rd_got) {
            rd_pos = 0;
            if (f_read(&file, rd_buf, sizeof rd_buf, &rd_got) != FR_OK || rd_got == 0) { rd_got = 0; break; }
        }
        char c = rd_buf[rd_pos++];
        any = true;
        if (c == '\n') break;
        if (c == '\r' || c == 0x1A) continue;                   // CR, and DOS's end-of-file mark
        if (n < sizeof line - 1) line[n++] = c;
    }
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t')) n--;
    line[n] = '\0';
    size_t lead = strspn(line, " \t");
    if (lead) memmove(line, line + lead, n - lead + 1);
    return any;
}

bool batch_run(const char *path, bool quiet) {
    if (running) {
        printf(ANSI_RED "A batch file can't run another batch file" ANSI_RESET "\n");
        return false;
    }
    if (!fs_mounted()) { if (!quiet) printf(ANSI_RED "No SD card" ANSI_RESET "\n"); return false; }
    if (f_open(&file, path, FA_READ) != FR_OK) {
        if (!quiet) printf(ANSI_RED "%s: can't open it" ANSI_RESET "\n", path);
        return false;
    }
    rd_got = rd_pos = 0;
    running = true;
    bool show = true;               // 'echo off' turns this off
    bool interactive = console_current_session() >= 0;
    while (next_line()) {
        const char *cmd = line;
        bool this_shown = show;
        if (*cmd == '@') { this_shown = false; cmd++; }
        if (*cmd == '\0' || word_is(cmd, "rem") || (cmd[0] == ':' && cmd[1] == ':')) continue;
        if (strcasecmp(cmd, "echo off") == 0) { show = false; continue; }
        if (strcasecmp(cmd, "echo on") == 0)  { show = true;  continue; }
        if (this_shown && !word_is(cmd, "echo") && strncasecmp(cmd, "echo.", 5) != 0)
            printf(ANSI_BBLUE "> %s" ANSI_RESET "\n", cmd);
        console_run_line(cmd);
        if (interactive && console_key_pressed()) { printf("(batch file stopped)\n"); break; }
    }
    f_close(&file);
    running = false;
    return true;
}

void batch_autoexec(void) {
    static FILINFO fi;
    if (!fs_mounted() || f_stat("/AUTOEXEC.BAT", &fi) != FR_OK || (fi.fattrib & AM_DIR)) return;
    printf(ANSI_BBLUE "Running \\AUTOEXEC.BAT" ANSI_RESET "\n");
    batch_run("/AUTOEXEC.BAT", true);
}

bool batch_handle(const char *cmd) {
    if (strncasecmp(cmd, "echo.", 5) == 0) {
        printf("%s\n", cmd + 5);
    } else if (word_is(cmd, "echo")) {
        const char *text = cmd + 4;
        if (*text == ' ') text++;
        if (*text) printf("%s\n", text);
        else printf("Usage: echo TEXT   (echo. prints an empty line)\n");
    } else if (word_is(cmd, "rem")) {
        // a comment
    } else if (word_is(cmd, "pause")) {
        if (console_current_session() < 0) return true;         // start-up: nobody to press a key
        printf("Press any key to continue . . . ");
        fflush(stdout);
        console_raw_getc(-1);
        printf("\n");
    } else {
        return false;
    }
    return true;
}

bool batch_try_run(const char *cmd) {
    static const char *const folders[] = { "", "/BIN/" };
    static FILINFO fi;
    if (!fs_mounted() || running) return false;
    size_t n = strcspn(cmd, " ");
    if (n == 0 || n > 64 || cmd[n] != '\0') return false;       // one word only (no arguments yet)
    bool has_bat = n > 4 && strcasecmp(cmd + n - 4, ".bat") == 0;
    bool has_folder = strpbrk(cmd, "/\\") != NULL;
    for (int f = 0; f < (has_folder ? 1 : 2); f++) {
        snprintf(path_buf, sizeof path_buf, "%s%s%s", folders[f], cmd, has_bat ? "" : ".bat");
        if (f_stat(path_buf, &fi) == FR_OK && !(fi.fattrib & AM_DIR)) return batch_run(path_buf, false);
    }
    return false;
}
