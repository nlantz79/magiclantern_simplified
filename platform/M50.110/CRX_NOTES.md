# M50 (fw 1.1.0): Canon CR3 lossless raw encoder ("algsmgr") - address map and probe

Addresses and function names only. No ROM contents are included in this repository.
All addresses are Thumb code in the main firmware (ROM at 0xE0000000), found by structure and by the
debug-string names compiled into Canon's code, compared with the EOS R port
(rizmarino/magiclantern-eosr, src/crxtest_r.c, ROM 1.8.0).

## Public API (AlgsMgr.c) - confirmed by disassembly of the M50 ROM

| M50 | name | prototype (as used by the R port, checked against the M50 code) |
|---|---|---|
| E07956A8 | ALGSMGR_Initialize | called twice at boot (E0041198 / E004196E); allocates the 0x3A0-byte manager object, stores it at RAM 0x5A20 |
| E0795850 | ALGSMGR_StartEncode | (desc, n==1, cb, ctx): copies n*32 bytes of descriptor, posts an event to the algsmgr task; returns odd on error |
| E0795CA8 | ALGSMGR_GetRingList | (handle, &n, &addrs, &sizes): handle[0x18], [0x1C], [0x20]; refuses if handle[0] != mgr[0] ("algsGetRingList Signature") |
| E0795CF0 | ALGSMGR_GetMainHeader | (handle, &addr, &size): handle[8], [0xC]; same signature check |
| E0795D2E | ALGSMGR_FreeEncBuffer | (handle, 0, 0): Canon always passes 0, 0 (16 callers, e.g. E0560F12) |
| E0795D9E | ALGSMGR_FreeAllEncBuffer | () one caller E0567E7A; not used by the probe |
| E07957D8 | ALGSMGR_Terminate | |
| E079581C | ALGSMGR_RegisterSpaceNotifyCallBack | |
| E0795DE8 / E0795E54 / E0795EF0 | ALGSMGR_EndEncode / EndEncodeInterrupt / SubEncBuffer | internal events |
| E0795B56 / E0795C02 | ALGSMGR_StartDecode / ...ForInner | |

Canon's own caller of StartEncode (stills): E083E60C (-> E083E668) and E083E6B0 (-> E083E70A). It builds the
descriptor on the stack: {type, width, height, d3, d4, bits=14, address, line width}. Types used: 0, 4, 6, 8.
Type 0 maps to encoder id 0 (E024DB5E), the lossless CR3 profile the R port uses.

## Internals used by the probe (algsmgr task side, AlgsMgrState.c / AlgsMgrExec.c)

* E024BBA4 algsmgrStartEncode (task side), E024DC3E algsmgrEncInit, E024DB5E type -> encoder id/tiles
* E024DC3E reads/sets "encoder id N already configured" at mgr + 0x108 + 4*N (id 0 -> mgr+0x108). The first encode
  after boot fixes size and bit depth until that word is cleared. (R port: mgr+0x124; the M50 layout is 0x1C smaller.)
* E02AACD0 CRawEnc.c encoder init: asserts width/height >= 44, bits >= 8, tile < 4.
* tiles = 1 + (width >> 12); the task asserts 0 < tiles < 3. This probe only accepts width <= 4095 (1 tile).
* Completion callback (task side, E024C180 / E024C2B2): cb(ctx, handle, size-or-error). The probe accepts either a
  handle or an array holding one (it checks the manager signature word), and treats values < 0x1000 as errors.
* mgr fields logged by the probe: +4 queue, +0xC, +0x14 log id, +0xA8 flags, +0xEC/+0xF0 (R port: counters), +0x108.. init flags,
  +0x394/+0x398 ("EncBufNum"). Only +0xA8, +0x108 and the handle layout were verified; the counters are logged, never gated on.

## Not part of the CR3 path
ENCDRWRAP_* (E02E793E..E02F2042, E0A9247C..) is the H.264 movie encoder wrapper. HPCopy (E02E0600.., E08FA684 strings) is
Canon's memory-copy engine; the R port uses it to move compressed chunks, it is not needed for this probe.
The "outside callers" E01E37A0..E01E46CE are PhySwDrv (button driver), unrelated; E07956FC..E0795812 are the bodies of
ALGSMGR_Initialize / Terminate.

## Probe (platform/M50.110/raw_probe.c, Debug > M50 RAW probe)
* "CRX candidates (read-only)": checks name strings + prologues at the addresses above and the manager object. Calls nothing.
* "CRX probe: allow encoder": safety switch, not saved, OFF after every boot.
* "CRX encode ONE frame (exp.)": LiveView, redirect on, Canon parked on buffer 1, buffer 0 frozen (3 checksums), one
  StartEncode (type 0, 14-bit, our frozen buffer only), 8 s timeout, GetMainHeader/GetRingList, saves
  ML/LOGS/CRXENC.BIN + CRXRAW.BIN, FreeEncBuffer, clears the init flag so Canon's next encode re-initialises.
  Log: ML/LOGS/CRXPRB.LOG (also RAWPRB.LOG for the redirect lines).
* Check on the PC: `python3 tools/m50/crx_probe_check.py CRXENC.BIN CRXRAW.BIN [--crxdec ./crxdec]`.
  crxdec comes from the R port (tools/eosr/lossless/crxdec.cpp, needs LibRaw 0.22.1 and a C++ compiler); the R port's
  crx2mlv.py turns whole lossless MLV clips into normal MLV for MLV App once the M50 recorder writes them.
