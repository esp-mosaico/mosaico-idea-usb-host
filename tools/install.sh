#!/usr/bin/env bash
# Install build/ on the board through mosaico.py only: enter Vibe Mode over
# Wi-Fi (USB Host owns the USB port as host), wait for Vibe Mode's USB link,
# system-update over it, then check the running firmware SHA over Wi-Fi.
#   tools/install.sh DEVICE_ID TCP_ENDPOINT     (build first: tools/build.sh)
#   tools/install.sh 4553...607e tcp:192.168.1.106:19772
# The host USB cable must be in the board's Type-C port: Vibe Mode is a USB device.
# Note: USB port discovery below uses macOS `ioreg`; on Linux/Windows pass the port explicitly to mosaico.py.
# A board that is not on Wi-Fi is entered by hand: AI key held at power-on.
# Boards move between hub ports, so the board is found by its USB serial
# (the last 12 hex digits of the Device ID), never by a fixed location.
set -uo pipefail
cd "$(dirname "$0")/.."
DEV=$1 TCP=$2 SER=${1: -12}
IDF_PY_ENV=$HOME/.espressif/python_env/idf6.2_py3.14_env/bin
if [ -d "$IDF_PY_ENV" ]; then DEFAULT_PY=$IDF_PY_ENV/python; else DEFAULT_PY=python3; fi
PY=${PY:-$DEFAULT_PY}
# system-update rebuilds the bundle with $IDF_PATH, which the shell may point at another ESP-IDF.
want_idf=7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe
if [ -n "${APP_IDF_PATH:-}" ]; then
    export IDF_PATH=$APP_IDF_PATH
elif [ -n "${IDF_PATH:-}" ] && [ "$(git -C "$IDF_PATH" rev-parse HEAD 2>/dev/null)" = "$want_idf" ]; then
    export IDF_PATH
else
    export IDF_PATH=$HOME/.espressif/esp-idf-pinned-7b9
fi
if [ -z "${ESP_MOSAICO_VIBE:-}" ]; then
    if [ -d ../../src/esp-mosaico-vibe ]; then
        ESP_MOSAICO_VIBE=$(cd ../../src/esp-mosaico-vibe && pwd)
    else
        echo "ESP_MOSAICO_VIBE is not set; point it at an esp-mosaico-vibe checkout." >&2
        exit 8
    fi
fi
export ESP_MOSAICO_VIBE
if [ -f "$ESP_MOSAICO_VIBE/submodule/esp-mosaico-utils/mosaico-tools/mosaico.py" ]; then
    M="$ESP_MOSAICO_VIBE/submodule/esp-mosaico-utils/mosaico-tools/mosaico.py"
else
    M="$ESP_MOSAICO_VIBE/mosaico.py"
fi
[ -f build/usb_host.elf ] || { echo "build/usb_host.elf missing; run tools/build.sh first" >&2; exit 2; }
VER=$(sed -n 's/^CONFIG_APP_PROJECT_VER="\(.*\)"/\1/p' sdkconfig.defaults)
WANT=$(shasum -a 256 build/usb_host.elf | cut -c1-64)
[ -n "$WANT" ] || { echo "failed to compute ELF SHA-256" >&2; exit 2; }
iris() { "$PY" "$M" --workspace "$ESP_MOSAICO_VIBE" iris "$@"; }
usb_find() { # "LOCATION PRODUCT" of the USB device with serial $SER, e.g. "1-1.2.2.2 ESP_Iris Mosaico Vibe Mode"
    ioreg -p IOUSB -l -a -w0 | "$PY" -c '
import plistlib, sys
want = sys.argv[1].lower()
def walk(n):
    loc = n.get("locationID")
    if loc and str(n.get("USB Serial Number", "")).lower() == want:
        ports = [str(loc >> s & 15) for s in range(20, -1, -4)]
        ports = ports[:ports.index("0")] if "0" in ports else ports
        print("%d-%s %s" % (loc >> 24, ".".join(ports), n.get("USB Product Name", "")))
        sys.exit()
    for c in n.get("IORegistryEntryChildren", []):
        walk(c)
walk(plistlib.loads(sys.stdin.buffer.read()))' "$SER"
}

echo "install $VER ($WANT) on $DEV"
# Core dumps only decode against the exact ELF that crashed; the last five are kept.
T=build-test/install
mkdir -p build-test/elf "$T" && cp build/usb_host.elf "build-test/elf/usb_host-$VER-${WANT:0:12}.elf"
ls -t build-test/elf/*.elf | tail -n +6 | xargs rm -f
vibe=0 LOC=
read -r LOC NAME <<< "$(usb_find)"
case "${NAME:-}" in
*Vibe*) vibe=1; echo "already in Vibe Mode on USB $LOC" ;; # entered on the board itself
*)
    # USB Host owns the USB port as host, so it is only reachable over Wi-Fi; a USB-device
    # firmware (e.g. Vibe Mode or USB-Iris apps) shows up on the host and accepts Iris over USB.
    via=$TCP
    [ -n "${NAME:-}" ] && via="usb:location=$LOC:1.0"
    echo "entering Vibe Mode over $via"
    iris test enter-recovery --project . --device-id "$DEV" --endpoint "$via" --timeout 60 > "$T/enter-vibe-$VER.log" 2>&1 &
    pid=$!
    for _ in $(seq 1 150); do
        sleep 2
        read -r LOC NAME <<< "$(usb_find)"
        case "${NAME:-}" in *Vibe*) vibe=1; break ;; esac
        if [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null; then
            wait "$pid" || echo "no answer over $via: hold the AI key while powering the board on (waiting up to 5 min)"
            pid=
        fi
    done
    [ -z "$pid" ] || wait "$pid"
    ;;
esac
[ $vibe = 1 ] || { echo "board $SER did not reach Vibe Mode on USB (is the host USB cable connected?)"; exit 3; }
# Right after the reboot the Gateway can still hold the old Wi-Fi connection
# and refuses the USB endpoint (selection_error, nothing written): retry while
# Vibe Mode is on USB.
for try in 1 2 3 4 5 6; do
    iris system-update --project . --device-id "$DEV" --endpoint "usb:location=$LOC:1.0" --timeout 1800 --json \
        > "$T/system-update-$VER.log" 2>&1
    rc=$?
    grep -q '"error": "selection_error"' "$T/system-update-$VER.log" || break
    read -r LOC NAME <<< "$(usb_find)"
    case "${NAME:-}" in *Vibe*) ;; *) break ;; esac
    echo "system-update attempt $try: Gateway still on the old connection, retrying"
    sleep 5
done
echo "system-update rc=$rc $(grep -o '"status": "[a-z_]*"' "$T/system-update-$VER.log" | tail -1)"
[ "$rc" -eq 0 ] || exit "$rc"
for _ in $(seq 1 20); do
    sleep 4
    iris device-status --endpoint "$TCP" --json > "$T/status-after-$VER.json" 2>/dev/null || continue
    got=$(grep -o '"firmware_sha256": "[0-9a-f]*"' "$T/status-after-$VER.json" | head -1 | grep -o '[0-9a-f]\{64\}')
    [ -n "$got" ] && break
done
if [ -n "${got:-}" ] && [ "$got" = "$WANT" ]; then echo "running $VER, SHA matches"; else echo "running SHA ${got:-unknown} != $WANT"; exit 4; fi
