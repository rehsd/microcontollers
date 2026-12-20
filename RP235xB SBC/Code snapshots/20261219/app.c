#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "ff.h"
#include "console.h"
#include "fs.h"
#include "psramctl.h"
#include "mcp23s17.h"
#include "seg7.h"
#include "hardware/sync.h"
#include "video.h"
#include "vterm.h"
#include "keyboard.h"
#include "mouse.h"
#include "nespad.h"
#include "wm8960.h"
#include "cpuload.h"
#include "shredos.h"
#include "app.h"
#include "rtc.h"
#include "gui_prog.h"
#include "radio.h"
#include "gui.h"
#include "webget.h"
#include "faultlog.h"
#include "credstore.h"
#include "ppool.h"
#include "gpioctl.h"
#include "oled.h"
#include "sysmon.h"
#include "pico/unique_id.h"
#include "hardware/structs/sysinfo.h"

#define APP_FILES       4           // files a program can have open at once
#define APP_ARGS        8           // words on the command line, including the name
#define LOAD_CHUNK      4096

extern char __psram_end__;          // end of shred OS's own variables in PSRAM (linker)

#define APP_PSRAM   __uninitialized_psram("app")    // internal RAM is scarce
#define TASK_STACK_MIN  (16u * 1024)        // each program's stack, in PSRAM (at least this)
#define TASK_STACK_MAX  (64u * 1024)
#define REGION_ALIGN    0x10000u            // programs go at 64 KB steps (a MOVW's constant then never changes)
#define SRAM_SPARE      (24u * 1024)        // heap left over before a program's stack goes in internal RAM

// One program. Its code, data, heap and stack are one block from the PSRAM
// pool. It runs in thread mode on the process stack (PSP), so interrupts keep
// using the main stack in internal RAM, as the HDMI and sound ones must.
// Programs take turns: one runs until it waits (for an event, a key, the
// time, or yield()), then shred OS's own work and the next program run.
enum { T_FREE, T_ALIVE, T_ENDED };
typedef struct {
    uint8_t  *mem;                  // the block (owner PP_TASK + its number)
    uint32_t  base, region;         // where it runs: code, data, heap
    uint8_t  *stack;
    uint32_t  stack_size;
    bool      stack_in_sram;        // (from the heap: interrupts save registers on it, faster there)
    uint32_t  sp;                   // its stack pointer while another runs
    shred_app_entry_t entry;
    jmp_buf   exit_jmp;             // exit() and a crash come back here (on its own stack)
    int       exit_code;
    bool      fault_ended;
    uint32_t  fault_pc, fault_lr, fault_cfsr;
    bool      detached;             // started from the desktop: no console of its own
    bool      want_cpu;             // it gave way with work still to do (yield)
    int       argc;
    char     *argv[APP_ARGS + 1];
    char      args[128];
    char      path[256];            // its file, as a full path
    FIL       files[APP_FILES];
    bool      file_open[APP_FILES];
} task_t;

static task_t APP_PSRAM tasks[APP_TASKS];
static const shred_api_t api;               // (the table, below)
static volatile uint8_t tstate[APP_TASKS];  // T_* (internal RAM: the scheduler looks often)
static volatile int cur = -1;               // the program running now (-1: shred OS itself)
static bool sched_busy;
static int  rr;                             // whose turn comes first next time

static FIL   APP_PSRAM load_file;
static char  name_buf[160];         // program path being tried
static char  arg_buf[128];
static char *arg_v[APP_ARGS + 1];
static void (*idle_hook)(void) = NULL;

void app_set_idle_hook(void (*fn)(void)) { idle_hook = fn; gui_prog_set_idle(fn); }

int app_current(void) { return cur; }

bool app_running(void) {
    for (int i = 0; i < APP_TASKS; i++) if (tstate[i] != T_FREE) return true;
    return false;
}

int app_count(void) {
    int n = 0;
    for (int i = 0; i < APP_TASKS; i++) if (tstate[i] == T_ALIVE) n++;
    return n;
}

const char *app_task_path(int i) { return i >= 0 && i < APP_TASKS && tstate[i] == T_ALIVE ? tasks[i].path : NULL; }
uint32_t app_task_memory(int i) { return i >= 0 && i < APP_TASKS && tstate[i] == T_ALIVE ? tasks[i].region + tasks[i].stack_size : 0; }
bool app_task_stack_in_sram(int i) { return i >= 0 && i < APP_TASKS && tstate[i] == T_ALIVE && tasks[i].stack_in_sram; }
bool app_task_detached(int i) { return i >= 0 && i < APP_TASKS && tasks[i].detached; }

const char *app_program_path(void) {
    if (cur >= 0) return tasks[cur].path;
    for (int i = 0; i < APP_TASKS; i++) if (tstate[i] == T_ALIVE) return tasks[i].path;
    return NULL;
}

// A fault in a program's own code (faultlog.c) comes back here, in place of
// restarting the board: as if the program had called exit()
volatile bool     app_fault_armed;
volatile uint32_t app_fault_pc, app_fault_lr, app_fault_cfsr;
volatile uint32_t app_fault_lo, app_fault_hi;      // the running program's code and data
char              app_fault_name[48];

void __not_in_flash_func(app_fault_resume)(void) {
    task_t *t = &tasks[cur];
    t->fault_ended = true;
    t->fault_pc = app_fault_pc;
    t->fault_lr = app_fault_lr;
    t->fault_cfsr = app_fault_cfsr;
    t->exit_code = -1;
    longjmp(t->exit_jmp, 1);
}

// ---------------------------------------------------------------------------
// Taking turns
// ---------------------------------------------------------------------------

// From shred OS (main stack) into a program: r0 = where its stack pointer is
// kept, r1 = its stack's limit. Saves shred OS's registers on the main stack,
// moves the thread to the process stack, and restores the program's
// registers from there. Comes back when the program calls switch_out().
__attribute__((naked, noinline))
static void switch_in(uint32_t *sp_slot, uint32_t limit) {
    (void)sp_slot; (void)limit;
    __asm volatile(
        "push   {r4-r11, lr}\n"
        "vpush  {s16-s31}\n"
        "ldr    r2, [r0]\n"
        "movs   r3, #0\n"
        "msr    psplim, r3\n"       // (no limit while the pointer moves)
        "msr    psp, r2\n"
        "msr    psplim, r1\n"
        "mrs    r3, control\n"
        "orr    r3, r3, #2\n"       // SPSEL: the thread uses the process stack
        "msr    control, r3\n"
        "isb\n"
        "vpop   {s16-s31}\n"
        "pop    {r4-r11, pc}\n"
    );
}

// From a program back to shred OS: r0 = where to keep its stack pointer
__attribute__((naked, noinline))
static void switch_out(uint32_t *sp_slot) {
    (void)sp_slot;
    __asm volatile(
        "push   {r4-r11, lr}\n"
        "vpush  {s16-s31}\n"
        "str    sp, [r0]\n"
        "mrs    r3, control\n"
        "bic    r3, r3, #2\n"       // back to the main stack, just as switch_in() left it
        "msr    control, r3\n"
        "isb\n"
        "vpop   {s16-s31}\n"
        "pop    {r4-r11, pc}\n"
    );
}

// The first thing a program does: call its entry point; whichever way it
// ends (returning, exit(), a crash) it comes back here, then for good to
// shred OS
static void task_start(void) {
    task_t *t = &tasks[cur];
    if (setjmp(t->exit_jmp) == 0) t->exit_code = t->entry(&api, t->argc, t->argv);
    tstate[cur] = T_ENDED;
    for (;;) switch_out(&t->sp);
}

static void task_end(int i);

static void resume(int i) {
    task_t *t = &tasks[i];
    cur = i;
    app_fault_lo = t->base;
    app_fault_hi = t->base + t->region;
    memcpy(app_fault_name, t->path, sizeof app_fault_name - 1);
    app_fault_name[sizeof app_fault_name - 1] = '\0';
    __dmb();
    app_fault_armed = true;
    int was = cpuload_enter(CPU_PROGRAM);
    switch_in(&t->sp, (uint32_t)(uintptr_t)t->stack);
    cpuload_leave(was);
    app_fault_armed = false;
    cur = -1;
    if (tstate[i] == T_ENDED) task_end(i);
}

// Inside a program: let shred OS and the other programs run, then carry on.
// want_cpu: it has work to do (yield) rather than waiting for something.
// False if called from shred OS itself (nothing to give way to).
bool app_wait(bool want_cpu) {
    int i = cur;
    if (i < 0) return false;
    tasks[i].want_cpu = want_cpu;
    switch_out(&tasks[i].sp);
    return true;
}

// shred OS's background work calls this: each program gets a turn. Not from
// inside a program, nor from shredx's own code (a program's turn calls into
// shredx), nor again while it's already going.
void app_task(void) {
    if (cur >= 0 || sched_busy || gui_inside()) return;
    sched_busy = true;
    for (int k = 0; k < APP_TASKS; k++) {
        int i = (rr + k) % APP_TASKS;
        if (tstate[i] == T_ALIVE) resume(i);
    }
    rr = (rr + 1) % APP_TASKS;
    sched_busy = false;
}

// A program has work waiting (so shred OS shouldn't sleep between turns)
bool app_wants_cpu(void) {
    for (int i = 0; i < APP_TASKS; i++) if (tstate[i] == T_ALIVE && tasks[i].want_cpu) return true;
    return false;
}

static void api_exit(int code) {
    tasks[cur].exit_code = code;
    longjmp(tasks[cur].exit_jmp, 1);
}

static int  api_putchar(int c)          { return putchar(c); }
static int  api_puts(const char *s)     { return puts(s); }

// Keys from the console that started it; a program started from the desktop has none
static int api_getkey(int timeout_ms) {
    if (cur < 0 || tasks[cur].detached) {
        if (timeout_ms != 0) app_wait(false);
        return -1;
    }
    absolute_time_t until = make_timeout_time_ms(timeout_ms < 0 ? 0 : (uint32_t)timeout_ms);
    for (;;) {
        int c = console_raw_getc(0);
        if (c >= 0) return c;
        if (timeout_ms == 0 || (timeout_ms > 0 && time_reached(until))) return -1;
        app_wait(false);
    }
}

static bool api_key_pressed(void) { return cur >= 0 && !tasks[cur].detached && console_key_pressed(); }

// ---------------------------------------------------------------------------
// The function table (shredos.h)
// ---------------------------------------------------------------------------

static uint64_t api_time_us(void) { return time_us_64(); }

static void api_sleep_ms(uint32_t ms) {
    absolute_time_t until = make_timeout_time_ms(ms);
    do app_wait(false); while (!time_reached(until));      // the others meanwhile
}

static bool handle_ok(int h) { return cur >= 0 && h >= 0 && h < APP_FILES && tasks[cur].file_open[h]; }

static int api_fs_open(const char *path, int mode) {
    BYTE m;
    switch (mode) {
        case SHRED_O_READ:   m = FA_READ; break;
        case SHRED_O_WRITE:  m = FA_WRITE | FA_CREATE_ALWAYS; break;
        case SHRED_O_APPEND: m = FA_WRITE | FA_OPEN_APPEND; break;
        case SHRED_O_UPDATE: m = FA_READ | FA_WRITE; break;
        default: return -(int)FR_INVALID_PARAMETER;
    }
    if (!fs_mounted()) return -(int)FR_NOT_READY;
    if (cur < 0) return -(int)FR_INVALID_OBJECT;
    for (int h = 0; h < APP_FILES; h++) {
        if (tasks[cur].file_open[h]) continue;
        FRESULT r = f_open(&tasks[cur].files[h], path, m);
        if (r != FR_OK) return -(int)r;
        tasks[cur].file_open[h] = true;
        return h;
    }
    return -(int)FR_TOO_MANY_OPEN_FILES;
}

static int api_fs_read(int h, void *buf, uint32_t bytes) {
    UINT got;
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    FRESULT r = f_read(&tasks[cur].files[h], buf, bytes, &got);
    return r == FR_OK ? (int)got : -(int)r;
}

static int api_fs_write(int h, const void *buf, uint32_t bytes) {
    UINT put;
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    FRESULT r = f_write(&tasks[cur].files[h], buf, bytes, &put);
    return r == FR_OK ? (int)put : -(int)r;
}

static int api_fs_seek(int h, uint32_t position) {
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    return -(int)f_lseek(&tasks[cur].files[h], position);
}

static uint32_t api_fs_tell(int h) { return handle_ok(h) ? (uint32_t)f_tell(&tasks[cur].files[h]) : 0; }
static uint32_t api_fs_size(int h) { return handle_ok(h) ? (uint32_t)f_size(&tasks[cur].files[h]) : 0; }

static int api_fs_close(int h) {
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    tasks[cur].file_open[h] = false;
    return -(int)f_close(&tasks[cur].files[h]);
}

static int api_fs_remove(const char *path) { return -(int)f_unlink(path); }

// ---- version 6 ----

static bool api_datetime(shred_datetime_t *now) {
    rtc_datetime_t t;
    if (!rtc_present() || rtc_lost_power() || !rtc_get(&t)) return false;
    now->year = t.year; now->month = t.month; now->day = t.day;
    now->hour = t.hour; now->minute = t.minute; now->second = t.second;
    now->weekday = (uint8_t)rtc_weekday(&t);
    return true;
}

static int api_fs_rename(const char *from, const char *to) { return fs_mounted() ? -(int)f_rename(from, to) : -(int)FR_NOT_READY; }
static int api_fs_mkdir(const char *path) { return fs_mounted() ? -(int)f_mkdir(path) : -(int)FR_NOT_READY; }

static int api_fs_rmdir(const char *path) {
    FILINFO fi;
    if (!fs_mounted()) return -(int)FR_NOT_READY;
    FRESULT r = f_stat(path, &fi);
    if (r != FR_OK) return -(int)r;
    if (!(fi.fattrib & AM_DIR)) return -(int)FR_NO_PATH;
    return -(int)f_unlink(path);                // FatFs won't remove a folder that isn't empty
}

// Split "folder/pattern": a folder alone (or one ending in a separator) means everything in it
static int api_fs_dir(const char *pattern, int n, shred_dirent_t *e) {
    static DIR d;
    static FILINFO APP_PSRAM fi;
    static char APP_PSRAM folder[256];
    if (!fs_mounted()) return -(int)FR_NOT_READY;
    snprintf(folder, sizeof folder, "%s", pattern && pattern[0] ? pattern : ".");
    const char *pat = "*";
    // a folder given by itself?
    FRESULT r = f_stat(folder, &fi);
    bool whole = strcmp(folder, ".") == 0 || strcmp(folder, "/") == 0 || strcmp(folder, "\\") == 0 ||
                 (r == FR_OK && (fi.fattrib & AM_DIR));
    if (!whole) {
        char *cut = NULL;
        for (char *p = folder; *p; p++) if (*p == '/' || *p == '\\') cut = p;
        static char patbuf[64];
        if (cut) {
            snprintf(patbuf, sizeof patbuf, "%s", cut + 1);
            if (cut == folder) cut[1] = '\0'; else *cut = '\0';
        } else {
            snprintf(patbuf, sizeof patbuf, "%s", folder);
            strcpy(folder, ".");
        }
        pat = patbuf;
    }
    r = f_findfirst(&d, &fi, folder, pat);
    int k = 0;
    while (r == FR_OK && fi.fname[0]) {
        if (!(fi.fattrib & (AM_HID | AM_SYS))) {
            if (k == n) {
                snprintf(e->name, sizeof e->name, "%s", fi.fname);
                e->size = (uint32_t)fi.fsize;
                e->is_dir = (fi.fattrib & AM_DIR) != 0;
                f_closedir(&d);
                return 1;
            }
            k++;
        }
        r = f_findnext(&d, &fi);
    }
    f_closedir(&d);
    return r == FR_OK ? 0 : -(int)r;
}

static void api_gpio_init(unsigned pin)              { if (pin < NUM_BANK0_GPIOS) gpio_init(pin); }
static void api_gpio_set_dir(unsigned pin, bool out) { if (pin < NUM_BANK0_GPIOS) gpio_set_dir(pin, out); }
static void api_gpio_put(unsigned pin, bool value)   { if (pin < NUM_BANK0_GPIOS) gpio_put(pin, value); }
static bool api_gpio_get(unsigned pin)               { return pin < NUM_BANK0_GPIOS && gpio_get(pin); }

// ---- Version 2: graphics, held keys, pads, sound ----

static bool gfx_on = false;
static int  gfx_owner = -1;             // the program that has the whole screen

static bool api_gfx_begin(shred_gfx_t *screen) {
    if (!screen || !video_running() || !video_fb()) return false;
    if (gfx_on && gfx_owner != cur) return false;           // another program has it
    if (!gfx_on) {
        gfx_owner = cur;
        vterm_pause();                  // the console stops drawing; its text is kept for later
        keyboard_set_capture(true);
        gfx_on = true;
    }
    screen->pixels = video_fb();
    screen->width  = VIDEO_WIDTH;
    screen->height = VIDEO_HEIGHT;
    screen->stride = VIDEO_WIDTH;
    screen->format = SHRED_GFX_RGB332;
    return true;
}

static void api_gfx_end(void) {
    if (!gfx_on || (cur >= 0 && gfx_owner != cur)) return;
    gfx_owner = -1;
    gfx_on = false;
    keyboard_set_capture(false);
    vterm_resume();                     // redraws the console over whatever the program drew
}

static uint32_t api_pad_read(void) {
    uint8_t b[NESPAD_COUNT] = { 0 };
    bool present[NESPAD_COUNT] = { false };
    nespad_read(b, present);
    uint32_t v = b[0];
    if (present[0]) v |= SHRED_PAD1_PRESENT;
#if NESPAD_COUNT > 1
    v |= (uint32_t)b[1] << 8;
    if (present[1]) v |= SHRED_PAD2_PRESENT;
#endif
    return v;
}

static void api_yield(void) { app_wait(true); }

// The heartbeat LED: a program can have it (main.c stops blinking it meanwhile)
static int led_owner = -1;
bool app_led_taken(void) { return led_owner >= 0; }
static void api_led(int state) {
    if (state < 0) { if (led_owner == cur) led_owner = -1; return; }
    led_owner = cur;
    gpio_put(PIN_HEARTBEAT_LED, state != 0);
}

// The OLED: a program can draw on it; shred OS's splash comes back when it ends
static int oled_owner = -1;
static void oled_give_back(void) {
    oled_owner = -1;
    oled_splash("shred OS", CURRENT_BUILD_VERSION);
}
static int api_oled(const uint8_t *frame) {
    if (!oled_present()) return 0;
    if (!frame) { if (oled_owner == cur) oled_give_back(); return 1; }
    oled_owner = cur;
    oled_clear();
    oled_draw_bitmap(0, 0, OLED_WIDTH, OLED_HEIGHT, frame);
    oled_update();
    return 1;
}

// The board's readings (version 17)
static void api_board_info(shred_board_info_t *o) {
    memset(o, 0, sizeof *o);
    o->temp_c = sysinfo_read_temp_c();
    sysinfo_rails_t r;
    sysinfo_read_rails(&r);
    o->rails_ok = r.ok;
    o->v5v0 = r.vsys;
    o->v3v3 = r.v3v3;
    o->vbus = r.vbus;
    o->v1v1 = r.v1v1;
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    memcpy(o->chip_id, id.id, sizeof o->chip_id < PICO_UNIQUE_BOARD_ID_SIZE_BYTES ? sizeof o->chip_id : PICO_UNIQUE_BOARD_ID_SIZE_BYTES);
    o->chip_info = sysinfo_hw->chip_id;
}

// A file's details; its attributes (version 17)
static int api_fs_stat(const char *path, shred_stat_t *o) {
    FILINFO fi;
    memset(o, 0, sizeof *o);
    if (!fs_mounted()) return -(int)FR_NOT_READY;
    if (!strcmp(path, "/") || !strcmp(path, "\\")) { o->attrib = SHRED_ATTR_DIR; return 0; }    // (f_stat: no root)
    FRESULT r = f_stat(path, &fi);
    if (r != FR_OK) return -(int)r;
    o->size = (uint32_t)fi.fsize;
    o->attrib = fi.fattrib & (AM_RDO | AM_HID | AM_SYS | AM_DIR | AM_ARC);
    o->when.year = (uint16_t)(1980 + (fi.fdate >> 9));
    o->when.month = (uint8_t)((fi.fdate >> 5) & 15);
    o->when.day = (uint8_t)(fi.fdate & 31);
    o->when.hour = (uint8_t)(fi.ftime >> 11);
    o->when.minute = (uint8_t)((fi.ftime >> 5) & 63);
    o->when.second = (uint8_t)((fi.ftime & 31) * 2);
    return 0;
}

static int api_fs_attrib(const char *path, uint8_t attrib, uint8_t mask) {
    if (!fs_mounted()) return -(int)FR_NOT_READY;
    mask &= AM_RDO | AM_HID | AM_SYS | AM_ARC;
    return -(int)f_chmod(path, attrib & mask, mask);
}

// Sound effects: up to SND_VOICES unsigned 8-bit mono samples, mixed into the
// codec's 48 kHz stream. sound_render() runs in the audio interrupt and reads
// the samples from the program's memory, so everything is stopped before the
// program is unloaded.
#define SND_VOICES  4
typedef struct {
    const uint8_t *data;        // NULL = free
    uint32_t count;
    uint32_t pos;               // 16.16 fixed point, in samples
    uint32_t step;              // advance per output frame
    int32_t  volume;            // 0-255
    int8_t   owner;             // the program whose samples they are
} snd_voice_t;
static snd_voice_t snd[SND_VOICES];

// The stream: a ring the program fills (stream_write, stream_write16) and the
// interrupt empties. One writer and one reader, so the two indexes need no
// lock. The samples are kept as 16-bit; 8-bit ones are widened on the way in.
#define STREAM_SIZE 4096                    // samples; a power of two
static int16_t  stream_buf[STREAM_SIZE];
static volatile uint32_t stream_head;       // next slot to write (program)
static volatile uint32_t stream_tail;       // next sample to play (interrupt)
static volatile uint32_t stream_step;       // 16.16: stream samples per output frame
static volatile int32_t  stream_volume;
static uint32_t stream_frac;                // interrupt only: fraction of a sample played

static void sound_render(uint32_t *frames, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        int32_t mix = 0;
        for (int v = 0; v < SND_VOICES; v++) {
            snd_voice_t *s = &snd[v];
            if (!s->data) continue;
            uint32_t at = s->pos >> 16;
            if (at >= s->count) { s->data = NULL; continue; }
            mix += ((int32_t)s->data[at] - 128) * s->volume;    // one voice at full volume: +-32512
            s->pos += s->step;
        }
        uint32_t tail = stream_tail;
        if (tail != stream_head) {                              // the stream, if it has anything
            // between two samples: a straight line from one to the next (a
            // slower stream then has no 48 kHz steps in it, which sound harsh)
            int32_t a = stream_buf[tail], b = a;
            uint32_t next = (tail + 1) & (STREAM_SIZE - 1);
            if (next != stream_head) b = stream_buf[next];
            int32_t s = a + (((b - a) * (int32_t)(stream_frac >> 1)) >> 15);
            mix += (s * stream_volume) >> 8;                    // full volume: +-32640, as a sound effect
            stream_frac += stream_step;
            uint32_t whole = stream_frac >> 16;
            stream_frac &= 0xFFFFu;
            uint32_t have = (stream_head - tail) & (STREAM_SIZE - 1);
            if (whole > have) whole = have;                     // ran dry: wait at the end
            stream_tail = (tail + whole) & (STREAM_SIZE - 1);
        }
        mix /= 2;                                               // headroom for voices on top of each other
        if (mix > 32767) mix = 32767;
        if (mix < -32768) mix = -32768;
        uint32_t u = (uint32_t)mix & 0xFFFFu;
        frames[i] = (u << 16) | u;
    }
}

static bool api_sound_play(const uint8_t *samples, uint32_t count, uint32_t rate_hz, uint8_t volume) {
    if (!samples || count == 0 || rate_hz == 0 || rate_hz > 192000 || !wm8960_present()) return false;
    wm8960_source_fn src = wm8960_get_source();
    if (src && src != sound_render) return false;               // a song or a file is playing: leave it alone
    uint32_t irq = save_and_disable_interrupts();
    int pick = 0;
    uint32_t most = 0;
    for (int v = 0; v < SND_VOICES; v++) {
        if (!snd[v].data) { pick = v; break; }
        uint32_t done = (uint32_t)(((uint64_t)(snd[v].pos >> 16) << 16) / snd[v].count);   // how far along, 0-65535
        if (done >= most) { most = done; pick = v; }
    }
    snd[pick].count  = count;
    snd[pick].pos    = 0;
    snd[pick].step   = (uint32_t)(((uint64_t)rate_hz << 16) / WM8960_SAMPLE_RATE);
    snd[pick].volume = volume;
    snd[pick].owner  = (int8_t)cur;
    snd[pick].data   = samples;
    restore_interrupts(irq);
    if (!src) wm8960_set_source(sound_render);
    return true;
}

static int stream_owner = -1;               // the program filling the stream

static bool sound_claim(void) {             // may this program's sound go to the codec?
    if (!wm8960_present()) return false;
    if (stream_owner >= 0 && stream_owner != cur && tstate[stream_owner] == T_ALIVE) return false;    // another program's
    wm8960_source_fn src = wm8960_get_source();
    if (src && src != sound_render) return false;               // a song or a file is playing
    if (!src) wm8960_set_source(sound_render);
    stream_owner = cur;
    return true;
}

static uint32_t api_stream_room(void) {
    return STREAM_SIZE - 1 - ((stream_head - stream_tail) & (STREAM_SIZE - 1));
}

static uint32_t api_stream_write(const uint8_t *samples, uint32_t count, uint32_t rate_hz, uint8_t volume) {
    if (!samples || rate_hz == 0 || rate_hz > 192000 || !sound_claim()) return 0;
    stream_step   = (uint32_t)(((uint64_t)rate_hz << 16) / WM8960_SAMPLE_RATE);
    stream_volume = volume;
    uint32_t room = api_stream_room();
    if (count > room) count = room;
    uint32_t head = stream_head;
    for (uint32_t i = 0; i < count; i++) {
        stream_buf[head] = (int16_t)(((int32_t)samples[i] - 128) << 8);
        head = (head + 1) & (STREAM_SIZE - 1);
    }
    stream_head = head;                                         // only now can the interrupt see them
    return count;
}

// Version 10: the same with 16-bit signed samples (speech and music sound
// cleaner than in 8 bits)
static uint32_t api_stream_write16(const int16_t *samples, uint32_t count, uint32_t rate_hz, uint8_t volume) {
    if (!samples || rate_hz == 0 || rate_hz > 192000 || !sound_claim()) return 0;
    stream_step   = (uint32_t)(((uint64_t)rate_hz << 16) / WM8960_SAMPLE_RATE);
    stream_volume = volume;
    uint32_t room = api_stream_room();
    if (count > room) count = room;
    uint32_t head = stream_head;
    for (uint32_t i = 0; i < count; i++) {
        stream_buf[head] = samples[i];
        head = (head + 1) & (STREAM_SIZE - 1);
    }
    stream_head = head;
    return count;
}

static void api_stream_stop(void) {
    uint32_t irq = save_and_disable_interrupts();
    stream_tail = stream_head;
    restore_interrupts(irq);
}

// A program's sounds stop (its samples go away when it ends)
static void sound_stop_for(int t) {
    uint32_t irq = save_and_disable_interrupts();
    bool any = false;
    for (int v = 0; v < SND_VOICES; v++) {
        if (snd[v].data && snd[v].owner == t) snd[v].data = NULL;
        any |= snd[v].data != NULL;
    }
    if (stream_owner == t) { stream_tail = stream_head; stream_owner = -1; }
    any |= stream_owner >= 0;
    restore_interrupts(irq);
    if (!any && wm8960_get_source() == sound_render) wm8960_set_source(NULL);
}

static void api_sound_stop(void) { sound_stop_for(cur); }

static const char *api_program_path(void) { return cur >= 0 ? tasks[cur].path : ""; }

// ---- A job on core 1 (API version 5) ----
// The program hands over a function; core 1's loop (main.c) picks it up
// through app_core1_service() and runs it on a stack of its own, since core
// 1's own stack is only 4 KB. State moves IDLE -> PENDING (core 0) -> RUNNING
// (core 1) -> IDLE (core 1). Core 1 looks about once a millisecond; if it
// hasn't looked for 5 ms it is doing something long (a buzzer tune, a stress
// test) and the job is refused, so the program does the work itself.
#define CORE1_STACK_BYTES   12288
#define CORE1_LISTENING_US  5000
enum { C1_IDLE, C1_PENDING, C1_RUNNING };
static volatile uint32_t c1_state = C1_IDLE;
static void (*c1_fn)(void *);
static void *c1_arg;
static uint8_t *c1_stack;
static int c1_owner = -1;               // the program whose job it is
static volatile uint32_t c1_looked;     // when core 1 last looked for a job (time_us_32)

static bool c1_move(uint32_t from, uint32_t to) {       // true if the state was 'from' and is now 'to'
    return __atomic_compare_exchange_n(&c1_state, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static bool api_core1_start(void (*fn)(void *), void *arg) {
    if (!fn || c1_state != C1_IDLE) return false;
    if (time_us_32() - c1_looked > CORE1_LISTENING_US) return false;    // core 1 is busy with something long
    if (!c1_stack && !(c1_stack = malloc(CORE1_STACK_BYTES))) return false;
    c1_fn = fn;
    c1_arg = arg;
    c1_owner = cur;
    __atomic_store_n(&c1_state, C1_PENDING, __ATOMIC_SEQ_CST);
    return true;                        // core 1 starts it within about a millisecond
}

static bool api_core1_busy(void) { return c1_state != C1_IDLE; }

// r0 = function, r1 = its argument, r2 = top of the new stack, r3 = its limit.
// Works whichever stack is higher in memory: the limit is taken away while
// the stack pointer moves. Inside a program the thread runs on the process
// stack (PSP, with PSPLIM); otherwise on the main stack (MSP, MSPLIM): the
// one in use is the one moved (shredx's own stack, say, when a program's
// wait for the network runs shred OS's background work).
__attribute__((naked, noinline))
static void call_on_any_stack(void (*fn)(void *), void *arg, void *stack_top, void *stack_limit) {
    (void)fn; (void)arg; (void)stack_top; (void)stack_limit;
    __asm volatile(
        "push  {r4, r5, r6, lr}\n"
        "mov   r4, sp\n"            // remember this stack...
        "mrs   r6, control\n"
        "tst   r6, #2\n"
        "bne   1f\n"
        "mrs   r5, msplim\n"        // ...and its limit (the main stack)
        "movs  r6, #0\n"
        "msr   msplim, r6\n"
        "mov   sp, r2\n"
        "msr   msplim, r3\n"
        "mov   r6, r0\n"
        "mov   r0, r1\n"
        "blx   r6\n"
        "movs  r6, #0\n"
        "msr   msplim, r6\n"
        "mov   sp, r4\n"
        "msr   msplim, r5\n"
        "pop   {r4, r5, r6, pc}\n"
        "1:\n"
        "mrs   r5, psplim\n"        // (a program's process stack)
        "movs  r6, #0\n"
        "msr   psplim, r6\n"
        "mov   sp, r2\n"
        "msr   psplim, r3\n"
        "mov   r6, r0\n"
        "mov   r0, r1\n"
        "blx   r6\n"
        "movs  r6, #0\n"
        "msr   psplim, r6\n"
        "mov   sp, r4\n"
        "msr   psplim, r5\n"
        "pop   {r4, r5, r6, pc}\n"
    );
}

// For tls.c: core 1's TLS work runs on a stack of its own the same way
void app_call_on_stack(void (*fn)(void *), void *arg, void *stack_top, void *stack_limit) {
    call_on_any_stack(fn, arg, stack_top, stack_limit);
}

// Core 1 calls this every turn of its loop (about once a millisecond).
void app_core1_service(void) {
    c1_looked = time_us_32();
    if (!c1_move(C1_PENDING, C1_RUNNING)) return;
    int was = cpuload_enter(CPU_PROGRAM);
    call_on_any_stack(c1_fn, c1_arg, c1_stack + CORE1_STACK_BYTES, c1_stack);
    cpuload_leave(was);
    c1_looked = time_us_32();
    __atomic_store_n(&c1_state, C1_IDLE, __ATOMIC_SEQ_CST);
}

// The program has ended: let a job that is still running finish (its code and
// data are about to go away), then give its stack back.
static void core1_cleanup(int t) {
    if (c1_owner != t) return;
    c1_owner = -1;
    while (c1_state != C1_IDLE) {
        if (c1_move(C1_PENDING, C1_IDLE)) break;
        tight_loop_contents();
    }
    free(c1_stack);
    c1_stack = NULL;
}

// ---- Version 11 ----
// The web is one request at a time, for everyone: a program that finds
// another's (or wget's, or the AI window's) under way is told it's busy
static int web_owner = -1;
static uint32_t web_gen;                // webget_generation() of its request
static bool web_refused[APP_TASKS];

static bool mine(void) { return web_owner == cur && cur >= 0 && webget_generation() == web_gen; }

static bool web_free_for_me(void) {
    if (webget_in_use() && !mine()) { web_refused[cur] = true; return false; }
    web_refused[cur] = false;
    return true;
}
static int api_web_start(const char *url, const char *method, const void *body, int body_len, const char *ctype, uint32_t flags) {
    if (!web_free_for_me()) return -1;
    int r = webget_start(url, method, body, body_len, ctype, flags);
    web_owner = cur;
    web_gen = webget_generation();
    return r;
}
static int api_web_start_key(const char *url, const char *method, const void *body, int body_len, const char *ctype,
                             uint32_t flags, const char *credential) {
    if (!web_free_for_me()) return -1;
    int r = webget_start_cred(url, method, body, body_len, ctype, flags, credential ? credential : "");
    web_owner = cur;
    web_gen = webget_generation();
    return r;
}
static int api_web_start_extra(const char *url, const char *method, const void *body, int body_len, const char *ctype,
                               uint32_t flags, const char *extra) {
    if (!web_free_for_me()) return -1;
    int r = webget_start_extra(url, method, body, body_len, ctype, flags, extra);
    web_owner = cur;
    web_gen = webget_generation();
    return r;
}
static int api_web_header(const char *name, int index, char *out, int n) { return mine() && out ? webget_header(name, index, out, n) : -1; }
static int api_key_state(const char *credential) { return credential ? credstore_state(credential) : CRED_NONE; }
static int api_web_poll(shred_web_status_t *st) {
    _Static_assert(sizeof(shred_web_status_t) == sizeof(webget_status_t), "shred_web_status_t and webget_status_t must match");
    if (!mine()) {
        memset(st, 0, sizeof *st);
        st->state = web_refused[cur] ? SHRED_WEB_ERROR : SHRED_WEB_IDLE;
        st->length = -1;
        if (web_refused[cur]) snprintf(st->error, sizeof st->error, "the web is busy (another program, wget or the AI is using it): try again");
        return st->state;
    }
    return webget_poll((webget_status_t *)st);
}
static int api_web_read(void *buf, int max) { return mine() ? webget_read(buf, max) : -1; }
static void api_web_close(void) { if (mine()) webget_close(); if (web_owner == cur) web_owner = -1; }
static const char *api_image_load(const char *path, int max_w, int max_h, uint8_t *out, int out_size, int *w, int *h) {
    if (!gui_running()) return "shredx isn't running (pictures are decoded in its memory)";
    if (!path || !out || max_w <= 0 || max_h <= 0) return "nothing to load into";
    gui_pic_t pic;
    const char *err = gui_image_load(path, max_w, max_h, &pic, NULL, NULL);
    if (err) return err;
    if ((int64_t)pic.w * pic.h > out_size) { gui_pic_free(&pic); return "the picture doesn't fit the room given"; }
    memcpy(out, pic.px, (size_t)pic.w * (size_t)pic.h);
    if (w) *w = pic.w;
    if (h) *h = pic.h;
    gui_pic_free(&pic);
    return NULL;
}

// ---- Version 9 ----
static void api_radio_status(shred_radio_t *o) {
    static radio_status_t APP_PSRAM s;
    radio_get_status(&s);
    memset(o, 0, sizeof *o);
    o->state = (uint8_t)s.state;
    o->buffer_pct = (uint8_t)s.buffer_pct;
    o->channels = (uint8_t)s.channels;
    o->buffered_s = (uint8_t)(s.buffered_s > 255 ? 255 : s.buffered_s);
    o->kbps = (uint16_t)s.kbps;
    o->hz = (uint32_t)s.hz;
    o->seconds = s.seconds;
    o->title_changes = s.title_changes;
    o->rebuffers = s.rebuffers;
    snprintf(o->station, sizeof o->station, "%s", s.station);
    snprintf(o->genre, sizeof o->genre, "%s", s.genre);
    snprintf(o->title, sizeof o->title, "%s", s.title);
    snprintf(o->error, sizeof o->error, "%s", s.error);
    snprintf(o->url, sizeof o->url, "%s", s.url);
}

static int api_volume(int percent) {
    if (percent >= 0) wm8960_set_volume(percent > 100 ? 100 : percent);
    return wm8960_get_volume();
}

static bool api_open_file(const char *path) {
    if (!gui_running() || !path) return false;
    gui_open_file(path);
    return true;
}

static const shred_api_t api = {
    .version        = SHRED_API_VERSION,
    .size           = sizeof(shred_api_t),
    .printf         = printf,
    .vprintf        = vprintf,
    .putchar        = api_putchar,
    .puts           = api_puts,
    .getkey         = api_getkey,
    .key_pressed    = api_key_pressed,
    .exit           = api_exit,
    .time_us        = api_time_us,
    .sleep_ms       = api_sleep_ms,
    .fs_open        = api_fs_open,
    .fs_read        = api_fs_read,
    .fs_write       = api_fs_write,
    .fs_seek        = api_fs_seek,
    .fs_tell        = api_fs_tell,
    .fs_size        = api_fs_size,
    .fs_close       = api_fs_close,
    .fs_remove      = api_fs_remove,
    .gpio_init      = api_gpio_init,
    .gpio_set_dir   = api_gpio_set_dir,
    .gpio_put       = api_gpio_put,
    .gpio_get       = api_gpio_get,
    .mcp23s17_write = mcp23s17_write,
    .mcp23s17_read  = mcp23s17_read,
    .seg7_show_dec  = seg7_show_dec,
    .seg7_show_hex  = seg7_show_hex,
    .seg7_raw       = seg7_raw,
    // version 2
    .gfx_begin      = api_gfx_begin,
    .gfx_end        = api_gfx_end,
    .gfx_frames     = video_frames,
    .kbd_held       = keyboard_key_held,
    .kbd_modifiers  = keyboard_modifiers,
    .pad_read       = api_pad_read,
    .yield          = api_yield,
    .sound_play     = api_sound_play,
    .sound_stop     = api_sound_stop,
    // version 3
    .stream_room    = api_stream_room,
    .stream_write   = api_stream_write,
    .stream_stop    = api_stream_stop,
    // version 4
    .program_path   = api_program_path,

    .core1_start    = api_core1_start,
    .core1_busy     = api_core1_busy,
    // version 6
    .datetime       = api_datetime,
    .fs_rename      = api_fs_rename,
    .fs_mkdir       = api_fs_mkdir,
    .fs_rmdir       = api_fs_rmdir,
    .fs_dir         = api_fs_dir,
    // version 7
    .mouse_present  = mouse_present,
    .mouse_event    = mouse_event,
    .mouse_state    = mouse_state,
    .mouse_range    = mouse_range,
    .mouse_move_to  = mouse_move_to,
    // version 8
    .gui_running    = gprog_gui_running,
    .win_open       = gprog_win_open,
    .win_close      = gprog_win_close,
    .win_title      = gprog_win_title,
    .win_icon       = gprog_win_icon,
    .win_surface    = gprog_win_surface,
    .win_update     = gprog_win_update,
    .win_event      = gprog_win_event,
    .win_menu       = gprog_win_menu,
    .win_message    = gprog_win_message,
    .win_resize     = gprog_win_resize,
    .draw_fill      = gprog_draw_fill,
    .draw_frame     = gprog_draw_frame,
    .draw_line      = gprog_draw_line,
    .draw_text      = gprog_draw_text,
    .text_width     = gprog_text_width,
    .font_height    = gprog_font_height,
    .draw_button    = gprog_draw_button,
    .clip_set       = gprog_clip_set,
    .clip_get       = gprog_clip_get,
    // version 9
    .radio_play     = radio_play,
    .radio_stop     = radio_stop,
    .radio_status   = api_radio_status,
    .volume         = api_volume,
    .open_file      = api_open_file,
    // version 10
    .stream_write16 = api_stream_write16,
    .web_start      = api_web_start,
    .web_poll       = api_web_poll,
    .web_read       = api_web_read,
    .web_close      = api_web_close,
    .image_load     = api_image_load,
    // version 12
    .web_start_key  = api_web_start_key,
    .key_state      = api_key_state,
    // version 14
    .led            = api_led,
    .web_start_extra = api_web_start_extra,
    .web_header     = api_web_header,
    // version 16
    .oled           = api_oled,
    // version 17
    .board_info     = api_board_info,
    .fs_stat        = api_fs_stat,
    .fs_attrib      = api_fs_attrib,
};

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------

static void say(const char *name, const char *why) {
    printf(ANSI_RED "run %s: %s" ANSI_RESET "\n", name, why);
}

// Try 'name', then name + ".bin" and ".binx", in the current folder, then in
// \BIN, then in \SHREDX (desktop programs).
// Leaves the path that worked in buf.
static bool find_program_in(const char *name, char *buf, size_t size) {
    static const char *const folders[] = { "", "/BIN/", "/SHREDX/" };
    static const char *const endings[] = { "", ".bin", ".binx" };
    static FILINFO APP_PSRAM fi;
    bool has_folder = strpbrk(name, "/\\") != NULL;
    for (int f = 0; f < (has_folder ? 1 : 3); f++) {
        for (int e = 0; e < 3; e++) {
            if (snprintf(buf, size, "%s%s%s", folders[f], name, endings[e]) >= (int)size) continue;
            if (f_stat(buf, &fi) == FR_OK && !(fi.fattrib & AM_DIR)) return true;
        }
    }
    return false;
}

static bool find_program(const char *name) { return find_program_in(name, name_buf, sizeof name_buf); }

// A program by this name in the current folder, \BIN or \SHREDX (not while
// one runs: the search uses the loader's name buffer)
bool app_program_exists(const char *name) { return fs_mounted() && find_program(name); }

// The same, also while a program runs (it doesn't touch the loader's buffer)
bool app_program_installed(const char *name) {
    static char APP_PSRAM buf[sizeof name_buf];
    return fs_mounted() && find_program_in(name, buf, sizeof buf);
}

// Split the command line into words (double quotes keep spaces). Returns argc.
static int split_words(const char *line) {
    strncpy(arg_buf, line, sizeof arg_buf - 1);
    arg_buf[sizeof arg_buf - 1] = '\0';
    int n = 0;
    char *p = arg_buf;
    while (*p && n < APP_ARGS) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (*p == '"') {
            arg_v[n++] = ++p;
            while (*p && *p != '"') p++;
        } else {
            arg_v[n++] = p;
            while (*p && *p != ' ') p++;
        }
        if (*p) *p++ = '\0';
    }
    arg_v[n] = NULL;
    return n;
}

// ---- ELF programs (kit 10.14 on): linked at SHRED_APP_BASE, with their
// relocations kept (--emit-relocs), so they can be loaded anywhere: each
// 32-bit address into the program (R_ARM_ABS32) is moved by the distance.
// Code calls and jumps are relative and need nothing. Programs go at 64 KB
// steps, so a MOVW's low half never changes and a MOVT's moves by whole units.
typedef struct {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} elf_hdr_t;
typedef struct { uint32_t name, type, flags, addr, offset, size, link, info, align, entsize; } elf_shdr_t;
#define SHT_PROGBITS    1
#define SHT_NOBITS      8
#define SHT_REL         9
#define SHF_ALLOC       2
#define R_ARM_ABS32     2
#define R_ARM_TARGET1   38
#define R_ARM_THM_MOVT  48
#define ELF_SECTIONS    48
#define REL_CHUNK       512

static elf_shdr_t APP_PSRAM shdr[ELF_SECTIONS];
static uint32_t APP_PSRAM rel_buf[REL_CHUNK * 2];

static bool read_at(uint32_t off, void *buf, uint32_t n) {
    UINT got;
    return f_lseek(&load_file, off) == FR_OK && f_read(&load_file, buf, n, &got) == FR_OK && got == n;
}

// The program's code and data at its link address range [lo, hi), from the ELF
static const char *elf_span(const elf_hdr_t *e, uint32_t *lo, uint32_t *hi, int *hdr_sec) {
    if (e->machine != 40 || e->shentsize != sizeof(elf_shdr_t) || e->shnum == 0 || e->shnum > ELF_SECTIONS)
        return "not a program for this board (an ELF file, but not one the kit made)";
    if (!read_at(e->shoff, shdr, (uint32_t)e->shnum * sizeof(elf_shdr_t))) return "read error while loading";
    *lo = 0xFFFFFFFFu; *hi = 0; *hdr_sec = -1;
    for (int k = 0; k < e->shnum; k++) {
        elf_shdr_t *h = &shdr[k];
        if (!(h->flags & SHF_ALLOC) || !h->size) continue;
        if (h->addr < *lo) { *lo = h->addr; *hdr_sec = k; }
        if (h->addr + h->size > *hi) *hi = h->addr + h->size;
    }
    if (*hdr_sec < 0 || shdr[*hdr_sec].type != SHT_PROGBITS) return "not a shred OS program (build it with the program kit)";
    return NULL;
}

static const char *elf_load(uint8_t *base, uint32_t lo, uint32_t region, int nsec) {
    uint32_t delta = (uint32_t)(uintptr_t)base - lo;
    for (int k = 0; k < nsec; k++) {                        // the sections, in place
        elf_shdr_t *h = &shdr[k];
        if (!(h->flags & SHF_ALLOC) || !h->size) continue;
        uint8_t *to = base + (h->addr - lo);
        if (h->type == SHT_NOBITS) { memset(to, 0, h->size); continue; }
        if (h->type != SHT_PROGBITS) continue;
        for (uint32_t done = 0; done < h->size; ) {
            uint32_t n = h->size - done > LOAD_CHUNK ? LOAD_CHUNK : h->size - done;
            if (!read_at(h->offset + done, to + done, n)) return "read error while loading";
            done += n;
        }
    }
    for (int k = 0; k < nsec; k++) {                        // then the addresses in them, moved
        elf_shdr_t *h = &shdr[k];
        if (h->type != SHT_REL || h->info >= (uint32_t)nsec || !(shdr[h->info].flags & SHF_ALLOC)) continue;
        uint32_t count = h->size / 8;
        for (uint32_t at = 0; at < count; ) {
            uint32_t n = count - at > REL_CHUNK ? REL_CHUNK : count - at;
            if (!read_at(h->offset + at * 8, rel_buf, n * 8)) return "read error while loading";
            for (uint32_t r = 0; r < n; r++) {
                uint32_t off = rel_buf[2 * r] - lo, type = rel_buf[2 * r + 1] & 0xFF;
                if (off > region - 4) continue;
                if (type == R_ARM_ABS32 || type == R_ARM_TARGET1) {
                    uint32_t v;
                    memcpy(&v, base + off, 4);
                    if (v >= lo && v <= lo + region) { v += delta; memcpy(base + off, &v, 4); }     // (an address in the program)
                } else if (type == R_ARM_THM_MOVT) {
                    uint16_t h1, h2;
                    memcpy(&h1, base + off, 2);
                    memcpy(&h2, base + off + 2, 2);
                    uint32_t imm = ((h1 & 0xFu) << 12) | ((h1 >> 10 & 1u) << 11) | ((h2 >> 12 & 7u) << 8) | (h2 & 0xFFu);
                    if ((imm << 16) >= (lo & 0xFFFF0000u) && (imm << 16) <= lo + region) {
                        imm = (imm + (delta >> 16)) & 0xFFFFu;
                        h1 = (uint16_t)((h1 & 0xFBF0u) | (imm >> 12) | ((imm >> 11 & 1u) << 10));
                        h2 = (uint16_t)((h2 & 0x8F00u) | ((imm >> 8 & 7u) << 12) | (imm & 0xFFu));
                        memcpy(base + off, &h1, 2);
                        memcpy(base + off + 2, &h2, 2);
                    }
                }
            }
            at += n;
        }
    }
    return NULL;
}

// The end of a program: what it left open is closed, its memory goes back
static void task_end(int i) {
    task_t *t = &tasks[i];
    core1_cleanup(i);               // first: its job must not outlive it
    gui_prog_end(i);                // its shredx windows
    if (web_owner == i) { if (webget_generation() == web_gen) webget_close(); web_owner = -1; }    // a web request it left open
    sound_stop_for(i);              // its samples are about to go away
    if (led_owner == i) led_owner = -1;                         // the heartbeat LED back to shred OS
    if (oled_owner == i) oled_give_back();                      // and the OLED
    if (gfx_owner == i) { int c = cur; cur = i; api_gfx_end(); cur = c; }   // the screen and keyboard back
    for (int k = 0; k < APP_FILES; k++)
        if (t->file_open[k]) { f_close(&t->files[k]); t->file_open[k] = false; }
    bool others = false;
    for (int k = 0; k < APP_TASKS; k++) if (k != i && tstate[k] == T_ALIVE) others = true;
    if (!others) mouse_program_start();                     // the next one starts afresh
    const char *name = t->path;
    if (t->fault_ended) {
        uint32_t cf = t->fault_cfsr;
        const char *what = (cf & (1u << 25)) ? "a division by zero" : (cf & (1u << 24)) ? "an unaligned access"
                         : (cf & 0x000F0000u) ? "an invalid instruction" : (cf & 0xFF00u) ? "a bad memory access (bus)"
                         : (cf & 0xFFu) ? "a bad memory access" : "a fault";
        uint32_t off = t->fault_pc - t->base, lroff = t->fault_lr - t->base;
        if (t->detached) {
            console_alert(ANSI_RED "%s crashed (%s at offset %05lX, called from %05lX)" ANSI_RESET "\n",
                          name, what, (unsigned long)off, (unsigned long)(lroff & ~1u));
            if (gui_running()) {
                char msg[200];
                snprintf(msg, sizeof msg, "%s crashed (%s).\nOnly the program was stopped; the details\nare in \\Reports\\crash.log.", name, what);
                gui_message("Program crashed", msg);
            }
        } else {
            printf(ANSI_RED "%s crashed (%s at offset %05lX, called from %05lX; CFSR %08lX)" ANSI_RESET "\n",
                   name, what, (unsigned long)off, (unsigned long)(lroff & ~1u), (unsigned long)cf);
            printf("Only the program was stopped. The details are in \\Reports\\crash.log.\n");
        }
        faultlog_note("%s crashed: %s at PC %08lX (offset %05lX), LR %08lX, CFSR %08lX\n", name, what,
                      (unsigned long)t->fault_pc, (unsigned long)off, (unsigned long)t->fault_lr, (unsigned long)cf);
    } else if (t->exit_code != 0 && !t->detached) {
        printf("%s ended with code %d\n", name, t->exit_code);
    }
    ppool_free_owner(PP_TASK + i);  // its code, data, heap and stack
    if (t->stack_in_sram) free(t->stack);
    t->stack_in_sram = false;
    t->mem = NULL;
    tstate[i] = T_FREE;
}

// Load name_buf with arg_v[0..argc-1] as a new program. Returns its number,
// or -1 (and says why)
static int load(int argc, bool detached) {
    const char *name = name_buf;
    int i = 0;
    while (i < APP_TASKS && tstate[i] != T_FREE) i++;
    if (i == APP_TASKS) { say(name, "too many programs running: close one first"); return -1; }
    if (!psramctl_ready() || psramctl_size() < 8u * 1024 * 1024) { say(name, "programs load into PSRAM, and it wasn't found (see 'psram')"); return -1; }
    task_t *t = &tasks[i];
    memset(t, 0, sizeof *t);

    // The file's full path: a name that doesn't start at the top of the card
    // is relative to the current folder
    if (name[0] != '/' && name[0] != '\\') {
        if (f_getcwd(t->path, sizeof t->path) != FR_OK) strcpy(t->path, "/");
        size_t n = strlen(t->path);
        if (n + 1 < sizeof t->path && (n == 0 || (t->path[n - 1] != '/' && t->path[n - 1] != '\\'))) strcat(t->path, "/");
    }
    if (strlen(t->path) + strlen(name) < sizeof t->path) strcat(t->path, name);
    else snprintf(t->path, sizeof t->path, "%s", name);

    FRESULT r = f_open(&load_file, name, FA_READ);
    if (r != FR_OK) { say(name, "can't open the file"); return -1; }
    elf_hdr_t e;
    shred_app_header_t h;
    UINT got;
    const char *bad = NULL;
    bool elf = false;
    uint32_t lo = SHRED_APP_BASE, hi = 0;
    int hdr_sec = -1;
    if (f_read(&load_file, &e, sizeof e, &got) != FR_OK || got < sizeof h) bad = "not a shred OS program (build it with the program kit)";
    else if (!memcmp(e.ident, "\x7f" "ELF", 4)) {           // a relocatable program (kit 10.14 on)
        elf = true;
        bad = elf_span(&e, &lo, &hi, &hdr_sec);
        if (!bad && !read_at(shdr[hdr_sec].offset, &h, sizeof h)) bad = "read error while loading";
    } else memcpy(&h, &e, sizeof h);                        // an older one: the header comes first
    if (!bad) {
        if (h.magic != SHRED_APP_MAGIC)                 bad = "not a shred OS program (build it with the program kit)";
        else if (h.api_version > SHRED_API_VERSION)     bad = "built for a newer shred OS (its API version is higher)";
        else if (h.load_addr != SHRED_APP_BASE)         bad = "linked for a different load address";
        else if (h.region_size > 16u * 1024 * 1024)     bad = "asks for more memory than there is";
        else if (!elf && (h.image_size < sizeof h || h.image_size > f_size(&load_file))) bad = "file is shorter than its header says";
        else if (!elf && (uint64_t)h.image_size + h.bss_size > h.region_size) bad = "too big for its own memory";
        else if (elf && hi - lo > h.region_size)        bad = "too big for its own memory";
        else if (h.entry < lo + sizeof h || h.entry >= lo + h.region_size || !(h.entry & 1)) bad = "bad entry point";
    }
    if (bad) { f_close(&load_file); say(name, bad); return -1; }

    // Its memory: code, data and heap, then its stack
    uint32_t region = (h.region_size + REGION_ALIGN - 1) & ~(REGION_ALIGN - 1);
    uint32_t stack_size = h.stack_size > TASK_STACK_MIN ? h.stack_size : TASK_STACK_MIN;
    if (stack_size > TASK_STACK_MAX) stack_size = TASK_STACK_MAX;
    stack_size = (stack_size + 7u) & ~7u;
    uint8_t *mem;
    if (elf) mem = ppool_alloc_aligned(region + stack_size, REGION_ALIGN, PP_TASK + i);
    else {                                                  // built for one fixed place: only there
        region = SHRED_APP_REGION;
        mem = ppool_alloc_at(SHRED_APP_BASE, region + stack_size, PP_TASK + i);
    }
    {                                                       // its name, for System monitor's PSRAM map
        const char *base = strrchr(name, '/');
        base = base ? base + 1 : name;
        char label[PPOOL_LABEL_LEN];
        int k = 0;
        while (base[k] && base[k] != '.' && k < (int)sizeof label - 1) { label[k] = base[k]; k++; }
        label[k] = '\0';
        ppool_label(mem, label);
    }
    if (!mem) {
        f_close(&load_file);
        if (!elf) say(name, "built with an older kit, it only runs at one fixed place in PSRAM, which another "
                            "program (or a window) is using now: rebuild it with kit 10.14 to run it alongside others");
        else {
            char why[120];
            snprintf(why, sizeof why, "not enough free PSRAM (it needs %lu KB; the most free in one piece is %lu KB)",
                     (unsigned long)((region + stack_size) / 1024), (unsigned long)(ppool_largest_free() / 1024));
            say(name, why);
        }
        return -1;
    }
    t->mem = mem;
    t->base = (uint32_t)(uintptr_t)mem;
    t->region = region;
    t->stack = mem + region;
    t->stack_size = stack_size;
    // The stack in internal RAM if the heap can spare it with room left over
    // (an interrupt while the program runs saves its registers on the
    // program's stack; internal RAM keeps that quick for HDMI and sound)
    void *probe = malloc(stack_size + SRAM_SPARE);
    if (probe) {
        free(probe);
        uint8_t *st = malloc(stack_size);
        if (st) { t->stack = st; t->stack_in_sram = true; }
    }

    if (elf) bad = elf_load(mem, lo, region, e.shnum);
    else {                                                  // straight in, then the variables that start at zero
        r = f_lseek(&load_file, 0);
        uint32_t done = 0;
        while (r == FR_OK && done < h.image_size) {
            UINT want = h.image_size - done > LOAD_CHUNK ? LOAD_CHUNK : (UINT)(h.image_size - done);
            r = f_read(&load_file, mem + done, want, &got);
            if (r == FR_OK && got != want) r = FR_INT_ERR;
            done += got;
        }
        if (r != FR_OK) bad = "read error while loading";
        else memset(mem + h.image_size, 0, h.bss_size);
    }
    f_close(&load_file);
    if (bad) { ppool_free_owner(PP_TASK + i); if (t->stack_in_sram) free(t->stack); t->stack_in_sram = false; say(name, bad); return -1; }

    // Its arguments, kept with it
    size_t used = 0;
    t->argc = 0;
    for (int k = 0; k < argc && k < APP_ARGS; k++) {
        size_t n = strlen(arg_v[k]) + 1;
        if (used + n > sizeof t->args) break;
        memcpy(t->args + used, arg_v[k], n);
        t->argv[t->argc++] = t->args + used;
        used += n;
    }
    t->argv[t->argc] = NULL;
    t->entry = (shred_app_entry_t)(uintptr_t)(h.entry + (t->base - lo));
    t->detached = detached;

    // Its first turn starts in task_start(), on its own stack
    uint32_t *sp = (uint32_t *)(void *)(t->stack + stack_size) - 25;   // s16-s31, r4-r11, pc (switch_in pops them)
    memset(sp, 0, 25 * 4);
    sp[24] = (uint32_t)(uintptr_t)task_start | 1u;
    t->sp = (uint32_t)(uintptr_t)sp;
    bool others = false;
    for (int k = 0; k < APP_TASKS; k++) if (tstate[k] == T_ALIVE) others = true;
    if (!others) mouse_program_start();         // an empty event queue, the whole picture as the pointer's range
    gui_prog_begin(i);
    tstate[i] = T_ALIVE;
    return i;
}

// A program started at the console: it has the console until it ends (the
// others keep taking turns meanwhile)
static void run_here(int argc) {
    int i = load(argc, false);
    if (i < 0) return;
    while (tstate[i] == T_ALIVE) {
        if (idle_hook) idle_hook();             // shred OS's work, which gives each program a turn (app_task)
        app_task();
        if (tstate[i] == T_ALIVE && !app_wants_cpu()) cpuload_sleep_us(1000);      // nothing to do: idle
    }
}

// Desktop programs (.binx) with shredx on start on their own: the console
// that started them is free again at once
static bool is_desktop(const char *path) {
    size_t n = strlen(path);
    return gui_running() && n > 5 && !strcasecmp(path + n - 5, ".binx");
}

static void load_and_run(int argc) {
    if (is_desktop(name_buf)) {
        if (load(argc, true) >= 0) printf("%s started (in its own window)\n", name_buf);
    } else run_here(argc);
}

// From shredx: 'NAME [arguments]' started on its own (NAME.binx first). NULL,
// or why it couldn't be
const char *app_launch(const char *line) {
    static char why[200];
    if (!fs_mounted()) return "there's no SD card";
    int argc = split_words(line);
    if (argc == 0) return "no program named";
    // A desktop program first: NAME.binx, then the name as given
    char want[170];
    snprintf(want, sizeof want, "%s.binx", arg_v[0]);
    if (!strpbrk(arg_v[0], ".") && find_program_in(want, name_buf, sizeof name_buf)) { /* found */ }
    else if (!find_program(arg_v[0])) { snprintf(why, sizeof why, "%s isn't here, in \\BIN or in \\SHREDX", arg_v[0]); return why; }
    // (load() says why on the console if it can't; the same goes in the message)
    static char out[300];
    console_capture_begin(out, sizeof out);
    int i = load(argc, true);
    console_capture_end();
    if (i >= 0) return NULL;
    char *p = out;
    while (*p == '\x1b') { while (*p && *p != 'm') p++; if (*p) p++; }   // (the color codes)
    snprintf(why, sizeof why, "%s", p);
    for (char *q = why; *q; q++) if (*q == '\x1b') { *q = '\0'; break; }
    return why;
}

// Task Manager: end a program that won't close (it gets no further turns)
void app_task_kill(int i) {
    if (i < 0 || i >= APP_TASKS || tstate[i] != T_ALIVE || cur >= 0) return;
    tasks[i].exit_code = 0;
    task_end(i);
}

static void run_usage(void) {
    printf("Usage: run NAME [ARGUMENTS]   run a program from the SD card\n");
    printf("  NAME is tried as given, then NAME.bin and NAME.binx, here, in \\BIN\n");
    printf("  and in \\SHREDX. .binx: desktop programs, with windows in shredx (with\n");
    printf("  shredx on they start on their own and the console is free at once).\n");
    printf("  A program's name typed by itself runs it too (hello = run hello).\n");
    printf("  Programs are built on a PC with the shred OS program kit (API version %d).\n", SHRED_API_VERSION);
    printf("  Up to %d run at once, each in its own PSRAM (%lu KB free in one piece now).\n",
           APP_TASKS, (unsigned long)(ppool_largest_free() / 1024));
    if (app_count()) {
        printf("Running:\n");
        for (int i = 0; i < APP_TASKS; i++)
            if (tstate[i] == T_ALIVE)
                printf("  %s  (%lu KB, stack %lu KB in %s%s)\n", tasks[i].path, (unsigned long)(tasks[i].region / 1024),
                       (unsigned long)(tasks[i].stack_size / 1024), tasks[i].stack_in_sram ? "internal RAM" : "PSRAM",
                       tasks[i].detached ? ", on its own" : "");
    }
}

bool app_handle(const char *line) {
    if (strncmp(line, "run", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return false;
    int argc = split_words(line + 3);
    if (argc == 0) { run_usage(); return true; }
    if (!fs_mounted()) { printf(ANSI_RED "No SD card" ANSI_RESET "\n"); return true; }
    if (!find_program(arg_v[0])) { say(arg_v[0], "no such program here, in \\BIN or in \\SHREDX"); return true; }
    load_and_run(argc);
    return true;
}

bool app_try_run(const char *line) {
    if (!fs_mounted() || !psramctl_ready()) return false;      // load_file is in PSRAM
    int argc = split_words(line);
    if (argc == 0 || !find_program(arg_v[0])) return false;
    // Only files that really are programs: a text file with the same name as
    // a mistyped command shouldn't produce a loader error
    shred_app_header_t h;
    UINT got;
    if (f_open(&load_file, name_buf, FA_READ) != FR_OK) return false;
    FRESULT r = f_read(&load_file, &h, sizeof h, &got);
    f_close(&load_file);
    // A program: an older flat one (the header first), or one from kit 10.14
    // on (an ELF file; load() checks the rest)
    bool elf = got >= 4 && !memcmp(&h, "\x7f" "ELF", 4);
    if (r != FR_OK || got != sizeof h || (h.magic != SHRED_APP_MAGIC && !elf)) return false;
    load_and_run(argc);
    return true;
}
