# Bounded new SCREEN snapshot after a lost READ

`gateway_serial_screen_snapshot_safe.py` is an opt-in HOST Gateway launcher.
The default validates local source hashes and prints a plan. It imports no
Gateway/serial module, starts no process, opens no device, and writes no runtime
evidence. Only explicit `--execute` starts the unchanged Gateway web CLI.

The existing serial cancellation guard (`873b5a…2cf6e`) and SCREEN480 guard
(`de9f9f…5cfc4`) remain unchanged and are reused with their original SDK SHA,
import-path, method-code and installed-wrapper identity guards. New source pins
also cover session state, identity fields, and the media metadata encoder.
There are no SDK, firmware, CMake or sdkconfig edits.

The pinned firmware's SCREEN READ is sequential: the supplied offset must equal
`capture.received`, and both cursor and rolling CRC advance before DATA is queued
(`esp_iris_snapshot_control.inc:73–101`, SHA
`e234e429296763e8e7817cc90b58695a77553b1948c91e59b090094d0ba36893`).
A consumed READ whose response is lost cannot be fetched again at that offset.
This launcher never retries a READ.

For each console `DeviceSession.screenshot()` invocation, it calls the original,
byte-unchanged SDK screenshot function once. A second entire invocation is allowed
only when all of these hold after the first function has unwound:

- The failure was a `TimeoutError` from a legal SCREEN READ in that invocation.
- The original `finally` made exactly one CLOSE request and received its actual
  correlated SCREEN/CLOSE response: same stream, flags17, nonzero request ID,
  empty payload. An attempted CLOSE or a suppressed CLOSE error is insufficient.
- The same session object, same info object, device/boot/session/firmware identity,
  max payload, info endpoint and link object/endpoint remain present. Identity
  comparisons at request boundaries latch any observed change.
- The session was initially ready and remains ready, open, and outside reopening;
  its link is open and not closing.

The second invocation starts a new OPEN and complete sequential READ/EOF/CRC32/
finally-CLOSE lifecycle. It uses a separate SDK bytearray and stream; first-attempt
bytes are never concatenated into the second. A reused stream ID or an unacknowledged
second CLOSE fails. There is no third invocation. The wrapper preserves the original
SDK timeout values and per-attempt600-second body deadline; a complete second
snapshot consequently has its own original deadline.

OPEN timeout, CLOSE without ACK, DeviceError, CRC/EOF/chunk-validation error,
cancellation, identity changes and nonconsole screenshots do not trigger recovery.
RPCs, product mutations and other channels are forwarded unchanged. The passive
request observer returns original frames unchanged; the original SDK remains the
response validator and assigns every new request ID. State is isolated by ContextVar,
session object and owning asyncio task.

Run only after the board owner explicitly authorizes a Gateway replacement, from
the repository root, with `IDF_PYTHON` set to the ESP-IDF Python interpreter:

```sh
"$IDF_PYTHON" tools/gateway_serial_screen_snapshot_safe.py \
  --execute --evidence-dir /ABSOLUTE/NEW/RUNTIME-EVIDENCE \
  -- web ORIGINAL_GATEWAY_ARGUMENTS
```

Each console screenshot creates `screenshot-NNNNNN/` in the explicit evidence
directory before its first wire request. Existing call directories are never
overwritten. `manifest.json` links each attempt and its result. The append-only
`screen-requests.jsonl` records OPEN/READ/CLOSE timing, request counter boundaries,
stream/offset/count/timeout, unchanged response flags/type/session/request metadata,
binary payload offsets and hashes, exceptions, identity observations and CLOSE ACK.
Counters bracketing a failed await are observations, not an assertion of its exact
request ID when other probes run concurrently.

`attempt-N.response-payloads.bin` preserves exact SCREEN response payloads, including
partial and validator-rejected responses. `attempt-N.unverified-prefix.bin` preserves
the contiguous DATA prefix separately; it is explicitly **not** a complete validated
image. Successful original SDK returns are additionally saved as
`attempt-N.sdk-validated-complete.bin` with their full SHA256. The first failure is
persisted before the second OPEN. No Base64, token, arbitrary exception message or
Gateway command line is printed. `SCREEN_NEW_SNAPSHOT` on stderr links the recovery
decision to the evidence directory. File-write failure prevents further recovery.
These files add local observation overhead; they are not physical UART captures.

The pinned HTTP image encoder int-casts description fields, so the returned image
description uses numeric markers that survive `X-ESP-Iris-Media`:

| Field | Meaning |
| --- | --- |
| `project_recovered_new_snapshot` | 1 means the returned bytes are the new second snapshot;0 means first-attempt success. |
| `project_snapshot_attempts` | 1 or2 original SDK screenshot invocations. |
| `project_snapshot_close_ack` | Actual returned attempt's observed CLOSE ACK; original first-attempt success retains the SDK's suppressed-CLOSE-error behavior. |
| `project_snapshot_evidence_id` | Call number within this launcher's explicit evidence directory. |

The manifest spells the recovered result `recovered-new-snapshot` and retains the
first timeout, partial bytes and CLOSE outcome. Caller/native review must treat a
recovered image as a new observation. It does not turn the first failed transfer
into a successful one, repair malformed console bytes, or establish the cause of
the intermittent504. Identity observations are software snapshots, not physical
pin measurements or proof that an unobserved reset could never occur between them.

Offline verification runs the actual pinned SDK screenshot and request functions
against a fake peer pinned to the firmware's sequential cursor/consume-before-send
contract. It demonstrates rejected same-offset recovery and successful CLOSE+new
OPEN returning exactly the complete **second** image, plus budget, ACK, validator,
cancellation, identity, nonconsole, forwarding, no-IO and guard negatives. The old
18 serial and15 SCREEN480 tests remain evidence for unchanged files; they need not
be rerun merely to validate this new wrapper.
