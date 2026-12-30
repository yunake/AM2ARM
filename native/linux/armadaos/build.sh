#!/bin/sh
# Builds libAM2RThor.so; run on ARM64 Linux with the packages in README.md.
set -eu
cd "$(dirname "$0")"
xml=$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
wayland-scanner client-header "$xml" xdg-shell-client-protocol.h
wayland-scanner private-code "$xml" xdg-shell-protocol.c
gcc -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -I. am2r-lower.c xdg-shell-protocol.c \
  -Wl,--no-undefined -lwayland-client -lm -ldl -lpthread -o libAM2RThor.so
strip --strip-unneeded libAM2RThor.so
