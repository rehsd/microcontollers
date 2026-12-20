// psram_map.c - shred OS's own PSRAM variables, by group (see psram_map.h)

#include <string.h>
#include "psram_map.h"

static const struct { const char *name, *what; } words[] = {
    { "app", "programs (their bookkeeping)" }, { "backup", "backup" }, { "chkdsk", "chkdsk" },
    { "console", "the consoles" }, { "editor", "edit (screen, clipboard)" }, { "fs", "files (copying)" },
    { "ftp", "FTP server" }, { "gui_ai", "AI (shredx)" }, { "gui_hexedit", "Hex editor (shredx)" },
    { "gui_image", "Image viewer (shredx)" }, { "gui_prog", "programs' window events" },
    { "image", "pictures (PNG, JPEG, GIF)" }, { "lcd", "LCD demos" }, { "netscan", "network scan" },
    { "ppool", "the pool's names" }, { "radio", "radio" }, { "remote", "remote control (web)" },
    { "sched", "scheduled commands" }, { "seclog", "security log" }, { "security", "accounts and sign-in" },
    { "sftp", "SFTP" }, { "ssh", "SSH server" }, { "telnet", "telnet server" },
    { "tls", "HTTPS (TLS)" }, { "usblog", "USB log" }, { "usbwb", "thumb drive writing" },
    { "video", "the screen" }, { "vterm", "console scrollback" }, { "web", "web server" },
    { "webcon", "web console" }, { "webget", "web client (wget)" },
};

static const char *words_for(const char *g) {
    for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++) if (!strcmp(words[i].name, g)) return words[i].what;
    return g;
}

#ifndef GUI_HOST
extern char __psram_start__[], __psram_end__[];

// A marker after each group: ".psram_uninitialised.NAME." sorts after the
// group's own sections and before the next group's ('.' is below any letter,
// digit or '_')
#define PSRAM_GROUP(g) static char __attribute__((section(".psram_uninitialised." #g "."))) end_##g[0];
#include "psram_groups.h"
#undef PSRAM_GROUP
#define PSRAM_GROUP(g) { #g, end_##g },
static const struct { const char *name; const char *end; } groups[] = {
#include "psram_groups.h"
};
#undef PSRAM_GROUP
#define NGROUPS ((int)(sizeof groups / sizeof groups[0]))

int psram_groups(psram_group_t *out, int max) {
    int order[NGROUPS];
    for (int i = 0; i < NGROUPS; i++) order[i] = i;
    for (int i = 1; i < NGROUPS; i++)                       // (by address: it should be already)
        for (int j = i; j > 0 && groups[order[j]].end < groups[order[j - 1]].end; j--) { int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t; }
    const char *at = __psram_start__;
    int n = 0;
    for (int k = 0; k < NGROUPS && n < max; k++) {
        const char *e = groups[order[k]].end;
        if (e > at) {
            out[n].name = groups[order[k]].name;
            out[n].what = words_for(out[n].name);
            out[n].addr = (uintptr_t)at;
            out[n].size = (uint32_t)(e - at);
            n++;
        }
        if (e > at) at = e;
    }
    if (__psram_end__ > at + 64 && n < max) {               // (anything after the last marker)
        out[n] = (psram_group_t){ "other", "other", (uintptr_t)at, (uint32_t)(__psram_end__ - at) };
        n++;
    }
    return n;
}
#else
int psram_groups(psram_group_t *out, int max) { (void)out; (void)max; (void)words_for; return 0; }
#endif
