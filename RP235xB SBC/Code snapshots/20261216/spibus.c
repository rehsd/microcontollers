#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "gpioctl.h"
#include "spibus.h"

static uint32_t cur_baud   = 0;     // last requested speed
static uint32_t cur_actual = 0;     // the speed it gave
static int      cur_slot   = -1;    // slot currently on the decoder's address pins
static bool     ready      = false; // SPI0 hangs the CPU if touched before spi_init()

void spibus_init(void) {
    if (ready) return;                  // safe to call more than once
    ready = true;

    // Decoder disabled first, so no device sees the bus start up
    gpio_init(PIN_SPI0_CS_EN);
    gpio_set_dir(PIN_SPI0_CS_EN, GPIO_OUT);
    gpio_put(PIN_SPI0_CS_EN, 0);

    const uint addr_pins[3] = { PIN_SPI0_CS_A0, PIN_SPI0_CS_A1, PIN_SPI0_CS_A2 };
    for (int i = 0; i < 3; i++) {
        gpio_init(addr_pins[i]);
        gpio_set_dir(addr_pins[i], GPIO_OUT);
        gpio_put(addr_pins[i], 0);
    }
    cur_slot = 0;

    cur_baud   = 1000000;
    cur_actual = spi_init(SPIBUS_SPI, cur_baud);
    spi_set_format(SPIBUS_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_set_function(PIN_SPI0_SCK,  GPIO_FUNC_SPI);
    gpio_set_function(PIN_SPI0_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(PIN_SPI0_MISO, GPIO_FUNC_SPI);
}

uint32_t spibus_select(unsigned slot, uint32_t baud_hz) {
    spibus_init();                      // in case a driver runs before main.c starts the bus
    slot &= 7;
    if (baud_hz != cur_baud) {
        cur_actual = spi_set_baudrate(SPIBUS_SPI, baud_hz);
        cur_baud = baud_hz;
    }
    if ((int)slot != cur_slot) {
        // Only change the address while the decoder is disabled, so no other
        // device's chip select glitches low on the way
        gpio_put(PIN_SPI0_CS_EN, 0);
        gpio_put(PIN_SPI0_CS_A0, slot & 1);
        gpio_put(PIN_SPI0_CS_A1, (slot >> 1) & 1);
        gpio_put(PIN_SPI0_CS_A2, (slot >> 2) & 1);
        cur_slot = (int)slot;
    }
    gpio_put(PIN_SPI0_CS_EN, 1);
    return cur_actual;
}

void spibus_deselect(void) {
    if (!ready) return;
    gpio_put(PIN_SPI0_CS_EN, 0);
}

bool spibus_busy(void) {
    return ready && gpio_get(PIN_SPI0_CS_EN);
}
