#!/bin/bash
# Device build of USB Host and its System Update bundle.
#   tools/build.sh [build dir] [extra idf.py args...]
# ESP-IDF must be the framework's pinned checkout (7b9cc1ac...). ESP_MOSAICO_VIBE
# defaults to the workspace checkout, which is only read.
set -o pipefail
cd "$(dirname "$0")/.."
B=${1:-build}
[ $# -gt 0 ] && shift
want=7b9cc1ac79f865983f59bb8ff3ff43eb74ff1dbe
if [ -n "${APP_IDF_PATH:-}" ]; then
    export IDF_PATH=$APP_IDF_PATH
elif [ -n "${IDF_PATH:-}" ] && [ "$(git -C "$IDF_PATH" rev-parse HEAD 2>/dev/null)" = "$want" ]; then
    export IDF_PATH
else
    export IDF_PATH=$HOME/.espressif/esp-idf-pinned-7b9
fi
have=$(git -C "$IDF_PATH" rev-parse HEAD 2>/dev/null)
[ "$have" = "$want" ] || {
    echo "ESP-IDF at $IDF_PATH is ${have:-not a git checkout}, need $want. To get it:"
    echo "  git clone https://github.com/espressif/esp-idf \"$IDF_PATH\""
    echo "  git -C \"$IDF_PATH\" checkout $want"
    echo "  git -C \"$IDF_PATH\" submodule update --init --recursive && \"$IDF_PATH/install.sh\""
    echo "or point APP_IDF_PATH at such a checkout."
    exit 8
}
# export.sh activates the IDF Python itself; this only prefers the pinned environment when present.
IDF_PY_ENV=$HOME/.espressif/python_env/idf6.2_py3.14_env/bin
if [ -d "$IDF_PY_ENV" ]; then export PATH=$IDF_PY_ENV:$PATH; fi
if [ -z "${ESP_MOSAICO_VIBE:-}" ]; then
    if [ -d ../../src/esp-mosaico-vibe ]; then
        ESP_MOSAICO_VIBE=$(cd ../../src/esp-mosaico-vibe && pwd)
    else
        echo "ESP_MOSAICO_VIBE is not set and ../../src/esp-mosaico-vibe does not exist."
        echo "Point ESP_MOSAICO_VIBE at an esp-mosaico-vibe checkout (with submodules)."
        exit 8
    fi
fi
export ESP_MOSAICO_VIBE
source "$IDF_PATH/export.sh" > /dev/null 2>&1
command -v idf.py > /dev/null || { echo "no idf.py (export.sh failed)"; exit 9; }
mkdir -p "$B"
LOG=$B/build.log
# Retained configurations must follow the version and USB FIFO choice too.
python3 - "$B/sdkconfig" sdkconfig.defaults <<'PY' || exit $?
from pathlib import Path
import re, sys
config, defaults = map(Path, sys.argv[1:])
if config.exists():
    values = dict(re.findall(r'^(CONFIG_[A-Za-z0-9_]+)=(.*)$', defaults.read_text(), re.M))
    keys = ('CONFIG_APP_PROJECT_VER', 'CONFIG_USB_HOST_HW_BUFFER_BIAS_BALANCED',
            'CONFIG_USB_HOST_HW_BUFFER_BIAS_IN', 'CONFIG_USB_HOST_HW_BUFFER_BIAS_PERIODIC_OUT')
    seen, lines = set(), []
    for line in config.read_text().splitlines():
        match = re.match(r'^(?:# )?(CONFIG_[A-Za-z0-9_]+)(?:=| is not set)', line)
        if match and match[1] in keys:
            key = match[1]; seen.add(key)
            line = f'{key}={values[key]}' if key in values else f'# {key} is not set'
        lines.append(line)
    lines.extend(f'{key}={values[key]}' if key in values else f'# {key} is not set'
                 for key in keys if key not in seen)
    config.write_text('\n'.join(lines) + '\n')
PY
IDF_EXTRA=()
[ -n "${APP_IRIS_PYTHON:-}" ] && IDF_EXTRA+=("-DESP_IRIS_PYTHON=$APP_IRIS_PYTHON")
idf.py -B "$B" "${IDF_EXTRA[@]}" "$@" build > "$LOG" 2>&1
rc=$?
echo "build($B)=$rc"
grep -E "error:|warning:|FAILED|CMake Error" "$LOG" | head -30
[ $rc = 0 ] || exit $rc
# The System Update bundle needs the ESP-Iris host runtime, which
# `mosaico.py iris system-update --project .` provisions and builds itself.
ARTIFACTS=("$B/usb_host.bin")
if [ -n "${APP_IRIS_PYTHON:-}" ]; then
    idf.py -B "$B" "-DESP_IRIS_PYTHON=$APP_IRIS_PYTHON" "$@" system-update-bundle >> "$LOG" 2>&1 || { tail -30 "$LOG"; exit 1; }
    echo "bundle($B)=0"
    ARTIFACTS+=("$B"/*.irisfw)
fi
shasum -a 256 "$B/usb_host.elf" | awk '{print "ELF sha256", $1}'
ls -l "${ARTIFACTS[@]}" 2>/dev/null | awk '{print $5, $9}'
exit 0
