#!/usr/bin/env python3
"""spu_regions.py against spu_lifter.py on random SPU programs.

Each program is a few functions that call each other: integer and floating point arithmetic, shuffles, inserts, loads and
stores (aligned or not, by register, displacement and index), forward branches, counted loops, conditional returns. The
first one loads its registers from made-up data (floats of every size, edge cases, addresses, counts) and stores every
register at the end. Both lifts run on the same local store, and the whole local store must come out the same.

    python tools/test_spu_regions.py [programs] [first seed]        (needs clang and an x86-64 host with AVX2 and FMA)
"""
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
from spu_disasm import spu_decode  # noqa: E402

RR = {"a": 0x0C0, "sf": 0x040, "and": 0x0C1, "or": 0x041, "xor": 0x241, "nor": 0x049, "nand": 0x0C9, "andc": 0x2C1, "orc": 0x2C9,
      "eqv": 0x249, "ceq": 0x3C0, "cgt": 0x240, "clgt": 0x2C0, "fa": 0x2C4, "fs": 0x2C5, "fm": 0x2C6, "fcgt": 0x2C2, "fceq": 0x3C2,
      "fcmgt": 0x2CA, "fcmeq": 0x3CA, "shl": 0x05B, "rot": 0x058, "rotm": 0x059, "rotma": 0x05A, "rotqby": 0x1DC, "shlqby": 0x1DF,
      "rotqmby": 0x1DD, "mpy": 0x3C4, "mpyu": 0x3CC, "mpyh": 0x3C5, "ah": 0x0C8, "sfh": 0x048, "ceqb": 0x3D0, "ceqh": 0x3C8,
      "fi": 0x3D4, "cwx": 0x1D6, "cbx": 0x1D4, "cg": 0x0C2, "bg": 0x042, "cgth": 0x248, "mpyhh": 0x3C6, "addx": 0x340, "sfx": 0x341}
R1 = {"clz": 0x2A5, "xsbh": 0x2B6, "xshw": 0x2AE, "xswd": 0x2A6, "frest": 0x1B8, "frsqest": 0x1B9, "fsm": 0x1B4, "orx": 0x1F0,
      "gb": 0x1B0, "cntb": 0x2B4}
RI7 = {"shli": 0x07B, "roti": 0x078, "rotmi": 0x079, "rotmai": 0x07A, "rotqbyi": 0x1FC, "shlqbyi": 0x1FF, "rotqmbyi": 0x1FD,
       "cwd": 0x1F6, "cbd": 0x1F4, "chd": 0x1F5, "cdd": 0x1F7, "shlqbii": 0x1FB}
RI10 = {"ai": 0x1C, "sfi": 0x0C, "andi": 0x14, "ori": 0x04, "xori": 0x44, "ceqi": 0x7C, "cgti": 0x4C, "clgti": 0x5C, "mpyi": 0x74,
        "mpyui": 0x75, "ceqbi": 0x7E, "ceqhi": 0x7D, "ahi": 0x1D, "andbi": 0x16, "orbi": 0x06, "cgtbi": 0x4E, "clgtbi": 0x5E}
RI16 = {"il": 0x081, "ilh": 0x083, "ilhu": 0x082, "iohl": 0x0C1, "fsmbi": 0x065}
RRR = {"selb": 8, "shufb": 0xB, "mpya": 0xC, "fnms": 0xD, "fma": 0xE, "fms": 0xF}
RI8 = {"cflts": 0x1D8, "cfltu": 0x1D9, "csflt": 0x1DA, "cuflt": 0x1DB}

rr = lambda op, rt, ra, rb=0: op << 21 | rb << 14 | ra << 7 | rt                       # noqa: E731
ri10 = lambda op, rt, ra, i: op << 24 | (i & 0x3FF) << 14 | ra << 7 | rt              # noqa: E731
ri16 = lambda op, rt, i: op << 23 | (i & 0xFFFF) << 7 | rt                            # noqa: E731
ila = lambda rt, i: 0x21 << 25 | (i & 0x3FFFF) << 7 | rt                              # noqa: E731
rrr = lambda op, rt, ra, rb, rc: op << 28 | rt << 21 | rb << 14 | ra << 7 | rc        # noqa: E731
LQD, STQD, LQX, STQX = 0x34, 0x24, 0x1C4, 0x144
RDCH, WRCH = 0x00D, 0x10D
BR, BRSL, BRZ, BRNZ, BRHZ, BRHNZ, BI, BIZ = 0x064, 0x066, 0x040, 0x042, 0x044, 0x046, 0x1A8, 0x128

BASE, DATA, NBASES = 0x3000, 0x10000, 5
GEN = list(range(2, 60))                    # the registers programs compute with
BASES = list(range(60, 60 + NBASES))        # constant data addresses, never written
FLOATY = ["fa", "fs", "fm", "fma", "fms", "fnms", "fcgt", "fceq", "fcmgt"]


class Prog:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.w = []
        self.nf = self.r.randint(2, 5)
        self.calls = []                     # (index, function)
        self.start = [0] * self.nf
        self.hot = [self.r.choice(GEN) for _ in range(12)]
        for f in range(self.nf):
            while len(self.w) & 1:
                self.w.append(0x40200000)
            self.start[f] = len(self.w)
            self.func(f)
        for k, f in self.calls:
            self.w[k] = ri16(BRSL, 0, self.start[f] - k)

    def reg(self):
        return self.r.choice(self.hot) if self.r.random() < 0.7 else self.r.choice(GEN)

    def op(self):
        r, R = self.r, self.reg
        k = r.random()
        if k < 0.30:
            n = r.choice(FLOATY)
            self.w.append(rrr(RRR[n], R(), R(), R(), R()) if n in RRR else rr(RR[n], R(), R(), R()))
        elif k < 0.48:
            self.w.append(rr(RR[r.choice(list(RR))], R(), R(), R()))
        elif k < 0.53:
            self.w.append(rr(R1[r.choice(list(R1))], R(), R()))
        elif k < 0.63:
            i = r.choice([0, 4, 8, 12, 16, r.randrange(128)])
            self.w.append(rr(RI7[r.choice(list(RI7))], R(), R(), i & 127))
        elif k < 0.73:
            self.w.append(ri10(RI10[r.choice(list(RI10))], R(), R(), r.choice([0, 1, -1, 4, 15, -16, 31, r.randrange(-512, 512)])))
        elif k < 0.77:
            n = r.choice(list(RI16))
            self.w.append(ri16(RI16[n], R(), r.choice([0, 0xFFFF, 0xF000, 0x3F80, 0x7F7F, 0x8000, 0xFF00, r.randrange(65536)])))
        elif k < 0.79:
            self.w.append(ila(R(), r.choice([0x10203, 0x4050607, 0, 0x8090A0B & 0x3FFFF, r.randrange(1 << 18)])))
        elif k < 0.84:
            n = r.choice(["selb", "shufb", "mpya"])
            self.w.append(rrr(RRR[n], R(), R(), R(), R()))
        elif k < 0.86:
            n = r.choice(list(RI8))
            self.w.append(rr(0, R(), R()) | RI8[n] << 22 | r.choice([155, 173, 160, 150]) << 14)
        elif k < 0.92:
            self.load()
        elif k < 0.97:
            self.store()
        elif k < 0.976:
            # a channel: the runtime is called with the caller's rounding
            self.w.append(rr(WRCH, R(), 28) if r.random() < 0.6 else rr(RDCH, R(), 29))
        elif k < 0.988:
            # a compare and a select, the compiler's favourite pattern to spoil
            a, b, m = R(), R(), R()
            self.w += [rr(RR["fcgt"], m, a, b), rrr(RRR["selb"], R(), a, b, m)]
        else:
            # a scalar store: load, make the mask, insert, store
            b, d, t, m = r.choice(BASES), r.randrange(8), R(), R()
            o = r.randrange(4) * 4
            if m == t:
                m = (t - 2 + 1) % len(GEN) + 2
            self.w += [ri10(LQD, t, b, d), rr(RI7[r.choice(["cwd", "cwd", "cdd", "cbd", "chd"])], m, b, o), rrr(RRR["shufb"], t, R(), t, m), ri10(STQD, t, b, d)]

    def load(self):
        r, b, t = self.r, self.r.choice(BASES), self.reg()
        k = r.random()
        if k < 0.35:
            self.w.append(ri10(LQD, t, b, r.randrange(-8, 24)))
        elif k < 0.75:
            # an unaligned word: load, rotate by the address
            a = self.reg()
            self.w += [ri10(RI10["ai"], a, b, r.choice([0, 4, 8, 12, 3])), ri10(LQD, t, a, r.randrange(4)), rr(RR["rotqby"], self.reg(), t, a)]
        else:
            a = self.reg()
            self.w += [ri10(RI10["andi"], a, self.reg(), 0x1FC), rr(LQX, t, b, a)]

    def store(self):
        r, b, v = self.r, self.r.choice(BASES), self.reg()
        if r.random() < 0.6:
            self.w.append(ri10(STQD, v, b, r.randrange(-8, 24)))
        else:
            a = self.reg()
            self.w += [ri10(RI10["andi"], a, self.reg(), 0x1F0), rr(STQX, v, b, a)]

    def straight(self, n):
        for _ in range(n):
            self.op()

    def func(self, f):
        r = self.r
        self.w += [ri10(STQD, 0, 1, 1), ri10(STQD, 1, 1, -4), ri10(RI10["ai"], 1, 1, -64)]
        if f == 0:
            for k, b in enumerate(BASES):
                self.w.append(ila(b, DATA + 0x400 * k + r.choice([0, 0, 4, 8, 12, 16, 2])))
            self.w.append(ila(79, DATA + 0x4000))
            for g in GEN:
                self.w.append(ri10(LQD, g, 79, g))
        for _ in range(r.randint(2, 6)):
            k = r.random()
            if k < 0.35:
                # a forward branch over a stretch, sometimes two ways
                c = self.reg()
                self.w.append(0)
                at = len(self.w) - 1
                self.straight(r.randint(1, 25))
                op = r.choice([BRZ, BRNZ, BRHZ, BRHNZ])
                if r.random() < 0.5:
                    self.w.append(0)
                    els = len(self.w) - 1
                    self.w[at] = ri16(op, c, len(self.w) - at)
                    self.straight(r.randint(1, 20))
                    self.w[els] = ri16(BR, 0, len(self.w) - els)
                else:
                    self.w[at] = ri16(op, c, len(self.w) - at)
            elif k < 0.6:
                # a counted loop; its counter is one register nothing else writes
                n = 70 + f
                self.w.append(ri16(RI16["il"], n, r.randint(1, 5)))
                top = len(self.w)
                self.straight(r.randint(2, 30))
                if r.random() < 0.4:
                    self.w.append(0)
                    at = len(self.w) - 1
                    self.straight(r.randint(1, 8))
                    self.w[at] = ri16(r.choice([BRZ, BRNZ]), self.reg(), len(self.w) - at)
                self.w.append(ri10(RI10["ai"], n, n, -1))
                self.w.append(ri16(BRNZ, n, top - len(self.w)))
            elif k < 0.8 and f + 1 < self.nf:
                self.w.append(0)
                self.calls.append((len(self.w) - 1, r.randrange(f + 1, self.nf)))
            else:
                self.straight(r.randint(3, 40))
        if f and r.random() < 0.3:
            # a leaf's conditional return
            self.w += [ri10(RI10["ai"], 1, 1, 64), ri10(LQD, 0, 1, 1), rr(BIZ, self.reg(), 0), ri10(RI10["ai"], 1, 1, -64)]
            self.straight(r.randint(1, 10))
        if f == 0:
            self.w.append(ila(79, DATA + 0x5000))
            for g in GEN:
                self.w.append(ri10(STQD, g, 79, g))
        self.w += [ri10(RI10["ai"], 1, 1, 64), ri10(LQD, 0, 1, 1), rr(BI, 0, 0)]

    def elf(self):
        text = b"".join(struct.pack(">I", x) for x in self.w)
        hdr = bytes([0x7F]) + b"ELF" + bytes([1, 2, 1]) + bytes(9)
        hdr += struct.pack(">HHIIIIIHHHHHH", 2, 0x17, 1, BASE, 52, 0, 0, 52, 32, 1, 0, 0, 0)
        ph = struct.pack(">IIIIIIII", 1, 0x100, BASE, BASE, len(text), len(text), 5, 16)
        return (hdr + ph).ljust(0x100, b"\0") + text


HARNESS = r'''
#include "spu_region.h"
SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*) = 0;
int g_spu_ls_watch_n = 0; volatile int g_spu_direct = 1; uint8_t g_spu_stack_reset_hint[1024];
uint8_t spr_cov[0x10000]; uint64_t spr_slow_n;
void spu_direct_init(void) {}
void spu_ls_watch_slow(uint32_t l, int w, const uint8_t* p, uint32_t pc, uint32_t lr) { (void)l; (void)w; (void)p; (void)pc; (void)lr; }
void spu_register_function(uint32_t a, void (*f)(spu_context*)) { (void)a; (void)f; }
static uint64_t s_ch, s_chn;
static void mode(void) { if (_mm_getcsr() & 0xE040) { puts("the runtime was called with the region's rounding"); exit(4); } }
void spu_wrch(spu_context* c, uint32_t ch, u128 v) { (void)c; mode(); s_ch = (s_ch ^ v._u32[0] ^ (uint64_t)ch << 40) * 0x100000001B3ull + 1; s_chn++; }
u128 spu_rdch(spu_context* c, uint32_t ch) { u128 r; (void)c; (void)ch; mode(); for (int i = 0; i < 4; i++) r._u32[i] = (uint32_t)(0x3F800000u + s_chn * 0x10001u * (unsigned)(i + 1)); s_chn++; return r; }
uint32_t spu_rchcnt(spu_context* c, uint32_t ch) { (void)c; (void)ch; abort(); }
void spu_stop(spu_context* c) { (void)c; abort(); }
void spu_halt(spu_context* c) { (void)c; abort(); }
void spu_img_restore(spu_context* c, int32_t i) { c->image_id = i; }
void spu_indirect_branch(spu_context* c) { (void)c; abort(); }
void spu_indirect_branch_mt(spu_context* c) { (void)c; abort(); }
void spu_drain_call(spu_context* c, uint32_t ret) {
    while (g_spu_trampoline_fn) { void (*f)(spu_context*) = g_spu_trampoline_fn; g_spu_trampoline_fn = 0; f(c); }
    if ((c->pc & SPU_LS_MASK) != ret) { printf("returned to %X, not %X\n", c->pc, ret); exit(3); }
}
static uint64_t s;
static uint64_t rr(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static uint32_t word(int k) {
    const uint64_t r = rr();
    static const uint32_t e[] = { 0, 0x80000000, 1, 0x13, 0x807FFFFF, 0x800000, 0x3F800000, 0xBF800000, 0x3F7FFFFF, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7FFFFFFF, 0xFFFFFFFF };
    switch (k) {
    case 0: return (uint32_t)r; case 1: return e[r % 16]; case 2: return (uint32_t)(r % 64);
    case 3: return (uint32_t)(r & 0x807FFFFF) | (uint32_t)(1 + (r >> 40) % 254) << 23;
    case 4: return (uint32_t)(r & 0x80000000) | (uint32_t)(120 + (r >> 40) % 14) << 23 | ((uint32_t)(r >> 8) & 0x7F0000);
    case 5: return 0x10000 + (uint32_t)(r & 0xFFC);
    default: return (uint32_t)(r & 0x807FFFFF) | (uint32_t)(117 + (r >> 40) % 20) << 23; }
}
void PRE(spu_func_00003000)(spu_context*);
int PRE(region_hook_03000)(spu_context*);
extern const uint8_t g_text[]; extern const unsigned g_text_n;
int main(int argc, char** argv) {
    const int runs = argc > 1 ? atoi(argv[1]) : 50; long bad = 0;
    static uint8_t ls0[SPU_LS_SIZE], ls1[SPU_LS_SIZE];
    spu_context* c = _mm_malloc(sizeof *c, 64);
    for (int k = 0; k < runs; k++) {
        s = 0x9E3779B97F4A7C15ull * (uint64_t)(k + 1) ^ 0x1234567; rr(); rr();
        memset(ls0, 0, sizeof ls0); memcpy(ls0 + 0x3000, g_text, g_text_n);
        const int mode = k % 3;         /* tame floats, everything, everything with addresses */
        for (uint32_t a = 0xFF00; a < 0x16000; a += 4) { uint32_t w = __builtin_bswap32(word(mode ? (int)(rr() >> 33) % 8 : 4 + (int)(rr() >> 33) % 3)); memcpy(ls0 + a, &w, 4); }
        uint64_t ch0 = 0;
        for (int v = 0; v < 2; v++) {
            memset(c, 0, sizeof *c); c->ls = c->ls_store; memcpy(c->ls, ls0, SPU_LS_SIZE);
            c->gpr[0] = spu_link(0x100); c->gpr[1] = spu_splat_u32(0x3C000); c->host_depth = 1; c->pc = 0x3000; g_spu_regions = v;
            for (int i = 2; i < 128; i++) for (int j = 0; j < 4; j++) c->gpr[i]._u32[j] = 0xC0DE0000u + (uint32_t)i;
            _mm_setcsr(0x1F80); s_ch = s_chn = 0;
            if (v) { if (!PRE(region_hook_03000)(c)) { puts("the region did not run"); return 2; } if (g_spu_trampoline_fn) spu_drain_call(c, 0x100); }
            else { PRE(spu_func_00003000)(c); spu_drain_call(c, 0x100); }
            if (_mm_getcsr() & 0xE040) { puts("MXCSR was not put back"); return 2; }
            if ((c->pc & SPU_LS_MASK) != 0x100) { printf("ended at %X\n", c->pc); return 2; }
            if (!v) { memcpy(ls1, c->ls, SPU_LS_SIZE); ch0 = s_ch; } else if (ch0 != s_ch) { bad++; printf("run %d: other channel writes\n", k); }
        }
        if (memcmp(ls1, c->ls, SPU_LS_SIZE)) { if (bad++ < 3) for (uint32_t a = 0; a < SPU_LS_SIZE; a += 4) if (memcmp(ls1 + a, c->ls + a, 4)) {
            printf("run %d: LS %05X: %02X%02X%02X%02X, region %02X%02X%02X%02X\n", k, a, ls1[a], ls1[a+1], ls1[a+2], ls1[a+3], c->ls[a], c->ls[a+1], c->ls[a+2], c->ls[a+3]); break; } }
    }
    int cov = 0; for (int i = 0; i < 0x10000; i++) cov += spr_cov[i];
    printf("%d runs, %ld different, %d blocks, %llu exact stretches\n", runs, bad, cov, (unsigned long long)spr_slow_n);
    return bad != 0;
}
'''


def check_encoder():
    for t, mk in ((RR, lambda o: rr(o, 1, 2, 3)), (R1, lambda o: rr(o, 1, 2)), (RI7, lambda o: rr(o, 1, 2, 3)), (RI10, lambda o: ri10(o, 1, 2, 3)),
                  (RI16, lambda o: ri16(o, 1, 3)), (RRR, lambda o: rrr(o, 1, 2, 3, 4)), (RI8, lambda o: o << 22 | 155 << 14 | 2 << 7 | 1)):
        for n, o in t.items():
            got = spu_decode(mk(o), 0x3000)
            got = got.mnemonic
            assert got == n, (n, got)


def main():
    clang = os.environ.get("CLANG") or shutil.which("clang") or "C:/Program Files/LLVM/bin/clang.exe"
    if not os.path.exists(clang):
        print("SKIP: no clang")
        return 0
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 6
    first = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    check_encoder()
    inc = ["-I" + os.path.join(ROOT, "runtime", "spu"), "-I" + os.path.join(ROOT, "include")]
    base = [clang, "-c", "-fno-strict-aliasing", "-w", "-D_CRT_SECURE_NO_WARNINGS", "-mavx2", "-mfma", "-DSPU_REGION_COVER", "-DPRE(x)=t_##x"] + inc
    fails = 0
    tmp = tempfile.mkdtemp(prefix="spu_regions_")
    keep = False
    try:
        with open(tmp + "/h.c", "w") as f:
            f.write(HARNESS)
        subprocess.run(base + ["-O1", tmp + "/h.c", "-o", tmp + "/h.o"], check=True)
        for seed in range(first, first + n):
            p = Prog(seed)
            open(tmp + "/p.elf", "wb").write(p.elf())
            text = b"".join(struct.pack(">I", x) for x in p.w)
            with open(tmp + "/t.c", "w") as f:
                f.write("const unsigned char g_text[] = {%s};\nconst unsigned g_text_n = sizeof g_text;\n" % ",".join(map(str, text)))
            q = subprocess.run([sys.executable, os.path.join(HERE, "spu_lifter.py"), "--auto-functions", tmp + "/p.elf", "--symbol-prefix", "t_", "-o", tmp], capture_output=True, text=True)
            g = subprocess.run([sys.executable, os.path.join(HERE, "spu_regions.py"), tmp + "/p.elf", "--symbol-prefix", "t_", "-o", tmp + "/r.c"], capture_output=True, text=True)
            if q.returncode or g.returncode:
                print("seed %d: lift failed\n%s%s" % (seed, q.stderr[-800:], g.stderr[-800:]))
                fails += 1
                continue
            src = open(tmp + "/spu_recomp.c").read().replace("../../runtime/spu/", "")
            open(tmp + "/spu_recomp.c", "w").write(src)
            hd = open(tmp + "/spu_recomp.h").read().replace("../../runtime/spu/", "")
            open(tmp + "/spu_recomp.h", "w").write(hd)
            subprocess.run(base + ["-O1", "-I" + tmp, tmp + "/spu_recomp.c", "-o", tmp + "/l.o"], check=True)
            subprocess.run(base + ["-O2", "-frounding-math", "-ffp-contract=off", tmp + "/r.c", "-o", tmp + "/r.o"], check=True)
            subprocess.run(base + ["-O0", tmp + "/t.c", "-o", tmp + "/t.o"], check=True)
            exe = tmp + "/t.exe"
            subprocess.run([clang, "-o", exe, tmp + "/h.o", tmp + "/l.o", tmp + "/r.o", tmp + "/t.o"], check=True)
            o = subprocess.run([exe, "60"], capture_output=True, text=True)
            ok = o.returncode == 0
            if not ok or n <= 10:
                print("seed %d (%d instructions, %d functions): %s%s" % (seed, len(p.w), p.nf, "" if ok else "FAIL ", o.stdout.strip() or "exit %d" % o.returncode), flush=True)
            fails += not ok
        print("test_spu_regions: %d programs, %d failed" % (n, fails))
    finally:
        if not keep:
            shutil.rmtree(tmp, ignore_errors=True)
    return fails != 0


if __name__ == "__main__":
    sys.exit(main())
