# USB host contract checks

Run `python3 components/usbh/tests/msc_timeout_test.py` for the pinned MSC 1.3.0
bulk timeout policy. It generates the same checked source used by the device
build and compiles its actual bulk, control, callback and wait functions with
ASan/UBSan and virtual-time USB/semaphore spies. The stock 5-second code cancels
the observed 10342 ms durable-write completion; the generated 30-second bulk
policy accepts it, still cancels a stuck device at 30 seconds, and leaves control
and ready-state timeout values unchanged. No wall-clock waits, hardware access
or managed-source edits occur. Output is in `build-test/msc-timeout/`. Hardware
validation must additionally copy real files through slow NAND GC, stop playback
and remount the retained volume to check that BOT remains synchronized.

Run `python3 components/usbh/tests/msc_state_test.py` for the drive state after
a failed install. It compiles the actual `mount`, `unmount` and `usbh_msc_gone`
from `usbh_msc.c` with ASan/UBSan against MSC driver and lock spies. The MSC
driver reports no removal for a drive it never installed, so the error must
clear when the core reports the device gone, also when it leaves while the
install still runs. Another address, the next mount and a mounted drive (whose
removal the driver reports) stay unaffected. Ignoring the removal, ignoring a
removal during the install, ignoring the address, or changing the state while
`mount` still runs each fail a journey. Output is in `build-test/msc-state/`.

Run `python3 components/usbh/tests/vendor_teardown_test.py` for MIDI and Xbox
pad teardown. It compiles the actual `usbh_midi.c`, `usbh_xinput.c`, `on_gone`
and `reap_closing` with ASan/UBSan against a model of the USB host library: a
transfer is in flight until its callback returns, an interface with a transfer
in flight cannot be released, and a device with a claimed interface cannot be
closed. A device that left stays open, with its driver slots, until every
transfer is back and every interface released; then it closes once. A transfer
that never returns keeps the device open instead of leaking its handle, which
would also keep its port from recovering. Freeing a transfer in flight,
ignoring a refused release, or freeing the table slot after a refused close
each fail a journey. Output is in `build-test/vendor-teardown/`.

Run `components/usbh/tests/uvc_bulk_test.sh` from the project. It compiles the
production `usbh_uvc_bulk.c` adaptation and the pinned usb_host_uvc 2.6.0 bulk
callback against small transfer/frame spies with ASan and UBSan. No board, USB
port, or managed source is modified. Output is in `build-test/uvc-bulk/`.

The reconstruction checks compare every image byte, covering multiple 2048-byte
UVC payloads merged into a 10 KiB URB, payloads split across 512-byte through
10 KiB URBs, data in EOF payloads, an entire image in one payload, full final
payloads, FID changes, header-only EOF, ZLP termination, error/overflow recovery,
and late completion while stopped. The unmodified callback must fail the same
merged-frame journey as a negative control.

`usbh_uvc_bulk.c` keeps the negotiated `dwMaxPayloadTransferSize` from PROBE and
tracks payload progress independently of host URB size. The 2.6.0 callback treats
only short packets as payload boundaries and discards data attached to EOF;
either behavior corrupts standards-compliant TinyUSB bulk streams. The linker
adaptation uses that pinned driver's private stream ABI and USB Host's existing
one-open-stream policy; review it when changing the dependency pin.

These are transport reconstruction checks. Hardware validation still needs
actual camera and Sign preview, photo save and gallery reopen, stream switching,
and disconnect/reconnect. RPC service `0x1001`, method 6 supports read-only
`camera_probe` frame/decode/write counters and `inputs` actual USB event counters.
Synthetic input submitted through RPC method 2 does not affect `inputs` counts.

Run `python3 components/usbh/tests/uvc_lifecycle_test.py` for ownership checks.
It compiles the exact production close/start/frame-return and mailbox function
bodies with deterministic scheduling and driver spies. The journeys retain a
loan across disconnect, fail its first return, reject a new open after close
failure, return it to the old owner, retry closure, ignore a stale epoch, preserve
the selected stream during list compaction, and interleave stop with a callback
before its mailbox critical section. ASan/UBSan are enabled. Restoring either
the old mailbox gate ordering or ignored close error must fail the same tests.
No wall-clock sleeps or physical device writes are needed.

The lifecycle journeys also deliver root-bus suspend/resume to the production
callback and owner worker. They preserve the same camera handle, callback,
negotiated format and retained frame owner, gate frames during suspension, and
reject duplicate/stale resumes and resumes after a caller stop. Restoration
runs on the existing owner task with three bounded attempts. Restoring the old
callback that ignored both PM events fails the same journey.

Run `python3 tools/test_uac_cleanup.py` and `python3 tools/test_uac_hs.py` for the
UAC 1.5.0 adaptations. They compile the actual dependency's cleanup, stream-start
and transmit functions with deterministic spies and ASan/UBSan. Negative controls
retain the original NULL/use-after-free cleanup, 1 ms High-Speed packet sizing,
1000 Hz pacing and ignored High-Speed interval. The build generates a local copy
with strict patch guards; managed component sources remain unchanged.

The cleanup runner also compiles the actual reusable UAC wrapper's PM, PCM and
stop functions. It checks deferred rearming of both cancelled isochronous
queues with the same selected format, temporary timeout behavior during a bus
pause, and idle/stop/unplug/session guards. Both an ignored bus event and an
omitted worker rearm fail the corresponding journey. No new task or driver
source modification is used: the existing UAC owner invokes the public
interface suspend/resume APIs after the root bus has resumed.

High-Speed UAC packets follow the endpoint service interval (48 kHz stereo
16-bit at 125 microseconds is 24 bytes). This fixes stream startup and nominal
transmit pacing; asynchronous speaker feedback is not consumed by this pinned
host driver. Physical long-duration playback must still check device FIFO drift,
drop counters and audible discontinuities.
