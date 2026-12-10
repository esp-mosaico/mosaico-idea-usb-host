#!/bin/sh
# Build the host preview library (the device UI core + fake platform) with the
# system C compiler. Output: build-host/libapp_preview.{dylib,so}
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
UI="$ROOT/components/app_ui"
OUT=${APP_HOST_OUT:-"$ROOT/build-host"}
mkdir -p "$OUT"
case "$(uname -s)" in
Darwin) LIB="$OUT/libapp_preview.dylib" ;;
*) LIB="$OUT/libapp_preview.so" ;;
esac
${CC:-cc} -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -g -shared -fPIC -Wall -Wextra -Werror -Wno-unused-parameter \
    ${APP_HOST_CFLAGS:-} \
    -I"$UI/include" -I"$UI/generated" -I"$UI/src" \
    -I"$ROOT/components/app_types/include" \
    "$UI"/src/*.c "$UI"/generated/*.c "$UI/host/preview_lib.c" \
    -lm -o "$LIB"
echo "$LIB"
