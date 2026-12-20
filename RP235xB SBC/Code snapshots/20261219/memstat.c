// memstat.c - where the memory goes (see memstat.h)

#include <stdio.h>
#include <string.h>
#include <malloc.h>
#include <unistd.h>
#include "pico/stdlib.h"
#include "hardware/sync.h"
#include "memstat.h"
#include "ppool.h"
#include "psramctl.h"
#include "video.h"
#include "app.h"
#include "console.h"

extern char __data_start__, __data_end__, __bss_start__, __bss_end__, __end__, __HeapLimit;
extern char __StackBottom, __StackTop, __StackOneBottom, __StackOneTop;
extern char __psram_start__, __psram_end__;

#define STACK_MARK  0x5AC3A55Cu

// Fills the stacks' unused parts with STACK_MARK. Core 0's runs from its
// bottom to just below where it is now (interrupts off meanwhile: one would
// use that space); core 1's, all of it (core 1 hasn't started).
void __attribute__((noinline)) memstat_mark_stacks(void) {
    uint32_t save = save_and_disable_interrupts();
    uint32_t sp;
    __asm volatile ("mov %0, sp" : "=r"(sp));
    for (uint32_t *p = (uint32_t *)&__StackBottom; (uintptr_t)p < sp - 64; p++) *p = STACK_MARK;
    for (uint32_t *p = (uint32_t *)&__StackOneBottom; (uintptr_t)p < (uintptr_t)&__StackOneTop; p++) *p = STACK_MARK;
    restore_interrupts(save);
}

static uint32_t peak(char *bottom, char *top) {
    const uint32_t *p = (const uint32_t *)bottom, *end = (const uint32_t *)top;
    while (p < end && *p == STACK_MARK) p++;
    return (uint32_t)((const char *)end - (const char *)p);
}

void memstat_get(memstat_t *m) {
    memset(m, 0, sizeof *m);
    uintptr_t fb = (uintptr_t)video_fb();
    uint32_t fb_bytes = VIDEO_WIDTH * VIDEO_HEIGHT;
    m->ram_total = (uint32_t)((uintptr_t)&__HeapLimit - 0x20000000u);
    m->data = (uint32_t)(&__data_end__ - &__data_start__);
    m->bss = (uint32_t)(&__bss_end__ - &__bss_start__);
    if (fb >= (uintptr_t)&__bss_start__ && fb < (uintptr_t)&__bss_end__) { m->fb = fb_bytes; m->bss -= fb_bytes; }
    else if (fb >= (uintptr_t)&__data_start__ && fb < (uintptr_t)&__data_end__) { m->fb = fb_bytes; m->data -= fb_bytes; }
    struct mallinfo mi = mallinfo();
    m->heap_total = (uint32_t)(&__HeapLimit - &__end__);
    m->heap_used = (uint32_t)mi.uordblks;
    m->heap_free = m->heap_total > m->heap_used ? m->heap_total - m->heap_used : 0;
    m->heap_reached = (uint32_t)mi.arena;
    uintptr_t brk = (uintptr_t)sbrk(0);
    m->heap_top_free = (uint32_t)((uintptr_t)&__HeapLimit > brk ? (uintptr_t)&__HeapLimit - brk : 0) + (uint32_t)mi.keepcost;
    m->stack_size[0] = (uint32_t)(&__StackTop - &__StackBottom);
    m->stack_size[1] = (uint32_t)(&__StackOneTop - &__StackOneBottom);
    m->stack_peak[0] = peak(&__StackBottom, &__StackTop);
    m->stack_peak[1] = peak(&__StackOneBottom, &__StackOneTop);
    m->psram = psramctl_ready();
    if (m->psram) {
        m->psram_total = (uint32_t)psramctl_size();
        m->psram_fixed = (uint32_t)(&__psram_end__ - &__psram_start__);
        m->pool_total = ppool_size();
        m->pool_used = ppool_used();
        m->pool_peak = ppool_peak();
        m->pool_largest = ppool_largest_free();
        m->pool_gui = ppool_used_by(PP_GUI);
        m->pool_sys = ppool_used_by(PP_SYS);
        m->pool_programs = m->pool_used - m->pool_gui - m->pool_sys;
    }
}

static void kb_line(const char *what, uint32_t bytes, uint32_t of) {
    if (of) printf("  %-30s %7.1f KB  %5.1f%%\n", what, bytes / 1024.0, 100.0 * bytes / of);
    else    printf("  %-30s %7.1f KB\n", what, bytes / 1024.0);
}

bool memstat_handle(const char *line) {
    if (strcmp(line, "memory") != 0) return false;
    memstat_t m;
    memstat_get(&m);
    uint32_t stat = m.ram_total - m.heap_total;
    printf("Internal RAM: %lu KB; static %.1f KB (%.1f%%)\n", (unsigned long)(m.ram_total / 1024), stat / 1024.0, 100.0 * stat / m.ram_total);
    if (m.fb) kb_line("Frame buffer", m.fb, m.ram_total);
    kb_line("Code in RAM, set variables", m.data, m.ram_total);
    kb_line("Other variables", m.bss, m.ram_total);
    kb_line("Heap", m.heap_total, m.ram_total);
    kb_line("  in use", m.heap_used, m.heap_total);
    kb_line("  free", m.heap_free, m.heap_total);
    kb_line("  most ever reached", m.heap_reached, m.heap_total);
    kb_line("  free in one piece at the top", m.heap_top_free, 0);
    for (int c = 0; c < 2; c++)
        printf("  Core %d stack: deepest %lu of %lu bytes (%.0f%%)\n", c, (unsigned long)m.stack_peak[c],
               (unsigned long)m.stack_size[c], 100.0 * m.stack_peak[c] / m.stack_size[c]);
    if (!m.psram) { printf("PSRAM: not found\n"); return true; }
    printf("PSRAM: %lu KB\n", (unsigned long)(m.psram_total / 1024));
    kb_line("shred OS's own variables", m.psram_fixed, m.psram_total);
    kb_line("Pool", m.pool_total, m.psram_total);
    kb_line("  shredx (windows, apps)", m.pool_gui, m.pool_total);
    kb_line("  borrowed by commands", m.pool_sys, m.pool_total);
    for (int i = 0; i < APP_TASKS; i++) {
        uint32_t n = app_task_memory(i);
        const char *path = app_task_path(i);
        if (!n || !path) continue;
        const char *name = strrchr(path, '/');
        char what[40];
        snprintf(what, sizeof what, "  %s", name ? name + 1 : path);
        kb_line(what, n, m.pool_total);
    }
    kb_line("  free", m.pool_total - m.pool_used, m.pool_total);
    kb_line("  most ever in use", m.pool_peak, m.pool_total);
    kb_line("  largest free block", m.pool_largest, 0);
    return true;
}
