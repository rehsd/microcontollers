// Stand-ins for the Pico SDK and shred OS, so the bootloader (../boot.c) and
// the firmware update (../../fwupdate.c) run on a PC against a pretend flash
// and PSRAM (test.c).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
typedef unsigned int uint;
#define __not_in_flash_func(f) f
#define PICO_RUNTIME_INIT_FUNC_HW(f, p) void boot_host_early(void) { f(); }
typedef struct { volatile uint32_t ctrl, load, reason; volatile uint32_t scratch[8]; } host_wd_t;
extern host_wd_t host_wd;
#define watchdog_hw (&host_wd)
typedef struct { uint32_t syst_csr, nvic_icer[2], nvic_icpr[2]; } host_m33_t;
typedef struct { uint32_t vtor; } host_scb_t;
extern host_m33_t host_m33;
extern host_scb_t host_scb;
#define m33_hw (&host_m33)
#define scb_hw (&host_scb)
void __attribute__((noreturn)) watchdog_reboot(uint32_t pc, uint32_t sp, uint32_t ms);
void flash_range_erase(uint32_t off, size_t n);
void flash_range_program(uint32_t off, const uint8_t *d, size_t n);
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t s) { (void)s; }
bool psram_is_available(void);
static inline void stdio_init_all(void) {}
static inline void stdio_flush(void) {}
static inline void sleep_ms(uint32_t ms) { (void)ms; }
#define GPIO_OUT 1
static inline void gpio_init(uint p) { (void)p; }
static inline void gpio_set_dir(uint p, bool o) { (void)p; (void)o; }
static inline void gpio_xor_mask64(uint64_t m) { (void)m; }
void __attribute__((noreturn)) rom_reset_usb_boot_extra(int pin, uint32_t mask, bool low);
#define tight_loop_contents() do {} while (0)
#define PICO_OK 0
int flash_safe_execute(void (*f)(void *), void *p, uint32_t ms);
static inline void xip_cache_clean_all(void) {}
uint64_t time_us_64(void);
extern int host_quiet;
#define printf(...) (host_quiet ? 0 : printf(__VA_ARGS__))
#define PSRAM_VAR
