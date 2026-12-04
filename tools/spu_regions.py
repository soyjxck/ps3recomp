#!/usr/bin/env python3
"""
SPU region compiler -- whole SPU functions as C functions with registers in
C locals (runtime/spu/spu_region.h).

spu_lifter.py turns every branch target into a C function that works on the
register file in the context. That is what makes any entry, any interrupt and
any indirect branch possible, and what makes it slow: every instruction loads
its operands from memory and stores its result there, nothing is known from
one block to the next, and single precision is computed in double precision
and checked.

This tool compiles the functions of an image a second time:

  * a function is everything reachable from a call target (brsl) without
    calling or returning; branches inside it are gotos;
  * registers are C locals. They are written to the context before a call for
    what the callee may read, and at a return for what any caller may read
    (a liveness analysis over the whole image);
  * single precision is the host's, under round toward zero
    (spu_region.h says why that is exact, and when it is not). The results of
    a stretch of code are checked together, before anything that was computed
    from them is stored, branched on or handed on; if one of them is out of
    range, the stretch is computed again with the exact integer forms;
  * the constants of the program's read-only segment are C constants. A
    region's entry compares them with the local store first;
  * calls, channel commands, stops and indirect branches leave through the
    same runtime functions as the lifted code, with MXCSR put back.

The lifted code stays. Each region function has a hook, called first thing in
the lifted function at the same address (apply_native_hooks in
build_spu_workloads.py): it runs the region and returns 1, or returns 0 when
it cannot (PS3_SPU_REGIONS=0, no AVX2/FMA in the build, different constants,
no host frame to return to).

A function with anything this tool does not know is left to the lifted code,
and so are calls to it.

    python spu_regions.py <image.elf> --symbol-prefix P_ --output spu_regions.c
           [--extra-funcs A,B] [--only A,B] [--report file.json]
"""
import argparse
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from spu_disasm import disassemble_spu, CHANNEL_NAMES                  # noqa: E402
from find_spu_functions import detect_functions, parse_elf, text_image  # noqa: E402
import spu_lifter                                                       # noqa: E402

COND = {"brz", "brnz", "brhz", "brhnz"}
CRET = {"biz", "binz", "bihz", "bihnz"}
FP = {"fa", "fs", "fm", "fma", "fms", "fnms"}
FCMP = {"fcgt", "fceq", "fcmgt", "fcmeq"}
SKIP = {"nop", "lnop", "hbr", "hbra", "hbrr", "fscrwr", "mtspr"}
HALT = {"hgti", "hlgti", "heqi", "hgt", "hlgt", "heq"}
STAGE = {"MFC_LSA": "mfc_lsa = {}", "MFC_EAH": "mfc_eah = {}", "MFC_EAL": "mfc_eal = {}",
         "MFC_Size": "mfc_size = {}", "MFC_TagID": "mfc_tag = {} & 0x1Fu", "MFC_WrTagMask": "mfc_tag_mask = {}"}
# results whose every 32-bit lane is all ones or all zeros
WMASK = {"ceq", "cgt", "clgt", "ceqi", "cgti", "clgti", "fcgt", "fceq", "fcmgt", "fcmeq", "fsm"}
# helpers of spu_helpers.h that depend on the rounding mode: not for region code
ROUNDED = {"dfa", "dfs", "dfm", "dfma", "dfms", "dfnms", "dfnma", "frds"}
UNKNOWN = {"fscrrd", "mfspr"}

OP_RE = re.compile(r"^ctx->gpr\[(\d+)\] = spu_(\w+)\((.*)\);$")
REG_RE = re.compile(r"^ctx->gpr\[(\d+)\]$")
ALLR = frozenset(range(128))


# A live set is an integer: four bits a register, one for each 32-bit lane somebody reads.
def lm(r, lanes=15):
    return lanes << (4 * r)


def lget(live, r):
    return live >> (4 * r) & 15


def lregs(live):
    return [r for r in range(128) if live >> (4 * r) & 15]


def lmask(regs):
    v = 0
    for r in regs:
        v |= 15 << (4 * r)
    return v


LALL = (1 << 512) - 1
# what code reached through a pointer may read of its caller's registers: link, stack, arguments, the preserved ones
ARGS = lmask([0, 1] + list(range(3, 13)) + list(range(80, 128)))


def sx(v, n):
    return v - (1 << n) if v & (1 << (n - 1)) else v


def btarget(i):
    v = sx((i.raw >> 7) & 0xFFFF, 16) << 2
    return (v if i.mnemonic in ("bra", "brasl") else i.addr + v) & 0x3FFFC


class Op:
    """One instruction. kind: op, ld, st, rdch, rchcnt, wrch, halt, fence, call, icall, stop"""
    __slots__ = ("addr", "kind", "name", "d", "src", "imm", "x", "mask", "ins", "dead")

    def __init__(self, addr, kind, name="", d=None, src=(), imm=None, x=None):
        self.addr, self.kind, self.name, self.d, self.src, self.imm, self.x = addr, kind, name, d, tuple(src), imm, x
        self.mask = None            # shufb: its mask, when that is a constant
        self.dead = frozenset()     # a call: the registers it leaves without a value (find_dead)
        self.ins = None             # shufb: "w", "d", "h", "b" when the mask was made by cwd, cdd, chd, cbd in this block


class Block:
    def __init__(self, start):
        self.start = start
        self.ops = []
        self.term = None          # ("goto", t) ("if", cond, reg, t, f) ("ret", reg) ("cret", cond, reg, linkreg, f) ("tail", f) ("stop",) ("leave", reg)
        self.succ = []


class Reject(Exception):
    pass


class Image:
    def __init__(self, elf, prefix, extra):
        buf = open(elf, "rb").read()
        self.prefix = prefix
        bounds, _ = detect_functions(buf)
        phs = parse_elf(buf)["phs"]
        data, base = text_image(buf, phs)
        self.base, self.end = base, base + len(data)
        self.data = data
        insns = disassemble_spu(data, base)
        self.ins = {i.addr: i for i in insns}
        self.lifter = spu_lifter.SPULifter(prefix=prefix)
        bset = sorted(set(bounds))
        for a in extra:
            out = []
            hit = False
            for s, e in bset:
                if s < a < e:
                    out += [(s, a), (a, e)]
                    hit = True
                else:
                    out.append((s, e))
            if not hit and not any(s == a for s, _ in bset):
                out.append((a, min([s for s, _ in bset if s > a] + [self.end])))
            bset = sorted(set(out))
        self.lifter.bi_r0_jump = spu_lifter.compute_bi_r0_jumps(insns, bset)
        self.lifter.link_return = spu_lifter.compute_link_returns(insns, bset)
        self.fake = spu_lifter.LiftedFunction(name="x", start_addr=0, end_addr=0x40000)
        # the program segment is read-only: bytes of it that a load reads are constants
        self.ro = (base, self.end)

    def ro_quad(self, a):
        a &= 0x3FFF0
        if self.ro[0] <= a and a + 16 <= self.ro[1]:
            b = self.data[a - self.base:a - self.base + 16]
            return tuple(int.from_bytes(b[k:k + 4], "big") for k in (0, 4, 8, 12))
        return None

    def decode(self, i):
        """An Op for a straight-line instruction, None for one with no effect, "branch" for the rest."""
        mn, a, raw = i.mnemonic, i.addr, i.raw
        rt, ra, rb = raw & 0x7F, (raw >> 7) & 0x7F, (raw >> 14) & 0x7F
        if mn in SKIP:
            return None
        if mn in COND or mn in CRET or mn in ("br", "bra", "bi", "iret", "stop", "stopd"):
            return "branch"
        if mn in ("brsl", "brasl"):
            t = btarget(i)
            if t == a + 4:
                return Op(a, "op", "link", rt, (), a + 4)
            if t == a:
                raise Reject("self call at %X" % a)
            return Op(a, "call", "", rt, (), t)
        if mn == "bisl":
            return Op(a, "icall", "", rt, (ra,), None, raw)
        if mn == "bisled":
            raise Reject("bisled at %X" % a)
        if mn in ("sync", "dsync", "syncc"):
            return Op(a, "fence")
        if mn in HALT:
            i10 = sx((raw >> 14) & 0x3FF, 10)
            if mn in ("hgti", "hlgti", "heqi"):
                return Op(a, "halt", mn, None, (ra,), i10)
            return Op(a, "halt", mn, None, (ra, rb))
        if mn in ("lqd", "stqd"):
            d = sx((raw >> 14) & 0x3FF, 10) << 4
            return Op(a, "ld", "", rt, (ra,), d) if mn == "lqd" else Op(a, "st", "", None, (rt, ra), d)
        if mn in ("lqx", "stqx"):
            return Op(a, "ld", "", rt, (ra, rb), 0) if mn == "lqx" else Op(a, "st", "", None, (rt, ra, rb), 0)
        if mn in ("lqa", "lqr", "stqa", "stqr"):
            v = sx((raw >> 7) & 0xFFFF, 16) << 2
            e = (v if mn in ("lqa", "stqa") else a + v) & 0x3FFF0
            return Op(a, "ld", "", rt, (), e) if mn in ("lqa", "lqr") else Op(a, "st", "", None, (rt,), e)
        if mn in ("rdch", "rchcnt", "wrch"):
            text = self.lifter._translate(i, self.fake)
            m = re.match(r"^ctx->gpr\[(\d+)\] = spu_rdch\(ctx, (\w+)\);$", text)
            if m:
                return Op(a, "rdch", m.group(2), int(m.group(1)))
            m = re.match(r"^ctx->gpr\[(\d+)\] = spu_pref_u32\(spu_rchcnt\(ctx, (\w+)\)\);$", text)
            if m:
                return Op(a, "rchcnt", m.group(2), int(m.group(1)))
            m = re.match(r"^spu_wrch\(ctx, (\w+), ctx->gpr\[(\d+)\]\);$", text)
            if m:
                return Op(a, "wrch", m.group(1), None, (int(m.group(2)),))
            raise Reject("channel op at %X: %s" % (a, text))
        text = self.lifter._translate(i, self.fake)
        m = OP_RE.match(text or "")
        if not m:
            raise Reject("%s at %X" % (mn, a))
        name = m.group(2)
        src, imm = [], None
        for t in [x.strip() for x in m.group(3).split(",")] if m.group(3).strip() else []:
            r = REG_RE.match(t)
            if r:
                if imm is not None:
                    raise Reject("%s at %X: operands" % (mn, a))
                src.append(int(r.group(1)))
            else:
                try:
                    imm = int(t, 0)
                except ValueError:
                    raise Reject("%s at %X: %s" % (mn, a, t))
        if name in UNKNOWN:
            raise Reject("%s at %X" % (name, a))
        d = int(m.group(1))
        # moves
        if (name in ("ori", "ai", "xori") and imm == 0) or (name in ("shlqbyi", "rotqbyi", "shli", "roti", "rotmi", "rotmai", "rotqmbyi", "shlqbii", "rotqbii", "rotqmbii") and imm == 0):
            return Op(a, "op", "mov", d, src)
        if name in ("or", "and") and len(src) == 2 and src[0] == src[1]:
            return Op(a, "op", "mov", d, src[:1])
        return Op(a, "op", name, d, src, imm)

    def function(self, entry, entries):
        """The blocks of the function at `entry`; branches to another function's entry are tail calls."""
        blocks = {}
        leaders = {entry}
        seen = {}
        work = [entry]
        # first pass: reachable instructions and leaders
        reach = set()
        while work:
            a = work.pop()
            while a in self.ins and a not in reach:
                if a != entry and a in entries and a in leaders and a not in reach:
                    break                                   # another function's entry
                reach.add(a)
                i = self.ins[a]
                mn = i.mnemonic
                if mn in COND:
                    t = btarget(i)
                    leaders |= {t, a + 4}
                    work.append(t)
                elif mn in ("br", "bra"):
                    t = btarget(i)
                    if t == a:
                        break
                    leaders.add(t)
                    work.append(t)
                    break
                elif mn in CRET:
                    leaders.add(a + 4)
                elif mn in ("bi", "iret", "stop", "stopd"):
                    break
                a += 4
                if a in entries:
                    leaders.add(a)
            if a not in self.ins:
                raise Reject("runs off the code at %X" % a)
        # second pass: blocks
        todo = [entry]
        while todo:
            s = todo.pop()
            if s in blocks:
                continue
            if s != entry and s in entries:
                b = Block(s)
                b.term = ("tail", s)
                blocks[s] = b
                continue
            b = Block(s)
            blocks[s] = b
            a = s
            while True:
                if a not in self.ins:
                    raise Reject("runs off the code at %X" % a)
                if a != s and a in leaders:
                    b.term = ("goto", a)
                    b.succ = [a]
                    break
                i = self.ins[a]
                op = self.decode(i)
                mn = i.mnemonic
                if op is None:
                    a += 4
                    continue
                if op != "branch":
                    b.ops.append(op)
                    a += 4
                    continue
                if i.raw & 0xC0000 and mn in ("bi", "iret", *CRET):
                    raise Reject("interrupt enable/disable at %X" % a)
                if mn in COND:
                    t = btarget(i)
                    b.term = ("if", mn[2:], i.raw & 0x7F, t, a + 4)
                    b.succ = [t, a + 4]
                elif mn in ("br", "bra"):
                    t = btarget(i)
                    if t == a:
                        raise Reject("trap at %X" % a)
                    if t == s and not b.ops:
                        b.term = ("spin",)                  # nops and a branch back: the lifter makes it a halt
                    else:
                        b.term = ("goto", t)
                        b.succ = [t]
                elif mn in CRET:
                    cr, lr = i.raw & 0x7F, (i.raw >> 7) & 0x7F
                    if (lr == 0 and a not in self.lifter.bi_r0_jump) or a in self.lifter.link_return:
                        b.term = ("cret", mn[2:], cr, lr, a + 4)
                        b.succ = [a + 4]
                    else:
                        raise Reject("computed conditional jump at %X" % a)
                elif mn == "bi":
                    lr = (i.raw >> 7) & 0x7F
                    if (lr == 0 and a not in self.lifter.bi_r0_jump) or a in self.lifter.link_return:
                        b.term = ("ret", lr)
                    else:
                        b.term = ("leave", lr)
                elif mn == "stop":
                    code = i.raw & 0x3FFF
                    if code in spu_lifter.LV2_RESUMING_STOPS:
                        raise Reject("resuming stop at %X" % a)
                    b.term = ("stop", code)
                else:
                    raise Reject("%s at %X" % (mn, a))
                break
            todo += b.succ
        return blocks


# ---------------------------------------------------------------------------
# constants
# ---------------------------------------------------------------------------
M32 = 0xFFFFFFFF


def fold(name, args, imm):
    """The constant result (4 words) of an op on constants, or None."""
    if name == "mov":
        return args[0]
    if name == "il":
        return (imm & M32,) * 4
    if name == "ila":
        return (imm & 0x3FFFF,) * 4
    if name == "ilh":
        v = imm & 0xFFFF
        return (v << 16 | v,) * 4
    if name == "ilhu":
        return ((imm & 0xFFFF) << 16,) * 4
    if name == "iohl":
        return tuple(w | (imm & 0xFFFF) for w in args[0])
    if name == "fsmbi":
        out = []
        for k in range(4):
            w = 0
            for b in range(4):
                w = w << 8 | (0xFF if (imm & 0xFFFF) >> (15 - (4 * k + b)) & 1 else 0)
            out.append(w)
        return tuple(out)
    if name == "link":
        return (imm, 0, 0, 0)
    if name == "ai":
        return tuple((w + imm) & M32 for w in args[0])
    if name == "ori":
        return tuple(w | (imm & M32) for w in args[0])
    if name == "andi":
        return tuple(w & (imm & M32) for w in args[0])
    if name == "xori":
        return tuple(w ^ (imm & M32) for w in args[0])
    if name == "a":
        return tuple((x + y) & M32 for x, y in zip(*args))
    if name == "sf":
        return tuple((y - x) & M32 for x, y in zip(*args))
    if name == "or":
        return tuple(x | y for x, y in zip(*args))
    if name == "and":
        return tuple(x & y for x, y in zip(*args))
    if name == "shli":
        s = imm & 0x3F
        return tuple((w << s) & M32 if s < 32 else 0 for w in args[0])
    if name in ("rotqbyi", "shlqbyi"):
        v = args[0][0] << 96 | args[0][1] << 64 | args[0][2] << 32 | args[0][3]
        if name == "rotqbyi":
            s = 8 * (imm & 15)
            v = (v << s | v >> (128 - s)) & ((1 << 128) - 1) if s else v
        else:
            s = 8 * (imm & 31)
            v = (v << s) & ((1 << 128) - 1)
        return tuple(v >> k & M32 for k in (96, 64, 32, 0))
    if name in ("cwd", "cbd", "chd", "cdd"):
        s = (args[0][0] + imm) & 15
        n = {"cwd": 4, "cbd": 1, "chd": 2, "cdd": 8}[name]
        s &= ~(n - 1)
        m = list(range(16, 32))
        first = {4: 0, 1: 3, 2: 2, 8: 0}[n]
        for k in range(n):
            m[s + k] = first + k
        return tuple(m[4 * k] << 24 | m[4 * k + 1] << 16 | m[4 * k + 2] << 8 | m[4 * k + 3] for k in range(4))
    return None


def wordmask(c):
    """A shufb mask of whole words: the list of four word numbers (0..7), None otherwise."""
    out = []
    for w in c:
        b = [w >> 24 & 255, w >> 16 & 255, w >> 8 & 255, w & 255]
        if b[0] & 3 or b[0] >= 32 or b != [b[0] + k for k in range(4)]:
            return None
        out.append(b[0] >> 2)
    return out


# ---------------------------------------------------------------------------
# which lanes of its sources an op reads
# ---------------------------------------------------------------------------
LANEWISE = {
    "a", "sf", "and", "or", "xor", "nor", "nand", "andc", "orc", "eqv", "ceq", "cgt", "clgt", "ai", "sfi", "andi", "ori", "xori",
    "ceqi", "cgti", "clgti", "shli", "rotmi", "rotmai", "roti", "shl", "rot", "rotm", "rotma", "mpy", "mpyu", "mpyh", "mpyhh",
    "mpyhhu", "mpys", "mpyi", "mpyui", "fa", "fs", "fm", "fma", "fms", "fnms", "fcgt", "fceq", "fcmgt", "fcmeq", "selb", "fi",
    "frest", "frsqest", "cflts", "cfltu", "csflt", "cuflt", "clz", "cntb", "xsbh", "xshw", "ah", "sfh", "ahi", "sfhi", "ceqb",
    "ceqh", "ceqbi", "ceqhi", "cgth", "cgtb", "clgth", "clgtb", "cgthi", "cgtbi", "clgthi", "clgtbi", "addx", "sfx", "cg", "bg",
    "cgx", "bgx", "mpya", "mpyhha", "mpyhhau", "iohl", "sumb", "absdb", "avgb", "andhi", "andbi", "orhi", "orbi", "xorhi", "xorbi",
    "shlh", "roth", "rothm", "rothma", "shlhi", "rothi", "rotmhi", "rotmahi", "rothmi", "mov"}
LANE0 = {"fsm", "fsmh", "fsmb", "cwd", "cdd", "cbd", "chd", "cwx", "cdx", "cbx", "chx"}
QUADV = {"shlqby", "rotqby", "shlqbybi", "rotqbybi", "rotqmby", "rotqmbybi", "shlqbi", "rotqbi", "rotqmbi"}
# ops that work on a vector even when only one lane is read
VECUSE = FP | FCMP | {"fi", "frest", "frsqest", "cflts", "cfltu", "csflt", "cuflt"}


def qbyte_map(name, imm):
    """rotqbyi/shlqbyi/rotqmbyi: the source byte of each result byte, None for a zero."""
    out = []
    for i in range(16):
        if name == "rotqbyi":
            out.append((i + imm) & 15)
        elif name == "shlqbyi":
            k = i + (imm & 31)
            out.append(k if k < 16 else None)
        else:
            k = i - ((0 - imm) & 31)
            out.append(k if k >= 0 else None)
    return out


def shuf_lanes(c, d):
    """Constant shufb mask c, result lanes d: the lanes read of the two sources."""
    a = b = 0
    for k in range(4):
        if not d >> k & 1:
            continue
        for s in (c[k] >> 24 & 255, c[k] >> 16 & 255, c[k] >> 8 & 255, c[k] & 255):
            if s & 0x80:
                continue
            s &= 31
            if s < 16:
                a |= 1 << (s >> 2)
            else:
                b |= 1 << ((s - 16) >> 2)
    return a, b


def src_lanes(o, d):
    """[(register, lanes)] an op reads when lanes d of its result are read."""
    n, src = o.name, o.src
    if o.kind == "ld":
        return [(r, 1) for r in src]
    if n in LANEWISE:
        return [(r, d) for r in src]
    if n in LANE0:
        return [(r, 1) for r in src]
    if n in QUADV:
        return [(src[0], 15), (src[1], 1)]
    if n in ("rotqbyi", "shlqbyi", "rotqmbyi"):
        m = qbyte_map(n, o.imm)
        s = 0
        for k in range(4):
            if d >> k & 1:
                for b in range(4):
                    x = m[4 * k + b]
                    if x is not None:
                        s |= 1 << (x >> 2)
        return [(src[0], s)]
    if n == "shufb":
        if o.mask is not None:
            a, b = shuf_lanes(o.mask, d)
            return [(src[0], a), (src[1], b)]
        if o.ins is not None:
            return [(src[0], 3 if o.ins == "d" else 1), (src[1], d), (src[2], d)]
        return [(src[0], 15), (src[1], 15), (src[2], d)]
    return [(r, 15) for r in src]


# ---------------------------------------------------------------------------
# analysis
# ---------------------------------------------------------------------------
class Func:
    def __init__(self, entry, blocks):
        self.entry = entry
        self.blocks = blocks
        self.use = 0
        self.may = frozenset()
        self.must = ALLR
        self.lo = 0
        self.calls = set()
        self.tails = set()
        self.icalls = False
        self.leaves = any(b.term[0] == "leave" for b in blocks.values())
        for b in blocks.values():
            for o in b.ops:
                if o.kind == "call":
                    self.calls.add(o.imm)
                if o.kind == "icall":
                    self.icalls = True
            if b.term[0] == "tail":
                self.tails.add(b.term[1])


def term_live(t):
    if t[0] == "if":
        return lm(t[2], 1)
    if t[0] in ("ret", "leave"):
        return lm(t[1], 1)
    if t[0] == "cret":
        return lm(t[2], 1) | lm(t[3], 1)
    return 0


class Program:
    def __init__(self, img, entries, indirect, abi=False):
        self.abi = abi
        self.img = img
        self.indirect = indirect
        self.entries = set(entries)
        self.funcs = {}
        self.bad = {}
        work = list(entries)
        done = set()
        while work:
            e = work.pop()
            if e in done:
                continue
            done.add(e)
            for t in self.scan_calls(e):
                self.entries.add(t)
                work.append(t)
        for e in sorted(self.entries):
            try:
                self.funcs[e] = Func(e, img.function(e, self.entries))
            except Reject as x:
                self.bad[e] = str(x)
        self.analyse()

    def scan_calls(self, e):
        out, seen, st = set(), set(), [e]
        ins = self.img.ins
        while st:
            a = st.pop()
            while a in ins and a not in seen:
                seen.add(a)
                i = ins[a]
                mn = i.mnemonic
                if mn in COND:
                    st.append(btarget(i))
                elif mn in ("br", "bra"):
                    st.append(btarget(i))
                    break
                elif mn in ("brsl", "brasl"):
                    t = btarget(i)
                    if t != a + 4 and t in ins:
                        out.add(t)
                elif mn in ("bi", "iret", "stop", "stopd"):
                    break
                a += 4
        return out

    def summary(self, t):
        """(lanes it may read, registers it may write, registers it always writes)"""
        f = self.funcs.get(t)
        if f is None:
            return LALL, ALLR, frozenset()
        return f.use, f.may, f.must

    def isummary(self):
        u = ARGS
        for t in self.indirect:
            u |= self.summary(t)[0]
        return u, ALLR, frozenset()

    def find_dead(self):
        """--abi: after a call, the scratch registers (2 and 3 to 79) that the callee may have written hold nothing,
        but for the ones it may return a value in: 3 and on, as far as it writes them on every path, and from 4 on
        only if an instruction reads it afterwards (that a later call may read it as an argument does not count: a
        caller sets its arguments). A register that the callee hands back as it got it holds that value. A callee that is not called through r0 is left alone (a helper with rules of its
        own)."""
        if not self.abi:
            return
        odd = set()
        for f in self.funcs.values():
            for b in f.blocks.values():
                for o in b.ops:
                    if o.kind == "call" and o.d != 0:
                        odd.add(o.imm)
        scratch = frozenset([2]) | frozenset(range(3, 80))
        # ret: what a function may return, 3 and on: the registers that hold a value on every path to a return -- one it
        # made, one a callee returned, or one it was called with and handed back as it was
        ret = {e: frozenset(range(3, 80)) for e in self.funcs}
        changed = True
        while changed:
            changed = False
            for e, f in self.funcs.items():
                din = {s: None for s in f.blocks}
                din[f.entry] = frozenset(range(3, 80))
                work = [f.entry]

                def walk(b, d):
                    for o in b.ops:
                        if o.kind in ("call", "icall"):
                            may = self.summary(o.imm)[1] if o.kind == "call" else ALLR
                            d -= may & scratch
                            d |= ret.get(o.imm, frozenset()) if o.kind == "call" else frozenset(range(3, 13))
                        elif o.d is not None:
                            d.add(o.d)
                    if b.term[0] == "tail":
                        d -= self.summary(b.term[1])[1] & scratch
                        d |= ret.get(b.term[1], frozenset())
                    if b.term[0] == "leave":
                        d -= scratch
                        d |= frozenset(range(3, 13))
                    return d
                while work:
                    q = work.pop()
                    d = walk(f.blocks[q], set(din[q]))
                    for t in f.blocks[q].succ:
                        n = frozenset(d) if din[t] is None else din[t] & d
                        if n != din[t]:
                            din[t] = n
                            work.append(t)
                ex = None
                for q, b in f.blocks.items():
                    if din[q] is not None and b.term[0] in ("ret", "cret", "tail", "leave"):
                        d = walk(b, set(din[q]))
                        ex = d if ex is None else ex & d
                ex = ex if ex is not None else set(range(3, 80))
                k = 3
                while k < 80 and k in ex:
                    k += 1
                n = frozenset(range(3, k))
                if n != ret[e]:
                    ret[e] = n
                    changed = True
        # registers an instruction reads after each call, or after the call of the function this one is in
        mid = lmask(range(4, 80))
        slo = {e: 0 for e in self.funcs}

        def back(o, live):
            if o.kind not in ("call", "icall"):
                return self.before(o, live)
            u, ma, mu = self.summary(o.imm) if o.kind == "call" else self.isummary()
            live = (live & ~lmask(ma & scratch)) | (u & ~mid) | lm(3)
            live &= ~lm(o.d)
            return live | lm(o.src[0], 1) if o.kind == "icall" else live
        after = {}
        changed = True
        while changed:
            changed = False
            for e, f in self.funcs.items():
                lin = {q: 0 for q in f.blocks}
                preds = {q: [] for q in f.blocks}
                for q, b in f.blocks.items():
                    for t in b.succ:
                        preds[t].append(q)

                def out(b):
                    k = b.term[0]
                    live = term_live(b.term)
                    for t in b.succ:
                        live |= lin[t]
                    if k in ("ret", "cret", "tail", "leave"):
                        live |= slo[e]
                    return live
                work = sorted(f.blocks, reverse=True)
                while work:
                    q = work.pop(0)
                    live = out(f.blocks[q])
                    for o in reversed(f.blocks[q].ops):
                        live = back(o, live)
                    if live != lin[q]:
                        lin[q] = live
                        work += [x for x in preds[q] if x not in work]
                for q, b in f.blocks.items():
                    live = out(b)
                    if b.term[0] == "tail" and slo[e] & ~slo.get(b.term[1], LALL):
                        slo[b.term[1]] |= slo[e]
                        changed = True
                    for o in reversed(b.ops):
                        if o.kind in ("call", "icall"):
                            after[o] = live
                            for t in ([o.imm] if o.kind == "call" else self.indirect):
                                if t in slo and live & ~slo[t]:
                                    slo[t] |= live
                                    changed = True
                        live = back(o, live)
        for f in self.funcs.values():
            for b in f.blocks.values():
                for o in b.ops:
                    if o.kind == "call" and o.imm in self.funcs and o.imm not in odd:
                        o.dead = frozenset(r for r in self.funcs[o.imm].may & scratch
                                           if r not in ret[o.imm] or (r != 3 and not lget(after[o], r)))
                    elif o.kind == "icall":
                        o.dead = frozenset(r for r in scratch if r >= 13 or r == 2 or (r != 3 and not lget(after[o], r)))

    def reads_of_dead(self):
        """Where a register that a call left without a value is read before it is written: [(call, register, reader)]."""
        out = []
        for f in self.funcs.values():
            for s, b in f.blocks.items():
                for k, o in enumerate(b.ops):
                    if o.kind not in ("call", "icall"):
                        continue
                    dead = self.dead_after(o)
                    live = self.out_live(f, b, f.lin, f.lo)
                    for q in reversed(b.ops[k + 1:]):
                        live = self.before(q, live)
                    for r in lregs(live & lmask(dead)):
                        # the first reader down some path
                        seen, st, hit = set(), [(s, k + 1)], None
                        while st and hit is None:
                            t, i = st.pop()
                            c = f.blocks[t]
                            stop = False
                            for q in c.ops[i:]:
                                if q.kind in ("call", "icall"):
                                    if r in self.dead_after(q) or (q.kind == "call" and r in self.summary(q.imm)[2]):
                                        stop = True
                                        break
                                    if q.kind == "call" and lget(self.summary(q.imm)[0], r):
                                        hit = q.addr
                                        break
                                elif r in q.src:
                                    hit = q.addr
                                    break
                                if q.d == r:
                                    stop = True
                                    break
                            if hit is None and not stop:
                                for n in c.succ:
                                    if n not in seen:
                                        seen.add(n)
                                        st.append((n, 0))
                        out.append((o.addr, o.imm, r, hit))
        return out

    def dead_after(self, o):
        return o.dead

    def before(self, o, live, whole=None):
        """Liveness before one op, from liveness after it. `whole`: the set that says which results are wanted at all,
        when `live` is only part of it."""
        k = o.kind
        if k in ("op", "ld"):
            d = lget(live if whole is None else whole, o.d)
            live &= ~lm(o.d)
            if d:
                for r, n in src_lanes(o, d):
                    live |= lm(r, n)
            return live
        if k == "call" or k == "icall":
            u, ma, mu = self.summary(o.imm) if k == "call" else self.isummary()
            live = (live & ~lmask(mu | self.dead_after(o))) | u
            live &= ~lm(o.d)
            if k == "icall":
                live |= lm(o.src[0], 1)
            return live
        if k == "st":
            live |= lm(o.src[0], 15)
            for r in o.src[1:]:
                live |= lm(r, 1)
            return live
        if o.d is not None:
            live &= ~lm(o.d)
        for r in o.src:
            live |= lm(r, 1)
        return live

    def out_live(self, f, b, lin, exit_live):
        """Liveness at the end of a block, its terminator's own reads included."""
        k = b.term[0]
        live = 0
        for t in b.succ:
            live |= lin[t]
        if k in ("ret", "cret"):
            live |= exit_live
        if k == "tail":
            u, ma, mu = self.summary(b.term[1])
            live |= u | (exit_live & ~lmask(mu))
        if k == "leave":
            live |= self.leave_need(f, exit_live)
        if k == "stop":
            live |= ARGS
        return live | term_live(b.term)

    def leave_need(self, f, exit_live):
        """What a jump through a pointer may read: anything; under the calling rules what a call may read, and what
        the function's own caller reads afterwards."""
        return self.isummary()[0] | exit_live if self.abi else LALL

    def entry_use(self, f):
        """The lanes f itself reads of its caller's registers, given f.lin (what is wanted, what only passes through f
        included): the same walk, with nothing wanted at the returns but through the results."""
        use = {s: 0 for s in f.blocks}
        preds = {s: [] for s in f.blocks}
        for s, b in f.blocks.items():
            for t in b.succ:
                preds[t].append(s)
        # what is wanted after each op does not change: note it once
        want = {}
        for s, b in f.blocks.items():
            live = self.out_live(f, b, f.lin, f.lo)
            w = []
            for o in reversed(b.ops):
                w.append(live)
                live = self.before(o, live)
            want[s] = w
        work = sorted(f.blocks, reverse=True)
        inw = set(work)
        while work:
            s = work.pop(0)
            inw.discard(s)
            b = f.blocks[s]
            live = self.out_live(f, b, use, 0)
            for o, w in zip(reversed(b.ops), want[s]):
                live = self.before(o, live, w)
            if live != use[s]:
                use[s] = live
                for q in preds[s]:
                    if q not in inw:
                        inw.add(q)
                        work.append(q)
        return use[f.entry]

    def liveness(self, f, exit_live):
        lin = {s: 0 for s in f.blocks}
        preds = {s: [] for s in f.blocks}
        for s, b in f.blocks.items():
            for t in b.succ:
                preds[t].append(s)
        work = sorted(f.blocks, reverse=True)
        inw = set(work)
        while work:
            s = work.pop(0)
            inw.discard(s)
            b = f.blocks[s]
            live = self.out_live(f, b, lin, exit_live)
            for o in reversed(b.ops):
                live = self.before(o, live)
            if live != lin[s]:
                lin[s] = live
                for q in preds[s]:
                    if q not in inw:
                        inw.add(q)
                        work.append(q)
        return lin

    def defs(self, f, b, d):
        for o in b.ops:
            if o.kind == "call":
                d |= self.summary(o.imm)[2]
                d.add(o.d)
            elif o.d is not None:
                d.add(o.d)
        if b.term[0] == "tail":
            d |= self.summary(b.term[1])[2]
        return d

    def analyse(self):
        fs = self.funcs
        for f in fs.values():
            f.own = frozenset(o.d for b in f.blocks.values() for o in b.ops if o.d is not None)
        changed = True
        while changed:
            changed = False
            for f in fs.values():
                m = set(f.own)
                for t in f.calls | f.tails:
                    m |= self.summary(t)[1]
                if f.icalls or f.leaves:
                    m = set(ALLR)
                if m != f.may:
                    f.may = frozenset(m)
                    changed = True
        for f in fs.values():
            f.cin = self.const_flow(f)
            self.mask_flow(f)
        changed = True
        while changed:
            changed = False
            for f in fs.values():
                din = {s: None for s in f.blocks}
                din[f.entry] = frozenset()
                work = [f.entry]
                while work:
                    s = work.pop()
                    d = self.defs(f, f.blocks[s], set(din[s]))
                    for t in f.blocks[s].succ:
                        n = frozenset(d) if din[t] is None else din[t] & d
                        if n != din[t]:
                            din[t] = n
                            work.append(t)
                ex = None
                for s, b in f.blocks.items():
                    if din[s] is None or b.term[0] not in ("ret", "cret", "tail", "leave"):
                        continue
                    d = self.defs(f, b, set(din[s]))
                    ex = d if ex is None else ex & d
                ex = frozenset(ex) if ex is not None else ALLR
                if ex != f.must:
                    f.must = ex
                    changed = True
        self.find_dead()
        # what a function reads depends on which of its results are wanted, and that on what its callers read: together
        for e in self.bad:
            for t in self.scan_calls(e):
                if t in fs:
                    fs[t].lo = LALL
        changed = True
        while changed:
            changed = False

            def need(t, live):
                nonlocal changed
                g = fs.get(t)
                if g and live & ~g.lo:
                    g.lo |= live
                    changed = True
            for f in fs.values():
                f.lin = self.liveness(f, f.lo)
                u = self.entry_use(f)
                if u != f.use:
                    f.use = u
                    changed = True
                for s, b in f.blocks.items():
                    live = self.out_live(f, b, f.lin, f.lo)
                    if b.term[0] == "tail":
                        need(b.term[1], f.lo)
                    if b.term[0] == "leave":
                        for t in self.indirect:
                            need(t, f.lo)
                    for o in reversed(b.ops):
                        if o.kind == "call":
                            need(o.imm, live & ~lmask(self.dead_after(o)))
                        elif o.kind == "icall":
                            for t in self.indirect:
                                need(t, live & ~lmask(self.dead_after(o)))
                        live = self.before(o, live)

    def mask_flow(self, f):
        """Which registers hold an insert mask (cwd and the like): the first source of a shufb with one is read in its
        first word only, wherever the mask was made."""
        kinds = {"cwd": "w", "cwx": "w", "cdd": "d", "cdx": "d", "chd": "h", "chx": "h", "cbd": "b", "cbx": "b"}
        kin = {s: None for s in f.blocks}
        kin[f.entry] = {}

        def flow(s, note):
            c = dict(kin[s])
            for o in f.blocks[s].ops:
                if note and o.kind == "op" and o.name == "shufb":
                    o.ins = c.get(o.src[2])
                if o.kind == "call":
                    for r in self.summary(o.imm)[1]:
                        c.pop(r, None)
                    c.pop(o.d, None)
                elif o.kind == "icall":
                    c = {}
                elif o.d is not None:
                    k = None
                    if o.kind == "op":
                        k = c.get(o.src[0]) if o.name == "mov" else kinds.get(o.name)
                    if k:
                        c[o.d] = k
                    else:
                        c.pop(o.d, None)
            return c
        work = [f.entry]
        while work:
            s = work.pop()
            c = flow(s, False)
            for t in f.blocks[s].succ:
                if kin[t] is None:
                    kin[t] = dict(c)
                    work.append(t)
                else:
                    n = {r: v for r, v in kin[t].items() if c.get(r) == v}
                    if n != kin[t]:
                        kin[t] = n
                        work.append(t)
        for s in f.blocks:
            if kin[s] is None:
                kin[s] = {}
            flow(s, True)

    def const_flow(self, f):
        """Registers that hold one known constant at block entries; notes constant shufb masks on the way."""
        cin = {s: None for s in f.blocks}
        cin[f.entry] = {}

        def flow(s, note):
            c = dict(cin[s])
            for o in f.blocks[s].ops:
                if o.kind == "op":
                    args = [c.get(r) for r in o.src]
                    if note and o.name == "shufb":
                        o.mask = args[2]
                    v = fold(o.name, args, o.imm) if all(a is not None for a in args) else None
                    if v is not None:
                        c[o.d] = v
                    else:
                        c.pop(o.d, None)
                elif o.kind == "ld":
                    v = None
                    if all(r in c for r in o.src):
                        v = self.img.ro_quad(sum(c[r][0] for r in o.src) + o.imm)
                    if v is not None:
                        c[o.d] = v
                    else:
                        c.pop(o.d, None)
                elif o.kind == "call":
                    for r in self.summary(o.imm)[1]:
                        c.pop(r, None)
                elif o.kind == "icall":
                    c = {}
                elif o.d is not None:
                    c.pop(o.d, None)
            return c
        work = [f.entry]
        while work:
            s = work.pop()
            c = flow(s, False)
            for t in f.blocks[s].succ:
                if cin[t] is None:
                    cin[t] = dict(c)
                    work.append(t)
                else:
                    n = {r: v for r, v in cin[t].items() if c.get(r) == v}
                    if n != cin[t]:
                        cin[t] = n
                        work.append(t)
        for s in f.blocks:
            if cin[s] is None:
                cin[s] = {}
            flow(s, True)
        return cin


# ---------------------------------------------------------------------------
# emission
# ---------------------------------------------------------------------------
# one lane only: the scalar form of an op, {0} and {1} its sources, {i} its immediate
SCALAR = {
    "a": "({0} + {1})", "sf": "({1} - {0})", "and": "({0} & {1})", "or": "({0} | {1})", "xor": "({0} ^ {1})",
    "nor": "(~({0} | {1}))", "nand": "(~({0} & {1}))", "andc": "({0} & ~{1})", "orc": "({0} | ~{1})", "eqv": "(~({0} ^ {1}))",
    "ceq": "spr_b({0} == {1})", "cgt": "spr_b((int32_t){0} > (int32_t){1})", "clgt": "spr_b({0} > {1})",
    "ai": "({0} + {i})", "sfi": "({i} - {0})", "andi": "({0} & {i})", "ori": "({0} | {i})", "xori": "({0} ^ {i})",
    "ceqi": "spr_b({0} == {i})", "cgti": "spr_b((int32_t){0} > (int32_t){i})", "clgti": "spr_b({0} > {i})",
    "selb": "(({0} & ~{2}) | ({1} & {2}))",
    "mpy": "((uint32_t)((int32_t)(int16_t){0} * (int32_t)(int16_t){1}))", "mpyu": "((uint32_t)(uint16_t){0} * (uint32_t)(uint16_t){1})",
    "mpyh": "((({0} >> 16) * ({1} & 0xFFFFu)) << 16)", "mpyi": "((uint32_t)((int32_t)(int16_t){0} * {s}))",
    "mpyui": "((uint32_t)(uint16_t){0} * {h})",
    "mpya": "((uint32_t)((int32_t)(int16_t){0} * (int32_t)(int16_t){1}) + {2})",
    "xshw": "((uint32_t)(int32_t)(int16_t){0})", "clz": "spr_clz1({0})",
    "shl": "spr_shl1({0}, {1})", "rot": "spr_rot1({0}, {1})", "rotm": "spr_rotm1({0}, {1})", "rotma": "spr_rotma1({0}, {1})",
    "shli": "spr_shl1({0}, {i})", "roti": "spr_rot1({0}, {i})", "rotmi": "spr_rotm1({0}, {i})", "rotmai": "spr_rotma1({0}, {i})",
    "iohl": "({0} | {h})", "xsbh": "spr_xsbh1({0})", "ceqbi": "spr_ceqbi1({0}, {i})", "ceqhi": "spr_ceqhi1({0}, {i})",
    "ahi": "spr_ahi1({0}, {i})", "andbi": "({0} & {B})", "orbi": "({0} | {B})", "xorbi": "({0} ^ {B})",
    "andhi": "({0} & {H})", "orhi": "({0} | {H})", "xorhi": "({0} ^ {H})",
}
CMPS = {"ceq", "cgt", "clgt", "ceqi", "cgti", "clgti"}


class Val:
    """A value inside a block: a vector (name), scalars for some of its lanes (sl), a constant (const), or several."""
    __slots__ = ("name", "const", "mz", "wm", "dep", "ins", "canon", "sl", "ld")

    def __init__(self, name=None, const=None, mz=False, wm=False, dep=False, sl=None):
        self.name, self.const, self.mz, self.wm, self.dep = name, const, mz, wm, dep
        self.sl = sl if sl is not None else {}
        self.canon = None
        self.ins = None             # (kind, address scalar) for a mask made by cwd and the like
        self.ld = None              # the address of a load not yet made
        if const is not None:
            self.wm = all(w in (0, M32) for w in const)
            self.sl = {k: "0x%Xu" % const[k] for k in range(4)}


def cconst(c):
    if c[0] == c[1] == c[2] == c[3]:
        return "spr_splat(0x%Xu)" % c[0]
    return "spr_c(0x%Xu, 0x%Xu, 0x%Xu, 0x%Xu)" % tuple(c)


class Emit:
    def __init__(self, prog, f, opt):
        self.p, self.f, self.opt = prog, f, opt
        self.img = prog.img
        self.lines = []
        self.usedv, self.useds = set(), set()
        self.n = 0
        self.consts = set()

    # ---- registers whose local is newer than the context, at block entries
    def call_of(self, o):
        return self.p.summary(o.imm) if o.kind == "call" else self.p.isummary()

    def flushset(self, o, dirty):
        """{register: lanes} to write to the context before a call."""
        u, ma, mu = self.call_of(o)
        a = self.after[o.addr]
        out = {}
        for r in dirty:
            # what is written counts as written: with the lanes the callee reads go the ones anybody reads later
            if lget(u, r) or r in ma:
                n = lget(u, r) | lget(a, r)
                if n:
                    out[r] = n
        return out

    def step_dirty(self, o, d):
        if o.kind in ("call", "icall"):
            d.add(o.d)
            d -= set(self.flushset(o, d))
            d -= self.call_of(o)[1]
        elif o.d is not None:
            d.add(o.d)

    def dirty_flow(self):
        f = self.f
        din = {s: frozenset() for s in f.blocks}
        seen = set()
        work = [f.entry]
        while work:
            s = work.pop()
            seen.add(s)
            d = set(din[s])
            for o in f.blocks[s].ops:
                self.step_dirty(o, d)
            for t in f.blocks[s].succ:
                n = din[t] | d
                if n != din[t] or t not in seen:
                    din[t] = frozenset(n)
                    work.append(t)
        self.din = din
        self.dirty_at = {}
        for s, b in f.blocks.items():
            d = set(din[s])
            for k, o in enumerate(b.ops):
                if o.kind in ("call", "icall"):
                    self.dirty_at[(s, k)] = frozenset(d | {o.d})
                self.step_dirty(o, d)
            self.dirty_at[(s, "end")] = frozenset(d)

    def machine_after(self):
        """Machine-level live lanes after each call."""
        self.after = {}
        f = self.f
        for s, b in f.blocks.items():
            live = self.p.out_live(f, b, f.lin, f.lo)
            for o in reversed(b.ops):
                if o.kind in ("call", "icall"):
                    self.after[o.addr] = live & ~lmask(self.p.dead_after(o))
                live = self.p.before(o, live)

    # ---- what the locals must hold
    def end_flush(self, s):
        b = self.f.blocks[s]
        d = self.dirty_at[(s, "end")]
        k = b.term[0]
        if k in ("ret", "cret"):
            need = self.f.lo
        elif k == "tail":
            u, ma, mu = self.p.summary(b.term[1])
            need = u | (self.f.lo & ~lmask(mu))
        elif k == "leave":
            need = self.p.leave_need(self.f, self.f.lo)
        elif k == "stop":
            need = ARGS
        else:
            return {}
        return {r: lget(need, r) for r in d if lget(need, r)}

    def loc_block(self, s, rec):
        b = self.f.blocks[s]
        live = 0
        for t in b.succ:
            live |= self.loc[t]
        for r, n in self.end_flush(s).items():
            live |= lm(r, n)
        live |= term_live(b.term)
        if rec is not None:
            rec["end"] = live
        for k in range(len(b.ops) - 1, -1, -1):
            o = b.ops[k]
            if rec is not None:
                rec[k] = live
            if o.kind in ("call", "icall"):
                live &= ~lmask(self.call_of(o)[1])
                for r, n in self.flushset(o, self.dirty_at[(s, k)]).items():
                    live |= lm(r, n)
                live &= ~lm(o.d)
                if o.kind == "icall":
                    live |= lm(o.src[0], 1)
            else:
                live = self.p.before(o, live)
        return live

    def local_live(self):
        f = self.f
        self.loc = {s: 0 for s in f.blocks}
        preds = {s: [] for s in f.blocks}
        for s, b in f.blocks.items():
            for t in b.succ:
                preds[t].append(s)
        work = sorted(f.blocks, reverse=True)
        inw = set(work)
        while work:
            s = work.pop(0)
            inw.discard(s)
            n = self.loc_block(s, None)
            if n != self.loc[s]:
                self.loc[s] = n
                for q in preds[s]:
                    if q not in inw:
                        inw.add(q)
                        work.append(q)
        # registers a vector operation reads before they are written again
        self.vu = {s: frozenset() for s in f.blocks}
        work = sorted(f.blocks, reverse=True)
        while work:
            s = work.pop(0)
            u = set()
            for t in f.blocks[s].succ:
                u |= self.vu[t]
            for o in reversed(f.blocks[s].ops):
                if o.kind in ("call", "icall"):
                    u -= self.call_of(o)[1]
                    u.discard(o.d)
                    continue
                if o.d is not None:
                    u.discard(o.d)
                if o.kind == "op" and o.name in VECUSE:
                    u |= set(o.src)
            if u != self.vu[s]:
                self.vu[s] = frozenset(u)
                work += preds[s]

    def kind(self, s, r):
        """How block s finds register r: "s" in a scalar local, "v" in a vector one."""
        return "s" if lget(self.loc[s], r) == 1 and r not in self.vu[s] else "v"

    def run(self):
        f = self.f
        self.machine_after()
        self.dirty_flow()
        self.local_live()
        order = sorted(f.blocks)
        order.remove(f.entry)
        order = [f.entry] + order
        body = []
        for idx, s in enumerate(order):
            self.lines = []
            self.block(s, order[idx + 1] if idx + 1 < len(order) else None)
            body.append("L_%05X: SPR_BLOCK(0x%05X);" % (s, s))
            body += self.lines
        head = ["static uint32_t %sregion_%05X(spu_context* ctx, uint8_t* ls, uint32_t csr)" % (self.img.prefix, f.entry), "{"]
        ent = lregs(self.loc[f.entry])
        for r in ent:
            (self.useds if self.kind(f.entry, r) == "s" else self.usedv).add(r)
        for t, pre, regs in (("V", "r", sorted(self.usedv)), ("uint32_t", "s", sorted(self.useds))):
            for k in range(0, len(regs), 16):
                head.append("    %s %s;" % (t, ", ".join("%s%d" % (pre, r) for r in regs[k:k + 16])))
        for r in ent:
            if self.kind(f.entry, r) == "s":
                head.append("    s%d = ctx->gpr[%d]._u32[0];" % (r, r))
            else:
                head.append("    r%d = spr_v(ctx->gpr[%d]);" % (r, r))
        head.append("    (void)csr; (void)ls;")
        return head + body + ["}", ""]

    def out(self, s):
        self.lines.append("    " + s)

    def tmp(self):
        self.n += 1
        return "t%d" % self.n

    # ---- values
    def get(self, r):
        v = self.cur.get(r)
        if v is None:
            c = self.bconst.get(r)
            if c is not None:
                v = Val(const=c)
            elif self.kind(self.bs, r) == "s":
                v = Val(sl={0: "s%d" % r})
                self.useds.add(r)
            else:
                v = Val("r%d" % r)
                self.usedv.add(r)
            self.cur[r] = v
        return v

    def operand(self, r):
        """An operation's operand. Where no lane of a register is live its local need not have been set (shlqbyi by 25
        reads nothing): such an operand is zero, since reading the local would be undefined in C."""
        if r not in self.cur and r not in self.bconst and not lget(self.loc[self.bs], r):
            return Val(const=(0, 0, 0, 0))
        return self.get(r)

    def rn(self):
        """The caller's rounding, for a runtime call. It stays until something needs the other one (rz)."""
        if not self.near:
            self.out("spr_csr(csr);")
            self.near = True

    def rz(self):
        if self.near:
            self.out("spr_csr(SPR_CSR_RZ);")
            self.near = False

    def stmt(self, ctype, fast, slow=None, deps=(), fp=False):
        """A new C variable; returns (name, depends on unchecked results)."""
        if fp:
            self.rz()
        t = self.tmp()
        dep = fp or any(d.dep for d in deps)
        self.out("%s %s = %s;" % (ctype, t, fast))
        if dep:
            self.pend.append((t, slow or fast))
        return t, dep

    def define(self, fast, slow=None, deps=(), fp=False, **kw):
        t, dep = self.stmt("V", fast, slow, deps, fp)
        v = Val(t, dep=dep, **kw)
        if dep:
            self.deps.append(v)
        return v

    def sdefine(self, fast, deps=()):
        t, dep = self.stmt("uint32_t", fast, None, deps)
        v = Val(None, dep=dep, sl={0: t})
        if dep:
            self.deps.append(v)
        return v

    def alias(self, sl, deps):
        v = Val(None, dep=any(d.dep for d in deps), sl=sl)
        if v.dep:
            self.deps.append(v)
        return v

    def vec(self, v):
        """v's vector."""
        if v.name is None:
            if v.ld is not None:
                v.name = self.tmp()
                self.out("V %s = spr_ld(ls, %s);" % (v.name, v.ld))
            elif v.const is not None:
                v.name = cconst(v.const)
            else:
                e = "spr_s(%s)" % v.sl[0] if sorted(v.sl) == [0] else "spr_c(%s)" % ", ".join(v.sl.get(k, "0") for k in range(4))
                t = self.tmp()
                self.out("V %s = %s;" % (t, e))
                if v.dep:
                    self.pend.append((t, e))
                v.name = t
        return v.name

    def fvec(self, v):
        """v's vector, for a floating point operation: the C compiler must know nothing about it (spr_k). Results of
        floating point operations are like that already; anything else becomes so in place, once in the block."""
        n = self.vec(v)
        if v.const is not None:
            return "spr_k(%s)" % n
        if n not in self.hidden:
            self.hidden.add(n)
            self.out("%s = spr_k(%s);" % (n, n))
            if v.dep:
                self.pend.append((n, "spr_k(%s)" % n))
        return n

    def same_zeros(self, *vs):
        """Values that go into one vector: either each is a floating point result, whose zeros' signs can wait, or none."""
        if all(v.mz for v in vs):
            return list(vs), True
        return [self.canon(v) for v in vs], False

    def scalar(self, v, k=0):
        """Lane k of v (canonical) as a uint32_t."""
        v = self.canon(v)
        if k in v.sl:
            return v.sl[k]
        t = self.tmp()
        if v.ld is not None and v.name is None:
            self.out("uint32_t %s = spr_ldk(ls, %s, %d);" % (t, v.ld, k))
        else:
            n = self.vec(v)
            e = "spr_w0(%s)" % n if k == 0 else "spr_wk(%s, %d)" % (n, k)
            self.out("uint32_t %s = %s;" % (t, e))
            if v.dep:
                self.pend.append((t, e))
        v.sl[k] = t
        return t

    def canon(self, v):
        """v with +0 for -0."""
        if not v.mz:
            return v
        if v.canon is None:
            v.canon = self.define("spr_canon(%s)" % self.vec(v), deps=(v,), wm=v.wm)
        return v.canon

    def watch(self, v, lanes, table=None):
        """The group check must see these lanes' magnitudes: results in mags, compares' operands in magc."""
        n = self.vec(v)
        table = self.mags if table is None else table
        table[n] = table.get(n, 0) | lanes

    def commit(self):
        if self.mags or self.magc:
            parts = []
            for table, f in ((self.mags, "spr_bad"), (self.magc, "spr_badc")):
                by = {}
                for n, l in table.items():
                    if table is self.magc:
                        l &= ~self.mags.get(n, 0)           # a result's own test covers it
                    if l:
                        by.setdefault(l, []).append(n)
                for l, ns in by.items():
                    e = "spr_mag(%s)" % ns[0]
                    for m in ns[1:]:
                        e = "spr_max(%s, spr_mag(%s))" % (e, m)
                    parts.append("%s(%s)" % (f, e) if l == 15 else "(%s(%s) & %d)" % (f, e, l))
            self.out("if (SPR_UNLIKELY(%s)) {" % " | ".join(parts))
            self.out("    SPR_SLOW;")
            if self.near:                                   # the exact forms use the host's operations too
                self.out("    spr_csr(SPR_CSR_RZ);")
            for t, s in self.pend:
                self.out("    %s = %s;" % (t, s))
            if self.near:
                self.out("    spr_csr(csr);")
            self.out("}")
        for v in self.deps:
            v.dep = False
        self.pend, self.mags, self.magc, self.deps = [], {}, {}, []

    def sure(self, *vs):
        """These values leave: check what they were computed from."""
        if any(v.dep for v in vs):
            self.commit()

    def store_clears(self, base, disp):
        """Memory changes: delayed loads that may read it are made first; loads off the same base at another
        displacement cannot (displacements are whole quadwords)."""
        keep = []
        for v, b, d in self.lds:
            if v.name is None and base is not None and b == base and d != disp:
                keep.append((v, b, d))
            elif v.name is None:
                self.vec(v)
        self.lds = keep

    def addr(self, o, base):
        """(C text, constant or None, what the alias test compares)"""
        regs = [self.canon(self.get(r)) for r in base]
        self.sure(*regs)
        if all(v.const is not None for v in regs):
            c = (sum(v.const[0] for v in regs) + o.imm) & 0x3FFF0
            return "0x%Xu" % c, c, ("", c)
        parts = [self.scalar(v) for v in regs]
        e = " + ".join(parts)
        if o.imm:
            e += " + 0x%Xu" % (o.imm & M32)
        return e, None, ((parts[0], o.imm) if len(parts) == 1 else (None, 0))

    def do_op(self, o, d):
        n = o.name
        src = [self.operand(r) for r in o.src]
        if n == "shufb" and o.mask is not None:
            src[2] = Val(const=o.mask)                      # liveness does not keep the mask's register
        if all(v.const is not None for v in src):
            c = fold(n, [v.const for v in src], o.imm)
            if c is not None:
                return Val(const=c)
        if n == "mov":
            return src[0]
        if n in FP:
            a = ", ".join(self.fvec(v) for v in src)
            v = self.define("spr_%s(%s)" % (n, a), "spr_r_%s(%s)" % (n, a), src, fp=True, mz=True)
            self.hidden.add(v.name)
            self.watch(v, d)
            return v
        if n in FCMP:
            for v in src:
                if v.const is None or any((w & 0x7FFFFFFF) >= 0x7F800000 for k, w in enumerate(v.const) if d >> k & 1):
                    self.watch(v, d, self.magc)
            a = ", ".join(self.fvec(v) for v in src)
            return self.define("spr_%s(%s)" % (n, a), "spr_r_%s(%s)" % (n, a), src, fp=True, wm=True)
        need = [k for k in range(4) if d >> k & 1]
        if n in ("rotqbyi", "shlqbyi", "rotqmbyi") and (o.imm & 3) == 0:
            v = src[0]
            m = [x >> 2 if x is not None else None for x in qbyte_map(n, o.imm)[::4]]
            # every lane read is a scalar already, or a word of a load not yet made
            if not v.mz and v.name is None and all(m[k] is None or m[k] in v.sl or (v.ld is not None and d == 1) for k in need):
                return self.alias({k: ("0x0u" if m[k] is None else self.scalar(v, m[k])) for k in need}, (v,))
            if n == "rotqbyi":
                k = (o.imm & 15) >> 2
                e = "_mm_shuffle_epi32(%s, 0x%02X)" % (self.vec(v), sum((((i + k) & 3) << (2 * i)) for i in range(4)))
            elif n == "shlqbyi":
                k = o.imm & 31
                e = "_mm_srli_si128(%s, %d)" % (self.vec(v), k) if k < 16 else "_mm_setzero_si128()"
            else:
                k = (0 - o.imm) & 31
                e = "_mm_slli_si128(%s, %d)" % (self.vec(v), k) if k < 16 else "_mm_setzero_si128()"
            return self.define(e, deps=(v,), mz=v.mz, wm=v.wm)
        if n == "shufb" and o.mask is not None:
            w = wordmask(o.mask)
            if w is not None:
                a, b = src[0], src[1]
                if a is b:
                    w = [x & 3 for x in w]
                one = {w[k] for k in need}
                if len(one) == 1:
                    v = a if w[need[0]] < 4 else b
                    k = w[need[0]] & 3
                    if not v.mz and v.name is None and k in v.sl:          # a splat of a scalar
                        if need == [0]:
                            return self.alias({0: v.sl[k]}, (v,))
                        return self.define("spr_splat(%s)" % v.sl[k], deps=(v,))
                if all(x < 4 for x in one) or all(x >= 4 for x in one):
                    v = a if min(one) < 4 else b
                    ws = [(w[k] & 3) if k in need else k for k in range(4)]
                    if ws == [0, 1, 2, 3]:
                        return v
                    return self.define("_mm_shuffle_epi32(%s, 0x%02X)" % (self.vec(v), sum(x << (2 * i) for i, x in enumerate(ws))), deps=(v,), mz=v.mz)
                ws = [w[k] if k in need else k for k in range(4)]
                (a, b), mz = self.same_zeros(a, b)
                return self.define("(V)__builtin_shufflevector((__v4si)%s, (__v4si)%s, %d, %d, %d, %d)" % ((self.vec(a), self.vec(b)) + tuple(ws)),
                                   deps=(a, b), mz=mz)
        if n == "selb" and src[2].wm and d != 1:
            a, b, c = src
            if c.const is not None and len({c.const[k] for k in need}) == 1:
                return b if c.const[need[0]] else a
            (a, b), mz = self.same_zeros(a, b)
            return self.define("spr_selw(%s, %s, %s)" % (self.vec(a), self.vec(b), self.vec(c)), deps=(a, b, c), mz=mz, wm=a.wm and b.wm)
        src = [self.canon(v) for v in src]
        if d == 1 and n in SCALAR and any(v.const is None and (0 in v.sl or (v.ld is not None and v.name is None)) for v in src):
            a = [self.scalar(v) for v in src]
            i = o.imm
            kw = {}
            if i is not None:
                kw = {"i": "0x%Xu" % (i & M32), "s": "(%d)" % sx(i & 0xFFFF, 16), "h": "0x%Xu" % (i & 0xFFFF),
                      "B": "0x%Xu" % ((i & 0xFF) * 0x01010101), "H": "0x%Xu" % ((i & 0xFFFF) * 0x00010001)}
            v = self.sdefine(SCALAR[n].format(*a, **kw), deps=src)
            v.wm = n in CMPS
            return v
        if n == "rotqby":
            v, c = src
            self.sure(c)
            if d == 1 and v.ld is not None and v.name is None:
                return self.sdefine("spr_ldw(ls, %s, %s)" % (v.ld, self.scalar(c)))
            return self.define("spr_rotqby_n(%s, %s)" % (self.vec(v), self.scalar(c)), deps=(v, c))
        if n == "shufb" and o.ins in ("w", "d") and src[2].ins is not None:
            kind, ad = src[2].ins
            if kind == "w" and src[0].name is None and 0 in src[0].sl:
                return self.define("spr_insw1(%s, %s, %s)" % (src[0].sl[0], self.vec(src[1]), ad), deps=src)
            return self.define("spr_ins%s(%s, %s, %s)" % (kind, self.vec(src[0]), self.vec(src[1]), ad), deps=src)
        if n in ("cwd", "cdd", "cwx", "cdx"):
            ad = self.scalar(src[0]) + (" + 0x%Xu" % (o.imm & M32) if n in ("cwd", "cdd") else " + " + self.scalar(src[1]))
            at = None
            if not any(v.dep for v in src):
                at = self.tmp()
                self.out("const uint32_t %s = %s;" % (at, ad))
            # the mask itself is made only if something other than an insert reads it: the C compiler drops it
            v = self.define("spr_%s(%s)" % (n, ", ".join([self.vec(v) for v in src] + ([str(o.imm)] if o.imm is not None else []))), deps=src)
            if at:
                v.ins = (n[1], at)
            return v
        args = [self.vec(v) for v in src]
        if o.imm is not None:
            args.append(str(o.imm))
        if n in ROUNDED:
            self.rz()
            self.sure(*src)
            return self.define("spr_%s(csr, %s)" % (n, ", ".join(args)))
        wm = n in WMASK or (n in ("nor", "and", "or", "xor", "andc", "orc", "nand", "eqv") and all(v.wm for v in src))
        return self.define("spr_%s(%s)" % (n, ", ".join(args)), deps=src, wm=wm)

    def flush(self, regs):
        vs = [(r, self.canon(self.get(r))) for r in sorted(regs)]
        self.sure(*[v for _, v in vs])
        for r, v in vs:
            self.out("ctx->gpr[%d] = spr_u(%s);" % (r, self.vec(v)))

    def block(self, s, nxt):
        f = self.f
        b = f.blocks[s]
        rec = {}
        self.bs = s
        self.loc_block(s, rec)
        self.cur, self.pend, self.mags, self.magc, self.deps, self.lds = {}, [], {}, {}, [], []
        self.bconst = dict(f.cin[s])
        self.near = False
        self.hidden = set()                                 # what fvec has been given, by name
        self.lines.append("  {")
        for k, o in enumerate(b.ops):
            if o.kind in ("op", "ld"):
                d = lget(rec[k], o.d)
                if not d:                                   # nothing reads it
                    self.cur.pop(o.d, None)
                    self.bconst.pop(o.d, None)
                elif o.kind == "op":
                    self.cur[o.d] = self.do_op(o, d)
                else:
                    e, c, key = self.addr(o, o.src)
                    q = self.img.ro_quad(c) if c is not None else None
                    if q is not None:
                        self.consts.add(c)
                        self.cur[o.d] = Val(const=q)
                    else:
                        # made when its form is known: a word of it, or all
                        t = self.tmp()
                        self.out("const uint32_t %s = %s;" % (t, e))
                        v = Val()
                        v.ld = t
                        self.lds.append((v, key[0], key[1]))
                        self.cur[o.d] = v
            elif o.kind == "st":
                v = self.canon(self.get(o.src[0]))
                e, c, key = self.addr(o, o.src[1:])
                self.sure(v)
                n = self.vec(v)
                self.store_clears(*key)
                self.out("spr_st(ls, %s, %s);" % (e, n))
            elif o.kind == "fence":
                self.store_clears(None, 0)
                self.out("spu_arch_fence();")
            elif o.kind == "halt":
                vs = [self.canon(self.get(r)) for r in o.src]
                self.sure(*vs)
                w = [self.scalar(v) for v in vs]
                cond = {"heqi": "(int32_t)%s == %d", "hgti": "(int32_t)%s > %d", "hlgti": "%s > (uint32_t)(%d)"}.get(o.name)
                if cond:
                    cond = cond % (w[0], o.imm)
                else:
                    cond = {"heq": "%s == %s", "hgt": "(int32_t)%s > (int32_t)%s", "hlgt": "%s > %s"}[o.name] % tuple(w)
                self.out("if (SPR_UNLIKELY(%s)) spr_halt(ctx, csr, 0x%05X, \"%s\");" % (cond, o.addr, o.name))
            elif o.kind == "wrch":
                v = self.canon(self.get(o.src[0]))
                self.sure(v)
                w = self.scalar(v)
                if o.name in STAGE:
                    self.out("ctx->%s;" % STAGE[o.name].format(w))
                else:
                    self.store_clears(None, 0)
                    self.rn()
                    self.out("spu_wrch(ctx, %s, spr_u(spr_s(%s)));" % (o.name, w))
            elif o.kind == "rdch" and o.name == "MFC_RdTagStat":
                self.store_clears(None, 0)
                t = self.tmp()
                self.out("V %s = spr_tag_status(ctx, csr);" % t)
                self.cur[o.d] = Val(t)
            elif o.kind in ("rdch", "rchcnt"):
                self.store_clears(None, 0)
                t = self.tmp()
                e = "spu_rdch(ctx, %s)" % o.name if o.kind == "rdch" else "spu_pref_u32(spu_rchcnt(ctx, %s))" % o.name
                self.rn()
                self.out("V %s = spr_v(%s);" % (t, e))
                self.cur[o.d] = Val(t)
            else:
                self.call(s, k, o, rec[k])
        self.finish(s, b, nxt)
        self.lines.append("  }")

    def direct(self, t, ret):
        return "if (SPR_UNLIKELY(%sregion_%05X(ctx, ls, csr) != 0x%05Xu)) spr_drain(ctx, csr, 0x%05Xu);" % (self.img.prefix, t, ret, ret)

    def call(self, s, k, o, live_after):
        self.rz()
        ret = (o.addr + 4) & 0x3FFFC
        tg = None
        if o.kind == "icall":
            v = self.canon(self.get(o.src[0]))
            self.sure(v)
            tg = self.scalar(v)
        self.cur[o.d] = Val(const=(ret, 0, 0, 0))
        self.flush(self.flushset(o, self.dirty_at[(s, k)]))
        self.store_clears(None, 0)
        P = self.img.prefix

        def outside(before, what):
            return ("{ spr_csr(csr); int32_t _si = (int32_t)ctx->image_id; uint32_t _dr = ctx->drain_ret_pc; ctx->drain_ret_pc = 0x%X; %sctx->host_depth++; %s; "
                    "spu_drain_call(ctx, 0x%X); ctx->host_depth--; ctx->drain_ret_pc = _dr; spu_img_restore(ctx, _si); spr_csr(SPR_CSR_RZ); }" % (ret, before, what, ret))
        if o.kind == "call":
            if o.imm in self.opt["emit"]:
                self.out(self.direct(o.imm, ret))
            else:
                self.out(outside("", "%sspu_func_%08X(ctx)" % (P, o.imm)))
                self.opt["extern"].add(o.imm)
        else:
            ied = "ctx->int_enable = 1; " if o.x & 0x40000 else "ctx->int_enable = 0; " if o.x & 0x80000 else ""
            self.out("switch (%s & 0x3FFFCu) {" % tg)
            if not ied:
                for g in sorted(self.p.indirect):
                    if g in self.opt["emit"]:
                        self.out("case 0x%05X: %s break;" % (g, self.direct(g, ret)))
            self.out("default: " + outside(ied + "ctx->pc = %s; " % tg, "spu_indirect_branch(ctx)") + " }")
        # a register the callee may have changed comes back from the context
        dead = self.p.dead_after(o)
        for r in sorted(self.call_of(o)[1]):
            self.cur.pop(r, None)
            self.bconst.pop(r, None)
            n = lget(live_after, r)
            if n and r in dead:
                self.cur[r] = Val(const=(0, 0, 0, 0))       # read on a path that does not happen
            elif n == 1:
                t = self.tmp()
                self.out("uint32_t %s = ctx->gpr[%d]._u32[0];" % (t, r))
                self.cur[r] = Val(sl={0: t})
            elif n:
                t = self.tmp()
                self.out("V %s = spr_v(ctx->gpr[%d]);" % (t, r))
                self.cur[r] = Val(t)

    def locals_out(self, succ):
        """The locals the successors read."""
        want = {}
        for t in succ:
            for r in lregs(self.loc[t]):
                want.setdefault(r, set()).add(self.kind(t, r))
        sets = []
        for r in sorted(want):
            v = self.cur.get(r)
            if v is None and want[r] == {self.kind(self.bs, r)}:
                continue                                    # its local is as the successors want it
            v = self.canon(v if v is not None else self.get(r))
            for w in sorted(want[r]):
                sets.append((r, w, v))
        self.sure(*[v for _, _, v in sets])
        todo = []
        for r, w, v in sets:
            n = self.scalar(v) if w == "s" else self.vec(v)
            name = ("s%d" if w == "s" else "r%d") % r
            if n != name:
                todo.append((r, w, name, n))
        names = {x[2] for x in todo}
        fin = []
        for r, w, name, n in todo:
            if n in names:                                  # another of these assignments overwrites it
                c = self.tmp()
                self.out("%s %s = %s;" % ("uint32_t" if w == "s" else "V", c, n))
                n = c
            fin.append((r, w, name, n))
        for r, w, name, n in fin:
            (self.useds if w == "s" else self.usedv).add(r)
            self.out("%s = %s;" % (name, n))

    def finish(self, s, b, nxt):
        self.rz()
        t = b.term
        k = t[0]

        def jump(x):
            if x != nxt:
                self.out("goto L_%05X;" % x)

        def cnd(c, r):
            v = self.canon(self.get(r))
            self.sure(v)
            w = self.scalar(v)
            cv = self.tmp()
            self.out("const int %s = %s;" % (cv, {"z": "%s == 0", "nz": "%s != 0", "hz": "(uint16_t)%s == 0", "hnz": "(uint16_t)%s != 0"}[c] % w))
            return cv

        if k == "goto":
            self.locals_out(b.succ)
            jump(t[1])
        elif k == "if":
            cv = cnd(t[1], t[2])
            self.locals_out(b.succ)
            if t[3] == nxt:
                self.out("if (!%s) goto L_%05X;" % (cv, t[4]))
            else:
                self.out("if (%s) goto L_%05X;" % (cv, t[3]))
                jump(t[4])
        elif k == "ret":
            lv = self.canon(self.get(t[1]))
            self.flush(self.end_flush(s))
            self.sure(lv)
            self.out("ctx->pc = %s; return (uint32_t)ctx->pc;" % self.scalar(lv))
        elif k == "cret":
            lv = self.canon(self.get(t[3]))
            fl = [(r, self.canon(self.get(r))) for r in sorted(self.end_flush(s))]
            self.sure(lv, *[x for _, x in fl])
            cv = cnd(t[1], t[2])
            lw = self.scalar(lv)
            ns = [(r, self.vec(x)) for r, x in fl]
            self.out("if (%s) {" % cv)
            for r, n in ns:
                self.out("    ctx->gpr[%d] = spr_u(%s);" % (r, n))
            self.out("    ctx->pc = %s; return (uint32_t)ctx->pc; }" % lw)
            self.locals_out(b.succ)
            jump(t[4])
        elif k == "tail":
            self.flush(self.end_flush(s))
            if t[1] in self.opt["emit"]:
                self.out("return %sregion_%05X(ctx, ls, csr);" % (self.img.prefix, t[1]))
            else:
                self.out("ctx->pc = 0x%X; g_spu_trampoline_fn = %sspu_func_%08X; return SPR_TRAMP;" % (t[1], self.img.prefix, t[1]))
                self.opt["extern"].add(t[1])
        elif k == "leave":
            lv = self.canon(self.get(t[1]))
            self.flush(self.end_flush(s))
            self.sure(lv)
            w = self.scalar(lv)
            self.out("switch (%s & 0x3FFFCu) {" % w)
            for g in sorted(self.p.indirect):
                if g in self.opt["emit"]:
                    self.out("case 0x%05X: return %sregion_%05X(ctx, ls, csr);" % (g, self.img.prefix, g))
            self.out("default: ctx->pc = %s; g_spu_trampoline_fn = spu_indirect_branch; return SPR_TRAMP; }" % w)
        elif k == "spin":
            self.out("spr_csr(csr); spu_halt(ctx); spr_csr(SPR_CSR_RZ); return SPR_TRAMP;")
        elif k == "stop":
            self.flush(self.end_flush(s))
            self.out("spr_csr(csr); ctx->stop_code = 0x%Xu; ctx->status = SPU_STATUS_STOPPED_BY_STOP; spu_stop(ctx); "
                     "spr_csr(SPR_CSR_RZ); return SPR_TRAMP;" % t[1])


HEAD = """/* Auto-generated by spu_regions.py -- do not edit by hand. */
#include "spu_region.h"
#if SPU_REGIONS_OK
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf")
    ap.add_argument("--symbol-prefix", default="")
    ap.add_argument("--output", "-o", default="spu_regions.c")
    ap.add_argument("--extra-funcs", default="", help="function entries reached through pointers")
    ap.add_argument("--only", default="", help="compile only these functions")
    ap.add_argument("--skip", default="", help="leave these functions to the lifted code")
    ap.add_argument("--abi", action="store_true",
                    help="the program's calls follow the SPU ABI: a scratch register holds nothing after a call but a returned value")
    ap.add_argument("--report")
    a = ap.parse_args()

    def xs(t):
        return [int(x, 16) for x in t.split(",") if x.strip()]
    extra = xs(a.extra_funcs)
    prefix = a.symbol_prefix
    if prefix and not prefix.endswith("_"):
        prefix += "_"
    with open(os.devnull, "w") as dn:
        so, se = sys.stdout, sys.stderr
        sys.stdout = sys.stderr = dn
        try:
            img = Image(a.elf, prefix, extra)
            buf = open(a.elf, "rb").read()
            entry = int.from_bytes(buf[0x18:0x1C], "big")
        finally:
            sys.stdout, sys.stderr = so, se
    prog = Program(img, [entry] + [x for x in extra if x in img.ins], set(extra), a.abi)
    emit = set(prog.funcs)
    if a.only:
        emit &= set(xs(a.only))
    emit -= set(xs(a.skip))
    opt = {"emit": emit, "extern": set()}
    bodies = []
    consts = set()
    for e in sorted(emit):
        em = Emit(prog, prog.funcs[e], opt)
        bodies.append(em.run())
        consts |= em.consts
    out = [HEAD]
    for e in sorted(opt["extern"]):
        out.append("void %sspu_func_%08X(spu_context* ctx);" % (prefix, e))
    for e in sorted(emit):
        out.append("static uint32_t %sregion_%05X(spu_context* ctx, uint8_t* ls, uint32_t csr);" % (prefix, e))
    out.append("")
    for b in bodies:
        out += b
    out.append("/* the program's constants the regions were compiled with */")
    out.append("static const struct { uint32_t a; uint8_t b[16]; } %sregion_consts[] = {" % prefix)
    for c in sorted(consts):
        q = img.data[c - img.base:c - img.base + 16]
        out.append("    { 0x%05X, { %s } }," % (c, ", ".join("0x%02X" % x for x in q)))
    out.append("    { 0, { 0 } }")
    out.append("};")
    out.append("static int %sregion_consts_same(const uint8_t* ls) {" % prefix)
    out.append("    for (uint32_t k = 0; k + 1 < sizeof %sregion_consts / sizeof %sregion_consts[0]; k++)" % (prefix, prefix))
    out.append("        if (memcmp(ls + %sregion_consts[k].a, %sregion_consts[k].b, 16)) return 0;" % (prefix, prefix))
    out.append("    return 1;")
    out.append("}")
    for e in sorted(emit):
        out.append("int %sregion_hook_%05X(spu_context* ctx) {" % (prefix, e))
        out.append("    if (SPR_UNLIKELY(g_spu_regions <= 0)) { if (!g_spu_regions) return 0; spu_regions_init(); if (!g_spu_regions) return 0; }")
        out.append("    if (!ctx->host_depth || !%sregion_consts_same(ctx->ls)) return 0;" % prefix)
        out.append("    const uint32_t csr = _mm_getcsr();")
        out.append("    spr_csr(SPR_CSR_RZ);")
        out.append("    (void)%sregion_%05X(ctx, ctx->ls, csr);" % (prefix, e))
        out.append("    spr_csr(csr);")
        out.append("    return 1;")
        out.append("}")
    out.append("#else")
    for e in sorted(emit):
        out.append("int %sregion_hook_%05X(spu_context* ctx) { (void)ctx; return 0; }" % (prefix, e))
    out.append("#endif")
    with open(a.output, "w", newline="\n") as fo:
        fo.write("\n".join(out) + "\n")
    print("%s: %d functions compiled, %d left to the lifted code" % (a.output, len(emit), len(prog.bad)))
    for e, w in sorted(prog.bad.items()):
        print("  0x%05X: %s" % (e, w))
    if a.abi:
        odd = prog.reads_of_dead()
        print("  registers read after a call that leaves nothing in them: %d (made zero there)" % len(odd))
        for c, t, r, h in odd:
            print("    call at 0x%05X of %s, r%d, read at %s" % (c, "0x%05X" % t if t else "a pointer", r, "0x%05X" % h if h else "?"))
    if a.report:
        fs = prog.funcs
        json.dump({"functions": {"%05X" % e: {"ops": sum(len(b.ops) for b in fs[e].blocks.values()), "blocks": len(fs[e].blocks),
                                              "live_out": {str(r): lget(fs[e].lo, r) for r in lregs(fs[e].lo)},
                                              "use": {str(r): lget(fs[e].use, r) for r in lregs(fs[e].use)}, "may": sorted(fs[e].may)} for e in sorted(emit)},
                   "left": {"%05X" % e: w for e, w in prog.bad.items()}}, open(a.report, "w"), indent=1)


if __name__ == "__main__":
    main()
