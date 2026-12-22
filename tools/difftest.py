#!/usr/bin/env python3
"""Differential test of nx-gen generated code against Unicorn (AArch64).

For every instruction family (bit patterns of the ARM encoding classes) random encodings are drawn,
kept if Unicorn executes them, translated by `nx-gen --test-words`, compiled into the harness
(tests/diff/harness.cpp) and run on random register/memory states. Final x/v registers, sp, NZCV, the
FPSR bits QC/IOC/DZC, the program counter and a 12 KB memory window must equal Unicorn's.

  python3 tools/difftest.py --nxgen build/nx-gen --root . --work /var/tmp/nx-diff [--words 150 --states 8 --families regex]

Needs: pip install unicorn capstone (a venv is fine). Exit status 0 only if no mismatch and every
encoding Unicorn executes was translated.
"""
import argparse, os, random, re, struct, subprocess, sys, time

try:
    from unicorn import Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM
    from unicorn.arm64_const import *
except ImportError:
    print("difftest: unicorn is not installed; skipping")
    sys.exit(77)
try:
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
    CS = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
except ImportError:
    CS = None

PC = 0x101800
WIN = 0x100000
WSIZE = 0x3000
STATE_FMT = '<31QQ512s4IQ%ds' % WSIZE
STATE_SIZE = struct.calcsize(STATE_FMT)

def pat(s):
    s = s.replace(' ', '')
    assert len(s) == 32, (s, len(s))
    mask = value = 0
    for ch in s:
        mask <<= 1; value <<= 1
        if ch in '01':
            mask |= 1; value |= int(ch)
    return mask, value

# name, pattern, kind ('int': random registers, 'mem': registers point into the memory window, 'fp': FP-biased vectors)
FAMILIES = []
def fam(name, p, kind='int', fix=None):
    FAMILIES.append((name, p, kind, fix))

def fix_literal(w, rng):
    imm19 = rng.randrange(-0x180, 0x180) & 0x7FFFF
    return (w & ~(0x7FFFF << 5)) | (imm19 << 5)
def fix_branch26(w, rng):
    return (w & ~0x3FFFFFF) | (rng.randrange(-0x200, 0x200) & 0x3FFFFFF)
def fix_imm19(w, rng):
    return (w & ~(0x7FFFF << 5)) | ((rng.randrange(-0x200, 0x200) & 0x7FFFF) << 5)
def fix_imm14(w, rng):
    return (w & ~(0x3FFF << 5)) | ((rng.randrange(-0x200, 0x200) & 0x3FFF) << 5)

# ---- data processing, immediate
fam('addsub_imm',  'xxx 100010 x xxxxxxxxxxxx xxxxx xxxxx')
fam('logic_imm',   'xxx 100100 xxxxxxxxxxxxxxxxxxxxxxx')
fam('movewide',    'xxx 100101 xxxxxxxxxxxxxxxxxxxxxxx')
fam('bitfield',    'xxx 100110 xxxxxxxxxxxxxxxxxxxxxxx')
fam('extr',        'xxx 100111 xxxxxxxxxxxxxxxxxxxxxxx')
fam('adr',         'xxx 10000 xxxxxxxxxxxxxxxxxxxxxxxx')
# ---- data processing, register
fam('logic_shift', 'xxx 01010 xxxxxxxxxxxxxxxxxxxxxxxx')
fam('addsub_reg',  'xxx 01011 xxxxxxxxxxxxxxxxxxxxxxxx')
fam('adc_sbc',     'xxx 11010000 xxxxx 000000 xxxxx xxxxx')
fam('ccmp',        'xx1 11010010 xxxxx xxxx x 0 xxxxx 0 xxxx')
fam('csel',        'xx0 11010100 xxxxx xxxx 0 x xxxxx xxxxx')
fam('dp1',         'x10 11010110 00000 xxxxxx xxxxx xxxxx')
fam('dp2',         'x00 11010110 xxxxx xxxxxx xxxxx xxxxx')
fam('dp3',         'x xx 11011 xxx xxxxx x xxxxx xxxxx xxxxx')
# ---- branches
fam('b_bl',        'x00101 xxxxxxxxxxxxxxxxxxxxxxxxxx', 'int', fix_branch26)
fam('bcond',       '01010100 xxxxxxxxxxxxxxxxxxx 0 xxxx', 'int', fix_imm19)
fam('cbz',         'x011010 x xxxxxxxxxxxxxxxxxxx xxxxx', 'int', fix_imm19)
fam('tbz',         'x011011 x xxxxx xxxxxxxxxxxxxx xxxxx', 'int', fix_imm14)
fam('br_blr_ret',  '1101011 00xx 11111 000000 xxxxx 00000', 'code')
# ---- loads / stores
fam('ldst_uimm',   'xx 111 x 01 xxxxxxxxxxxxxxxxxxxxxxxx', 'mem')
fam('ldst_imm9',   'xx 111 x 00 xx 0 xxxxxxxxx xx xxxxx xxxxx', 'mem')
fam('ldst_reg',    'xx 111 x 00 xx 1 xxxxx xxx x 10 xxxxx xxxxx', 'mem')
fam('lse_atomic',  'xx 111 0 00 xx 1 xxxxx x xxx 00 xxxxx xxxxx', 'mem')
fam('lse_cas',     'xx 001000 1 x 1 xxxxx x 11111 xxxxx xxxxx', 'mem')
fam('lse_casp',    'x0 001000 0 x 1 xxxxx x 11111 xxxxx xxxxx', 'mem')
fam('ldst_pair',   'xx 101 x 0 xx xxxxxxxxxxxxxxxxxxxxxxx', 'mem')
fam('ldst_lit',    'xx 011 x 00 xxxxxxxxxxxxxxxxxxx xxxxx', 'mem', fix_literal)
fam('ldst_excl',   'xx 001000 xxxxxxxxxxxxxxxxxxxxxxxx', 'mem')
fam('simd_ldst_multi',  '0 x 0011000 x 000000 xxxx xx xxxxx xxxxx', 'mem')
fam('simd_ldst_multi_post', '0 x 0011001 x 0 xxxxx xxxx xx xxxxx xxxxx', 'mem')
fam('simd_ldst_single', '0 x 0011010 x x 00000 xxx x xx xxxxx xxxxx', 'mem')
fam('simd_ldst_single_post', '0 x 0011011 x x xxxxx xxx x xx xxxxx xxxxx', 'mem')
# ---- scalar floating point
fam('fp_1src',     '000 11110 xx 1 xxxxxx 10000 xxxxx xxxxx', 'fp')
fam('fp_cmp',      '000 11110 xx 1 xxxxx 00 1000 xxxxx xx 000', 'fp')
fam('fp_imm',      '000 11110 xx 1 xxxxxxxx 100 xxxxx xxxxx', 'fp')
fam('fp_ccmp',     '000 11110 xx 1 xxxxx xxxx 01 xxxxx x xxxx', 'fp')
fam('fp_2src',     '000 11110 xx 1 xxxxx xxxx 10 xxxxx xxxxx', 'fp')
fam('fp_csel',     '000 11110 xx 1 xxxxx xxxx 11 xxxxx xxxxx', 'fp')
fam('fp_int',      'x 00 11110 xx 1 xx xxx 000000 xxxxx xxxxx', 'fp')
fam('fp_fixed',    'x 00 11110 xx 0 xx xxx xxxxxx xxxxx xxxxx', 'fp')
fam('fp_3src',     '000 11111 xx x xxxxx x xxxxx xxxxx xxxxx', 'fp')
# ---- advanced SIMD, vector
fam('v_three_same','0 x x 01110 xx 1 xxxxx xxxxx 1 xxxxx xxxxx', 'fp')
fam('v_three_diff','0 x x 01110 xx 1 xxxxx xxxx 00 xxxxx xxxxx', 'fp')
fam('v_two_misc',  '0 x x 01110 xx 10000 xxxxx 10 xxxxx xxxxx', 'fp')
fam('v_across',    '0 x x 01110 xx 11000 xxxxx 10 xxxxx xxxxx', 'fp')
fam('v_copy',      '0 x x 01110000 xxxxx 0 xxxx 1 xxxxx xxxxx', 'fp')
fam('v_modimm',    '0 x x 0111100000 xxx xxxx x 1 xxxxx xxxxx', 'fp')
fam('v_shift_imm', '0 x x 011110 xxxxxxx xxxxx 1 xxxxx xxxxx', 'fp')
fam('v_indexed',   '0 x x 01111 xx x x xxxx xxxx x 0 xxxxx xxxxx', 'fp')
fam('v_permute',   '0 x 001110 xx 0 xxxxx 0 xxx 10 xxxxx xxxxx', 'fp')
fam('v_ext',       '0 x 101110 00 0 xxxxx 0 xxxx 0 xxxxx xxxxx', 'fp')
fam('v_tbl',       '0 x 001110 00 0 xxxxx 0 xx x 00 xxxxx xxxxx', 'fp')
# ---- advanced SIMD, scalar
fam('s_copy',      '01 x 11110000 xxxxx 0 xxxx 1 xxxxx xxxxx', 'fp')
fam('s_three_same','01 x 11110 xx 1 xxxxx xxxxx 1 xxxxx xxxxx', 'fp')
fam('s_three_diff','01 x 11110 xx 1 xxxxx xxxx 00 xxxxx xxxxx', 'fp')
fam('s_two_misc',  '01 x 11110 xx 10000 xxxxx 10 xxxxx xxxxx', 'fp')
fam('s_pairwise',  '01 x 11110 xx 11000 xxxxx 10 xxxxx xxxxx', 'fp')
fam('s_shift_imm', '01 x 111110 xxxxxxx xxxxx 1 xxxxx xxxxx', 'fp')
fam('s_indexed',   '01 x 11111 xx x x xxxx xxxx x 0 xxxxx xxxxx', 'fp')
# ---- crypto
fam('aes',         '01001110 xx 10100 xxxxx 10 xxxxx xxxxx', 'fp')
fam('sha3reg',     '01011110 xx 0 xxxxx 0 xxx 00 xxxxx xxxxx', 'fp')
fam('sha2reg',     '01011110 xx 10100 xxxxx 10 xxxxx xxxxx', 'fp')
# ---- system registers that are kept in the context
FIXED = {
    'mrs_nzcv': 0xD53B4200, 'msr_nzcv': 0xD51B4200, 'mrs_fpcr': 0xD53B4400, 'mrs_fpsr': 0xD53B4420,
    'msr_fpsr': 0xD51B4420, 'nop': 0xD503201F, 'dmb': 0xD5033BBF, 'clrex': 0xD5033F5F,
}

SPECIAL32 = [0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7FA00000, 0xFFC00001,
             0x00000001, 0x007FFFFF, 0x00800000, 0x80000001, 0x7F7FFFFF, 0xFF7FFFFF, 0x40000000, 0x3F000000, 0x4B000000,
             0x4F000000, 0xCF000000, 0x5F000000, 0x437F0000, 0x477FE000, 0x38000000, 0x3FC00000, 0xC0400000]
SPECIAL64 = [0x0, 0x8000000000000000, 0x3FF0000000000000, 0xBFF0000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
             0x7FF8000000000000, 0x7FF4000000000000, 0x0000000000000001, 0x000FFFFFFFFFFFFF, 0x0010000000000000,
             0x7FEFFFFFFFFFFFFF, 0x4000000000000000, 0x3FE0000000000000, 0x43E0000000000000, 0xC3E0000000000000,
             0x41DFFFFFFFC00000, 0x7FFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF]
SPECIALINT = [0, 1, 2, 0xFF, 0x7F, 0x80, 0xFFFF, 0x7FFF, 0x8000, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000,
              0xFFFFFFFFFFFFFFFF, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0x100000000, 0xFFFFFFFF00000000]

def rand_x(rng):
    r = rng.random()
    if r < 0.45: return rng.getrandbits(64)
    if r < 0.75: return rng.choice(SPECIALINT)
    if r < 0.9: return rng.getrandbits(rng.randrange(1, 17))
    return (1 << rng.randrange(64)) ^ rng.choice([0, 1, 0xFFFFFFFFFFFFFFFF])

def rand_lane64(rng, fp):
    r = rng.random()
    if not fp or r < 0.35:
        r2 = rng.random()
        if r2 < 0.6: return rng.getrandbits(64)
        if r2 < 0.8: return rng.choice(SPECIALINT)
        return sum(rng.getrandbits(8) << (8 * i) if rng.random() < 0.5 else 0 for i in range(8))
    if r < 0.6: return rng.choice(SPECIAL64)
    if r < 0.85: return (rng.choice(SPECIAL32) << 32) | rng.choice(SPECIAL32)
    # smooth doubles / floats: random sign/exponent near 1
    if rng.random() < 0.5:
        return (rng.getrandbits(1) << 63) | ((1023 + rng.randrange(-8, 9)) << 52) | rng.getrandbits(52)
    a = (rng.getrandbits(1) << 31) | ((127 + rng.randrange(-8, 9)) << 23) | rng.getrandbits(23)
    b = (rng.getrandbits(1) << 31) | ((127 + rng.randrange(-8, 9)) << 23) | rng.getrandbits(23)
    return (a << 32) | b

def unpredictable(name, w):
    rn, rt, rt2, rs = (w >> 5) & 31, w & 31, (w >> 10) & 31, (w >> 16) & 31
    if name == 'lse_atomic' and ((w >> 12) & 7) in (4, 5) and not (w >> 15) & 1 and (w >> 30) < 3:
        return True     # Unicorn's QEMU zero-extends the byte/half operand of LDSMAX/LDSMIN (wrong); covered by tests/a64_test.cpp
    if name == 'ldst_imm9':
        return (w >> 10) & 1 and rn != 31 and rn == rt         # writeback base == transfer register
    if name == 'ldst_pair':
        wb = ((w >> 23) & 3) in (1, 3)
        load = (w >> 22) & 1
        return (wb and rn != 31 and (rn == rt or rn == rt2)) or (load and rt == rt2)
    if name == 'ldst_excl':
        load = (w >> 22) & 1
        pair = (w >> 21) & 1 and not (w >> 23) & 1
        if not load and not (w >> 23) & 1: return rs == rt or rs == rn or (pair and rs == rt2)
        return bool(load and pair and rt == rt2)
    return False

def make_state(rng, kind, word):
    x = [rand_x(rng) for _ in range(31)]
    if kind == 'code':
        x = [PC + 4 * rng.randrange(-64, 64) for _ in range(31)]
        kind = 'int'
    sp = rand_x(rng) & ~0xF
    if kind == 'mem':
        base = WIN + 0x1000
        x = [base + 16 * rng.randrange(0, 40) for _ in range(31)]
        for i in rng.sample(range(31), 3):
            x[i] = rng.randrange(-8, 9) & 0xFFFFFFFFFFFFFFFF if rng.random() < 0.5 else rng.randrange(0, 12)
        sp = base + 16 * rng.randrange(0, 40)
    v = [(rand_lane64(rng, kind == 'fp') | (rand_lane64(rng, kind == 'fp') << 64)) for _ in range(32)]
    fpcr = 0
    if rng.random() < 0.5: fpcr |= rng.randrange(4) << 22
    if rng.random() < 0.25: fpcr |= 1 << 24
    if rng.random() < 0.25: fpcr |= 1 << 25
    if kind != 'fp': fpcr = 0 if rng.random() < 0.8 else fpcr
    nzcv = rng.getrandbits(4) << 28
    mem = bytearray(rng.getrandbits(8) for _ in range(WSIZE))
    if rng.random() < 0.3:   # smoother memory (FP-ish patterns)
        for off in range(0, WSIZE, 8):
            mem[off:off + 8] = struct.pack('<Q', rand_lane64(rng, kind == 'fp'))
    mem[PC - WIN:PC - WIN + 8] = struct.pack('<II', word, 0xD4200000)   # brk after it: ends the translation block
    return dict(x=x, sp=sp, v=v, nzcv=nzcv, fpcr=fpcr, fpsr=0, mem=bytes(mem))

def pack_state(s):
    vb = b''.join(q.to_bytes(16, 'little') for q in s['v'])
    return struct.pack(STATE_FMT, *s['x'], s['sp'], vb, s['nzcv'], s['fpcr'], s['fpsr'], 0, 0, s['mem'])

def unpack_state(b):
    t = struct.unpack(STATE_FMT, b)
    x = list(t[:31]); sp = t[31]; vb = t[32]
    v = [int.from_bytes(vb[16 * i:16 * i + 16], 'little') for i in range(32)]
    return dict(x=x, sp=sp, v=v, nzcv=t[33], fpcr=t[34], fpsr=t[35], status=t[36], pc=t[37], mem=t[38])

class Emu:
    def __init__(self, cpu='a57'):
        self.uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        self.uc.ctl_set_cpu_model({'a57': UC_CPU_ARM64_A57, 'max': UC_CPU_ARM64_MAX}[cpu])
        self.uc.mem_map(WIN, WSIZE)
        self.uc.reg_write(UC_ARM64_REG_CPACR_EL1, 0x300000)
        self.xr = [getattr(__import__('unicorn.arm64_const', fromlist=['x']), 'UC_ARM64_REG_X%d' % i) for i in range(29)] + [UC_ARM64_REG_X29, UC_ARM64_REG_X30]
        self.qr = [UC_ARM64_REG_Q0 + i for i in range(32)]

    def run(self, s, count=1):
        uc = self.uc
        uc.mem_write(WIN, s['mem'])
        uc.ctl_flush_tb()      # the instruction at PC changes between runs
        for i in range(31): uc.reg_write(self.xr[i], s['x'][i])
        uc.reg_write(UC_ARM64_REG_SP, s['sp'])
        for i in range(32): uc.reg_write(self.qr[i], s['v'][i])
        uc.reg_write(UC_ARM64_REG_NZCV, s['nzcv'])
        uc.reg_write(UC_ARM64_REG_FPCR, s['fpcr'])
        uc.reg_write(UC_ARM64_REG_FPSR, s['fpsr'])
        uc.emu_start(PC, 0, count=count)
        r = dict(x=[uc.reg_read(self.xr[i]) for i in range(31)], sp=uc.reg_read(UC_ARM64_REG_SP),
                 v=[uc.reg_read(self.qr[i]) for i in range(32)], nzcv=uc.reg_read(UC_ARM64_REG_NZCV) & 0xF0000000,
                 fpcr=uc.reg_read(UC_ARM64_REG_FPCR), fpsr=uc.reg_read(UC_ARM64_REG_FPSR),
                 pc=uc.reg_read(UC_ARM64_REG_PC), mem=bytes(uc.mem_read(WIN, WSIZE)))
        return r

FPSR_MASK = 0x08000003   # QC | DZC | IOC

def diff(a, b, word):
    """a: unicorn, b: ours"""
    d = []
    for i in range(31):
        if a['x'][i] != b['x'][i]: d.append('x%d: uc=%016x nx=%016x' % (i, a['x'][i], b['x'][i]))
    if a['sp'] != b['sp']: d.append('sp: uc=%x nx=%x' % (a['sp'], b['sp']))
    for i in range(32):
        if a['v'][i] != b['v'][i]: d.append('v%d: uc=%032x nx=%032x' % (i, a['v'][i], b['v'][i]))
    if a['nzcv'] != (b['nzcv'] & 0xF0000000): d.append('nzcv: uc=%x nx=%x' % (a['nzcv'], b['nzcv']))
    if (a['fpsr'] & FPSR_MASK) != (b['fpsr'] & FPSR_MASK): d.append('fpsr: uc=%x nx=%x' % (a['fpsr'] & FPSR_MASK, b['fpsr'] & FPSR_MASK))
    if a['fpcr'] != b['fpcr']: d.append('fpcr: uc=%x nx=%x' % (a['fpcr'], b['fpcr']))
    if a['pc'] != b['pc']: d.append('pc: uc=%x nx=%x' % (a['pc'], b['pc']))
    if a['mem'] != b['mem']:
        for off in range(WSIZE):
            if a['mem'][off] != b['mem'][off]:
                d.append('mem[%x]: uc=%02x nx=%02x (first difference)' % (WIN + off, a['mem'][off], b['mem'][off])); break
    return d

def dis(word):
    if CS is None: return ''
    for i in CS.disasm(struct.pack('<I', word), PC):
        return '%s %s' % (i.mnemonic, i.op_str)
    return '(capstone: invalid)'

def inputs_of(w, s):
    txt = dis(w)
    out = []
    for kind, num in re.findall(r'\b([vqsdhb])(\d+)\b', txt):
        out.append('%s%s=%032x' % (kind, num, s['v'][int(num)]))
    for num in re.findall(r'\bx(\d+)\b', txt):
        out.append('x%s=%016x' % (num, s['x'][int(num)]))
    out.append('fpcr=%x nzcv=%x' % (s['fpcr'], s['nzcv']))
    return ' '.join(dict.fromkeys(out))

def sh(cmd, **kw):
    return subprocess.run(cmd, check=True, **kw)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--nxgen', required=True)
    ap.add_argument('--root', required=True, help='nxrecomp source directory')
    ap.add_argument('--work', default='/var/tmp/nx-diff')
    ap.add_argument('--words', type=int, default=150, help='valid encodings per family')
    ap.add_argument('--states', type=int, default=8, help='random states per encoding')
    ap.add_argument('--families', default='.*')
    ap.add_argument('--cpu', default='a57', help='Unicorn CPU model: a57 (the Switch CPU; default) or max (needed for LSE atomics; run it only with --families lse_atomic, QEMU aborts on FP16)')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--wrap', default='', help='command prefix for heavy jobs, e.g. "flock /var/tmp/heavy.lock nice -n 19"')
    args = ap.parse_args()
    rng = random.Random(args.seed)
    os.makedirs(args.work, exist_ok=True)
    emu = Emu(args.cpu)
    selected = [f for f in FAMILIES if re.search(args.families, f[0])]
    words = []        # (family, word, kind)
    stats = {}
    t0 = time.time()
    for name, p, kind, fix in selected:
        mask, value = pat(p)
        valid = 0; tries = 0; fault = 0
        seen = set()
        while valid < args.words and tries < args.words * 60:
            tries += 1
            w = value | (rng.getrandbits(32) & ~mask)
            if fix: w = fix(w, rng)
            if w in seen: continue
            seen.add(w)
            if unpredictable(name, w): continue
            try:
                emu.run(make_state(rng, kind, w))
            except UcError:
                fault += 1; continue
            words.append((name, w, kind)); valid += 1
        stats[name] = dict(valid=valid, tries=tries, tested=0, mismatches=0, unsupported=0)
    for n, w in FIXED.items():
        if re.search(args.families, n) or args.families == '.*':
            words.append((n, w, 'int')); stats[n] = dict(valid=1, tries=1, tested=0, mismatches=0, unsupported=0)
    print('generated %d valid encodings in %.0fs' % (len(words), time.time() - t0))
    gen = os.path.join(args.work, 'gen')
    os.makedirs(gen, exist_ok=True)
    for f in os.listdir(gen): os.remove(os.path.join(gen, f))
    with open(os.path.join(args.work, 'words.txt'), 'w') as f:
        for name, w, kind in words: f.write('%08x %x\n' % (w, PC))
    sh([args.nxgen, '--test-words', os.path.join(args.work, 'words.txt'), gen])
    build = os.path.join(args.work, 'build')
    wrap = args.wrap.split() if args.wrap else []
    sh(wrap + ['cmake', '-S', args.root, '-B', build, '-DCMAKE_BUILD_TYPE=Release', '-DNXRT_DIFFTEST_GEN_DIR=' + gen], stdout=subprocess.DEVNULL)
    t1 = time.time()
    sh(wrap + ['cmake', '--build', build, '--target', 'difftest_run', '-j', str(args.jobs)], stdout=subprocess.DEVNULL)
    print('compiled harness in %.0fs' % (time.time() - t1))
    # states and unicorn reference
    cases = []   # (word index, state, unicorn result)
    skipped = 0
    for idx, (name, w, kind) in enumerate(words):
        for _ in range(args.states):
            s = make_state(rng, kind, w)
            try:
                r = emu.run(s)
            except UcError:
                skipped += 1; continue
            cases.append((idx, s, r))
    inp = os.path.join(args.work, 'in.bin'); outp = os.path.join(args.work, 'out.bin')
    with open(inp, 'wb') as f:
        f.write(struct.pack('<I', len(cases)))
        for idx, s, r in cases:
            f.write(struct.pack('<I', idx)); f.write(pack_state(s))
    res = subprocess.run([os.path.join(build, 'difftest_run'), inp, outp], stderr=subprocess.PIPE, text=True, timeout=1800)
    if res.returncode != 0:
        print('harness failed:', res.returncode, res.stderr[-2000:]); return 1
    data = open(outp, 'rb').read()
    shown = {}
    total_bad = 0
    for k, (idx, s, r) in enumerate(cases):
        ours = unpack_state(data[k * STATE_SIZE:(k + 1) * STATE_SIZE])
        s = cases[k][1]
        name, w, kind = words[idx]
        st = stats[name]; st['tested'] += 1
        if ours['status'] == 1:
            st['unsupported'] += 1
            if shown.get(('u', name), 0) < 2:
                shown[('u', name)] = shown.get(('u', name), 0) + 1
                print('UNSUPPORTED %s %08x %s' % (name, w, dis(w)))
            continue
        d = diff(r, ours, w)
        if d:
            st['mismatches'] += 1; total_bad += 1
            if shown.get(name, 0) < 3:
                shown[name] = shown.get(name, 0) + 1
                print('MISMATCH %s %08x  %s' % (name, w, dis(w)))
                print('    inputs: ' + inputs_of(w, s))
                for line in d[:6]: print('    ' + line)
    print('\n%-24s %8s %8s %8s %8s' % ('family', 'encodings', 'cases', 'mismatch', 'unsupp'))
    tot = [0, 0, 0, 0]
    for name, st in stats.items():
        print('%-24s %8d %8d %8d %8d' % (name, st['valid'], st['tested'], st['mismatches'], st['unsupported']))
        tot[0] += st['valid']; tot[1] += st['tested']; tot[2] += st['mismatches']; tot[3] += st['unsupported']
    print('%-24s %8d %8d %8d %8d   (unicorn faults skipped: %d)' % ('TOTAL', *tot, skipped))
    return 0 if tot[2] == 0 and tot[3] == 0 else 1

if __name__ == '__main__':
    sys.exit(main())
