#!/usr/bin/env python3
"""Decoder coverage and agreement with Capstone over every word of the NSO text segments.

  python3 tools/decode_check.py --nxgen build/nx-gen --exefs <dir with rtld/main/sdk> [--modules rtld,main,sdk]

For each word: our decoder (nx-gen --decode) says which instruction class it is or "undef"; Capstone says
valid/invalid and the mnemonic. Reported per module: words, classes seen, words we reject although
Capstone decodes them (grouped by mnemonic: these are decoder gaps unless the word is data), and words we
accept that Capstone rejects. Exit status 1 if any word that analysis reaches is undecodable is checked by
`nx-gen` itself; this tool is the broad cross-check.
"""
import argparse, collections, os, struct, subprocess, sys, tempfile

try:
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
except ImportError:
    print("decode_check: capstone is not installed; skipping")
    sys.exit(77)

def lz4_block(src, usize):
    out = bytearray(); i = 0
    while i < len(src):
        t = src[i]; i += 1
        l = t >> 4
        if l == 15:
            while True:
                b = src[i]; i += 1; l += b
                if b != 255: break
        out += src[i:i + l]; i += l
        if i >= len(src): break
        off = src[i] | (src[i + 1] << 8); i += 2
        m = t & 15
        if m == 15:
            while True:
                b = src[i]; i += 1; m += b
                if b != 255: break
        m += 4
        for _ in range(m): out.append(out[-off])
    assert len(out) == usize
    return bytes(out)

def text_segment(path):
    f = open(path, 'rb').read()
    flags = struct.unpack_from('<I', f, 0xC)[0]
    fo, mo, sz = struct.unpack_from('<III', f, 0x10)
    cs = struct.unpack_from('<I', f, 0x60)[0]
    data = f[fo:fo + (cs if flags & 1 else sz)]
    return lz4_block(data, sz) if flags & 1 else data

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--nxgen', required=True)
    ap.add_argument('--exefs', required=True)
    ap.add_argument('--modules', default='rtld,main,sdk')
    ap.add_argument('--top', type=int, default=25)
    args = ap.parse_args()
    md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    rc = 0
    for m in args.modules.split(','):
        t = text_segment(os.path.join(args.exefs, m))
        t = t[:len(t) // 4 * 4]
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            tf.write(t); name = tf.name
        out = subprocess.run([args.nxgen, '--decode', name, '0'], capture_output=True, text=True, check=True).stdout.split('\n')[:-1]
        os.unlink(name)
        assert len(out) == len(t) // 4
        classes = collections.Counter(out)
        gaps = collections.Counter(); extra = collections.Counter(); both_bad = 0
        for i, cls in enumerate(out):
            w = t[4 * i:4 * i + 4]
            cap = list(md.disasm(w, 0))
            if cls in ('undef',) and cap:
                gaps[cap[0].mnemonic] += 1
            elif cls not in ('undef', 'udf') and not cap:
                extra[cls] += 1
            elif cls == 'undef' and not cap:
                both_bad += 1
        print('== %s: %d words, %d classes' % (m, len(out), len([c for c in classes if c not in ('undef', 'udf')])))
        print('   udf words %d, undecodable by both %d (data / padding), we reject but Capstone decodes: %d, we accept but Capstone rejects: %d' %
              (classes.get('udf', 0), both_bad, sum(gaps.values()), sum(extra.values())))
        if gaps:
            print('   gaps by mnemonic:', ', '.join('%s:%d' % kv for kv in gaps.most_common(args.top)))
        if extra:
            print('   accepted-only-by-us by class:', ', '.join('%s:%d' % kv for kv in extra.most_common(args.top)))
        if gaps: rc = 1
    return rc

if __name__ == '__main__':
    sys.exit(main())
