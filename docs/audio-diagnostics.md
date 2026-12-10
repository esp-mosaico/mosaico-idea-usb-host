# Audio Diagnostics

Read this only when diagnosing audio samples, tuner capture, or recordings.

## Physical USB Lifecycle

The existing service `0x1001`, method 6 accepts `usb_bus`, `usb_suspend`,
`usb_resume`, and `usb_power 0|1`. These call the native USB Host Library on
the root port. An accepted command reports `pending=true`; poll `usb_bus`
for `suspended` and device count before the next action. Power-off disconnects
the devices; power-on permits reset and enumeration again. Use these commands
only when the connected devices are owned by the hardware test.

## One-Shot YIN Evidence

The existing service `0x1001`, method 6 accepts these short diagnostic commands:

- `yin_arm`: arm the next real `tune_detect()` invocation. It does not start audio
  or the tuner. A concurrent capture/read returns `busy`.
- `yin_info`: return state and sequence. In `ready`, metadata includes the exact
  sample rate, YIN/FFT window parameters, detection timestamps and `accepted`.
- `yin_read SEQ OFFSET BYTES`: read the frozen window. Offsets/counts are bytes,
  multiples of 4; count is 1..480 and must fit the 5696-byte window. Every read
  must supply the sequence returned by the current capture. Old sequences are rejected.

The audio task freezes 1424 IEEE 754 `float32` samples at the next detector entry,
then publishes metadata after that same detection finishes. The window is the
exact `tune_buf[624:2048]` used by YIN; its last 1024 samples also support a
coherent FFT comparison. The CMND threshold remains 0.12. No capture happens
until explicitly armed, and no data is copied in an ISR.

`yin_info` reports `previous` and `result` arrays with fields ordered as
`hz10, cents, note, octave, heard_us`; `accepted=false` distinguishes a rejected
window from a previously held pitch. `capture_us`, `detect_us` and `done_us`
record acquisition, the actual detector clock and completion. To replay exactly,
restore `previous`, place the frozen `float32` bytes at `base` in a 2048-sample
buffer, and call the unchanged detector with its recorded `detect_us` clock.
Do not assume that FFT's strongest partial is the waveform fundamental.

A successful read is binary and at most 512 bytes, including a 32-byte header.
The first 4 bytes are `YIN1`, followed by seven little-endian `uint32` values:
sequence, sample rate, sample count, byte offset, payload bytes, total window
bytes, format code (`1` = IEEE 754 `f32le`). The remaining bytes are the exact
frozen `float32` payload. The existing raw RPC Gateway response already encodes
binary payloads as Base64; no independent data link or filesystem download is
required. Treat non-`YIN1` responses as JSON status/errors.

A snapshot is immutable while ready. A new successful arm replaces it with a new
sequence. Device boot identity must also be recorded, since sequences restart
at boot. `yin_info` and short reads temporarily reserve the snapshot, so an arm
cannot replace data partway through a read.

Offline checks:

```sh
python3 tools/tests/test_yin_capture.py
python3 tools/tests/test_audio_capture_tuner.py
```

The tests compile actual production detector/diagnostic functions and exercise
concurrent capture/read/arm, stale sequences, payload bounds, immutable `float32`
bytes and negative controls. No hardware is accessed by these checks.

## Read-Only Recording Evidence

The same test RPC 6 also accepts `wav_info R0009.wav` and
`wav_read R0009.wav OFFSET BYTES`. Only ASCII letters, digits, underscore and
hyphen are allowed before the literal `.wav` extension; paths and other media
folders are rejected. The engine must have stopped recording/playback and all
pending IO/close operations. Busy operations return a JSON error; retry after
stopping the engine. There is no file write, delete or separate data-link path.

`wav_info` reports actual file/data bytes, data offset, sample rate and channels,
including the project's streaming-WAV headers. A read returns exact file bytes,
including the original WAV header. Requests must fit the measured file, contain
1..480 bytes and fit the existing response capacity. A short storage read returns
an error rather than padding or declaring a successful chunk.

Each successful reply is at most 512 bytes: `WAV1`, followed by seven little-endian
`uint32` values: total file bytes, byte offset, payload bytes, sample rate, channels,
bits per sample, protocol version (`1`). The remaining bytes are the original
file data. Validate offsets and lengths, reconstruct the file in memory, retain
the completed file, and compare `wav_info` before/after all chunks.
Record the boot/firmware identity as with YIN evidence. A 440 Hz result from the
existing `probe` means the strongest component in 60–1200 Hz; it does not establish
the strongest full-band component or that the recording is a pure 440 Hz tone.

For WAV, Ogg Opus and MP3, use `audio_info NAME` and
`audio_read NAME OFFSET BYTES`. These return original file bytes with the
`AUD1` envelope documented in `components/app_audio/include/app_audio.h`. Bounded
import uses method 7 and the same I/O owner; see the
[audio file API and import example](../components/app_audio_codec/README.md).

## Actual Completed Host OUT PCM

`txpcm_arm`, `txpcm_info`, and `txpcm_read SEQ OFFSET BYTES` use the same
service `0x1001` / method 6. Arm while the real USB source is running; this does not
start audio. The next tracked OUT transfers bind a speaker stream epoch and
48 kHz PCM16 stereo format. The snapshot contains 4096 original left samples
(8192 B, about 85.33 ms), copied in the actual completion callback before refill.
Samples are not copied from a producer buffer or fabricated across a failed
packet. Any unsupported format, failed/short/skipped transfer, out-of-order
completion or stream change freezes invalid evidence with a reason.

A completion may happen before its submit call returns. Final publication waits
for the tracked submit results, including their failure paths. A ready snapshot
remains immutable after the source stops. New arms are refused during capture
or reads. The default unarmed path only checks capture state; the normal transfer
payload, buffer lifetime and submit order are unchanged.

Info reports sequence/epoch, format, completed sample count, endpoint, ticket
range, callback/publication times and validity. For schema `txpcm/1`, `errors`
orders counts as submit, transfer, skipped packet, packet error, short packet,
zero packet, ordering error, sidecar overflow. Invalid snapshots retain whatever
preceding samples were completed; they must not be reported as a valid full run.
The timestamps describe callback handling, not an electrical bus capture.

Reads are even-aligned and 1..480 B, bounded by the reported completed bytes. The
32 B `TXP1` header is followed by exact `s16le` payload. Its seven little-endian
`uint32` values are sequence, epoch, rate, completed sample count, byte offset,
payload bytes and format code 1 (signed 16-bit first channel). Every read requires
the current sequence. Save the raw headers, payload SHA and immutable info before
and after reading, plus external boot/ELF identity. Stop the source after ready
and before exporting data. This evidence shows HCD-API completed OUT memory;
it does not prove the electrical wire or actual DAC output.

Offline native gate: `python3 tools/test_txpcm.py`. It executes the actual
patched submission/completion/suspend functions and private capture module,
including callbacks before submit returns and concurrent producers/readers.

## Sine Synth Interpolation

The synth's Sine oscillator uses linear interpolation with 16 fractional phase
bits, explicit `uint8` index wrap, and a bounded signed 32-bit product. Phase
increment, ADSR envelope, gain and other waveforms are independent; the separate
tone/fade path retains its own lookup.

The native gate executes actual production functions, checks 1025 table boundary
points plus other-waveform/phase/gain invariants under sanitizers, and measures
full-band source output. It derives the legacy floor lookup from the current
oscillator as a failing control and spur baseline. Run
`python3 tools/tests/test_sine_interpolation.py` with NumPy available for the
offline spectral comparison.
