# UART Control

The console uses UART0 at 115200 baud, TX GPIO59 / RX GPIO58. ESP-Iris reuses
that console; USB-C remains the product USB Host port. Only one process may
read UART at a time. Confirm the currently authorized serial port and device
identity before use (for example `/dev/cu.usbserial-*` on macOS or `/dev/ttyUSB*`
on Linux).

Use one Gateway entry from this project. `ESP_IRIS_PYTHON` must point to the
provisioned ESP-Iris Python runtime:

```sh
session_dir=$(mktemp -d "${TMPDIR:-/tmp}/usb-host-control.XXXXXX")
"$ESP_IRIS_PYTHON" tools/gateway_serial_screen_snapshot_safe.py \
  --execute --evidence-dir "$session_dir/screens" -- web \
  --uart <SERIAL_PORT> --uart-baudrate 115200 \
  --no-discover-usb --no-discover-mdns \
  --listen 127.0.0.1 --port 63480 \
  --instance-id usb-host-uart --state-dir build-test/usb-host-uart
```

Without `--execute`, the entry checks local pins and prints a plan. It neither
connects to a board nor starts a Gateway. While connected, obtain logs through
the Gateway history. Stop only this owned Gateway before UART flashing.

The two imported helper modules are required implementation dependencies:

- Keep the serial write lock until a cancelled native write actually finishes.
- Bound console `SCREEN` responses to 480 bytes.
- After a `READ` timeout, allow at most one complete new snapshot only after an
  acknowledged `CLOSE` and unchanged ready identity. Never retry an old sequential
  `READ` offset, combine partial images, or retry a product mutation.

Use screenshot quality 45. Retain any failed transfer and treat a recovered
snapshot as a new observation. These guards do not prove the origin of serial
corruption. See [snapshot protocol details](../tools/gateway_serial_screen_snapshot_safe.md)
only when diagnosing this control path.

For a new transport build, check its actual UART/TCP configuration. The pinned
SDK may still include unused TinyUSB dependencies through its early CMake
expansion; that alone does not mean the image enabled USB control. The shared
framework and retained Recovery image remain read-only.
