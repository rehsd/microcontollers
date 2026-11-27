#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "console.h"

#define RX_QUEUE_LEN 128
#define LINE_MAX     64

static queue_t rx_queue;
static char line_buf[LINE_MAX];
static size_t line_len = 0;
static console_line_handler_t line_handler = NULL;

// Runs in interrupt context: keep it short, no printf.
static void usb_rx_callback(void *param) {
    (void)param;
    int c;
    while ((c = getchar_timeout_us(0)) >= 0) {
        uint8_t ch = (uint8_t)c;
        queue_try_add(&rx_queue, &ch);   // drops the byte if the queue is full
    }
}

static void process_char(uint8_t ch) {
    if (ch == '\r' || ch == '\n') {
        if (line_len == 0 && ch == '\n') return;   // swallow the \n of a \r\n pair
        printf("\n");
        line_buf[line_len] = '\0';
        if (line_handler) line_handler(line_buf);
        line_len = 0;
    } else if (ch == '\b' || ch == 0x7F) {          // backspace / DEL
        if (line_len > 0) {
            line_len--;
            printf("\b \b");
        }
    } else if (ch >= 0x20 && ch < 0x7F) {           // printable characters only
        if (line_len < LINE_MAX - 1) {
            line_buf[line_len++] = (char)ch;
            putchar(ch);                            // echo
        }
    }
}

void console_init(console_line_handler_t handler) {
    line_handler = handler;
    queue_init(&rx_queue, sizeof(uint8_t), RX_QUEUE_LEN);   // before registering the callback
    stdio_set_chars_available_callback(usb_rx_callback, NULL);
}

void console_poll(void) {
    uint8_t ch;
    while (queue_try_remove(&rx_queue, &ch)) {
        process_char(ch);
    }
}

void print_banner(void) {
    printf("\n\n");
    printf(ANSI_CYAN "************************************************************\n");
    printf("***        " ANSI_BYELLOW ANSI_BOLD "shred OS v0.01" ANSI_RESET ANSI_CYAN
           " by rehsd   |  RP235x           ***\n");
    printf("************************************************************\n" ANSI_RESET);
    printf("\n");
}

void print_help(void) {
    printf("\n");
    printf("======= shred OS Command Console Help =======\n");
    printf("  mute          Silence the music (stops it mid-play)\n");
    printf("  unmute        Start the music\n");
    printf("  status        Show system status\n");
    printf("  stress N      Run a stress test for N seconds (1-600, default 30)\n");
    printf("  reboot        Restart the system\n");
    printf("  help          Show this list\n");
    printf("\n");
}
