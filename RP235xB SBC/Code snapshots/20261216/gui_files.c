// shredx Files: browse the SD card and thumb drives; open, copy, move,
// rename and delete. Copies run a piece at a time from the GUI's tick, with
// progress in the status line, so the desktop keeps working meanwhile.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"
#include "gui.h"
#include "gui_widgets.h"
#include "keyboard.h"
#include "usbdisk.h"

#define FW_W        580
#define FW_H        360
#define TOOL_H      30
#define PATH_H      26
#define STATUS_H    22
#define PLACES_W    110
#define HISTORY     16
#define JOB_MAX     1024            // files and folders in one copy / delete
#define COPY_BUF    (32 * 1024)

typedef struct {
    gw_form_t form;
    gw_t *back, *up, *newf, *copy, *cut, *paste, *ren, *del;
    gw_t *path, *places, *list;
    char folder[256];
    char history[HISTORY][128];
    int nhist;
    gui_dir_t dir;
    int sort;
    bool rev;
    char status[96];
    int nplaces;
    char free_text[24];             // the drive's free space ("" until known)
    bool free_pending;              // a thumb drive's: worked out just after the list shows
} files_t;

// What Copy / Cut put aside (shared by all Files windows)
static struct { char *paths; int n; bool cut; } fclip;
#define FCLIP_MAX   64
#define FCLIP_LEN   256

// A copy, move or delete in progress (one at a time)
typedef struct { char src[256], dst[256]; bool dir, rm; } op_t;
static struct {
    bool on, del, move;
    op_t *ops;
    int n, i;
    FIL in, out;
    bool open;
    uint8_t *buf;
    uint32_t done_bytes, total_bytes;
    int errors;
    gui_win_t *win;
} job;

static void files_reload(files_t *f);

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static gui_win_t *win_of(gw_t *g) { return g->form->win; }

static void layout(gui_win_t *w) {
    files_t *f = w->data;
    int cw = w->client.w, ch = w->client.h;
    int x = 6;
    gw_t *tools[] = { f->back, f->up, f->newf, f->copy, f->cut, f->paste, f->ren, f->del };
    for (int i = 0; i < 8; i++) {
        int bw = gfx_text_width(&font_ui, tools[i]->text) + 20 + 12;      // icon, text, margins
        tools[i]->r = gfx_rect(x, 3, bw, TOOL_H - 6);
        x += bw + 2;
    }
    f->path->r = gfx_rect(6, TOOL_H, cw - 12, PATH_H - 4);
    int top = TOOL_H + PATH_H, h = ch - top - STATUS_H - 2;
    f->places->r = gfx_rect(6, top, PLACES_W, h);
    f->list->r = gfx_rect(6 + PLACES_W + 6, top, cw - PLACES_W - 18, h);
}

static void paint_status(gui_win_t *w) {
    files_t *f = w->data;
    gfx_surf_t s = gfx_sub(&w->client, 0, w->client.h - STATUS_H, w->client.w, STATUS_H);
    gfx_fill(&s, 0, 0, s.w, s.h, GUI_C_FACE);
    gfx_text(&s, 8, (s.h - font_ui.h) / 2, &font_ui, f->status, GUI_C_TEXT, GFX_NONE, s.w - 16);
    gui_dirty(w, gfx_rect(0, w->client.h - STATUS_H, w->client.w, STATUS_H));
}

static void set_status(files_t *f, const char *t) {
    strncpy(f->status, t, sizeof f->status - 1);
    paint_status(f->form.win);
}

// Free space. The first time on a thumb drive FatFs may have to count it from
// the FAT, which over USB takes a while: so for a thumb drive the list shows
// first, and the count follows on the next tick.
static bool on_thumb(const char *p) { return strncasecmp(p, "/thumb", 6) == 0 && (p[7] == '/' || !p[7]); }

static void find_free(files_t *f) {
    DWORD free_cl;
    FATFS *fs;
    f->free_text[0] = '\0';
    f->free_pending = false;
    if (f_getfree(f->folder, &free_cl, &fs) != FR_OK) return;
    uint64_t b = (uint64_t)free_cl * fs->csize * 512u;
    if (b >= 1073741824ull) snprintf(f->free_text, sizeof f->free_text, "%.1f GB", (double)b / 1073741824.0);
    else gui_size_text(f->free_text, sizeof f->free_text, (uint32_t)b);
}

static void count_status(files_t *f) {
    char t[96];
    int sel = gw_list_count_selected(f->list);
    const char *items = f->dir.n == 1 ? "item" : "items";
    const char *fr = f->free_pending ? "(counting) " : f->free_text;
    if (sel) snprintf(t, sizeof t, "%d %s, %d selected   %s free", f->dir.n, items, sel, fr);
    else snprintf(t, sizeof t, "%d %s   %s free", f->dir.n, items, fr);
    set_status(f, t);
}

static void files_paint(gui_win_t *w) {
    files_t *f = w->data;
    layout(w);
    gfx_fill(&w->client, 0, 0, w->client.w, w->client.h, GUI_C_FACE);
    gw_form_paint(&f->form);
    paint_status(w);
}

// ---------------------------------------------------------------------------
// The list
// ---------------------------------------------------------------------------

static const uint8_t *icon_for(const gui_dirent_t *e, const char *name) {
    if (e->attr & AM_DIR) return icon_folder16;
    const char *x = gui_path_ext(name);
    if (!strcasecmp(x, ".png") || !strcasecmp(x, ".bmp") || !strcasecmp(x, ".jpg") || !strcasecmp(x, ".jpeg")) return icon_image16;
    if (!strcasecmp(x, ".bin")) return icon_terminal16;
    if (!strcasecmp(x, ".binx")) return icon_app16;
    return icon_notepad16;
}

static const char *cell(gw_t *g, int row, int col, const uint8_t **icon) {
    files_t *f = win_of(g)->data;
    static char buf[32];
    gui_dirent_t *e = &f->dir.e[row];
    const char *name = gui_dir_name(&f->dir, row);
    if (col == 0) { *icon = icon_for(e, name); return name; }
    if (col == 1) {
        if (e->attr & AM_DIR) return "";
        gui_size_text(buf, sizeof buf, e->size);
        return buf;
    }
    int y = 1980 + (e->date >> 9), mo = (e->date >> 5) & 15, d = e->date & 31, h = e->time >> 11, mi = (e->time >> 5) & 63;
    snprintf(buf, sizeof buf, "%04d-%02d-%02d %d:%02d %s", y, mo, d, h % 12 ? h % 12 : 12, mi, h < 12 ? "AM" : "PM");
    return buf;
}

static const char *place_path(int i) {
    static char p[12];
    if (i == 0) return "/";
    snprintf(p, sizeof p, "/thumb%d", i);
    return p;
}

static const char *place_cell(gw_t *g, int row, int col, const uint8_t **icon) {
    (void)g; (void)col;
    *icon = icon_folder16;
    static char t[12];
    if (row == 0) return "SD card";
    snprintf(t, sizeof t, "thumb%d", row);
    return t;
}

static void fill_places(files_t *f) {
    int n = 1;
    for (int i = 1; i <= 2; i++) {
        FILINFO fi;
        if (f_stat(place_path(i), &fi) == FR_OK) n = i + 1;
    }
    f->nplaces = n;
    gw_list_set_rows(f->places, n);
    int cur = 0;
    for (int i = 1; i < n; i++) if (strncasecmp(f->folder, place_path(i), 7) == 0) cur = i;
    gw_list_select(f->places, cur, true);
    gw_redraw(f->places);
}

static void files_reload(files_t *f) {
    gui_win_t *w = f->form.win;
    if (!gui_dir_load(&f->dir, f->folder, NULL, f->sort, f->rev)) {
        if (strcmp(f->folder, "/") != 0) { strcpy(f->folder, "/"); gui_dir_load(&f->dir, f->folder, NULL, f->sort, f->rev); }
    }
    gw_list_set_rows(f->list, f->dir.n);
    char shown[260], title[64];
    gui_path_show(shown, sizeof shown, f->folder);
    gw_set_text(f->path, shown);
    const char *base = strrchr(f->folder, '/');
    snprintf(title, sizeof title, "Files: %s", strcmp(f->folder, "/") == 0 ? "SD card" : base + 1);
    gui_window_title(w, title);
    fill_places(f);
    gw_redraw(f->path);
    gw_redraw(f->list);
    if (on_thumb(f->folder)) { f->free_pending = true; w->ticks = true; }     // after the list is on the screen
    else find_free(f);
    count_status(f);
}

static void go(files_t *f, const char *folder, bool remember) {
    if (remember && strcmp(folder, f->folder) != 0) {
        if (f->nhist == HISTORY) { memmove(f->history[0], f->history[1], sizeof f->history[0] * (HISTORY - 1)); f->nhist--; }
        strncpy(f->history[f->nhist++], f->folder, sizeof f->history[0] - 1);
    }
    strncpy(f->folder, folder, sizeof f->folder - 1);
    f->list->top = 0;
    f->list->focus_row = 0;
    files_reload(f);
}

static bool selected_path(files_t *f, int row, char *out, int n) {
    return gui_path_join(out, n, f->folder, gui_dir_name(&f->dir, row));
}

static void open_row(files_t *f, int row) {
    char p[256];
    if (!selected_path(f, row, p, sizeof p)) return;
    if (f->dir.e[row].attr & AM_DIR) go(f, p, true);
    else gui_open_file(p);
}

static void list_activate(gw_t *g) {
    files_t *f = win_of(g)->data;
    int row = gw_list_selected(g);
    if (row >= 0) open_row(f, row);
}

static void list_change(gw_t *g) { count_status(win_of(g)->data); }

static void list_header(gw_t *g, int col) {
    files_t *f = win_of(g)->data;
    int sort = col == 0 ? GUI_SORT_NAME : col == 1 ? GUI_SORT_SIZE : GUI_SORT_DATE;
    f->rev = f->sort == sort ? !f->rev : false;
    f->sort = sort;
    files_reload(f);
}

static void place_change(gw_t *g) {
    files_t *f = win_of(g)->data;
    int row = gw_list_selected(g);
    if (row >= 0 && strncasecmp(f->folder, place_path(row), row ? 7 : 1) != 0) go(f, place_path(row), true);
    else if (row == 0 && strncasecmp(f->folder, "/thumb", 6) == 0) go(f, "/", true);
}

static void path_enter(files_t *f) {                        // the path box: Enter goes there
    char p[256];
    int k = 0;
    const char *t = f->path->text;
    if (t[0] != '\\' && t[0] != '/') p[k++] = '/';
    for (; *t && k < (int)sizeof p - 1; t++) p[k++] = *t == '\\' ? '/' : *t;
    p[k] = '\0';
    if (k > 1 && p[k - 1] == '/') p[k - 1] = '\0';
    FILINFO fi;
    if (strcmp(p, "/") == 0 || (f_stat(p, &fi) == FR_OK && (fi.fattrib & AM_DIR))) go(f, p, true);
    else { gui_message("Files", "There's no folder by that name."); files_reload(f); }
}

// ---------------------------------------------------------------------------
// Copy, move, delete: built as a list of steps, then run a piece at a time
// ---------------------------------------------------------------------------

static bool add_op(const char *src, const char *dst, bool dir) {
    if (job.n >= JOB_MAX) return false;
    op_t *o = &job.ops[job.n++];
    strncpy(o->src, src, sizeof o->src - 1);
    o->src[sizeof o->src - 1] = '\0';
    strncpy(o->dst, dst ? dst : "", sizeof o->dst - 1);
    o->dst[sizeof o->dst - 1] = '\0';
    o->dir = dir;
    o->rm = false;
    return true;
}

// Everything in a folder, depth first: for a copy the folder comes before
// what's in it, for a delete after
static bool add_tree(const char *src, const char *dst, bool del, int depth) {
    if (depth > 8) return false;
    if (!del && !add_op(src, dst, true)) return false;
    DIR d;
    FILINFO fi;
    if (f_opendir(&d, src) != FR_OK) return false;
    bool ok = true;
    while (ok && f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        char s[256], t[256] = "";
        if (!gui_path_join(s, sizeof s, src, fi.fname)) { ok = false; break; }
        if (!del && !gui_path_join(t, sizeof t, dst, fi.fname)) { ok = false; break; }
        if (fi.fattrib & AM_DIR) ok = add_tree(s, t, del, depth + 1);
        else { ok = add_op(s, t, false); job.total_bytes += (uint32_t)fi.fsize; }
    }
    f_closedir(&d);
    if (ok && del) ok = add_op(src, NULL, true);
    return ok;
}

static bool exists(const char *p) { FILINFO fi; return f_stat(p, &fi) == FR_OK; }

// "name.txt" in a folder where it's already there: "name - Copy.txt", "name - Copy (2).txt"
static void unique_name(char *out, int n, const char *folder, const char *name) {
    gui_path_join(out, n, folder, name);
    if (!exists(out)) return;
    char base[128], ext[32] = "";
    strncpy(base, name, sizeof base - 1);
    base[sizeof base - 1] = '\0';
    char *dot = strrchr(base, '.');
    if (dot && dot != base) { strncpy(ext, dot, sizeof ext - 1); *dot = '\0'; }
    for (int i = 1; i < 100; i++) {
        char nm[200];
        if (i == 1) snprintf(nm, sizeof nm, "%s - Copy%s", base, ext);
        else snprintf(nm, sizeof nm, "%s - Copy (%d)%s", base, i, ext);
        gui_path_join(out, n, folder, nm);
        if (!exists(out)) return;
    }
}

static bool same_drive(const char *a, const char *b) {
    bool ta = strncasecmp(a, "/thumb", 6) == 0 && (a[7] == '/' || !a[7]);
    bool tb = strncasecmp(b, "/thumb", 6) == 0 && (b[7] == '/' || !b[7]);
    if (ta != tb) return false;
    return !ta || a[6] == b[6];
}

static bool job_begin(gui_win_t *w) {
    if (job.on) { gui_message("Files", "Another copy or delete is still going.\nWait for it to finish."); return false; }
    if (!job.ops) job.ops = gui_alloc(JOB_MAX * sizeof(op_t));
    if (!job.buf) job.buf = gui_alloc(COPY_BUF);
    if (!job.ops || !job.buf) { gui_message("Files", "Not enough memory for that."); return false; }
    job.n = job.i = job.errors = 0;
    job.done_bytes = job.total_bytes = 0;
    job.open = false;
    job.win = w;
    return true;
}

static void job_start(void) {
    job.on = true;
    job.win->ticks = true;
}

static void job_end(void) {
    job.on = false;
    if (job.open) { f_close(&job.in); f_close(&job.out); job.open = false; }
    if (job.win) {
        files_t *f = job.win->data;
        job.win->ticks = false;
        files_reload(f);
        if (job.errors) {
            char t[64];
            snprintf(t, sizeof t, "%d item%s couldn't be %s.", job.errors, job.errors == 1 ? "" : "s",
                     job.del ? "deleted" : job.move ? "moved" : "copied");
            gui_message("Files", t);
        }
    }
    job.win = NULL;
}

// Do a piece of the job (about 15 ms of it)
static void job_step(void) {
    absolute_time_t stop = make_timeout_time_ms(15);
    while (job.on && !time_reached(stop)) {
        if (job.i >= job.n) { job_end(); return; }
        op_t *o = &job.ops[job.i];
        if (job.del || o->rm) {
            if (f_unlink(o->src) != FR_OK) job.errors++;
            job.i++;
            continue;
        }
        if (o->dir) {
            if (f_mkdir(o->dst) != FR_OK && !exists(o->dst)) job.errors++;
            job.i++;
            continue;
        }
        if (!job.open) {
            if (f_open(&job.in, o->src, FA_READ) != FR_OK) { job.errors++; job.i++; continue; }
            if (f_open(&job.out, o->dst, FA_WRITE | FA_CREATE_NEW) != FR_OK) { f_close(&job.in); job.errors++; job.i++; continue; }
            job.open = true;
        }
        UINT got = 0, put = 0;
        FRESULT r = f_read(&job.in, job.buf, COPY_BUF, &got);
        if (r == FR_OK && got) r = f_write(&job.out, job.buf, got, &put);
        job.done_bytes += put;
        if (r != FR_OK || put < got || got < COPY_BUF) {         // finished (or failed)
            FILINFO fi;
            bool ok = r == FR_OK && put == got;
            f_close(&job.in);
            f_close(&job.out);
            job.open = false;
            if (ok && f_stat(o->src, &fi) == FR_OK) f_utime(o->dst, &fi);       // keep its date
            if (!ok) { f_unlink(o->dst); job.errors++; }
            else if (job.move) f_unlink(o->src);
            job.i++;
        }
    }
    if (job.on && job.win) {
        files_t *f = job.win->data;
        char t[96], a[24], b[24];
        gui_size_text(a, sizeof a, job.done_bytes);
        gui_size_text(b, sizeof b, job.total_bytes);
        snprintf(t, sizeof t, "%s: %d of %d   %s of %s", job.del ? "Deleting" : job.move ? "Moving" : "Copying",
                 job.i + 1 > job.n ? job.n : job.i + 1, job.n, a, b);
        set_status(f, t);
    }
}

static void do_paste(files_t *f) {
    if (!fclip.n) return;
    gui_win_t *w = f->form.win;
    if (!job_begin(w)) return;
    bool cut = fclip.cut;
    job.del = false;
    job.move = cut;
    for (int i = 0; i < fclip.n; i++) {
        const char *src = fclip.paths + i * FCLIP_LEN;
        const char *name = strrchr(src, '/') + 1;
        size_t sl = strlen(src);
        char dst[256];
        if (cut && same_drive(src, f->folder)) {            // a move on the same drive: just rename
            gui_path_join(dst, sizeof dst, f->folder, name);
            if (strcmp(dst, src) == 0) continue;
            if (strncasecmp(dst, src, sl) == 0 && dst[sl] == '/') { job.errors++; continue; }   // into itself
            if (f_rename(src, dst) != FR_OK) job.errors++;
            continue;
        }
        unique_name(dst, sizeof dst, f->folder, name);
        if (strncasecmp(dst, src, sl) == 0 && dst[sl] == '/') { job.errors++; continue; }
        FILINFO fi;
        if (f_stat(src, &fi) != FR_OK) { job.errors++; continue; }
        if (!(fi.fattrib & AM_DIR)) {
            add_op(src, dst, false);
            job.total_bytes += (uint32_t)fi.fsize;
            continue;
        }
        int start = job.n;
        if (!add_tree(src, dst, false, 0)) { gui_message("Files", "That's too many files to copy at once."); job.n = 0; break; }
        if (cut) {                                          // moved between drives: then remove the emptied folders, deepest first
            for (int k = job.n - 1; k >= start; k--) {
                if (!job.ops[k].dir || job.ops[k].rm) continue;
                char p[256];
                strcpy(p, job.ops[k].src);
                if (add_op(p, NULL, true)) job.ops[job.n - 1].rm = true;
            }
        }
    }
    if (cut) fclip.n = 0;                                   // a cut can be pasted once
    if (job.n) job_start();
    else job_end();
}

static void clip_set(files_t *f, bool cut) {
    if (!fclip.paths) fclip.paths = gui_alloc(FCLIP_MAX * FCLIP_LEN);
    if (!fclip.paths) return;
    fclip.n = 0;
    fclip.cut = cut;
    for (int r = 0; r < f->list->rows && fclip.n < FCLIP_MAX; r++) {
        if (!f->list->sel[r]) continue;
        if (selected_path(f, r, fclip.paths + fclip.n * FCLIP_LEN, FCLIP_LEN)) fclip.n++;
    }
    char t[64];
    snprintf(t, sizeof t, "%d item%s %s; open a folder and Paste", fclip.n, fclip.n == 1 ? "" : "s", cut ? "cut" : "copied");
    if (fclip.n) set_status(f, t);
}

static void delete_answer(int b, void *ctx) {
    files_t *f = ((gui_win_t *)ctx)->data;
    if (b != 0) return;
    if (!job_begin(f->form.win)) return;
    job.del = true;
    job.move = false;
    for (int r = 0; r < f->list->rows; r++) {
        if (!f->list->sel[r]) continue;
        char p[256];
        if (!selected_path(f, r, p, sizeof p)) continue;
        if (f->dir.e[r].attr & AM_DIR) {
            if (!add_tree(p, NULL, true, 0)) { gui_message("Files", "That's too many files to delete at once."); job.n = 0; break; }
        } else add_op(p, NULL, false);
    }
    if (job.n) job_start();
    else job_end();
}

static void do_delete(files_t *f) {
    int n = gw_list_count_selected(f->list);
    if (!n) return;
    char q[160];
    int row = gw_list_selected(f->list);
    if (n == 1) snprintf(q, sizeof q, "Delete %s%s?", gui_dir_name(&f->dir, row),
                         (f->dir.e[row].attr & AM_DIR) ? " and everything in it" : "");
    else snprintf(q, sizeof q, "Delete these %d items?", n);
    static const char *const yn[] = { "Delete", "Cancel" };
    gui_ask(f->form.win, "Delete", q, yn, 2, delete_answer, f->form.win);
}

static void rename_answer(const char *text, void *ctx) {
    files_t *f = ((gui_win_t *)ctx)->data;
    int row = gw_list_selected(f->list);
    if (!text || !text[0] || row < 0) return;
    char from[256], to[256];
    selected_path(f, row, from, sizeof from);
    if (strchr(text, '/') || strchr(text, '\\') || !gui_path_join(to, sizeof to, f->folder, text)) {
        gui_message("Rename", "A name can't have \\ or / in it.");
        return;
    }
    if (f_rename(from, to) != FR_OK) gui_message("Rename", "It couldn't be renamed (is the name in use?)");
    files_reload(f);
}

static void do_rename(files_t *f) {
    int row = gw_list_selected(f->list);
    if (row < 0) return;
    gui_input(f->form.win, "Rename", "New name:", gui_dir_name(&f->dir, row), rename_answer, f->form.win);
}

static void newfolder_answer(const char *text, void *ctx) {
    files_t *f = ((gui_win_t *)ctx)->data;
    if (!text || !text[0]) return;
    char p[256];
    if (strchr(text, '/') || strchr(text, '\\') || !gui_path_join(p, sizeof p, f->folder, text)) return;
    if (f_mkdir(p) != FR_OK) gui_message("New folder", "The folder couldn't be made (is the name in use?)");
    files_reload(f);
    for (int r = 0; r < f->dir.n; r++)
        if (strcasecmp(gui_dir_name(&f->dir, r), text) == 0) { gw_list_select(f->list, r, true); gw_redraw(f->list); }
}

static void do_newfolder(files_t *f) {
    char name[32] = "New folder", p[256];
    for (int i = 2; i < 100 && gui_path_join(p, sizeof p, f->folder, name) && exists(p); i++) snprintf(name, sizeof name, "New folder (%d)", i);
    gui_input(f->form.win, "New folder", "Name:", name, newfolder_answer, f->form.win);
}

static void do_back(files_t *f) {
    if (!f->nhist) return;
    char p[128];
    strcpy(p, f->history[--f->nhist]);
    go(f, p, false);
}

static void do_up(files_t *f) {
    if (strcmp(f->folder, "/") == 0) return;
    char p[256];
    strcpy(p, f->folder);
    gui_path_up(p);
    go(f, p, true);
}

// ---------------------------------------------------------------------------
// Buttons, menu, keys
// ---------------------------------------------------------------------------

static void b_back(gw_t *g)  { do_back(win_of(g)->data); }
static void b_up(gw_t *g)    { do_up(win_of(g)->data); }
static void b_new(gw_t *g)   { do_newfolder(win_of(g)->data); }
static void b_copy(gw_t *g)  { clip_set(win_of(g)->data, false); }
static void b_cut(gw_t *g)   { clip_set(win_of(g)->data, true); }
static void b_paste(gw_t *g) { do_paste(win_of(g)->data); }
static void b_ren(gw_t *g)   { do_rename(win_of(g)->data); }
static void b_del(gw_t *g)   { do_delete(win_of(g)->data); }

static gui_win_t *menu_win;
static const char *const row_menu[] = { "Open\tEnter", "-", "Copy\tCtrl+C", "Cut\tCtrl+X", "Paste\tCtrl+V", "-",
                                        "Rename\tF2", "Delete\tDel", "-", "New folder" };

static void row_menu_chosen(int i, void *ctx) {
    (void)ctx;
    if (!menu_win || i < 0) return;
    files_t *f = menu_win->data;
    switch (i) {
        case 0: { int r = gw_list_selected(f->list); if (r >= 0) open_row(f, r); break; }
        case 2: clip_set(f, false); break;
        case 3: clip_set(f, true); break;
        case 4: do_paste(f); break;
        case 6: do_rename(f); break;
        case 7: do_delete(f); break;
        case 9: do_newfolder(f); break;
    }
}

static void list_menu(gw_t *g, int row, int sx, int sy) {
    menu_win = win_of(g);
    static const char *items[10];
    memcpy(items, row_menu, sizeof items);
    static char paste_dim[] = "!Paste\tCtrl+V", open_dim[] = "!Open\tEnter", ren_dim[] = "!Rename\tF2",
                del_dim[] = "!Delete\tDel", copy_dim[] = "!Copy\tCtrl+C", cut_dim[] = "!Cut\tCtrl+X";
    if (!fclip.n) items[4] = paste_dim;
    if (row < 0) { items[0] = open_dim; items[2] = copy_dim; items[3] = cut_dim; items[6] = ren_dim; items[7] = del_dim; }
    gui_menu(menu_win, sx, sy, items, 10, row_menu_chosen, NULL);
}

static bool files_event(gui_win_t *w, const gui_event_t *e) {
    files_t *f = w->data;
    if (e->type == GUI_EV_TICK) {
        if (job.on && job.win == w) job_step();
        else if (f->free_pending) {
            // A thumb drive's free space is counted in the background after it's
            // plugged in (usbdisk.c): wait for that rather than counting again
            if (on_thumb(f->folder) && usbdisk_free_pending(f->folder[6] - '0')) return true;
            find_free(f);
            count_status(f);
            w->ticks = false;
        }
        return true;
    }
    if (e->type == GUI_EV_RESIZE) return true;
    if (e->type == GUI_EV_FOCUS && !job.on) {               // a thumb drive may have come or gone meanwhile
        FILINFO fi;
        if (strcmp(f->folder, "/") != 0 && f_stat(f->folder, &fi) != FR_OK) go(f, "/", false);
        else fill_places(f);
    }
    if (e->type == GUI_EV_KEY) {
        bool ctrl = e->mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL);
        bool alt = e->mods & (KEYBOARD_MODIFIER_LEFTALT | KEYBOARD_MODIFIER_RIGHTALT);
        if (f->form.focus == f->path) {
            if (e->key == HID_KEY_ENTER || e->key == HID_KEY_KEYPAD_ENTER) { path_enter(f); return true; }
            if (e->key == HID_KEY_ESCAPE) { files_reload(f); gw_focus(f->list); return true; }
        } else {
            if (ctrl && e->key == HID_KEY_C) { clip_set(f, false); return true; }
            if (ctrl && e->key == HID_KEY_X) { clip_set(f, true); return true; }
            if (ctrl && e->key == HID_KEY_V) { do_paste(f); return true; }
            if (e->key == HID_KEY_DELETE) { do_delete(f); return true; }
            if (e->key == HID_KEY_F2) { do_rename(f); return true; }
            if (e->key == HID_KEY_BACKSPACE || (alt && e->key == HID_KEY_ARROW_UP)) { do_up(f); return true; }
            if (alt && e->key == HID_KEY_ARROW_LEFT) { do_back(f); return true; }
        }
        if (e->key == HID_KEY_F5) { files_reload(f); return true; }
    }
    if (e->type == GUI_EV_MOUSE_DOWN && (e->button & SHRED_MOUSE_BACK)) { do_back(f); return true; }
    return gw_form_event(&f->form, e);
}

static void files_destroy(gui_win_t *w) {
    files_t *f = w->data;
    if (job.win == w) { job.win = NULL; job_end(); }
    if (menu_win == w) menu_win = NULL;
    gui_dir_free(&f->dir);
    for (int i = 0; i < f->form.n; i++) { gui_free(f->form.g[i]->sel); gui_free(f->form.g[i]); }
    gui_free(f);
}

void gui_files_open(const char *folder) {
    gui_win_t *w = gui_window_new("Files", icon_folder16, FW_W, FW_H, GUI_WIN_NORMAL);
    if (!w) return;
    files_t *f = gui_alloc(sizeof *f);
    if (!f) { gui_window_close(w); return; }
    memset(f, 0, sizeof *f);
    w->data = f;
    w->min_w = 420;
    w->min_h = 220;
    gw_form_init(&f->form, w);
    const char *names[8] = { "Back", "Up", "New folder", "Copy", "Cut", "Paste", "Rename", "Delete" };
    void (*fns[8])(gw_t *) = { b_back, b_up, b_new, b_copy, b_cut, b_paste, b_ren, b_del };
    const uint8_t *icons[8] = { icon_back16, icon_up16, icon_newfolder16, icon_copy16, icon_cut16, icon_paste16,
                                icon_rename16, icon_delete16 };
    gw_t **slots[8] = { &f->back, &f->up, &f->newf, &f->copy, &f->cut, &f->paste, &f->ren, &f->del };
    for (int i = 0; i < 8; i++) {
        *slots[i] = gw_add(&f->form, GW_BUTTON, 0, 0, 10, 10, names[i]);
        if (!*slots[i]) { gui_window_close(w); return; }
        (*slots[i])->flat = true;
        (*slots[i])->icon16 = icons[i];
        (*slots[i])->on_click = fns[i];
    }
    f->path = gw_add(&f->form, GW_TEXT, 0, 0, 10, 10, "");
    f->places = gw_add(&f->form, GW_LIST, 0, 0, 10, 10, NULL);
    f->list = gw_add(&f->form, GW_LIST, 0, 0, 10, 10, NULL);
    if (!f->path || !f->places || !f->list || !gw_list_setup(f->list, 2048) || !gw_list_setup(f->places, 3)) {
        gui_window_close(w);
        return;
    }
    f->places->ncols = 1;
    f->places->cols[0] = (gw_col_t){ "Places", 0, false };
    f->places->cell = place_cell;
    f->places->on_change = place_change;
    f->list->ncols = 3;
    f->list->cols[0] = (gw_col_t){ "Name", 230, false };
    f->list->cols[1] = (gw_col_t){ "Size", 80, true };
    f->list->cols[2] = (gw_col_t){ "Modified", 0, false };
    f->list->cell = cell;
    f->list->multi = true;
    f->list->on_click = list_activate;
    f->list->on_change = list_change;
    f->list->on_header = list_header;
    f->list->on_menu = list_menu;
    f->form.focus = f->list;
    w->paint = files_paint;
    w->event = files_event;
    w->destroy = files_destroy;
    strcpy(f->folder, folder ? folder : "/");
    layout(w);
    files_reload(f);
    gui_window_repaint(w);
}

// ---------------------------------------------------------------------------
// Opening a file in the right app
// ---------------------------------------------------------------------------

static bool ext_in(const char *x, const char *const list[]) {
    for (int i = 0; list[i]; i++) if (!strcasecmp(x, list[i])) return true;
    return false;
}

void gui_open_file(const char *path) {
    static const char *const text[] = { ".txt", ".bat", ".bas", ".cfg", ".ini", ".log", ".md", ".c", ".h", ".csv",
                                        ".json", ".xml", ".htm", ".html", ".py", ".asm", ".s", ".inc", ".hlp", NULL };
    static const char *const sound[] = { ".wav", ".mp3", NULL };
    const char *x = gui_path_ext(path);
    char shown[260], cmd[300];
    gui_path_show(shown, sizeof shown, path);
    if (ext_in(x, text) || !x[0]) { gui_notepad_open(path); return; }
    if (!strcasecmp(x, ".bin") || !strcasecmp(x, ".binx")) { gui_run_program(shown); return; }
    if (ext_in(x, sound)) { snprintf(cmd, sizeof cmd, "play \"%s\"", shown); gui_term_command(cmd); return; }
    if (gui_image_type(path)) { gui_viewer_open(path); return; }
    char t[300];
    snprintf(t, sizeof t, "There's no app for %s files yet.\nNotepad can open it as text from its File menu.", x);
    gui_message("Files", t);
}
