#!/bin/sh
# Production callback contract tests; no hardware or managed-source mutations.
set -eu
cd "$(dirname "$0")/../../.."
OUT=build-test/uvc-bulk
mkdir -p "$OUT"
CC=${CC:-/opt/homebrew/opt/llvm/bin/clang}
[ -x "$CC" ] || CC=cc
FLAGS='-std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-variable -fsanitize=address,undefined'
if [ "$(uname -s)" = Darwin ]; then
    FLAGS="$FLAGS -isysroot $(xcrun --show-sdk-path)"
fi
STUBS=components/usbh/tests/stubs
"$CC" $FLAGS -Wno-c23-extensions -Wno-sign-compare -I"$STUBS" -Dbulk_transfer_callback=__real_bulk_transfer_callback \
    -c managed_components/espressif__usb_host_uvc/uvc_bulk.c -o "$OUT/baseline.o"
"$CC" $FLAGS -I"$STUBS" components/usbh/usbh_uvc_bulk.c components/usbh/tests/uvc_bulk_test.c \
    "$OUT/baseline.o" -o "$OUT/fixed"
"$OUT/fixed"
"$CC" $FLAGS -DBASELINE -I"$STUBS" components/usbh/usbh_uvc_bulk.c components/usbh/tests/uvc_bulk_test.c \
    "$OUT/baseline.o" -o "$OUT/baseline"
if "$OUT/baseline" > "$OUT/baseline.log" 2>&1; then
    echo 'FAIL: unmodified driver unexpectedly reconstructs merged UVC payloads' >&2
    exit 1
fi
if ! rg -q 'function (merged_frame|complete)' "$OUT/baseline.log"; then
    cat "$OUT/baseline.log" >&2
    echo 'FAIL: negative control failed outside frame reconstruction' >&2
    exit 1
fi
echo 'PASS negative control: unmodified usb_host_uvc 2.6.0 rejects byte-perfect reconstruction'
