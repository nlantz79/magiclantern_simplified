#!/usr/bin/env python3
"""crx_probe_check: look at the output of the M50 "CRX encode ONE frame" probe.

Files (from the card, ML/LOGS/):
  CRXENC.BIN  "CRX1" header + Canon CMP1 main header + every encoder ring entry (entry 0 = mdat header, rest = chunks)
  CRXRAW.BIN  the uncompressed 14-bit frame that was encoded (Canon's packing, pitch = width*14/8)

Without a decoder it parses the CMP1 header and checks the entry sizes. With `crxdec` (built from the EOS R port's
tools/eosr/lossless/crxdec.cpp + LibRaw 0.22.1, see CRX_NOTES.md) it also decodes the frame and compares it with
CRXRAW.BIN bit for bit (tries Canon's LSB-first packing and ML's MSB-first packing).

usage: crx_probe_check.py CRXENC.BIN [CRXRAW.BIN] [--crxdec /path/to/crxdec]
"""
import os, struct, subprocess, sys, tempfile

def be(b, o, n): return int.from_bytes(b[o:o + n], 'big')

def parse_cmp1(b):
    if len(b) < 32: return None
    d = dict(version=be(b, 4, 2), width=be(b, 8, 4), height=be(b, 12, 4), tile_w=be(b, 16, 4), tile_h=be(b, 20, 4),
             bits=b[24], planes=b[25] >> 4, cfa=b[25] & 15, enc_type=b[26] >> 4, levels=b[26] & 15,
             tile_cols=b[27] >> 7, tile_rows=(b[27] >> 6) & 1, mdat_hdr=be(b, 28, 4))
    return d

def unpack(buf, n, bpp, lsb_first):
    import numpy as np
    b = np.frombuffer(buf, np.uint8, n * bpp // 8)
    if lsb_first:
        bits = np.unpackbits(b, bitorder='little').reshape(-1, bpp).astype(np.uint32)
        return (bits << np.arange(bpp, dtype=np.uint32)).sum(1).astype(np.uint16)
    b = b.reshape(-1, 2)[:, ::-1].reshape(-1)         # ML raw_pixblock order
    bits = np.unpackbits(b).reshape(-1, bpp).astype(np.uint32)
    return (bits << np.arange(bpp - 1, -1, -1, dtype=np.uint32)).sum(1).astype(np.uint16)

def main():
    args = [a for a in sys.argv[1:]]
    crxdec = None
    if '--crxdec' in args:
        i = args.index('--crxdec'); crxdec = args[i + 1]; del args[i:i + 2]
    if not args: raise SystemExit(__doc__)
    enc = open(args[0], 'rb').read()
    raw = open(args[1], 'rb').read() if len(args) > 1 else None
    if enc[:4] != b'CRX1': raise SystemExit('not a CRXENC.BIN (magic %r)' % enc[:4])
    hs, w, h, bpp, pitch = struct.unpack_from('<5I', enc, 4)
    addr, frozen, enc_ms, mh, n = struct.unpack_from('<5I', enc, 4 + 5 * 4 + 5 * 4)
    sizes = struct.unpack_from('<64I', enc, hs - 256)[:n]
    print(f'probe: {w}x{h} {bpp}-bit pitch {pitch}, input @{addr:08X}, frozen={frozen}, encode {enc_ms} ms, '
          f'main header {mh} B, {n} ring entries {list(sizes)}')
    mhdr = enc[hs:hs + mh]
    d = parse_cmp1(mhdr)
    print('main header first 32 bytes:', mhdr[:32].hex(' '))
    ok = True
    if not d: print('main header too short'); ok = False
    else:
        print('CMP1:', d)
        if d['version'] not in (0x100, 0x200): print('  !! unexpected version'); ok = False
        if (d['width'], d['height']) != (w, h): print('  !! CMP1 size differs from the probe geometry'); ok = False
        if d['bits'] != bpp: print('  !! CMP1 bit depth differs'); ok = False
        if d['planes'] != 4: print('  !! expected 4 CFA planes'); ok = False
        if sizes and sizes[0] != d['mdat_hdr']: print(f'  note: entry 0 is {sizes[0]} B, CMP1 mdatHdrSize {d["mdat_hdr"]}')
    total = sum(sizes)
    print(f'compressed {total + mh} B = {(total + mh) * 8 / (w * h):.2f} bits/px; raw {pitch * h} B '
          f'({100.0 * (total + mh) / (pitch * h):.1f}% of raw)')
    if len(enc) != hs + mh + total: print(f'  !! file size {len(enc)} != {hs + mh + total}'); ok = False
    if crxdec and d:
        with tempfile.TemporaryDirectory() as t:
            sample = enc[hs + mh:]
            open(f'{t}/c', 'wb').write(mhdr); open(f'{t}/s', 'wb').write(sample)
            r = subprocess.run([crxdec, f'{t}/c', f'{t}/s', f'{t}/o'], capture_output=True, text=True)
            print('crxdec:', r.stdout.strip(), r.stderr.strip())
            if r.returncode == 0 and raw:
                import numpy as np
                got = np.fromfile(f'{t}/o', '<u2')
                for lsb in (True, False):
                    ref = unpack(raw, w * h, bpp, lsb)
                    same = got.size == ref.size and (got == ref).all()
                    print(f'  decoded == CRXRAW.BIN ({"LSB-first (Canon)" if lsb else "MSB-first (ML)"} unpack): {"IDENTICAL" if same else "differs"}')
            elif r.returncode: ok = False
    elif not crxdec:
        print('(no --crxdec: structure checked only; see CRX_NOTES.md to build the decoder)')
    print('RESULT:', 'structure OK' if ok else 'PROBLEMS above')
    sys.exit(0 if ok else 1)

main()
