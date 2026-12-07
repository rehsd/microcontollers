// Board definition: shred RP2350B board (schematic "RP2350B v0.03")
//
// RP2350B (QFN-80, 48 GPIOs), 12 MHz crystal, W25Q128JV 16 MB QSPI flash on CS0,
// APS6404L 8 MB QSPI PSRAM on CS1 (GPIO47).
//
// Used via CMakeLists.txt:
//   set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)
//   set(PICO_BOARD shred_rp2350b CACHE STRING "Board type")

// pico_cmake_set PICO_PLATFORM=rp2350

#ifndef _BOARDS_SHRED_RP2350B_H
#define _BOARDS_SHRED_RP2350B_H

#define SHRED_RP2350B_BOARD

// ---- Chip: RP2350B (80-pin package, GPIO0-47, ADC on GPIO40-47) ----
#define PICO_RP2350A 0

// ---- Default UART: UART0 on header H9 ----
#ifndef PICO_DEFAULT_UART
#define PICO_DEFAULT_UART 0
#endif
#ifndef PICO_DEFAULT_UART_TX_PIN
#define PICO_DEFAULT_UART_TX_PIN 0
#endif
#ifndef PICO_DEFAULT_UART_RX_PIN
#define PICO_DEFAULT_UART_RX_PIN 1
#endif

// ---- Heartbeat LED: LED4 on GPIO36 (debug LEDs are on GPIO33-36) ----
#ifndef PICO_DEFAULT_LED_PIN
#define PICO_DEFAULT_LED_PIN 36
#endif

// ---- Default I2C: I2C0 on GPIO8/9 (QWIIC connectors, WM8960 header; 3.3k pull-ups on board) ----
#ifndef PICO_DEFAULT_I2C
#define PICO_DEFAULT_I2C 0
#endif
#ifndef PICO_DEFAULT_I2C_SDA_PIN
#define PICO_DEFAULT_I2C_SDA_PIN 8
#endif
#ifndef PICO_DEFAULT_I2C_SCL_PIN
#define PICO_DEFAULT_I2C_SCL_PIN 9
#endif

// ---- Default SPI: SPI0 expansion bus (chip selects through the 74HC138 on GPIO44-46, enable GPIO5) ----
#ifndef PICO_DEFAULT_SPI
#define PICO_DEFAULT_SPI 0
#endif
#ifndef PICO_DEFAULT_SPI_SCK_PIN
#define PICO_DEFAULT_SPI_SCK_PIN 6
#endif
#ifndef PICO_DEFAULT_SPI_TX_PIN
#define PICO_DEFAULT_SPI_TX_PIN 7
#endif
#ifndef PICO_DEFAULT_SPI_RX_PIN
#define PICO_DEFAULT_SPI_RX_PIN 4
#endif

// ---- Flash: W25Q128JV, 16 MB ----
#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1

#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 2
#endif

// pico_cmake_set_default PICO_FLASH_SIZE_BYTES = (16 * 1024 * 1024)
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (16 * 1024 * 1024)
#endif

// ---- PSRAM: APS6404L, 8 MB, QSPI chip select 1 ----
#define SHRED_PSRAM_CS_PIN    47
#define SHRED_PSRAM_SIZE      (8 * 1024 * 1024)

// The SDK's hardware_psram sets the PSRAM up at boot: it reads the chip's ID on
// this pin and only uses the PSRAM if a chip answers (size taken from the ID).
#define PICO_PSRAM_CS_PIN            SHRED_PSRAM_CS_PIN
#define PICO_AUTO_DETECT_PSRAM_SIZE  1

// Size of the PSRAM region in the linker script, so variables can be placed
// there with __uninitialized_psram() (e.g. the video frame buffer). The size
// actually used at run time still comes from the chip's ID.
// pico_cmake_set_default PICO_PSRAM_SIZE_BYTES = (8 * 1024 * 1024)
#ifndef PICO_PSRAM_SIZE_BYTES
#define PICO_PSRAM_SIZE_BYTES        SHRED_PSRAM_SIZE
#endif

// ---- Silicon ----
#ifndef PICO_RP2350_A2_SUPPORTED
#define PICO_RP2350_A2_SUPPORTED 1
#endif

#endif // _BOARDS_SHRED_RP2350B_H
