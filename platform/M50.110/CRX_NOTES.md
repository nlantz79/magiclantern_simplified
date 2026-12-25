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

## v22: why the first camera test timed out, and the fix (from the M50 ROM; addresses only)

Camera result (v21, LiveView movie mode): StartEncode returned 0, init flag 0 -> 1, no callback in 8 s,
counters 0/0, EncBufNum (mgr+0x394/+0x398) 0/0 before and after.

* algsmgr's task (E024BBA4) needs encoder output memory. When mgr+0xEC + mgr+0xF0 (buffers held) is 0 it posts a
  request (E0571970, message 0x47, two callbacks) to Canon's shoot-resource manager (RscMgr.c) and sleeps on the
  semaphore at mgr+0x1C.
* The answer arrives in _algsmgrAllocateResourceCompleteCBR (E024B756): cb(mgr, table), table = 0x248 bytes:
  lower[36] +0x00, upper[36] +0x90, size[36] +0x120, flags[36] +0x1B0, count +0x240, count +0x244. It is copied to mgr+0x154
  (so count = mgr+0x394/0x398) and the semaphore is given. Each entry is two RAM regions of the same size, as uncached
  aliases (Canon's own state-0 entry: ~42.7 MB each, fixed shoot-memory areas).
* Canon's handler (E051F08E) builds the table from the camera's shoot-resource state (RscMgr +0x150). With count 0
  (LiveView movie mode) algsmgr adds no buffers and the encode stays queued: that is the timeout.
* _algsmgrRequestEncBufferFreeCBR is E024B790 (leads to SubEncBuffer E0795EF0).
* Fix in the probe: hook the first 8 bytes of E024B756 (push {r4-r6,lr}; movs r4,r0; mov r5,r1; bne), and if the
  table arrives with count 0, put two 4 MB fio_malloc regions into it (count 1). Same patch method as the hardware pack
  hook. Descriptor 'line' stays in PIXELS (EOS R port passes the width, logs "line N px", decodes bit-exact; Canon's own
  M50 caller fills desc[7] from its capture config). The regions are never freed after algsmgr has seen them: restart the camera.
* Log lines to read: "resource CBR: called N times, table count seen C ..." (C == 0 confirms the diagnosis),
  "output region lower/upper: data up to ~X KB" and ML/LOGS/CRXLO.BIN / CRXHI.BIN (what the encoder wrote, whatever
  the ring list says). "Check candidates" now also dumps mgr+0x150, the semaphore pointer and the table entries Canon
  itself delivered (take a RAW still in photo mode first to see Canon's real values).

## Status 2026-12-06 (Halifax)

### Boot fix (confirmed on the camera)
- Cause of the green-LED no-boot of 5601aa78f/5_CRX: the ML reservation (`_bss_end - 0xdc870`) left Canon's user_mem
  (0x114920) below MINIMUM_USER_MEM_LEFT (0x80010) -> `while(1)` in boot-d678.c.
- Fix: bss split around the 64 KB-aligned MMU space (`SPLIT=1`, implied by `CRX=1`). 7a (no CRX) and 7 (CRX) both boot.
  Build-time `ASSERT(_bss_end <= 0x170000)` guards it.

### CRX probe26 (7_CRX on the camera): "crx probe timeout"
- Hook installed, two 4 MB regions allocated, but the resource CBR (E024B756) was never called (0 calls), algsmgr state
  unchanged (+0x150 0, counters 0/0, EncBufNum 0/0), StartEncode returned 0, 8 s timeout. Same as probe22 (no hook yet):
  the failure is upstream of the CBR.
- ROM reading: RscMgr dispatcher E051FADA does `tbb` on message type (msg+8, < 0x5C); type 0x47 -> E051F08E (single call
  site E051FBA8). Globals: RscMgr pointer at 0x653C, request queue object at 0x51CC (addresses only).
- Open question: did algsmgrStartEncode (E024BBA4) run on its task, did it post the request (E0571970), and did RscMgr get it?

### v23 probe (1d5b75947, CRX=1)
- Trace hooks (record only): E024BBA4, E0571974, E051FADA(type 0x47), plus the CBR. Needs 3 remap pages ->
  `M50_MMU_EXTRA_PAGES=2` (CRX build only): `_bss_end` 0x16db00, reserve 0x91290, Canon keeps 0x83690.
- If no CBR within 2.5 s and exactly one request was seen, the probe calls the CBR itself with our two regions.

### v23 (8_CRX_trace_answer_1d5b75947) froze the camera - root cause found (probe27)
- CRXPRB.LOG (appended after probe26's text) ends right after "before: mgr state" of the v23 run: nothing after, so the freeze is
  inside the step that ends with "output regions ... CBR hook installed" = cx_hook_install(), i.e. before StartEncode.
  No trace hook, self-answer or encoder activity ever ran. (Log is written open/append/close per line, so it is not truncated.)
- Cause: `M50_MMU_EXTRA_PAGES=2` only enlarged the remap pages. The MMU pool needs one 0x400 L2 table and one struct per page too.
  With 3 pages, L2 tables 1 and 2 (0x165000..0x165800) were outside `generic_mmu_space` and overwrote bss (console buffers etc.).
  The first patch (page 0) is fine, the second distinct 1 MB section used L2 table 1 -> corruption -> freeze.
- Fix (v24, 4d625566d): space = (0x10000 + 0x400 + sizeof(info)) * pages + L1 + 0x300; hooks applied one at a time, each logged before.
  `_bss_end` 0x16e300 (reserve 0x92A90, Canon keeps 0x81E90, minimum 0x80010).

### v24 (9_CRX_mmu_fix_4d625566d) result: THE ENCODER RUNS (probe28)
- All 4 hooks applied (pool 3 pages / 3 L2 tables). Trace: algsmgr task entered algsmgrStartEncode (E024BBA4), posted ONE request
  (E0571970, cbr1 E024B757, ctx = mgr 0082F884, cbr2 E024B791), and RscMgr's dispatcher (E051FADA) got that type 0x47 message
  in state +0x150 = 0 - but never called the CBR (queued/pending: Canon's manager holds the request in LiveView movie mode).
- Self-answering the request with our two 4 MB regions (calling E024B757 ourselves) unblocked algsmgr: callback after ~200 ms,
  GetMainHeader 52 B (words 300000FF 00000001 30080000 8C040000 ...: 0x830 x 0x48C), GetRingList 9 entries: 4 data entries of
  ~1.08-1.10 MB (two in each region) + empty ones. Total 4,347,728 B vs raw 4,269,552 B = NO compression (about 14.3 bits/px).
- The log ended "not run" only because the plausibility branch ("total > raw") never set the NotifyBox string (fixed in v25).
- Hypothesis: input was read in the wrong layout (packed 14-bit blocks read as 16-bit words). v25 saves everything and, if A
  does not compress, runs trial B with one 16-bit word per pixel.

### v25 (10_CRX_v25_905566edb, probe29): trial A ran, trial B froze - and the input format is now known
- Trial A (Canon LiveView frame as-is) ran again via our self-answer: 9 ring entries, 4,301,284 B = 14.10 bits/px, saved.
- Trial B (one 16-bit word per pixel, copy at 7B93F000 from fio_malloc's high pool) froze the camera right after
  StartEncode returned 0 (no further log line within the 2.5 s wait). Dropped.
- Offline: CRXENC.BIN decoded with LibRaw's own CRX decoder (main header = the CR3 CMP1 data: v0x100, 2096x1164, 14 bit,
  4 planes, encType 0, levels 0, mdat header 112 B). The decode equals, for 100% of pixels, the frozen frame read as a
  plain little-endian LSB-first 14-bit bitstream with row stride = pitch (3668). So the encoder is bit-exact lossless;
  it just reads a different packing than Canon's LiveView raw_pixblock layout (MSB-first inside 16-bit words), which is why
  it saw noise. Real frame entropy (left-neighbour residual per Bayer plane): ~4.4-4.8 bits.
- v26 (11_CRX_v26_lsb14_fcac7e1e2): saves the original frame, repacks it in place to LSB-first 14-bit (block-for-block,
  14 bytes per 8 px; verified bit-exact on the probe29 frame on the PC), encodes once.

### v26 (11_CRX_v26_lsb14_fcac7e1e2, probe30): REAL LOSSLESS COMPRESSION WORKS
- Repacked frame (Canon raw_pixblock -> LSB-first 14-bit stream, in place, 943 ms with uncached CPU access) encoded to
  1,791,852 B = 5.87 bits/px = 41% of the 4,269,552 B 14-bit frame; 4 plane entries of 441-454 KB.
- CRXENC.BIN decoded with LibRaw's CRX decoder equals the original frame (taken from CRXRAW.BIN, Canon layout) on 100% of
  pixels (0 mismatches). Frame range 0..5295, mean 2143.
- Encode itself is fast: callback ~22 ms after our answer to the resource request (includes the answer call).
- Next (v27, 12_CRX_v27_multiframe_721dea7fd): 12-frame live chain with per-stage timing (copy to cached RAM, repack in cached
  RAM, copy to the frozen buffer, encode, free). Dispatcher trace hook dropped (2 MMU pages), res string no longer uses "%%".

## v27 "CRX hook not installed (2048)" -> v28
- Cause: ROM-patch remap pool exhausted. Pool pages are never given back by unpatch (static backing_page_index in patch_mmu.c). v27 had 2 pages; a HW 10/12-bit REC test earlier in the same boot used one (hook E054A9BA), E024 hooks took the second, the E0571974 trace hook needed a third -> result 0x800 (E_PATCH_BAD_MMU_PAGE). Not a skipped user step.
- v28: hook at E0571974 removed (self-answer is keyed on the algsmgr task-entry hook instead; callback E024B757 + ctx=manager were identical in every run), pool back to 3 pages (M50_MMU_EXTRA_PAGES=2), RscMgr dump dropped. _bss_end 0x16e300 (same layout as v26). First .bss must stay under 0x130000 (only ~0x8C bytes spare): if the linker guard trips, trim code. Message now says "(pages used up: restart)" for 0x800.

## v28 crash (probe32) -> v29
- What happened: frame A encoded cleanly (5.92 bpp, 1,807,148 B; Canon's log000.log shows hardware encode took 2.1 ms: `algsmgrEncStart` 90493.702 -> `ALGSMGR_EndEncode` 90495.810). Then frame 0 of the 12-frame loop called `ALGSMGR_StartEncode` a 2nd time; `algsmgrStartEncode` called `E0571970` (RscMgr) again while frame A's `Wait AlgsBUF` request was still pending in RscMgr. RscMgr asserted at `EC412/Resource/./SrmActionMemory.c:3324` (`0xE051F3E0`), crashing RscMgr (followed by `ImageController.c:905` in `CRASH01.LOG`), and frame 1 hung.
- Frame 0 timings before the crash: copy-in 262 ms, repack 677 ms, copy-out 275 ms (1214 ms CPU), encode 2689 ms (2500 ms was our artificial RscMgr timeout!).
- v29 fix: single 8-byte hook at `0xE024BCC8` inside `algsmgrStartEncode` (replacing `ldr r2,=E024B791; ldr r0,=E024B757; bl E0571970`). When armed, skips RscMgr completely and calls `_algsmgrAllocateResourceCompleteCBR(mgr, tab)` immediately with our two 4 MB regions, then resumes at `0xE024BCD0` (`take_semaphore`). Eliminates both the RscMgr double-request crash and the 2.5 s wait per frame. Drops the old CBR/trace hooks (+~3 KB .bss headroom under 0x130000; `_bss_end` 0x16e300).

## v29 (14_CRX_v29_rscbypass_c63c124dc, probe33): 12-frame chain works
- All 12 live frames encoded, no crash, no new CRASH log. log000.log on the card is still the earlier v28 crash (timestamp 12:05).
- Frame A: 1,855,284 B, 6.08 bpp, encode call 15 ms. LibRaw decode vs CRXRAW.BIN: 0 mismatches of 2,439,744 pixels.
- Frames 0..11: 5.95 to 6.21 bpp, average 1,857,442 B = 6.09 bpp. Last frame CRXENC2.BIN vs CRXRAW2.BIN: 0 mismatches.
- Per frame averages: copy-in 324 ms, repack 844 ms, copy-out 345 ms, encode 5 ms (3 ms typical; last frame 31 ms includes its logging). CPU 1513 ms/frame.
- Cause of the CPU time: fio_malloc returns the uncacheable alias, so the "cached" work buffers were uncached. Next build (v30) uses the cacheable alias, a word-wise repack (bit-exact on the PC), and points the encoder at the repacked work buffer instead of copying it back.

## v30 (15_CRX_v30_cached_e7c0fefdf, probe34): cached path
- speed: memcpy uncached 263 ms, memcpy cached 65 ms, repack uncached 689 ms, repack cached fast 75 ms.
- 12 frames averages: copy-in 65, repack 78, cache-clean 18, encode 4 ms; CPU 161 ms/frame. bpp 6.16-6.28, avg 6.21.
- Encoder read the work buffer (addr 7B93E484): CRXENC2.BIN vs CRXRAW2.BIN, 0 mismatches. No new crash.
- v31 (16): repack directly from the live frame, no copy-in. Expected CPU about 78+18 ms, still above 41 ms. Cached memcpy of 4.27 MB is already 65 ms, so a CPU format conversion cannot reach 24 fps at this size; the remaining path is hardware producing LSB-first 14-bit, which the 10/12-bit pack modes do not (they stay MSB-first).

## v32 (variant 17, CRX trace of Canon's own encode): research on how Canon feeds the CRX encoder
- ALGSMGR_StartEncode (E0795850) has exactly two callers, both in ImageCodecExec.c: E083E60C (plain raw/CRAW, types 0/4/6/8) and E083E6B0 (DP raw, types 1/5/7/9). No CRM / movie-RAW path exists in the M50 ROM (no CRM strings; movie is H.264).
- Descriptor (32 B): +0 type, +4 w, +8 h, +0xC/+0x10 offsets, +0x14 bit depth (always 14), +0x18 input address, +0x1C line in pixels. algsmgrEncInit (E024DC3E) maps odd types 1/3/5 to a flag 1 (DP), even types to 0; CRawDirectEncSetParam (E02AAE50) programs format/Bayer/bit depth/address. No field selects bit order or packing.
- The CRX block has its own DMA (ALGS_IRQ_DMAR/DMAW strings) and reads the input from DRAM; it is not fed by an EDMAC channel.
- Capture side: Mem1Path writes the RAW channel (EDMAC write ch 3) with PackUnpack (E054B99A at E080D40A, config RAM 0x127AC). DirectCapture (Mem1Direct) uses write ch 2. PackUnpack fields are bit depth and data type (Bilal: low bit RAW/YUV, "no visible effect"); no bit-order option is documented. LiveView raw is packed 14-bit MSB-first (pitch 3668 = 2096*14/8), and the encoder wants LSB-first 14-bit.
- v32 adds two Debug menu items: "CRX trace Canon encode (arm)" and "(save)". Arm installs read-only 8-byte hooks at E083E60C and E083E6B0 (both start with push.w; mov; sub sp = 8 bytes). Each hook records up to 8 Canon encode requests: wrapper args, input address, codec context sizes, pack registers D0422124/D0422224, pack config 0x127AC, and 16 KB of the input buffer; then replays the original 3 instructions. Save writes ML/LOGS/CRXTRC.LOG + CRXINn.BIN and removes the hooks. Records and samples are fio_malloc'd.
- To fit: RP_FT_MAX (RECFRM.CSV timing rows) 2000 -> 1936, freeing 1 KB of bss. _bss_end 0x16e300, same as v31.

## probe36: variant 17 trace result (Canon's own CR3 encode input)
- 6 records = 3 photos. Each photo: E083E6B0 first (input 51459400), then E083E60C (input 4E9A8400).
- E083E60C input, decoded as plain little-endian LSB-first 14-bit, stride 6288*14/8 = 11004 B, matches rows 0-1 of the LibRaw-decoded CR3 (r = 0.966-0.968; residual +-13 from lossy C-RAW, CMP1 encType 3). Other bit orders do not match.
- E083E6B0 with sel+8 = 0 encodes CR3 track 2, the 1624x1080 small-RAW preview (line 1632), also LSB-first 14-bit (row0-row2 corr 0.996 at stride 1632).
- Pack registers during stills: ch2/ch3 = C0000021 (bit 20 = 0). LiveView config 0x127AC = {0,1,2,1,0}, word1 (0x127B0) = 1 -> bit 20. Hypothesis, untested: word1 = 0 makes LiveView ch 3 write LSB-first.

## v33 (variant 18): CRX HW LSB-first test
- Menu: Debug > M50 RAW probe > "CRX HW LSB-first test (exp.)". Needs "CRX probe: allow encoder" ON and LiveView.
- Redirect ch 3 (2 buffers), log pack state, set 0x127B0 = 0 only if it is 1, wait 3 frames, park Canon on buffer 1, restore 0x127B0 (also at every exit), save ML/LOGS/CRXHWRAW.BIN, OB check both layouts, encode buffer 0 directly (no repack, no cache clean, v29 bypass), save CRXHWENC.BIN / CRXHWLO / CRXHWHI. Log CRXPRB.LOG.
- bss: rp_ft (RECFRM.CSV timing, 2000 rows) moved to the heap. _bss_end 0x16e300.

## probe37: variant 18 result (bit 20 / 0x127B0 test)
- Bit 20 did flip in hardware (ch3 C0100020 -> C0000020 -> restored), but the captured frame stayed in Canon's LiveView layout (OB 2047 dev 5 in LV order, garbage in LSB order) and encoded at 14.04 bpp in 13 ms. So bit 20 is not a live bit-order switch.

## v34 (variant 19): fast dual-core aligned repack + pipelined CRX encode benchmark
- Menu: Debug > M50 RAW probe > "CRX fast dual-core bench (exp.)". Needs "CRX probe: allow encoder" ON and LiveView.
- Optimisations: (1) aligned 16-px (28 B = 7 uint32_t) Thumb-2 inner loop (`-O3`, `pld`, no 64-bit math); (2) invalidate-only (`c7,c6,1`) on src and clean-only (`c7,c10,1`) on dst; (3) dual-core (`cpu0` + `cpu1` via `task_create_ex`), split on a multiple of 8 rows so the byte boundary is 32-byte aligned; (4) pipelined double-buffered encode overlapping CRX hardware encode of frame N with dual-core repack of frame N+1; (5) tests both 2096x1164 and 2096x900 (y_off=128).
- Also logs MIDR, CPACR (to check NEON/VFP status safely without executing VFP instructions), and verifies 0 differing bytes between old/new 1-core/2-core repack on camera, saving CRXRAW2.BIN + CRXENC2.BIN for offline check.
