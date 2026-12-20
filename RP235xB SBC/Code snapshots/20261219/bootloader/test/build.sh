#!/bin/sh
# Builds fwtest: the bootloader and the firmware update, on a PC (test.c)
cd "$(dirname "$0")"
mkdir -p /tmp/fwtest && cp ../../fwupdate.c /tmp/fwtest/fwupdate.c
F="-O1 -g -Wall -Wno-unused-function -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast -DBOOT_HOST -Iinc -I../.. -I../../bootloader"
gcc $F -Dmain=boot_main -c ../boot.c -o /tmp/fwtest/boot.o &&
gcc $F -c /tmp/fwtest/fwupdate.c -o /tmp/fwtest/fwupdate.o &&
gcc $F -c test.c -o /tmp/fwtest/test.o &&
gcc -o fwtest /tmp/fwtest/boot.o /tmp/fwtest/fwupdate.o /tmp/fwtest/test.o
