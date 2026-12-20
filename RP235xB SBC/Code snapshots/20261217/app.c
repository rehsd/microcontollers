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

#define APP_FILES       4           // files a program can have open at once
#define APP_ARGS        8           // words on the command line, including the name
#define LOAD_CHUNK      4096

extern char __psram_end__;          // end of shred OS's own variables in PSRAM (linker)

#define APP_PSRAM   __uninitialized_psram("app")    // programs need PSRAM anyway, to load into
static FIL   APP_PSRAM files[APP_FILES];    // only used while file_open[] says so
static bool  file_open[APP_FILES];
static FIL   APP_PSRAM load_file;
static char  APP_PSRAM prog_path[256];      // the running program's file, as a full path
static char  name_buf[160];         // program path being tried
static char  arg_buf[128];
static char *arg_v[APP_ARGS + 1];

static jmp_buf        exit_jmp;     // api exit() comes back here
static volatile int   exit_code;
static bool           running = false;
static void         (*idle_hook)(void) = NULL;

void app_set_idle_hook(void (*fn)(void)) { idle_hook = fn; gui_prog_set_idle(fn); }

const char *app_program_path(void) { return running ? prog_path : NULL; }

bool app_running(void) { return running; }

// A fault in the program's own code (faultlog.c) comes back here, in place of
// restarting the board: as if the program had called exit()
volatile bool     app_fault_armed;
volatile uint32_t app_fault_pc, app_fault_lr, app_fault_cfsr;
char              app_fault_name[48];
static volatile bool fault_ended;

void __not_in_flash_func(app_fault_resume)(void) {
    fault_ended = true;
    exit_code = -1;
    longjmp(exit_jmp, 1);
}

// ---------------------------------------------------------------------------
// The function table (shredos.h)
// ---------------------------------------------------------------------------

static int  api_putchar(int c)          { return putchar(c); }
static int  api_puts(const char *s)     { return puts(s); }
static int  api_getkey(int timeout_ms)  { return console_raw_getc(timeout_ms); }

static void api_exit(int code) {
    exit_code = code;
    longjmp(exit_jmp, 1);
}

static uint64_t api_time_us(void) { return time_us_64(); }

static void api_sleep_ms(uint32_t ms) {
    absolute_time_t until = make_timeout_time_ms(ms);
    while (!time_reached(until)) {
        if (idle_hook) idle_hook();
        int64_t left = absolute_time_diff_us(get_absolute_time(), until);
        if (left > 0) cpuload_sleep_us(left > 2000 ? 2000u : (uint32_t)left);     // idle, and counted as such
    }
}

static bool handle_ok(int h) { return h >= 0 && h < APP_FILES && file_open[h]; }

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
    for (int h = 0; h < APP_FILES; h++) {
        if (file_open[h]) continue;
        FRESULT r = f_open(&files[h], path, m);
        if (r != FR_OK) return -(int)r;
        file_open[h] = true;
        return h;
    }
    return -(int)FR_TOO_MANY_OPEN_FILES;
}

static int api_fs_read(int h, void *buf, uint32_t bytes) {
    UINT got;
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    FRESULT r = f_read(&files[h], buf, bytes, &got);
    return r == FR_OK ? (int)got : -(int)r;
}

static int api_fs_write(int h, const void *buf, uint32_t bytes) {
    UINT put;
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    FRESULT r = f_write(&files[h], buf, bytes, &put);
    return r == FR_OK ? (int)put : -(int)r;
}

static int api_fs_seek(int h, uint32_t position) {
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    return -(int)f_lseek(&files[h], position);
}

static uint32_t api_fs_tell(int h) { return handle_ok(h) ? (uint32_t)f_tell(&files[h]) : 0; }
static uint32_t api_fs_size(int h) { return handle_ok(h) ? (uint32_t)f_size(&files[h]) : 0; }

static int api_fs_close(int h) {
    if (!handle_ok(h)) return -(int)FR_INVALID_OBJECT;
    file_open[h] = false;
    return -(int)f_close(&files[h]);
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
    static FILINFO fi;
    static char folder[256];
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

static bool api_gfx_begin(shred_gfx_t *screen) {
    if (!screen || !video_running() || !video_fb()) return false;
    if (!gfx_on) {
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
    if (!gfx_on) return;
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

static void api_yield(void) { if (idle_hook) idle_hook(); }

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
    wm8960_source_fn cur = wm8960_get_source();
    if (cur && cur != sound_render) return false;               // a song or a file is playing: leave it alone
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
    snd[pick].data   = samples;
    restore_interrupts(irq);
    if (!cur) wm8960_set_source(sound_render);
    return true;
}

static bool sound_claim(void) {             // may this program's sound go to the codec?
    if (!wm8960_present()) return false;
    wm8960_source_fn cur = wm8960_get_source();
    if (cur && cur != sound_render) return false;               // a song or a file is playing
    if (!cur) wm8960_set_source(sound_render);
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

static void api_sound_stop(void) {
    uint32_t irq = save_and_disable_interrupts();
    for (int v = 0; v < SND_VOICES; v++) snd[v].data = NULL;
    stream_tail = stream_head;
    restore_interrupts(irq);
    if (wm8960_get_source() == sound_render) wm8960_set_source(NULL);
}

static const char *api_program_path(void) { return prog_path; }

// ---- A job on core 1 (API version 5) ----
// The program hands over a function; core 1's loop (main.c) picks it up
// through app_core1_service() and runs it on a stack of its own, since core
// 1's own stack is only 2 KB. State moves IDLE -> PENDING (core 0) -> RUNNING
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
    __atomic_store_n(&c1_state, C1_PENDING, __ATOMIC_SEQ_CST);
    return true;                        // core 1 starts it within about a millisecond
}

static bool api_core1_busy(void) { return c1_state != C1_IDLE; }

// r0 = function, r1 = its argument, r2 = top of the new stack, r3 = its limit.
// Unlike call_on_stack() below this works whichever stack is higher in memory:
// the limit is taken away while the stack pointer moves.
__attribute__((naked, noinline))
static void call_on_any_stack(void (*fn)(void *), void *arg, void *stack_top, void *stack_limit) {
    (void)fn; (void)arg; (void)stack_top; (void)stack_limit;
    __asm volatile(
        "push  {r4, r5, r6, lr}\n"
        "mov   r4, sp\n"            // remember this core's stack...
        "mrs   r5, msplim\n"        // ...and its limit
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
static void core1_cleanup(void) {
    while (c1_state != C1_IDLE) {
        if (c1_move(C1_PENDING, C1_IDLE)) break;
        tight_loop_contents();
    }
    free(c1_stack);
    c1_stack = NULL;
}

// ---- Version 11 ----
static int api_web_start(const char *url, const char *method, const void *body, int body_len, const char *ctype, uint32_t flags) {
    return webget_start(url, method, body, body_len, ctype, flags);
}
static int api_web_poll(shred_web_status_t *st) {
    _Static_assert(sizeof(shred_web_status_t) == sizeof(webget_status_t), "shred_web_status_t and webget_status_t must match");
    return webget_poll((webget_status_t *)st);
}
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
    static radio_status_t s;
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
    .key_pressed    = console_key_pressed,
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
    .web_read       = webget_read,
    .web_close      = webget_close,
    .image_load     = api_image_load,
};

// ---------------------------------------------------------------------------
// Running the program on its own stack
// ---------------------------------------------------------------------------
// shred OS's own stack is 2 KB, too small to lend to a program, so the entry
// point is called with the stack pointer moved to a block from the heap. The
// stack-limit register (MSPLIM) is set to the block's start, so running off
// the end of it raises a fault instead of overwriting the heap. Interrupts
// that arrive meanwhile use the same stack, as they do for any command.

typedef struct {
    shred_app_entry_t entry;
    int               argc;
    char            **argv;
} call_t;

static int call_entry(call_t *c) { return c->entry(&api, c->argc, c->argv); }

// r0 = function, r1 = its argument, r2 = top of the new stack, r3 = its limit
__attribute__((naked, noinline))
static int call_on_stack(int (*fn)(call_t *), call_t *arg, void *stack_top, void *stack_limit) {
    (void)fn; (void)arg; (void)stack_top; (void)stack_limit;
    __asm volatile(
        "push  {r4, r5, r6, lr}\n"
        "mov   r4, sp\n"            // remember shred OS's stack...
        "mrs   r5, msplim\n"        // ...and its limit
        "msr   msplim, r3\n"        // the new limit is below the current stack: safe to set first
        "mov   sp, r2\n"
        "mov   r6, r0\n"
        "mov   r0, r1\n"
        "blx   r6\n"
        "mov   sp, r4\n"            // back up to shred OS's stack, then its limit
        "msr   msplim, r5\n"
        "pop   {r4, r5, r6, pc}\n"
    );
}

static inline uint32_t get_msplim(void) { uint32_t v; __asm volatile("mrs %0, msplim" : "=r"(v)); return v; }
static inline void set_msplim(uint32_t v) { __asm volatile("msr msplim, %0" : : "r"(v)); }

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------

static void say(const char *name, const char *why) {
    printf(ANSI_RED "run %s: %s" ANSI_RESET "\n", name, why);
}

// Try 'name', then name + ".bin" and ".binx", in the current folder, then in
// \BIN, then in \SHREDX (desktop programs).
// Leaves the path that worked in name_buf.
static bool find_program(const char *name) {
    static const char *const folders[] = { "", "/BIN/", "/SHREDX/" };
    static const char *const endings[] = { "", ".bin", ".binx" };
    static FILINFO fi;
    bool has_folder = strpbrk(name, "/\\") != NULL;
    for (int f = 0; f < (has_folder ? 1 : 3); f++) {
        for (int e = 0; e < 3; e++) {
            if (snprintf(name_buf, sizeof name_buf, "%s%s%s", folders[f], name, endings[e]) >= (int)sizeof name_buf) continue;
            if (f_stat(name_buf, &fi) == FR_OK && !(fi.fattrib & AM_DIR)) return true;
        }
    }
    return false;
}

// A program by this name in the current folder, \BIN or \SHREDX (not while
// one runs: the search uses the loader's name buffer)
bool app_program_exists(const char *name) { return !app_running() && fs_mounted() && find_program(name); }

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

// Load name_buf and run it with arg_v[0..argc-1]. quiet_missing_header: the
// file was found by a bare name, so say less if it isn't a program.
static void load_and_run(int argc) {
    const char *name = name_buf;
    if (running) { say(name, "a program is already running"); return; }
    if (!psramctl_ready() || psramctl_size() < (SHRED_APP_BASE - PSRAMCTL_CACHED_BASE) + SHRED_APP_REGION) {
        say(name, "programs load into PSRAM, and it wasn't found (see 'psram')");
        return;
    }
    if ((uintptr_t)&__psram_end__ > SHRED_APP_BASE) {
        say(name, "shred OS's own PSRAM use has grown into the program area (move SHRED_APP_BASE)");
        return;
    }

    FRESULT r = f_open(&load_file, name, FA_READ);
    if (r != FR_OK) { say(name, "can't open the file"); return; }

    // The file's full path, for program_path(): a name that doesn't start at
    // the top of the card is relative to the current folder
    prog_path[0] = '\0';
    if (name[0] != '/' && name[0] != '\\') {
        if (f_getcwd(prog_path, sizeof prog_path) != FR_OK) strcpy(prog_path, "/");
        size_t n = strlen(prog_path);
        if (n + 1 < sizeof prog_path && (n == 0 || (prog_path[n - 1] != '/' && prog_path[n - 1] != '\\'))) strcat(prog_path, "/");
    }
    if (strlen(prog_path) + strlen(name) < sizeof prog_path) strcat(prog_path, name);
    else strcpy(prog_path, name);
    shred_app_header_t h;
    UINT got;
    r = f_read(&load_file, &h, sizeof h, &got);
    const char *bad = NULL;
    if (r != FR_OK || got != sizeof h || h.magic != SHRED_APP_MAGIC) bad = "not a shred OS program (build it with the program kit)";
    else if (h.api_version > SHRED_API_VERSION)     bad = "built for a newer shred OS (its API version is higher)";
    else if (h.load_addr != SHRED_APP_BASE)         bad = "linked for a different load address";
    else if (h.region_size > SHRED_APP_REGION)      bad = "linked for more memory than the program area has";
    else if (h.image_size < sizeof h || h.image_size > f_size(&load_file)) bad = "file is shorter than its header says";
    else if ((uint64_t)h.image_size + h.bss_size > SHRED_APP_REGION)       bad = "too big for the program area";
    else if (h.entry < SHRED_APP_BASE + sizeof h || h.entry >= SHRED_APP_BASE + h.image_size || !(h.entry & 1))
                                                    bad = "bad entry point";
    if (bad) { f_close(&load_file); say(name, bad); return; }

    // Straight into PSRAM, then clear the variables that start at zero
    uint8_t *base = (uint8_t *)SHRED_APP_BASE;
    r = f_lseek(&load_file, 0);
    uint32_t done = 0;
    while (r == FR_OK && done < h.image_size) {
        UINT want = h.image_size - done > LOAD_CHUNK ? LOAD_CHUNK : (UINT)(h.image_size - done);
        r = f_read(&load_file, base + done, want, &got);
        if (r == FR_OK && got != want) r = FR_INT_ERR;
        done += got;
    }
    f_close(&load_file);
    if (r != FR_OK) { say(name, "read error while loading"); return; }
    memset(base + h.image_size, 0, h.bss_size);

    uint32_t stack_size = h.stack_size ? h.stack_size : SHRED_APP_STACK;
    if (stack_size > SHRED_APP_STACK_MAX) stack_size = SHRED_APP_STACK_MAX;
    stack_size &= ~7u;
    uint8_t *stack = malloc(stack_size);
    if (!stack) { say(name, "not enough memory for its stack"); return; }

    static call_t call;             // static: must survive the longjmp from exit()
    static uint32_t saved_limit;
    call.entry = (shred_app_entry_t)(uintptr_t)h.entry;
    call.argc = argc;
    call.argv = arg_v;
    saved_limit = get_msplim();
    running = true;
    fault_ended = false;
    snprintf(app_fault_name, sizeof app_fault_name, "%s", prog_path);
    __dmb();
    app_fault_armed = true;
    gui_prog_begin();
    mouse_program_start();          // an empty event queue, the whole picture as the pointer's range
    static int load_was;            // static: must survive the longjmp below
    load_was = cpuload_enter(CPU_PROGRAM);
    int code;
    if (setjmp(exit_jmp) == 0) {
        code = call_on_stack(call_entry, &call, stack + stack_size, stack);
    } else {
        set_msplim(saved_limit);    // exit(): longjmp put the stack pointer back; this restores its limit
        code = exit_code;
    }
    app_fault_armed = false;
    cpuload_leave(load_was);
    running = false;
    if (fault_ended) {                  // (its windows and the rest are tidied below, as for any ending)
        uint32_t cf = app_fault_cfsr;
        const char *what = (cf & (1u << 25)) ? "a division by zero" : (cf & (1u << 24)) ? "an unaligned access"
                         : (cf & 0x000F0000u) ? "an invalid instruction" : (cf & 0xFF00u) ? "a bad memory access (bus)"
                         : (cf & 0xFFu) ? "a bad memory access" : "a fault";
        uint32_t off = app_fault_pc - SHRED_APP_BASE, lroff = app_fault_lr - SHRED_APP_BASE;
        printf(ANSI_RED "%s crashed (%s at offset %05lX, called from %05lX; CFSR %08lX)" ANSI_RESET "\n",
               app_fault_name, what, (unsigned long)off, (unsigned long)(lroff & ~1u), (unsigned long)cf);
        printf("Only the program was stopped. The details are in \\Reports\\crash.log.\n");
        faultlog_note("%s crashed: %s at PC %08lX (offset %05lX), LR %08lX, CFSR %08lX\n", app_fault_name, what,
                      (unsigned long)app_fault_pc, (unsigned long)off, (unsigned long)app_fault_lr, (unsigned long)cf);
    }
    core1_cleanup();                // before anything else: its job must not outlive it
    gui_prog_end();                 // its shredx windows
    webget_close();                 // a web request it left open
    api_sound_stop();               // its samples are about to go away
    api_gfx_end();                  // give the screen and the keyboard back
    mouse_program_start();          // the next one starts afresh too
    free(stack);
    for (int i = 0; i < APP_FILES; i++) {       // close what the program left open
        if (file_open[i]) { f_close(&files[i]); file_open[i] = false; }
    }
    if (code != 0) printf("%s ended with code %d\n", name, code);
}

static void run_usage(void) {
    printf("Usage: run NAME [ARGUMENTS]   run a program from the SD card\n");
    printf("  NAME is tried as given, then NAME.bin and NAME.binx, here, in \\BIN\n");
    printf("  and in \\SHREDX. .binx: desktop programs, with windows in shredx.\n");
    printf("  A program's name typed by itself runs it too (hello = run hello).\n");
    printf("  Programs are built on a PC with the shred OS program kit (API version %d).\n", SHRED_API_VERSION);
    printf("  They load into PSRAM at 0x%08X (%u KB area), stack %u KB in RAM.\n",
           (unsigned)SHRED_APP_BASE, (unsigned)(SHRED_APP_REGION / 1024), (unsigned)(SHRED_APP_STACK / 1024));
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
    if (r != FR_OK || got != sizeof h || h.magic != SHRED_APP_MAGIC) return false;
    load_and_run(argc);
    return true;
}
