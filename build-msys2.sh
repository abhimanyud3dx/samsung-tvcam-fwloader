#!/bin/bash
# Build firmwareloader.exe in an MSYS2 MINGW64 shell.
# Requires: pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-libusb
set -e
cd "$(dirname "$0")"
g++ -O2 -Wall -Wextra -std=c++17 \
    win_samsung_tvcam_fwload.cpp \
    -I/mingw64/include/libusb-1.0 \
    -o firmwareloader.exe \
    -lusb-1.0 -lcfgmgr32 \
    -static-libgcc -static-libstdc++
echo "built firmwareloader.exe"
echo "ship it with libusb-1.0.dll (from /mingw64/bin) and firmware\\*.bin|img"
