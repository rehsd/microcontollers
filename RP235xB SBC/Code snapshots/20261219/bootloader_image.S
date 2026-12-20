// The bootloader's image (bootloader/boot.c, built first as shred_boot), put
// at 0x10000000 by link_os/section_extra_post_end.incl
    .section .shred_bootloader, "a"
    .incbin SHRED_BOOT_BIN
