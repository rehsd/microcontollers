// USB mouse: reports in, one pointer and an event queue out. See mouse.h.
//
// Core 1 (the USB host) turns each report into movement, buttons and wheel
// and updates the pointer; core 0 (programs, the console) reads it. The
// pointer and the queue are shared under a critical section (a hardware spin
// lock): each side holds it only for a few dozen instructions.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/critical_section.h"
#include "console.h"
#include "eeprom.h"
#include "mouse.h"

#define MAX_MICE        4               // mouse interfaces at once
#define QUEUE_LEN       64
#define RANGE_W_DEFAULT 640             // the HDMI picture
#define RANGE_H_DEFAULT 480
#define HID_PROTOCOL_REPORT_ 1          // (TinyUSB's HID_PROTOCOL_REPORT, without its headers here)

// Where one value sits in a report
typedef struct { uint16_t off; uint8_t size; bool sign; } field_t;

typedef struct {
    bool     used, ready;
    uint8_t  dev, inst;
    bool     boot;                      // the boot format (else what the descriptor said)
    bool     parsed;                    // the descriptor gave a layout (used once in report mode)
    uint8_t  id;                        // report ID of its reports (0: none)
    field_t  btn, x, y, wheel;
    uint8_t  nbtn;
    bool     has_wheel;
    uint8_t  held;                      // its buttons, from its last report
    uint32_t reports;
} mouse_t;

static mouse_t mice[MAX_MICE];          // core 1 writes; 'mouse' reads (a snapshot is fine)

// The pointer and its queue (under 'lock'). Everything that holds the lock
// runs from RAM: the lock turns interrupts off, and code fetched from flash
// while the other core keeps the QSPI bus busy (HTTPS, PSRAM) can take tens
// of microseconds, long enough to make the HDMI output lose a line. (Both
// cores take it, so a slow holder on one stalls the other with its
// interrupts off too.)
static critical_section_t lock;
static bool lock_ready;
static int  px, py;                     // the pointer
static int  frac_x, frac_y;             // sub-pixel remainders (speed is in eighths)
static int  range_w = RANGE_W_DEFAULT, range_h = RANGE_H_DEFAULT;
static uint8_t buttons;                 // held, every mouse together
static shred_mouse_t queue[QUEUE_LEN];
static int  q_head, q_count;
static uint32_t total_events;
static int  speed = MOUSE_SPEED_DEFAULT;
static bool    remote_on;               // the web page's remote control is using the pointer
static uint8_t remote_held;             // ... and holds these buttons

// ---------------------------------------------------------------------------
// The speed setting ("MS", 1, speed, check)
// ---------------------------------------------------------------------------

static void speed_load(void) {
    uint8_t r[5];
    if (!eeprom_present() || !eeprom_read(MOUSE_EEPROM_ADDR, r, sizeof r)) return;
    if (r[0] == 'M' && r[1] == 'S' && r[2] == 1 && r[3] >= 1 && r[3] <= MOUSE_SPEED_MAX && r[4] == (uint8_t)(r[3] ^ 0xA5))
        speed = r[3];
}

static bool speed_save(int s) {
    uint8_t r[5] = { 'M', 'S', 1, (uint8_t)s, (uint8_t)(s ^ 0xA5) }, back[5];
    return eeprom_present() && eeprom_write(MOUSE_EEPROM_ADDR, r, sizeof r) &&
           eeprom_read(MOUSE_EEPROM_ADDR, back, sizeof back) && memcmp(r, back, sizeof r) == 0;
}

int mouse_get_speed(void) { return speed; }

bool mouse_set_speed(int s) {
    if (s < 1) s = 1;
    if (s > MOUSE_SPEED_MAX) s = MOUSE_SPEED_MAX;
    speed = s;
    return speed_save(s);
}

void mouse_init(void) {
    if (lock_ready) return;
    critical_section_init(&lock);
    lock_ready = true;
    px = RANGE_W_DEFAULT / 2;
    py = RANGE_H_DEFAULT / 2;
    speed_load();
}

// ---------------------------------------------------------------------------
// The report descriptor: where the buttons, X, Y and the wheel are
// ---------------------------------------------------------------------------

#define UP_GENERIC_DESKTOP  0x01
#define UP_BUTTON           0x09
#define USAGE(page, id)     ((uint32_t)(page) << 16 | (id))

static bool parse_descriptor(const uint8_t *d, uint16_t len, mouse_t *m) {
    struct glob { uint32_t page; int32_t lmin; uint32_t size, count; uint8_t id; } g = { 0 }, stack[4];
    int sp = 0;
    uint32_t usages[16];
    int nus = 0;
    uint32_t umin = 0, umax = 0;
    bool range = false;
    struct { uint8_t id; uint16_t bits; } offs[8];      // input bits so far, per report ID
    int noffs = 0;
    int depth = 0, mouse_depth = -1;                    // where the Mouse application collection began
    bool have_x = false, have_y = false, have_btn = false;
    m->has_wheel = false;
    m->nbtn = 0;

    for (uint16_t i = 0; i < len; ) {
        uint8_t b = d[i++];
        if (b == 0xFE) {                                // a long item: skip it
            if (i + 1 >= len) break;
            i = (uint16_t)(i + 2 + d[i]);
            continue;
        }
        uint8_t sz = b & 3;
        if (sz == 3) sz = 4;
        uint8_t type = (b >> 2) & 3, tag = b >> 4;
        if (i + sz > len) break;
        uint32_t u = 0;
        for (int k = 0; k < sz; k++) u |= (uint32_t)d[i + k] << (8 * k);
        int32_t s = sz == 1 ? (int8_t)u : sz == 2 ? (int16_t)u : (int32_t)u;
        i = (uint16_t)(i + sz);

        if (type == 1) {                                // global
            switch (tag) {
                case 0:  g.page = u; break;
                case 1:  g.lmin = s; break;
                case 7:  g.size = u; break;
                case 8:  g.id = (uint8_t)u; break;
                case 9:  g.count = u; break;
                case 10: if (sp < 4) stack[sp++] = g; break;
                case 11: if (sp > 0) g = stack[--sp]; break;
                default: break;
            }
        } else if (type == 2) {                         // local
            uint32_t full = sz == 4 ? u : USAGE(g.page, u);
            if (tag == 0 && nus < 16) usages[nus++] = full;
            else if (tag == 1) { umin = full; range = true; }
            else if (tag == 2) { umax = full; range = true; }
        } else if (type == 0) {                         // main
            if (tag == 10) {                            // Collection
                if (mouse_depth < 0 && u == 1 && nus && usages[0] == USAGE(UP_GENERIC_DESKTOP, 0x02)) mouse_depth = depth;
                depth++;
            } else if (tag == 12) {                     // End Collection
                depth--;
                if (depth == mouse_depth) {
                    mouse_depth = -1;
                    if (have_x && have_y) break;        // the first mouse is enough
                }
            } else if (tag == 8) {                      // Input
                int o = 0;
                while (o < noffs && offs[o].id != g.id) o++;
                if (o == noffs) {
                    if (noffs == 8) return false;
                    offs[noffs].id = g.id;
                    offs[noffs++].bits = 0;
                }
                bool data = !(u & 0x01), relative = (u & 0x04) != 0;
                if (mouse_depth >= 0 && data && g.size > 0 && g.size <= 32) {
                    for (uint32_t f = 0; f < g.count && f < 64; f++) {
                        uint32_t usage = range ? (umin + f <= umax ? umin + f : umax) : nus ? usages[f < (uint32_t)nus ? f : (uint32_t)nus - 1] : 0;
                        field_t fl = { (uint16_t)(offs[o].bits + f * g.size), (uint8_t)g.size, g.lmin < 0 };
                        if ((usage >> 16) == UP_BUTTON && g.size == 1) {
                            if (!have_btn) { m->btn = fl; m->id = g.id; have_btn = true; m->nbtn = 0; }
                            if (g.id == m->id && fl.off == m->btn.off + m->nbtn && m->nbtn < 8) m->nbtn++;
                        } else if (usage == USAGE(UP_GENERIC_DESKTOP, 0x30) && relative && !have_x) {
                            m->x = fl; have_x = true; if (!have_btn) m->id = g.id;
                        } else if (usage == USAGE(UP_GENERIC_DESKTOP, 0x31) && relative && !have_y) {
                            m->y = fl; have_y = true;
                        } else if (usage == USAGE(UP_GENERIC_DESKTOP, 0x38) && relative && !m->has_wheel) {
                            m->wheel = fl; m->has_wheel = true;
                        }
                    }
                }
                offs[o].bits = (uint16_t)(offs[o].bits + g.size * g.count);
            }
            nus = 0;                                    // local items last until the next main item
            range = false;
        }
    }
    if (!have_x || !have_y) return false;
    if (!have_btn) { m->btn = (field_t){ 0, 0, false }; m->nbtn = 0; }
    // Everything must be in the same report as X
    return true;
}

static void boot_layout(mouse_t *m) {
    m->boot = true;
    m->id = 0;
    m->btn = (field_t){ 0, 1, false };
    m->nbtn = 5;                                        // boot mice use the low 3 (often 5) bits
    m->x = (field_t){ 8, 8, true };
    m->y = (field_t){ 16, 8, true };
    m->wheel = (field_t){ 24, 8, true };
    m->has_wheel = true;                                // used only if the report is long enough
}

static int32_t field(const uint8_t *r, uint16_t len, field_t f) {
    if (!f.size || (uint32_t)(f.off + f.size + 7) / 8 > len) return 0;
    uint32_t v = 0;
    for (int b = 0; b < f.size; b++) {
        unsigned bit = f.off + (unsigned)b;
        if ((r[bit >> 3] >> (bit & 7)) & 1) v |= 1u << b;
    }
    if (f.sign && f.size < 32 && ((v >> (f.size - 1)) & 1)) v |= ~0u << f.size;
    return (int32_t)v;
}

// ---------------------------------------------------------------------------
// The pointer and the queue (the lock is held)
// ---------------------------------------------------------------------------

static void __not_in_flash_func(push)(const shred_mouse_t *e) {
    total_events++;
    if (q_count == QUEUE_LEN) {
        // Full: fold it into the newest event if the buttons match, else drop the oldest
        shred_mouse_t *last = &queue[(q_head + q_count - 1) % QUEUE_LEN];
        if (last->buttons == e->buttons && !e->pressed && !e->released) {
            last->x = e->x; last->y = e->y;
            last->dx = (int16_t)(last->dx + e->dx); last->dy = (int16_t)(last->dy + e->dy);
            last->wheel = (int8_t)(last->wheel + e->wheel);
            return;
        }
        q_head = (q_head + 1) % QUEUE_LEN;
        q_count--;
    }
    queue[(q_head + q_count) % QUEUE_LEN] = *e;
    q_count++;
}

static void __not_in_flash_func(clamp)(void) {
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px > range_w - 1) px = range_w - 1;
    if (py > range_h - 1) py = range_h - 1;
}

// ---------------------------------------------------------------------------
// Core 1: from the USB host
// ---------------------------------------------------------------------------

static mouse_t *find(uint8_t dev, uint8_t inst) {
    for (int i = 0; i < MAX_MICE; i++) if (mice[i].used && mice[i].dev == dev && mice[i].inst == inst) return &mice[i];
    return NULL;
}

bool mouse_attach(uint8_t dev, uint8_t inst, uint8_t itf_protocol, const uint8_t *desc, uint16_t desc_len,
                  bool *switch_protocol) {
    *switch_protocol = false;
    mouse_t lay;
    memset(&lay, 0, sizeof lay);
    bool parsed = desc && desc_len && parse_descriptor(desc, desc_len, &lay);
    bool boot_mouse = itf_protocol == 2;
    if (!boot_mouse && !parsed) return false;           // not a mouse
    mouse_t *m = NULL;
    for (int i = 0; i < MAX_MICE && !m; i++) if (!mice[i].used) m = &mice[i];
    if (!m) return false;
    *m = lay;                                           // the layout its descriptor gave (if any)
    m->used = true;
    m->dev = dev;
    m->inst = inst;
    m->parsed = parsed;
    m->reports = 0;
    m->held = 0;
    if (boot_mouse && parsed) {
        // It was put in the boot format while it was set up: ask for its full
        // format (wheel, side buttons); mouse_protocol_set() says how it went
        m->boot = false;
        m->ready = false;
        *switch_protocol = true;
    } else if (boot_mouse) {
        boot_layout(m);                                 // no usable descriptor: the boot format
        m->ready = true;
    } else {
        m->boot = false;                                // a described mouse, already in its report format
        m->ready = true;
    }
    return true;
}

void mouse_protocol_set(uint8_t dev, uint8_t inst, uint8_t protocol) {
    mouse_t *m = find(dev, inst);
    if (!m) return;
    if (protocol != HID_PROTOCOL_REPORT_) boot_layout(m);  // it stayed in the boot format
    m->ready = true;
}

bool mouse_is(uint8_t dev, uint8_t inst) { return find(dev, inst) != NULL; }

bool mouse_on_device(uint8_t dev) {
    for (int i = 0; i < MAX_MICE; i++) if (mice[i].used && mice[i].dev == dev) return true;
    return false;
}

static volatile uint32_t activity;          // every move, click and wheel turn (blank.c)
uint32_t mouse_activity(void) { return activity; }

void __not_in_flash_func(mouse_report)(uint8_t dev, uint8_t inst, const uint8_t *r, uint16_t len) {
    mouse_t *m = find(dev, inst);
    if (!m || !m->ready || !lock_ready) return;
    if (m->id) {                                        // numbered reports: only the mouse's
        if (len < 1 || r[0] != m->id) return;
        r++;
        len--;
    }
    int dx = field(r, len, m->x), dy = field(r, len, m->y);
    int wh = 0;
    if (m->has_wheel && (!m->boot || len >= 4)) wh = field(r, len, m->wheel);
    uint8_t held = 0;
    for (int b = 0; b < m->nbtn && b < 5; b++)
        if (field(r, len, (field_t){ (uint16_t)(m->btn.off + b), 1, false })) held |= (uint8_t)(1u << b);
    m->reports++;
    if (wh > 127) wh = 127;
    if (wh < -127) wh = -127;

    critical_section_enter_blocking(&lock);
    uint8_t before = buttons;
    // every mouse together: this one's buttons replace what it held before
    uint8_t others = remote_held;
    for (int i = 0; i < MAX_MICE; i++) if (mice[i].used && &mice[i] != m) others |= mice[i].held;
    m->held = held;
    buttons = (uint8_t)(others | held);
    frac_x += dx * speed;
    frac_y += dy * speed;
    px += frac_x / 8; frac_x %= 8;
    py += frac_y / 8; frac_y %= 8;
    clamp();
    if (dx || dy || wh || buttons != before) {
        activity++;
        shred_mouse_t e = { (int16_t)px, (int16_t)py, (int16_t)dx, (int16_t)dy, (int8_t)wh, buttons,
                            (uint8_t)(buttons & ~before), (uint8_t)(before & ~buttons) };
        push(&e);
    }
    critical_section_exit(&lock);
}

void __not_in_flash_func(mouse_detach)(uint8_t dev) {
    bool any = false;
    for (int i = 0; i < MAX_MICE; i++) {
        if (!mice[i].used || mice[i].dev != dev) continue;
        mice[i].used = mice[i].ready = false;
        any = true;
    }
    if (!any || !lock_ready) return;
    printf(ANSI_YELLOW "USB mouse disconnected" ANSI_RESET "\n");
    critical_section_enter_blocking(&lock);
    uint8_t before = buttons, now = remote_held;
    for (int i = 0; i < MAX_MICE; i++) if (mice[i].used) now |= mice[i].held;
    buttons = now;
    if (before != now) {                                // buttons it held come up
        shred_mouse_t e = { (int16_t)px, (int16_t)py, 0, 0, 0, now, 0, (uint8_t)(before & ~now) };
        push(&e);
    }
    critical_section_exit(&lock);
}

// ---------------------------------------------------------------------------
// Core 0: programs and the console
// ---------------------------------------------------------------------------

bool mouse_present(void) {
    if (remote_on) return true;
    for (int i = 0; i < MAX_MICE; i++) if (mice[i].used) return true;
    return false;
}

bool __not_in_flash_func(mouse_event)(shred_mouse_t *ev) {
    if (!lock_ready || !ev) return false;
    critical_section_enter_blocking(&lock);
    bool got = q_count > 0;
    if (got) {
        *ev = queue[q_head];
        q_head = (q_head + 1) % QUEUE_LEN;
        q_count--;
    }
    critical_section_exit(&lock);
    return got;
}

void __not_in_flash_func(mouse_state)(shred_mouse_t *now) {
    if (!now) return;
    memset(now, 0, sizeof *now);
    if (!lock_ready) return;
    critical_section_enter_blocking(&lock);
    now->x = (int16_t)px;
    now->y = (int16_t)py;
    now->buttons = buttons;
    critical_section_exit(&lock);
}

void __not_in_flash_func(mouse_range)(int width, int height) {
    if (!lock_ready) return;
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    if (width > 32767) width = 32767;
    if (height > 32767) height = 32767;
    critical_section_enter_blocking(&lock);
    range_w = width;
    range_h = height;
    clamp();
    critical_section_exit(&lock);
}

void __not_in_flash_func(mouse_move_to)(int x, int y) {
    if (!lock_ready) return;
    critical_section_enter_blocking(&lock);
    px = x;
    py = y;
    frac_x = frac_y = 0;
    clamp();
    shred_mouse_t e = { (int16_t)px, (int16_t)py, 0, 0, 0, buttons, 0, 0 };
    push(&e);
    critical_section_exit(&lock);
}

// The web page's remote control (core 0): the pointer to (x, y) on the
// 640x480 picture (scaled to a program's range), with these buttons held
// and the wheel turned
void __not_in_flash_func(mouse_remote)(int x, int y, uint8_t held, int wheel) {
    if (!lock_ready) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > RANGE_W_DEFAULT - 1) x = RANGE_W_DEFAULT - 1;
    if (y > RANGE_H_DEFAULT - 1) y = RANGE_H_DEFAULT - 1;
    if (wheel > 127) wheel = 127;
    if (wheel < -127) wheel = -127;
    critical_section_enter_blocking(&lock);
    remote_on = true;
    int ox = px, oy = py;
    px = x * range_w / RANGE_W_DEFAULT;
    py = y * range_h / RANGE_H_DEFAULT;
    frac_x = frac_y = 0;
    clamp();
    uint8_t before = buttons, others = 0;
    for (int i = 0; i < MAX_MICE; i++) if (mice[i].used) others |= mice[i].held;
    remote_held = held & 0x1F;
    buttons = (uint8_t)(others | remote_held);
    if (px != ox || py != oy || wheel || buttons != before) {
        activity++;
        shred_mouse_t e = { (int16_t)px, (int16_t)py, (int16_t)(px - ox), (int16_t)(py - oy), (int8_t)wheel, buttons,
                            (uint8_t)(buttons & ~before), (uint8_t)(before & ~buttons) };
        push(&e);
    }
    critical_section_exit(&lock);
}

// Remote control has ended: its buttons come up
void __not_in_flash_func(mouse_remote_end)(void) {
    if (!lock_ready) return;
    critical_section_enter_blocking(&lock);
    uint8_t before = buttons, now = 0;
    for (int i = 0; i < MAX_MICE; i++) if (mice[i].used) now |= mice[i].held;
    remote_held = 0;
    remote_on = false;
    buttons = now;
    if (before != now) {
        shred_mouse_t e = { (int16_t)px, (int16_t)py, 0, 0, 0, now, 0, (uint8_t)(before & ~now) };
        push(&e);
    }
    critical_section_exit(&lock);
}

void __not_in_flash_func(mouse_program_start)(void) {
    if (!lock_ready) return;
    critical_section_enter_blocking(&lock);
    q_head = q_count = 0;
    if (range_w != RANGE_W_DEFAULT || range_h != RANGE_H_DEFAULT) {
        // back to the picture: keep the pointer at the same place on it
        px = px * RANGE_W_DEFAULT / range_w;
        py = py * RANGE_H_DEFAULT / range_h;
        range_w = RANGE_W_DEFAULT;
        range_h = RANGE_H_DEFAULT;
        clamp();
    }
    critical_section_exit(&lock);
}

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

static void status(void) {
    int n = 0;
    for (int i = 0; i < MAX_MICE; i++) {
        mouse_t *m = &mice[i];
        if (!m->used) continue;
        n++;
        if (m->boot) printf("Mouse %d      : USB device %u, interface %u (it doesn't say how many buttons)\n", n, m->dev, m->inst);
        else printf("Mouse %d      : USB device %u, interface %u, %d button%s%s\n", n, m->dev, m->inst,
                    m->nbtn, m->nbtn == 1 ? "" : "s", m->has_wheel ? " and a wheel" : "");
        printf("               %s; %lu reports so far%s\n",
               m->boot ? "boot format (the wheel works if it sends one)" : "full report format (from its descriptor)",
               (unsigned long)m->reports, m->ready ? "" : " (being set up)");
    }
    if (!n) printf("Mouse        : none plugged in (the USB host port, or a hub on it)\n");
    shred_mouse_t s;
    mouse_state(&s);
    printf("Pointer      : %d, %d in %dx%d\n", s.x, s.y, range_w, range_h);
    printf("Speed        : %d (8 = one pixel per count; 'mouse speed N', 1 to %d)\n", speed, MOUSE_SPEED_MAX);
    printf("Events       : %lu so far\n", (unsigned long)total_events);
}

// Live: where it is, what's held, the wheel, until a key is pressed
static void test(void) {
    if (!mouse_present()) printf(ANSI_YELLOW "No mouse is plugged in yet: plug one in to see it here." ANSI_RESET "\n");
    printf("Move the mouse, click its buttons and roll the wheel. Any key ends.\n");
    critical_section_enter_blocking(&lock);
    q_head = q_count = 0;
    critical_section_exit(&lock);
    int wheel = 0;
    uint32_t clicks[5] = { 0 }, events = 0;
    char last[96] = "";
    absolute_time_t next = get_absolute_time();
    while (!console_key_pressed()) {
        shred_mouse_t e;
        while (mouse_event(&e)) {
            events++;
            wheel += e.wheel;
            for (int b = 0; b < 5; b++) if (e.pressed & (1u << b)) clicks[b]++;
        }
        if (time_reached(next)) {
            next = make_timeout_time_ms(50);
            shred_mouse_t s;
            mouse_state(&s);
            static const char *const name[5] = { "L", "R", "M", "4", "5" };
            char line[96];
            int o = snprintf(line, sizeof line, "x %3d  y %3d  ", s.x, s.y);
            for (int b = 0; b < 5; b++)
                o += snprintf(line + o, sizeof line - (size_t)o, "%s%s:%-3lu" ANSI_RESET " ",
                              (s.buttons & (1u << b)) ? ANSI_BGREEN : "", name[b], (unsigned long)clicks[b]);
            snprintf(line + o, sizeof line - (size_t)o, " wheel %+4d  events %lu", wheel, (unsigned long)events);
            if (strcmp(line, last) != 0) {
                printf("\r%s\x1b[K", line);
                fflush(stdout);
                snprintf(last, sizeof last, "%s", line);
            }
        }
        sleep_ms(5);
    }
    printf("\n");
}

static void usage(void) {
    printf("Usage: mouse             what's plugged in, the pointer, the speed\n");
    printf("       mouse test        show the pointer, the buttons (held in green,\n");
    printf("                         with a count of clicks) and the wheel, live\n");
    printf("       mouse speed [N]   how far the pointer moves: 1 to %d, in eighths of\n", MOUSE_SPEED_MAX);
    printf("                         a pixel per count (8, the default, is one to one);\n");
    printf("                         kept in the EEPROM\n");
    printf("Programs read it through the program interface (version 7); QBasic has\n");
    printf("_MOUSEX, _MOUSEY, _MOUSEBUTTON, _MOUSEWHEEL and _MOUSEINPUT.\n");
}

bool mouse_handle(const char *line) {
    if (strncmp(line, "mouse", 5) != 0 || (line[5] != '\0' && line[5] != ' ')) return false;
    const char *a = line + 5;
    while (*a == ' ') a++;
    if (*a == '\0') status();
    else if (strcmp(a, "test") == 0) test();
    else if (strncmp(a, "speed", 5) == 0 && (a[5] == '\0' || a[5] == ' ')) {
        const char *n = a + 5;
        while (*n == ' ') n++;
        if (!*n) { printf("Mouse speed: %d (8 = one to one)\n", speed); return true; }
        char *end;
        long v = strtol(n, &end, 10);
        if (*end || v < 1 || v > MOUSE_SPEED_MAX) { printf("Usage: mouse speed N   (1 to %d; 8 is one to one)\n", MOUSE_SPEED_MAX); return true; }
        speed = (int)v;
        if (speed_save(speed)) printf("Mouse speed %d (kept in the EEPROM)\n", speed);
        else printf("Mouse speed %d " ANSI_YELLOW "(the EEPROM couldn't keep it: back to %d at start-up)" ANSI_RESET "\n", speed, MOUSE_SPEED_DEFAULT);
    } else usage();
    return true;
}
