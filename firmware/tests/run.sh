#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Run from any directory. Optional arguments are the compiler (c++ or zig)
# and a reusable directory for Zig's caches.
set -eu
tests=$(cd "$(dirname "$0")" && pwd -P)
compiler=${1:-c++}
work=$(mktemp -d)
trap 'rm -r -- "$work"' EXIT
mkdir -p "$work/include/driver" "$work/include/usb" "$work/usb0/lightstick"

# The host harness provides just the interfaces used by recorder.cpp.
for header in Arduino.h ArduinoJson.h driver/gpio.h esp_err.h esp_heap_caps.h \
  esp_intr_alloc.h esp_system.h esp_timer.h ff.h usb/msc_host.h \
  usb/msc_host_vfs.h usb/usb_host.h
do
  : > "$work/include/$header"
done

case "$compiler" in
  zig|*/zig)
    cache=${2:-$work}
    "$compiler" build-exe -lc++ -lc -O ReleaseFast \
      --global-cache-dir "$cache/globcache" --cache-dir "$cache/zigcache" \
      -I "$work/include" -femit-bin="$work/test" \
      -cflags -std=gnu++17 -fexceptions -Wall -Wextra -- "$tests/recorder_test.cpp"
    ;;
  *)
    "$compiler" -std=gnu++17 -Wall -Wextra -I "$work/include" \
      "$tests/recorder_test.cpp" -o "$work/test"
    ;;
esac
cd "$work"
./test
