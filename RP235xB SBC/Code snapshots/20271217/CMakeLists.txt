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

# The USB host (keyboards, mice, hubs, thumb drives) uses Pico-PIO-USB, kept in lib/Pico-PIO-USB (0.7.3+, which
# has the RP2350 fixes; builds with TinyUSB in SDK 2.3.1). Must be set before
# pico_sdk_init().
set(PICO_PIO_USB_PATH ${CMAKE_CURRENT_LIST_DIR}/lib/Pico-PIO-USB)

# Mbed TLS (HTTPS, tls.c) comes with the Pico SDK as lib/mbedtls. If the SDK
# was fetched without its submodules, a copy in lib/mbedtls here is used.
if (NOT PICO_MBEDTLS_PATH AND NOT DEFINED ENV{PICO_MBEDTLS_PATH} AND EXISTS ${CMAKE_CURRENT_LIST_DIR}/lib/mbedtls/library/aes.c)
    set(PICO_MBEDTLS_PATH ${CMAKE_CURRENT_LIST_DIR}/lib/mbedtls)
endif()
set(PICO_MBEDTLS_CONFIG_FILE "shred_mbedtls_config.h")

# Pull in Raspberry Pi Pico SDK (must be before project)
# The video output and the USB host are timed to the cycle: an unoptimized
# (Debug) build is too slow for them (the HDMI picture loses its place). So
# always build optimized, whatever the editor asks for.
if (NOT CMAKE_BUILD_TYPE OR CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(STATUS "shred OS: building as Release (a Debug build is too slow for the video timing)")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

include(pico_sdk_import.cmake)

project(rp235x C CXX ASM)

# Initialize the Raspberry Pi Pico SDK
pico_sdk_init()

# Add executable. Default name is the project name, version 0.1

# The build date and time shown by 'status' and 'version': buildstamp.c is
# written again on every build (so every build links again, which takes a few
# seconds), instead of relying on __DATE__ / __TIME__ in a file that may not
# have been recompiled.
set(BUILDSTAMP_C ${CMAKE_CURRENT_BINARY_DIR}/buildstamp.c)
add_custom_target(buildstamp ALL
    COMMAND ${CMAKE_COMMAND} -DOUT=${BUILDSTAMP_C} -P ${CMAKE_CURRENT_LIST_DIR}/buildstamp.cmake
    BYPRODUCTS ${BUILDSTAMP_C}
    COMMENT "Stamping the build date and time"
    VERBATIM)

add_executable(rp235x
    ${BUILDSTAMP_C}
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
    usbhost.c
    keyboard.c
    usbdisk.c
    mouse.c
    gfx.c
    gfx_data.c
    gfx_fonts.c
    gui.c
    gui_term.c
    gui_widgets.c
    gui_dialogs.c
    gui_files.c
    gui_notepad.c
    gui_image.c
    gui_viewer.c
    gui_sysmon.c gui_taskmgr.c gui_tray.c gui_props.c gui_help.c
    gui_hwinfo.c
    gui_prog.c
    gui_programs.c
    gui_settings.c
    gui_media.c
    gui_calc.c
    settings.c
    screenshot.c
    radio.c
    gui_paint.c
    tjpgd.c
    vterm.c
    vfont.c
    w5500.c
    net.c
    ntp.c
    sched.c
    doomboot.c
    nesboot.c
    hdmi.c
    hdmi_island.c
    hdmi_audio.c faultlog.c
    fs.c fs_diskio.c backup.c chkdsk.c blank.c remote.c zip.c webget.c ff.c ffunicode.c player.c mp3dec.c
    image.c png_decoder.c editor.c nespad.c mcp23s17.c seg7.c app.c batch.c telnetd.c sshd.c sftp.c ftpd.c httpd.c webcon.c tls.c security.c login.c seclog.c cpuload.c pwstore.c pwhash.c eebackup.c adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c deflate.c trees.c
    )
add_dependencies(rp235x buildstamp)

pico_generate_pio_header(rp235x ${CMAKE_CURRENT_LIST_DIR}/i2s_slave.pio)

# pull in common dependencies
# panic() in the SDK goes to faultlog.c, which notes the message for the next boot
target_link_options(rp235x PRIVATE -Wl,--wrap=panic)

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
    hardware_psram
    pico_sha256                 # SHA-256 hardware (password hashing)
    pico_rand                   # hardware random numbers (password salt)
    pico_mbedtls                # HTTPS (tls.c), SSH (sshd.c); see shred_mbedtls_config.h
    tinyusb_device              # console (native USB)
    tinyusb_host                # USB host on GPIO10/11: keyboards, mice, hubs, thumb drives
    tinyusb_pico_pio_usb)

# tusb_config.h lives next to main.c
target_include_directories(rp235x PRIVATE ${CMAKE_CURRENT_LIST_DIR})

# The app now runs TinyUSB itself (device + host), so tell stdio_usb to keep
# servicing the console in the background and to use its usual descriptors
# (VS Code / picotool can still reset the board over USB)
target_compile_definitions(rp235x PRIVATE
    PICO_MALLOC_PANIC=0             # malloc() returns NULL when the heap is full (the code checks), not a crash
    # Each core's own stack: the whole 4 KB of its scratch bank (core 0: SCRATCH_Y,
    # core 1: SCRATCH_X, just below it), not the SDK's 2 KB, and guarded (MSPLIM):
    # running off the end is a fault that's reported, instead of core 0 quietly
    # writing over core 1's stack (which crashed the board, seemingly at random)
    PICO_STACK_SIZE=0x1000
    PICO_CORE1_STACK_SIZE=0x1000
    PICO_USE_STACK_GUARDS=1
    PICO_STDIO_USB_ENABLE_IRQ_BACKGROUND_TASK=1
    PICO_STDIO_USB_USE_DEFAULT_DESCRIPTORS=1
    PICO_STDIO_USB_ENABLE_TINYUSB_INIT=0
    PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE=1
    PICO_USB_RESET_SUPPORT_MS_OS_20_DESCRIPTOR=1
    PICO_USB_RESET_MS_OS_20_DESCRIPTOR_ITF=2)

if (PICO_CYW43_SUPPORTED)
    target_link_libraries(rp235x pico_cyw43_arch_none)
endif()

# Mbed TLS 3.5 moved shared certificate-writing code into x509write.c, which
# the SDK's list of Mbed TLS files doesn't have yet
if (EXISTS ${PICO_MBEDTLS_PATH}/library/x509write.c)
    target_sources(rp235x PRIVATE ${PICO_MBEDTLS_PATH}/library/x509write.c)
endif()

if (NOT TARGET pico_mbedtls)
    message(FATAL_ERROR "Mbed TLS wasn't found: HTTPS needs it. Run 'git submodule update --init lib/mbedtls' "
                        "in the Pico SDK folder, or put Mbed TLS 3.6 in lib/mbedtls here.")
endif()

# create map/bin/hex file etc.
pico_add_extra_outputs(rp235x)

# add url via pico_set_program_url

pico_enable_stdio_usb(rp235x 1)
pico_enable_stdio_uart(rp235x 0)