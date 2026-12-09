# DualShock 4 v2: report flood, lost axes, no reconnect (2026-12-09)

A DS4 **v2** (`054c:09cc`) on webOS CE 3.2.0 hit three bugs the v1 (`054c:05c4`)
never did. None came from the CE image: the shim binary, `libPmBtBsaif.so` and
`PmBtStack` were byte-identical to what had worked. All three come from the
v2 itself, and all three are fixed in the shim.

## 1. Stick and d-pad dead, buttons fine (`sdp_unwrap`, shim.c)

On a fresh pair the stack handed over the raw SDP `HIDDescriptorList` attribute
(`36 01c2 36 01bf 08 22 26 01ba …`) instead of the report descriptor inside it.
Parsed as HID, `0xba` reads as a 2-byte local item and swallows `05 01` (Usage
Page: Generic Desktop), so X/Y/Z/Rz and the hat lose their usages. Rx/Ry and the
buttons set their own page and survive, the result still classifies as a
gamepad, and the ladder accepted it: `fields=16`, node `ABS=18`.

Fix: strip a well-formed SDP wrapper before parsing (and when loading the
cache). A bare descriptor never starts with `0x35`–`0x37`, so clean input is
untouched. Now `fields=21`, `ABS=3003f`.

## 2. PmBtStack crashes; input lags and sticks (`ds4.c`)

The v2 streams report `0x01` at ~260/s (the v1: ~90/s). PmBtStack serialises
every report to PmBtEngine; at that rate it ran at **76% CPU**, its ~500 KB
pool filled with the backlog, and it aborted with
`PANIC: pm mem alloc limit (tech 0, reason 1)` after 18 s – 3 min. Until then
the backlog showed up in games as a sluggish d-pad and late releases.

Fix: when a DS4 is measured above 150 reports/s, the shim sends output report
`0x11` with `byte1 = 0xC0 | 10` (10 ms poll interval, as Linux hid-sony and
DS4Windows do), CRC32 seeded with `0xA2`, via `CsrBtHidhDataReq_struct` +
`CsrPutMessage(CSR_BT_HIDH_IFACEQUEUE, 0x11f, …)` — the same path Palm's own
`PmBtBsaifHidhSendReport` uses, data byte 0 being the HIDP header slot. The
command also sets the lightbar dim blue, which confirms it landed. The pad
switches to full report `0x11` (same fields, two bytes further in), which the
DS4 dual profile decodes. Up to 3 tries; a pad that never floods is never sent
anything.

Measured: 117 reports/s, PmBtStack ~6% CPU, RSS flat, no crash.

## 3. Pad never reconnects; must re-pair (`hidj.c`)

PmBtEngine reads `/var/hid.j` back at every Bluetooth start with
`fgets(buf, 1024, f)` (`PmBtHidhIpcGetDevicInfo`, `…GetNumberOfDevices`). The
v2's 453-byte descriptor makes a 1033-byte record line; it is cut,
`PmBtJsonCreate` fails (`[HIDH]: Faild to open json`), and the stack forgets the
pad.

Fix: the shim interposes `fopen("/var/hid.j", "r")`. If any line would not fit,
the engine gets a private copy with each over-long record's descriptor emptied
(`"length":0,"descriptor":""`); the file on disk is unchanged. The stored
descriptor is not needed — its read-back is lossy anyway, and the shim rebuilds
it from `/var/btshim.d/<bdaddr>.rdesc` (`descriptor source: shim-cache`).
Verified: PS button reconnects without re-pairing.
