# S31 Descriptor-DMA ISO CTD

The pinned S31 register contract selects ISO CTD from the current frame or
microframe; the application initializes CTD to zero. The project links an owned
`usb_dwc_hal_chan_activate` wrapper that passes a zero hardware start index for
S31 ISO transfers. The original HAL performs PING, descriptor-count and
channel-enable writes in its original order.

The HCD's 64-entry descriptor ring, software start/next indices, active/inactive
slots, data, queue and completion parser are unchanged. Control-stage nonzero
indices, bulk, interrupt and other targets pass through unchanged. Shared IDF
and managed components stay read-only; configuration checks their exact hashes
and the S31 channel ABI.

CTD policy is fixed in production. The former private A/B mode, commands,
counters and audio quiet guard have been removed. The supported YIN, WAV and TX
capture diagnostics retain their existing RPC interfaces.

```sh
python3 tools/tests/test_hcd_ctd.py
```

The native check compiles the complete owned wrapper against a recording-only
HAL for S31 and other targets. It verifies argument forwarding, preservation of
channel and descriptor state, and non-ISO behavior. Negative controls reject
restoring nonzero S31 ISO CTD or zeroing other transfer types. Temporary test
files are removed after each run. This does not establish physical USB
transmission or resolve any observed audio-loss cause; hardware regression
should exercise UAC streaming and a composite device with non-ISO endpoints.
