# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialize pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
# set(PICO_BOARD pico2 CACHE STRING "Board type")
set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)
set(PICO_BOARD shred_rp2350b CACHE STRING "Board type")

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(rp235x C CXX ASM)

# Initialize the Raspberry Pi Pico SDK
pico_sdk_init()

# Add executable. Default name is the project name, version 0.1

add_executable(rp235x
    main.c
    console.c
    sysmon.c
    audio.c
    performance.c
    lcd.c
    gpioctl.c
    memctl.c
    i2cbus.c
    oled.c
    gfx_assets.c
    rtc.c
    eeprom.c
    ads1115.c
    sdcard.c
    video.c
    wm8960.c
    song.c
    spibus.c
    psramctl.c
    selftest.c
    )

pico_generate_pio_header(rp235x ${CMAKE_CURRENT_LIST_DIR}/i2s_slave.pio)

# pull in common dependencies
target_link_libraries(rp235x 
    pico_stdlib
    pico_multicore
    hardware_pwm
    hardware_clocks
    hardware_watchdog
    hardware_adc
    hardware_spi
    hardware_i2c
    hardware_dma
    hardware_pio
    hardware_psram)

if (PICO_CYW43_SUPPORTED)
    target_link_libraries(rp235x pico_cyw43_arch_none)
endif()

# create map/bin/hex file etc.
pico_add_extra_outputs(rp235x)

# add url via pico_set_program_url

pico_enable_stdio_usb(rp235x 1)
pico_enable_stdio_uart(rp235x 0)