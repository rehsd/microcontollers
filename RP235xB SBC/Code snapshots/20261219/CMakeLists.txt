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
    gui_wordpad.c
    gui_image.c
    gui_viewer.c
    gui_sysmon.c gui_taskmgr.c gui_tray.c gui_props.c gui_help.c
    gui_hwinfo.c
    gui_fwupdate.c
    gui_prog.c
    gui_programs.c
    gui_settings.c
    gui_media.c
    gui_calc.c
    gui_hexedit.c gui_ai.c ppool.c
    memstat.c psram_map.c
    settings.c
    screenshot.c
    radio.c
    gui_paint.c
    tjpgd.c
    pjpeg.c
    vterm.c
    vfont.c
    w5500.c
    net.c
    ntp.c
    sched.c
    doomboot.c
    nesboot.c
    fwupdate.c
    hdmi.c
    hdmi_island.c
    hdmi_audio.c faultlog.c
    fs.c fs_diskio.c backup.c chkdsk.c blank.c remote.c zip.c webget.c ff.c ffunicode.c player.c mp3dec.c
    image.c png_decoder.c editor.c nespad.c mcp23s17.c seg7.c app.c batch.c telnetd.c sshd.c sftp.c ftpd.c httpd.c webcon.c tls.c security.c login.c seclog.c cpuload.c pwstore.c pwhash.c eebackup.c credstore.c adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c deflate.c trees.c
    )
add_dependencies(rp235x buildstamp)

# The groups of shred OS's PSRAM variables (__uninitialized_psram("name") in
# the sources), for System monitor's PSRAM map: psram_groups.h, made each
# time CMake runs (a group it doesn't know is counted with the one after it)
file(GLOB PSRAM_SCAN ${CMAKE_CURRENT_LIST_DIR}/*.c)
set(PSRAM_GROUPS "")
foreach(f ${PSRAM_SCAN})
    file(STRINGS ${f} hits REGEX "__uninitialized_psram\\(\"[A-Za-z0-9_]+\"\\)")
    foreach(h ${hits})
        string(REGEX MATCHALL "__uninitialized_psram\\(\"[A-Za-z0-9_]+\"\\)" ms "${h}")
        foreach(m ${ms})
            string(REGEX REPLACE "__uninitialized_psram\\(\"([A-Za-z0-9_]+)\"\\)" "\\1" g "${m}")
            list(APPEND PSRAM_GROUPS ${g})
        endforeach()
    endforeach()
endforeach()
list(REMOVE_DUPLICATES PSRAM_GROUPS)
list(SORT PSRAM_GROUPS)
set(PSRAM_GROUPS_TEXT "// Made by CMakeLists.txt: the __uninitialized_psram() groups in the sources\n")
foreach(g ${PSRAM_GROUPS})
    string(APPEND PSRAM_GROUPS_TEXT "PSRAM_GROUP(${g})\n")
endforeach()
set(PSRAM_GROUPS_OLD "")
if(EXISTS ${CMAKE_CURRENT_BINARY_DIR}/psram_groups.h)
    file(READ ${CMAKE_CURRENT_BINARY_DIR}/psram_groups.h PSRAM_GROUPS_OLD)
endif()
if(NOT PSRAM_GROUPS_OLD STREQUAL PSRAM_GROUPS_TEXT)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/psram_groups.h "${PSRAM_GROUPS_TEXT}")
endif()
target_include_directories(rp235x PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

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
    hardware_flash
    hardware_xip_cache
    pico_flash                  # flash_safe_execute (fwupdate.c: the update record)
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

# shred OS runs at 0x10010000, after its bootloader (flashmap.h): this puts it
# there, in a slot of 3008 KB (the link fails if it outgrows it), and puts the
# bootloader's own image at 0x10000000 in the same .elf and .uf2
pico_add_linker_script_override_path(rp235x ${CMAKE_CURRENT_LIST_DIR}/link_os
    FILES pico_flash_region.ld memory_extra.incl section_extra_post_end.incl)
set(SHRED_BOOT_BIN ${CMAKE_CURRENT_BINARY_DIR}/shred_boot_image.bin)
add_custom_command(OUTPUT ${SHRED_BOOT_BIN}
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:shred_boot> ${SHRED_BOOT_BIN}
    DEPENDS shred_boot
    COMMENT "The bootloader's image, for shred OS's .elf and .uf2")
target_sources(rp235x PRIVATE bootloader_image.S ${SHRED_BOOT_BIN})
set_source_files_properties(bootloader_image.S PROPERTIES
    OBJECT_DEPENDS ${SHRED_BOOT_BIN}
    COMPILE_DEFINITIONS "SHRED_BOOT_BIN=\"${SHRED_BOOT_BIN}\"")

# create map/bin/hex file etc.
pico_add_extra_outputs(rp235x)

# The bootloader (bootloader/boot.c): its own small image at 0x10000000, 64 KB
# at most. It goes into shred OS's .elf and .uf2 (below), so loading shred OS
# installs it too; shred OS never writes it.
add_executable(shred_boot bootloader/boot.c)
target_include_directories(shred_boot PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(shred_boot pico_stdlib hardware_flash hardware_watchdog hardware_psram pico_bootrom)
pico_add_linker_script_override_path(shred_boot ${CMAKE_CURRENT_LIST_DIR}/bootloader/link FILES pico_flash_region.ld)
pico_enable_stdio_uart(shred_boot 1)
pico_enable_stdio_usb(shred_boot 0)
pico_add_extra_outputs(shred_boot)

# add url via pico_set_program_url

pico_enable_stdio_usb(rp235x 1)
pico_enable_stdio_uart(rp235x 0)