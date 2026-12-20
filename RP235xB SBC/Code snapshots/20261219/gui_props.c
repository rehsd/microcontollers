// shredx Properties (Files: right-click > Properties, or Alt+Enter).
//
// One file or folder: its type, what opens it, where it is, its size (and
// what it takes on the card, in whole clusters), when it was last changed,
// and its attributes, which can be changed (OK applies them). A folder, or
// several items, are counted a little at a time (a few milliseconds a
// tick), so a big folder doesn't stop the desktop: the totals grow until
// "Counting..." goes. A drive's top folder (the SD card, \thumb1, \thumb2)
// shows the drive instead: its file system, size, and how full it is.

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"
#include "gui.h"
#include "gui_widgets.h"
#include "app.h"

#define PW          320
#define PAD         12
#define VAL_X       96
#define ROW_H       18
#define DEPTH_MAX   16
#define SLICE_US    6000            // of counting, each tick

typedef struct {
    gw_form_t form;
    char folder[256];               // where the items are
    char *names;                    // the items (NUL after each); NULL: the folder itself
    int nnames;
    bool drive;                     // a drive's top folder
    bool single_file, single_dir;
    // counting
    bool counting;
    int item;                       // the item being counted next
    DIR *stack;
    int depth;
    char path[256];
    uint64_t bytes, disk;
    uint32_t files, folders;
    uint32_t cluster;               // bytes a cluster, on that drive
    FILINFO one;                    // a single item's own entry
    // drive
    uint64_t total, free_b;
    char fstype[8];
    gw_t *b_ro, *b_hid, *b_sys, *b_arc, *b_ok, *b_cancel;
    uint8_t attr0;
    int attr_y;
} props_t;

// "1.2 MB (1,234,567 bytes)"
static void size_long(char *out, size_t n, uint64_t b) {
    char num[32], grp[40];
    snprintf(num, sizeof num, "%llu", (unsigned long long)b);
    int len = (int)strlen(num), k = 0;
    for (int i = 0; i < len; i++) {
        grp[k++] = num[i];
        if ((len - i - 1) % 3 == 0 && i < len - 1) grp[k++] = ',';
    }
    grp[k] = '\0';
    if (b < 1024) snprintf(out, n, "%s bytes", grp);
    else if (b < 1048576ull) snprintf(out, n, "%.1f KB (%s bytes)", (double)b / 1024.0, grp);
    else if (b < 1073741824ull) snprintf(out, n, "%.1f MB (%s bytes)", (double)b / 1048576.0, grp);
    else snprintf(out, n, "%.2f GB (%s bytes)", (double)b / 1073741824.0, grp);
}

static const char *kind_of(const char *name, bool dir, const char **opens) {
    const char *x = gui_path_ext(name);
    *opens = "Notepad";
    if (dir) { *opens = "Files"; return "Folder"; }
    if (!strcasecmp(x, ".bin"))  { *opens = "runs in the Terminal"; return "Program"; }
    if (!strcasecmp(x, ".binx")) { *opens = "runs on the desktop"; return "shredx program"; }
    if (!strcasecmp(x, ".bas"))  { *opens = app_program_installed("qbasic") ? "QBasic (runs it)" : "Notepad"; return "QBasic program"; }
    if (!strcasecmp(x, ".rtf"))  { *opens = "WordPad"; return "Rich Text document"; }
    if (!strcasecmp(x, ".bat"))  return "Batch file";
    if (!strcasecmp(x, ".mp3") || !strcasecmp(x, ".wav")) { *opens = "Media Player"; return "Sound"; }
    if (!strcasecmp(x, ".png") || !strcasecmp(x, ".jpg") || !strcasecmp(x, ".jpeg") || !strcasecmp(x, ".gif") || !strcasecmp(x, ".bmp")) { *opens = "Image viewer"; return "Picture"; }
    if (!strcasecmp(x, ".zip")) { *opens = "Files (ZIP)"; return "ZIP archive"; }
    if (!strcasecmp(x, ".uf2")) { *opens = "-"; return "Firmware (UF2)"; }
    if (!strcasecmp(x, ".txt") || !strcasecmp(x, ".md") || !strcasecmp(x, ".log")) return "Text";
    if (!strcasecmp(x, ".cfg") || !strcasecmp(x, ".ini")) return "Settings text";
    if (!strcasecmp(x, ".htm") || !strcasecmp(x, ".html")) return "Web page";
    if (!x[0]) return "File";
    static char t[24];
    snprintf(t, sizeof t, "%s file", x + 1);
    for (char *c = t; *c && *c != ' '; c++) if (*c >= 'a' && *c <= 'z') *c -= 32;
    return t;
}

static uint64_t on_disk(props_t *p, uint64_t size) {
    if (!p->cluster) return size;
    return (size + p->cluster - 1) / p->cluster * p->cluster;
}

// ---------------------------------------------------------------------------
// Counting (folders and several items), a slice at a time
// ---------------------------------------------------------------------------

static void count_add_file(props_t *p, FSIZE_t size) {
    p->files++;
    p->bytes += size;
    p->disk += on_disk(p, size);
}

static bool push(props_t *p, const char *path) {
    if (p->depth >= DEPTH_MAX) return false;
    if (f_opendir(&p->stack[p->depth], path) != FR_OK) return false;
    p->depth++;
    return true;
}

static void count_slice(props_t *p) {
    uint64_t t0 = time_us_64();
    while (p->counting && time_us_64() - t0 < SLICE_US) {
        if (!p->depth) {                                    // the next item at the top
            if (!p->names || p->item >= p->nnames) {
                if (!p->names && p->item == 0) { p->item = 1; strcpy(p->path, p->folder); push(p, p->path); continue; }
                p->counting = false;
                break;
            }
            const char *nm = p->names;
            for (int i = 0; i < p->item; i++) nm += strlen(nm) + 1;
            p->item++;
            FILINFO fi;
            if (!gui_path_join(p->path, sizeof p->path, p->folder, nm) || f_stat(p->path, &fi) != FR_OK) continue;
            if (fi.fattrib & AM_DIR) { if (p->nnames > 1) p->folders++; push(p, p->path); }   // (one folder: what's in it)
            else count_add_file(p, fi.fsize);
            continue;
        }
        FILINFO fi;
        if (f_readdir(&p->stack[p->depth - 1], &fi) != FR_OK || !fi.fname[0]) {     // this folder is done
            f_closedir(&p->stack[--p->depth]);
            gui_path_up(p->path);
            continue;
        }
        if (fi.fattrib & AM_DIR) {
            if (!strcmp(fi.fname, ".") || !strcmp(fi.fname, "..")) continue;
            p->folders++;
            char sub[256];
            if (gui_path_join(sub, sizeof sub, p->path, fi.fname) && push(p, sub)) strcpy(p->path, sub);
        } else count_add_file(p, fi.fsize);
    }
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

static int line(gfx_surf_t *s, int y, const char *label, const char *value) {
    gfx_text(s, PAD, y, &font_ui, label, GUI_C_TEXT_DIM, GFX_NONE, VAL_X - PAD - 4);
    gfx_text(s, VAL_X, y, &font_ui, value, GUI_C_TEXT, GFX_NONE, s->w - VAL_X - PAD);
    return y + ROW_H;
}

static void props_paint(gui_win_t *w) {
    props_t *p = w->data;
    gfx_surf_t *s = &w->client;
    gfx_fill(s, 0, 0, s->w, s->h, GUI_C_FACE);
    char t[96], shown[260];
    const char *first = p->names ? p->names : "";
    int y = PAD;
    // Heading: an icon and the name
    const uint8_t *icon = p->drive || p->single_dir || !p->names ? icon_folder32 : p->nnames > 1 ? icon_notepad32 : icon_notepad32;
    if (p->single_file) {
        const char *x = gui_path_ext(first);
        if (!strcasecmp(x, ".png") || !strcasecmp(x, ".jpg") || !strcasecmp(x, ".jpeg") || !strcasecmp(x, ".gif") || !strcasecmp(x, ".bmp")) icon = icon_image32;
        else if (!strcasecmp(x, ".mp3") || !strcasecmp(x, ".wav")) icon = icon_media32;
        else if (!strcasecmp(x, ".bin")) icon = icon_terminal32;
        else if (!strcasecmp(x, ".binx")) icon = icon_app32;
    }
    gfx_icon(s, PAD, y, icon, 32);
    if (p->drive) {
        gui_path_show(shown, sizeof shown, p->folder);
        snprintf(t, sizeof t, "%s", strcmp(p->folder, "/") == 0 ? "SD card" : shown + 1);
    } else if (!p->names) snprintf(t, sizeof t, "%s", strrchr(p->folder, '/') + 1);
    else if (p->nnames == 1) snprintf(t, sizeof t, "%s", first);
    else snprintf(t, sizeof t, "%d items", p->nnames);
    gfx_text(s, PAD + 44, y + 8, &font_ui_bold, t, GUI_C_TEXT, GFX_NONE, s->w - PAD * 2 - 44);
    y += 42;
    gfx_hline(s, PAD, y, s->w - 2 * PAD, GUI_C_INACTIVE);
    y += 8;

    if (p->drive) {
        snprintf(t, sizeof t, "%s (%s)", strcmp(p->folder, "/") == 0 ? "SD card" : "USB thumb drive", p->fstype);
        y = line(s, y, "Type:", t);
        size_long(t, sizeof t, p->total);
        y = line(s, y, "Capacity:", t);
        size_long(t, sizeof t, p->total - p->free_b);
        y = line(s, y, "Used:", t);
        size_long(t, sizeof t, p->free_b);
        y = line(s, y, "Free:", t);
        if (p->cluster >= 1024) snprintf(t, sizeof t, "%lu KB", (unsigned long)(p->cluster / 1024));
        else snprintf(t, sizeof t, "%lu bytes", (unsigned long)p->cluster);
        y = line(s, y, "Cluster size:", t);
        y += 6;                                             // how full: a bar
        int bw = s->w - 2 * PAD, used = p->total ? (int)((double)bw * (double)(p->total - p->free_b) / (double)p->total) : 0;
        gfx_fill(s, PAD, y, bw, 16, 0xFF);
        gfx_fill(s, PAD, y, used, 16, GUI_C_ACCENT);
        gfx_frame(s, PAD, y, bw, 16, GUI_C_INACTIVE);
        y += 26;
        snprintf(t, sizeof t, "%.0f%% used", p->total ? 100.0 * (double)(p->total - p->free_b) / (double)p->total : 0.0);
        gfx_text(s, PAD, y, &font_ui, t, GUI_C_TEXT, GFX_NONE, 0);
    } else {
        const char *opens;
        if (p->single_file || p->single_dir) {
            const char *k = kind_of(first, p->single_dir, &opens);
            y = line(s, y, "Type:", k);
            if (p->single_file) y = line(s, y, "Opens with:", opens);
        } else if (!p->names) y = line(s, y, "Type:", "Folder");
        else y = line(s, y, "Type:", "Several items");
        gui_path_show(shown, sizeof shown, p->folder);
        if (!p->names) { char up[256]; strcpy(up, p->folder); gui_path_up(up); gui_path_show(shown, sizeof shown, up); }
        y = line(s, y, "Location:", shown);
        size_long(t, sizeof t, p->bytes);
        y = line(s, y, "Size:", t);
        size_long(t, sizeof t, p->disk);
        y = line(s, y, "On the card:", t);
        if (!p->single_file) {
            snprintf(t, sizeof t, "%lu file%s, %lu folder%s%s", (unsigned long)p->files, p->files == 1 ? "" : "s",
                     (unsigned long)p->folders, p->folders == 1 ? "" : "s", p->counting ? "   Counting..." : "");
            y = line(s, y, "Contains:", t);
        }
        if (p->single_file || p->single_dir) {
            FILINFO *f = &p->one;
            int h = f->ftime >> 11;
            if (f->fdate) {
                snprintf(t, sizeof t, "%d-%02d-%02d  %d:%02d %s", 1980 + (f->fdate >> 9), (f->fdate >> 5) & 15, f->fdate & 31,
                         h % 12 ? h % 12 : 12, (f->ftime >> 5) & 63, h < 12 ? "AM" : "PM");
            } else snprintf(t, sizeof t, "-");
            y = line(s, y, "Modified:", t);
            y += 6;
            gfx_hline(s, PAD, y, s->w - 2 * PAD, GUI_C_INACTIVE);
            gfx_text(s, PAD, p->attr_y + 2, &font_ui, "Attributes:", GUI_C_TEXT_DIM, GFX_NONE, 0);
        }
    }
    gw_form_paint(&p->form);
}

static bool apply(gui_win_t *w) {
    props_t *p = w->data;
    if (!p->b_ro) return true;
    uint8_t a = (p->b_ro->checked ? AM_RDO : 0) | (p->b_hid->checked ? AM_HID : 0) | (p->b_sys->checked ? AM_SYS : 0) |
                (p->b_arc->checked ? AM_ARC : 0);
    if (a == p->attr0) return true;
    char path[256];
    if (!gui_path_join(path, sizeof path, p->folder, p->names) || f_chmod(path, a, AM_RDO | AM_HID | AM_SYS | AM_ARC) != FR_OK) {
        gui_message("Properties", "The attributes couldn't be changed.");
        return false;
    }
    return true;
}

static void on_ok(gw_t *g) { gui_win_t *w = g->form->win; if (apply(w)) gui_window_close(w); }
static void on_cancel(gw_t *g) { gui_window_close(g->form->win); }

static bool props_event(gui_win_t *w, const gui_event_t *e) {
    props_t *p = w->data;
    if (e->type == GUI_EV_TICK) {
        if (p->counting) { count_slice(p); props_paint(w); gui_window_repaint(w); }
        return true;
    }
    if (e->type == GUI_EV_KEY && e->key == HID_KEY_ESCAPE) { gui_window_close(w); return true; }
    return gw_form_event(&p->form, e);
}

static void props_destroy(gui_win_t *w) {
    props_t *p = w->data;
    while (p->depth) f_closedir(&p->stack[--p->depth]);
    gui_free(p->stack);
    gui_free(p->names);
    for (int i = 0; i < p->form.n; i++) gui_free(p->form.g[i]);
    gui_free(p);
}

// 'names': the items in 'folder' (NUL after each), n of them; NULL: the folder itself
void gui_properties_open(const char *folder, const char *names, int n) {
    props_t *p = gui_alloc(sizeof *p);
    if (!p) return;
    memset(p, 0, sizeof *p);
    snprintf(p->folder, sizeof p->folder, "%s", folder);
    if (names && n > 0) {
        size_t len = 0;
        const char *q = names;
        for (int i = 0; i < n; i++) { size_t l = strlen(q) + 1; len += l; q += l; }
        p->names = gui_alloc((uint32_t)len);
        if (!p->names) { gui_free(p); return; }
        memcpy(p->names, names, len);
        p->nnames = n;
    }
    bool top = !p->names && (!strcmp(folder, "/") || ((!strncasecmp(folder, "/thumb", 6)) && strlen(folder) == 7));
    p->drive = top;
    DWORD free_cl = 0;
    FATFS *fs = NULL;
    if (f_getfree(folder, &free_cl, &fs) == FR_OK && fs) {
        p->cluster = (uint32_t)fs->csize * 512u;
        p->total = (uint64_t)(fs->n_fatent - 2) * p->cluster;
        p->free_b = (uint64_t)free_cl * p->cluster;
        snprintf(p->fstype, sizeof p->fstype, "%s", fs->fs_type == FS_EXFAT ? "exFAT" : fs->fs_type == FS_FAT32 ? "FAT32" :
                 fs->fs_type == FS_FAT16 ? "FAT16" : "FAT12");
    }
    char path[256];
    if (p->nnames == 1 && gui_path_join(path, sizeof path, folder, p->names) && f_stat(path, &p->one) == FR_OK) {
        p->single_dir = (p->one.fattrib & AM_DIR) != 0;
        p->single_file = !p->single_dir;
    } else if (!p->names && !top) f_stat(folder, &p->one);
    if (p->single_file) count_add_file(p, p->one.fsize);
    else if (!top) {
        p->stack = gui_alloc(DEPTH_MAX * sizeof(DIR));
        p->counting = p->stack != NULL;
    }
    // Height: the rows shown
    int rows = top ? 5 : (p->single_file ? 6 : 5) + ((p->single_file || p->single_dir) ? 1 : 0);
    int h = PAD + 42 + 8 + rows * ROW_H + (top ? 50 : 0) + ((p->single_file || p->single_dir) ? 64 : 0) + 44;
    char title[64];
    if (p->nnames > 1) snprintf(title, sizeof title, "Properties");
    else snprintf(title, sizeof title, "%s Properties", p->nnames == 1 ? p->names : top ? (strcmp(folder, "/") ? folder + 1 : "SD card") :
                  strrchr(folder, '/') + 1);
    gui_win_t *w = gui_window_new(title, icon_folder16, PW, h, GUI_WIN_DIALOG);
    if (!w) { gui_free(p->stack); gui_free(p->names); gui_free(p); return; }
    w->data = p;
    gw_form_init(&p->form, w);
    p->form.bg = GUI_C_FACE;
    if (p->single_file || p->single_dir) {
        p->attr_y = PAD + 42 + 8 + rows * ROW_H + 14;
        int ay = p->attr_y;
        p->b_ro  = gw_add(&p->form, GW_BUTTON, VAL_X, ay, 100, 20, "Read-only");
        p->b_hid = gw_add(&p->form, GW_BUTTON, VAL_X + 104, ay, 100, 20, "Hidden");
        p->b_sys = gw_add(&p->form, GW_BUTTON, VAL_X, ay + 24, 100, 20, "System");
        p->b_arc = gw_add(&p->form, GW_BUTTON, VAL_X + 104, ay + 24, 100, 20, "Archive");
        gw_t *b[4] = { p->b_ro, p->b_hid, p->b_sys, p->b_arc };
        static const uint8_t bit[4] = { AM_RDO, AM_HID, AM_SYS, AM_ARC };
        for (int i = 0; i < 4; i++) if (b[i]) { b[i]->checkbox = true; b[i]->checked = (p->one.fattrib & bit[i]) != 0; }
        p->attr0 = p->one.fattrib & (AM_RDO | AM_HID | AM_SYS | AM_ARC);
        if (!p->b_ro || !p->b_hid || !p->b_sys || !p->b_arc) p->b_ro = NULL;
    }
    p->b_ok = gw_add(&p->form, GW_BUTTON, PW - PAD - 2 * 80 - 8, h - 36, 80, 26, "OK");
    p->b_cancel = gw_add(&p->form, GW_BUTTON, PW - PAD - 80, h - 36, 80, 26, "Cancel");
    if (p->b_ok) { p->b_ok->primary = true; p->b_ok->on_click = on_ok; }
    if (p->b_cancel) p->b_cancel->on_click = on_cancel;
    w->paint = props_paint;
    w->event = props_event;
    w->destroy = props_destroy;
    w->ticks = true;
    gui_window_repaint(w);
}
