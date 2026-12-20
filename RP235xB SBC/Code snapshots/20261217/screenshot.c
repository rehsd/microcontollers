// Screenshots: the HDMI screen saved as a PNG file (see screenshot.h).

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "fs.h"
#include "video.h"
#include "keyboard.h"
#include "gui.h"
#include "screenshot.h"

// The next free \Pictures\SHOTnnnn.png (creating the folder if needed)
static bool next_name(char *out, size_t n) {
    FILINFO fi;
    if (f_stat(SCREENSHOT_DIR, &fi) != FR_OK && f_mkdir(SCREENSHOT_DIR) != FR_OK) return false;
    for (int i = 1; i <= 9999; i++) {
        snprintf(out, n, SCREENSHOT_DIR "/SHOT%04d.png", i);
        if (f_stat(out, &fi) == FR_NO_FILE) return true;
    }
    return false;
}

const char *screenshot_save(const char *path, char *saved, size_t n) {
    if (!fs_mounted()) return "There's no SD card.";
    if (!video_running() || !video_fb()) return "The video output isn't running.";
    char name[128];
    if (path && *path) {
        snprintf(name, sizeof name, "%s", path);
        const char *dot = strrchr(name, '.'), *slash = strrchr(name, '/');
        if (!slash) slash = strrchr(name, '\\');
        if (!dot || (slash && dot < slash)) strncat(name, ".png", sizeof name - strlen(name) - 1);
    } else if (!next_name(name, sizeof name)) {
        return "No free name in \\Pictures (or the folder couldn't be made).";
    }
    for (char *p = name; *p; p++) if (*p == '\\') *p = '/';
    const char *err = gui_png_save(name, video_fb(), VIDEO_WIDTH, VIDEO_HEIGHT);
    if (err) return err;
    if (saved) {
        snprintf(saved, n, "%s", name);
        for (char *p = saved; *p; p++) if (*p == '/') *p = '\\';
    }
    return NULL;
}

const char *screenshot_save_area(int x, int y, int w, int h, char *saved, size_t n) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > VIDEO_WIDTH) w = VIDEO_WIDTH - x;
    if (y + h > VIDEO_HEIGHT) h = VIDEO_HEIGHT - y;
    if (w <= 0 || h <= 0) return "Nothing to save.";
    if (x == 0 && y == 0 && w == VIDEO_WIDTH && h == VIDEO_HEIGHT) return screenshot_save(NULL, saved, n);
    if (!fs_mounted()) return "There's no SD card.";
    if (!video_running() || !video_fb()) return "The video output isn't running.";
    uint8_t *copy = gui_alloc((uint32_t)w * (uint32_t)h);
    if (!copy) return "Not enough memory for the copy.";
    for (int r = 0; r < h; r++) memcpy(copy + (size_t)r * w, video_fb() + (size_t)(y + r) * VIDEO_WIDTH + x, (size_t)w);
    char name[128];
    const char *err = next_name(name, sizeof name) ? gui_png_save(name, copy, w, h)
                                                   : "No free name in \\Pictures (or the folder couldn't be made).";
    gui_free(copy);
    if (!err && saved) {
        snprintf(saved, n, "%s", name);
        for (char *p = saved; *p; p++) if (*p == '/') *p = '\\';
    }
    return err;
}

void screenshot_task(void) {
    if (!keyboard_take_print_screen()) return;
    char saved[128];
    const char *err = screenshot_save(NULL, saved, sizeof saved);
    if (err) console_notify("Screenshot not saved: %s\n", err);
    else console_notify("Screenshot saved: %s\n", saved);
}

bool screenshot_handle(const char *line) {
    if (strncasecmp(line, "screenshot", 10) != 0 || (line[10] != '\0' && line[10] != ' ')) return false;
    const char *a = line + 10;
    while (*a == ' ') a++;
    char path[128];
    snprintf(path, sizeof path, "%s", a);
    size_t len = strlen(path);
    while (len && path[len - 1] == ' ') path[--len] = '\0';
    if (len >= 2 && path[0] == '"' && path[len - 1] == '"') { memmove(path, path + 1, len - 2); path[len - 2] = '\0'; }
    if (strcmp(path, "/?") == 0 || strcmp(path, "help") == 0) {
        printf("Usage: screenshot [FILE]   save the HDMI screen as a PNG file (FILE, or the\n");
        printf("                           next \\Pictures\\SHOTnnnn.png). Print Screen on\n");
        printf("                           the USB keyboard does the same.\n");
        return true;
    }
    char saved[128];
    const char *err = screenshot_save(path, saved, sizeof saved);      // before printing anything
    if (err) printf(ANSI_RED "Not saved" ANSI_RESET ": %s\n", err);
    else printf("Saved %s (%dx%d)\n", saved, VIDEO_WIDTH, VIDEO_HEIGHT);
    return true;
}
