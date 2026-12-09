#!/bin/sh
# Compile the production source unchanged, with a small POSIX VitaSDK shim.
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for header in sys/syslimits.h psp2/types.h psp2/kernel/threadmgr.h psp2/io/fcntl.h \
    psp2/io/dirent.h psp2/io/stat.h psp2/net/net.h psp2/net/netctl.h psp2/rtc.h; do
    mkdir -p "$tmp/$(dirname "$header")"
    touch "$tmp/$header"
done
${CC:-cc} -I"$tmp" -std=gnu17 -g -O1 -Wall -Wextra -Werror -Wno-unused-parameter \
    -Wno-format-truncation -pthread ${CFLAGS:-} transfer_test.c -o "$tmp/test"
cd "$tmp"
./test
