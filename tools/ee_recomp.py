#!/usr/bin/env python3
"""Static recompiler for the EE (R5900) code of MGS3_N.ELF: game code -> C++ against the runtime.

    python -I tools/ee_recomp.py disc/MGS3_N.unpacked.bin OUTDIR [--overlay NAME=FILE ...] [--shards N]

Modules: the unpacked executable image (tools/unpack_elf.py; loaded at 0x00100000) and stage
code overlays (tools/extract_overlays.py; loaded at 0x002DA680, one stage at a time). Functions
are found by recursive descent from the entry points (the executable's; an overlay's header
entries and command table), `jal` targets and code pointers in data. Writes OUTDIR/rc_<module>_NN.cpp
(the functions) and OUTDIR/rc_table.cpp (the tables, with a hash of the code each function was
made from). The output is derived from the user's own disc: it stays in the build directory and
is never committed or distributed.

Every function leaves exactly the state the interpreter would (runtime/src/recomp.h): what it
doesn't translate runs through the interpreter one instruction at a time (rc_interp), and what
it can't follow (syscalls, jumps through registers to unknown places, calls to code that isn't
recompiled) ends the function with cpu.pc set, for the interpreter to go on. See docs/RECOMP.md.
"""
import argparse
import os
import struct
import sys

BASE = 0x00100000
ENTRY = 0x00100024
OVERLAY_BASE = 0x002DA680
MAX_FN_WORDS = 1 << 15


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


class Ins:
    __slots__ = ('pc', 'w', 'kind', 'c', 'target', 'cond', 'likely', 'rs', 'rd', 'wr0', 'mem', 'table')

    def __init__(self, pc, w):
        self.pc, self.w = pc, w
        self.kind = 'bail'      # alu / mem / interp / br / j / jal / jr / jalr / bail / nop
        self.c = ''             # C statement(s) for alu
        self.target = None
        self.cond = None
        self.likely = False
        self.rs = self.rd = 0
        self.wr0 = False        # writes r0 (reset it afterwards)
        self.mem = None         # (load/store, bits, C address, register expression / dest)
        self.table = None       # jr through a switch table: its targets


def decode(pc, w):
    i = Ins(pc, w)
    op, rs, rt, rd, sa, fn = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
    imm = w & 0xFFFF
    simm = sx16(imm)
    G = lambda r: 'g[%d].lo' % r
    btarget = (pc + 4 + (simm << 2)) & 0xFFFFFFFF

    def alu(dst, code):
        i.kind, i.c, i.wr0 = 'alu', code, dst == 0

    def br(cond, likely):
        i.kind, i.cond, i.likely, i.target = 'br', cond, likely, btarget

    def interp():
        i.kind = 'interp'

    if w == 0:
        i.kind = 'nop'
        return i
    if op == 0x00:
        sh = {0x00: 'sx32((uint32_t){rt} << %d)' % sa, 0x02: 'sx32((uint32_t){rt} >> %d)' % sa,
              0x03: 'sx32((uint32_t)((int32_t){rt} >> %d))' % sa,
              0x04: 'sx32((uint32_t){rt} << ({rs} & 31))', 0x06: 'sx32((uint32_t){rt} >> ({rs} & 31))',
              0x07: 'sx32((uint32_t)((int32_t){rt} >> ({rs} & 31)))',
              0x14: '{rt} << ({rs} & 63)', 0x16: '{rt} >> ({rs} & 63)', 0x17: '(uint64_t)((int64_t){rt} >> ({rs} & 63))',
              0x20: 'sx32((uint32_t){rs} + (uint32_t){rt})', 0x21: 'sx32((uint32_t){rs} + (uint32_t){rt})',
              0x22: 'sx32((uint32_t){rs} - (uint32_t){rt})', 0x23: 'sx32((uint32_t){rs} - (uint32_t){rt})',
              0x24: '{rs} & {rt}', 0x25: '{rs} | {rt}', 0x26: '{rs} ^ {rt}', 0x27: '~({rs} | {rt})',
              0x2A: '(uint64_t)((int64_t){rs} < (int64_t){rt})', 0x2B: '(uint64_t)({rs} < {rt})',
              0x2C: '{rs} + {rt}', 0x2D: '{rs} + {rt}', 0x2E: '{rs} - {rt}', 0x2F: '{rs} - {rt}',
              0x38: '{rt} << %d' % sa, 0x3A: '{rt} >> %d' % sa, 0x3B: '(uint64_t)((int64_t){rt} >> %d)' % sa,
              0x3C: '{rt} << %d' % (sa + 32), 0x3E: '{rt} >> %d' % (sa + 32), 0x3F: '(uint64_t)((int64_t){rt} >> %d)' % (sa + 32)}
        if fn in sh:
            alu(rd, '%s = %s;' % (G(rd), sh[fn].replace('sx32', 'rc_sx32').format(rs=G(rs), rt=G(rt))))
        elif fn == 0x08:
            i.kind, i.rs = 'jr', rs
        elif fn == 0x09:
            i.kind, i.rs, i.rd = 'jalr', rs, rd
        elif fn == 0x0A:
            alu(rd, 'if (%s == 0) %s = %s;' % (G(rt), G(rd), G(rs)))
        elif fn == 0x0B:
            alu(rd, 'if (%s != 0) %s = %s;' % (G(rt), G(rd), G(rs)))
        elif fn in (0x0C, 0x0D):
            pass                                  # SYSCALL / BREAK: the interpreter
        elif fn == 0x0F:
            i.kind = 'nop'                        # SYNC
        elif fn == 0x10:
            alu(rd, '%s = c.hi;' % G(rd))
        elif fn == 0x11:
            alu(-1, 'c.hi = %s;' % G(rs))
        elif fn == 0x12:
            alu(rd, '%s = c.lo;' % G(rd))
        elif fn == 0x13:
            alu(-1, 'c.lo = %s;' % G(rs))
        elif fn == 0x18:
            alu(rd, 'rc_mult(c, %d, %d, %d);' % (rs, rt, rd))
        elif fn == 0x19:
            alu(rd, 'rc_multu(c, %d, %d, %d);' % (rs, rt, rd))
        elif fn == 0x1A:
            alu(-1, 'rc_div(c, %d, %d);' % (rs, rt))
        elif fn == 0x1B:
            alu(-1, 'rc_divu(c, %d, %d);' % (rs, rt))
        elif fn == 0x28:
            alu(rd, '%s = c.sa;' % G(rd))
        elif fn == 0x29:
            alu(-1, 'c.sa = (uint32_t)%s;' % G(rs))
        elif fn in (0x30, 0x31, 0x32, 0x33, 0x34, 0x36):
            interp()                              # traps
        return i
    if op == 0x01:
        if rt in (0, 1, 2, 3):
            br(('(int64_t)%s < 0' if rt in (0, 2) else '(int64_t)%s >= 0') % G(rs), rt >= 2)
        elif rt in (0x18, 0x19):
            interp()                              # MTSAB / MTSAH
        return i                                  # (BLTZAL...: the interpreter)
    if op in (0x02, 0x03):
        i.kind = 'j' if op == 2 else 'jal'
        i.target = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
        return i
    if op in (0x04, 0x05, 0x14, 0x15):
        br('%s %s %s' % (G(rs), '==' if op in (4, 0x14) else '!=', G(rt)), op >= 0x14)
        return i
    if op in (0x06, 0x07, 0x16, 0x17):
        br('(int64_t)%s %s 0' % (G(rs), '<=' if op in (6, 0x16) else '>'), op >= 0x14)
        return i
    if op in (0x08, 0x09):
        alu(rt, '%s = rc_sx32((uint32_t)%s + 0x%Xu);' % (G(rt), G(rs), simm & 0xFFFFFFFF))
    elif op == 0x0A:
        alu(rt, '%s = (uint64_t)((int64_t)%s < %dll);' % (G(rt), G(rs), simm))
    elif op == 0x0B:
        alu(rt, '%s = (uint64_t)(%s < 0x%Xull);' % (G(rt), G(rs), simm & 0xFFFFFFFFFFFFFFFF))
    elif op == 0x0C:
        alu(rt, '%s = %s & 0x%Xu;' % (G(rt), G(rs), imm))
    elif op == 0x0D:
        alu(rt, '%s = %s | 0x%Xu;' % (G(rt), G(rs), imm))
    elif op == 0x0E:
        alu(rt, '%s = %s ^ 0x%Xu;' % (G(rt), G(rs), imm))
    elif op == 0x0F:
        alu(rt, '%s = %dll;' % (G(rt), sx16(imm) << 16))
    elif op == 0x10:
        if rs != 0x08 and not (rs == 0x10 and fn == 0x18):
            interp()                              # (BC0x, ERET: the interpreter)
    elif op == 0x11:
        if rs == 0x08:
            br('((c.fcr31 >> 23) & 1) == %d' % (rt & 1), (rt & 2) != 0)
        else:
            interp()
    elif op == 0x12:
        if rs != 0x08:
            interp()                              # VU0 macro (BC2x: the interpreter)
    elif op in (0x18, 0x19):
        alu(rt, '%s = %s + 0x%Xull;' % (G(rt), G(rs), simm & 0xFFFFFFFFFFFFFFFF))
    elif op in (0x1A, 0x1B, 0x1C, 0x22, 0x26, 0x2A, 0x2E, 0x2C, 0x2D, 0x36, 0x3E):
        interp()                                  # LDL/LDR, MMI, LWL/LWR, SWL/SWR, SDL/SDR, LQC2/SQC2
    elif op in (0x2F, 0x33):
        i.kind = 'nop'                            # CACHE / PREF
    else:
        a = '(uint32_t)(%s + 0x%Xull)' % (G(rs), simm & 0xFFFFFFFFFFFFFFFF)
        loads = {0x20: (8, '(uint64_t)(int64_t)(int8_t)'), 0x21: (16, '(uint64_t)(int64_t)(int16_t)'),
                 0x23: (32, 'rc_sx32'), 0x24: (8, '(uint64_t)'), 0x25: (16, '(uint64_t)'), 0x27: (32, '(uint64_t)'),
                 0x37: (64, '')}
        stores = {0x28: (8, '(uint8_t)'), 0x29: (16, '(uint16_t)'), 0x2B: (32, '(uint32_t)'), 0x3F: (64, '')}
        if op in loads:
            i.kind, i.mem, i.wr0 = 'mem', ('ld', loads[op][0], a, loads[op][1], rt), rt == 0
        elif op in stores:
            i.kind, i.mem = 'mem', ('st', stores[op][0], a, stores[op][1] + G(rt), rt)
        elif op == 0x1E:
            i.kind, i.mem, i.wr0 = 'mem', ('lq', 128, a, '', rt), rt == 0
        elif op == 0x1F:
            i.kind, i.mem = 'mem', ('sq', 128, a, '', rt)
        elif op == 0x31:
            i.kind, i.mem = 'mem', ('lwc1', 32, a, '', rt)
        elif op == 0x39:
            i.kind, i.mem = 'mem', ('swc1', 32, a, '', rt)
    return i


def is_ctl(k):
    return k in ('br', 'j', 'jal', 'jr', 'jalr')


class Image:
    def __init__(self, data, base):
        self.data = data
        self.base = base
        self.end = base + len(data) // 4 * 4

    def has(self, a):
        return self.base <= a < self.end and not a & 3

    def word(self, a):
        return struct.unpack_from('<I', self.data, a - self.base)[0]


def code_hash(words):
    """FNV-1a, a word at a time (as rc_hash in interp.cpp)."""
    h = 0xCBF29CE484222325
    for w in words:
        h = ((h ^ w) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def bail_next(pc, w):
    """Where code goes on after an instruction left to the interpreter: both ways of a
    branch it can't evaluate (BC0x / BC2x, BLTZAL and the like, after their delay slot), the
    next instruction after SYSCALL / BREAK (the handler returns there)."""
    op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
    if op in (0x10, 0x12) and rs == 0x08:
        return [(pc + 4 + (sx16(w & 0xFFFF) << 2)) & 0xFFFFFFFF, pc + 8]
    if op == 0x01 and 0x10 <= rt <= 0x13:
        return [pc + 8]
    if op == 0 and w & 63 in (0x0C, 0x0D):
        return [pc + 4]
    return []


def explore(img, entry, entries, ranges):
    """Instructions reachable from entry inside one function: {pc: Ins}, and its calls."""
    body, todo, calls = {}, [entry], set()
    while todo and len(body) < MAX_FN_WORDS:
        pc = todo.pop()
        while img.has(pc) and pc not in body:
            if pc != entry and pc in entries:
                break                             # (another function: reached by a tail call)
            ins = decode(pc, img.word(pc))
            body[pc] = ins
            if is_ctl(ins.kind):
                slot_pc = pc + 4
                if not img.has(slot_pc) or is_ctl(decode(slot_pc, img.word(slot_pc)).kind):
                    ins.kind = 'bail'             # (a jump in a delay slot, or none: the interpreter)
                    break
                body[slot_pc] = decode(slot_pc, img.word(slot_pc))
                if ins.kind == 'br':
                    if img.has(ins.target) and (ins.target == entry or ins.target not in entries):
                        todo.append(ins.target)
                    pc += 8
                    continue
                if ins.kind == 'j':
                    if ins.target != entry and ins.target in entries:
                        calls.add(ins.target)     # a tail call
                    elif img.has(ins.target):
                        todo.append(ins.target)
                    break
                if ins.kind in ('jal', 'jalr'):
                    if ins.kind == 'jal':
                        calls.add(ins.target)
                    pc += 8
                    continue
                if ins.rs != 31:                  # jr through a switch table: the cases are this function's
                    ins.table = jump_table(img, ranges, pc, ins.rs)
                    for t in ins.table or ():
                        if t != entry and t in entries:
                            calls.add(t)
                        elif img.has(t):
                            todo.append(t)
                break                             # jr
            if ins.kind == 'bail':
                for t in bail_next(pc, ins.w):    # (block starts: the dispatcher comes back in there)
                    if img.has(t) and (t == entry or t not in entries):
                        todo.append(t)
                break
            pc += 4
    return body, calls


def code_ranges(img):
    """Where the code is: runs of 4 KB pages with `jr ra` in them (gaps of up to two pages
    without one inside a run, for big functions), with at least 8 in all. Overlays start with
    their data; the executable's data follows its code."""
    runs, gap = [], 99
    for pg in range(img.base & ~0xFFF, img.end, 0x1000):
        a0, a1 = max(pg, img.base), min(pg + 0x1000, img.end)
        n = sum(1 for a in range(a0, a1, 4) if img.word(a) == 0x03E00008)
        if n:
            if runs and gap <= 2:
                runs[-1][1] = a1
                runs[-1][2] += n
            else:
                runs.append([a0, a1, n])
            gap = 0
        else:
            gap += 1
    return [(a0, a1) for a0, a1, n in runs if n >= 8]


def in_code(ranges, a):
    return not a & 3 and any(a0 <= a < a1 for a0, a1 in ranges)


def dest_reg(w):
    """The GPR an instruction writes, for the common ones (None: none, or not known)."""
    op = w >> 26
    if op == 0:
        return (w >> 11) & 31 if w & 63 not in (0x08, 0x0C, 0x0D, 0x0F, 0x11, 0x13, 0x18, 0x19, 0x1A, 0x1B) else None
    if op in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x18, 0x19) or 0x1A <= op <= 0x27 or op in (0x1E, 0x37):
        return (w >> 16) & 31
    if op == 0x1C:
        return (w >> 11) & 31
    if op == 3:
        return 31
    return None


def jump_table(img, ranges, pc, rs):
    """Targets of `jr rs` at pc when it goes through a switch table (GCC's: sltiu t, i, n;
    beqz t, default; ... lui b, %hi(T); addiu b, b, %lo(T); addu b, b, i*4; lw rs, off(b);
    jr rs). None if it doesn't look like one. (Only an optimisation: the code switches on the
    actual target and calls anything else.)"""
    lw = None
    for k in range(1, 5):
        w = img.word(pc - 4 * k)
        if w >> 26 == 0x23 and (w >> 16) & 31 == rs:
            lw = (pc - 4 * k, (w >> 21) & 31, sx16(w & 0xFFFF))
            break
        if dest_reg(w) == rs:
            return None
    if not lw:
        return None
    at, rb, off = lw
    add = None
    for a in range(at - 4, at - 4 * 8, -4):
        w = img.word(a)
        if w >> 26 == 0 and w & 63 in (0x21, 0x2D) and (w >> 11) & 31 == rb:
            add = (a, ((w >> 21) & 31, (w >> 16) & 31))
            break
    if not add:
        return None
    base = None
    for reg in add[1]:
        lo = 0
        for a in range(add[0] - 4, add[0] - 4 * 12, -4):
            w = img.word(a)
            op = w >> 26
            if op == 0x0F and (w >> 16) & 31 == reg:
                base = ((w & 0xFFFF) << 16) + lo
                break
            if op == 0x09 and (w >> 16) & 31 == reg and (w >> 21) & 31 == reg:
                lo = sx16(w & 0xFFFF)
                continue
            if dest_reg(w) == reg:
                break
        if base is not None:
            break
    if base is None:
        return None
    n = None
    for a in range(pc - 4, pc - 4 * 16, -4):
        w = img.word(a)
        if w >> 26 == 0x0B:
            n = w & 0xFFFF
            break
    if not n or n > 1024:
        return None
    table = (base + off) & 0xFFFFFFFF
    if not (img.has(table) and img.has(table + 4 * (n - 1))):
        return None
    targets = [img.word(table + 4 * k) for k in range(n)]
    if not all(in_code(ranges, t) for t in targets):
        return None
    return targets


def find_functions(img, seeds, outside=None, ranges=None):
    """Function entries: the seeds, jal targets (followed recursively) and code pointers
    found in data that start right after a function's end. Calls that leave the image are
    added to `outside` (an overlay's calls into the executable)."""
    ranges = ranges or code_ranges(img)
    entries = {a for a in seeds if img.has(a)}
    # Code pointers: words in the image that point into it, at an address preceded by
    # `jr ra` + delay slot (and maybe a padding word) and starting with a decodable
    # instruction, or starting with a stack frame (`addiu sp, sp, -n`; a function after one
    # that ends in a call that doesn't return follows no `jr ra`).
    for off in range(0, len(img.data) - 3, 4):
        v = struct.unpack_from('<I', img.data, off)[0]
        if not in_code(ranges, v) or v < img.base + 12:
            continue
        prev, prev2 = img.word(v - 4), img.word(v - 8)
        first = img.word(v)
        ret = prev2 == 0x03E00008 or (prev == 0 and img.word(v - 12) == 0x03E00008)
        if (ret and decode(v, first).kind != 'bail') or \
                (first >> 16 == 0x27BD and first & 0x8000):
            entries.add(v)
    # Every `jal` in the code (a linear sweep): whole call trees hang off functions that are
    # only reached through pointers built at run time. And those pointers: `lui` + `addiu` /
    # `ori` constants that point into the code. (A wrong guess costs nothing but size: a
    # function that is split becomes a tail call.)
    for a0, a1 in ranges:
        for a in range(a0, a1, 4):
            w = img.word(a)
            op = w >> 26
            if op == 3:
                t = (a + 4) & 0xF0000000 | (w & 0x3FFFFFF) << 2
                if in_code(ranges, t):
                    entries.add(t)
                elif not img.has(t) and outside is not None:
                    outside.add(t)
            elif op == 0x0F:
                rt = (w >> 16) & 31
                for b in range(a + 4, min(a + 36, a1), 4):
                    x = img.word(b)
                    if x >> 26 in (0x09, 0x0D) and (x >> 21) & 31 == rt:
                        t = ((w & 0xFFFF) << 16) + (sx16(x & 0xFFFF) if x >> 26 == 0x09 else x & 0xFFFF)
                        t &= 0xFFFFFFFF
                        if in_code(ranges, t) and decode(t, img.word(t)).kind != 'bail':
                            entries.add(t)
                        elif not img.has(t) and outside is not None and BASE <= t < OVERLAY_BASE:
                            outside.add(t)
                        break
                    if dest_reg(x) == rt:
                        break
    # jal targets, by recursive descent.
    todo = sorted(entries)
    done = set()
    while todo:
        e = todo.pop()
        if e in done:
            continue
        done.add(e)
        _, calls = explore(img, e, entries, ranges)
        for t in calls:
            if img.has(t) and t not in entries:
                entries.add(t)
                todo.append(t)
            elif not img.has(t) and outside is not None:
                outside.add(t)
    return sorted(e for e in entries if img.has(e))


def slots_of(body):
    return {pc + 4 for pc, ins in body.items() if is_ctl(ins.kind)}


def fn_name(mod, entry, names):
    """The C++ name: rc_<module>_<address>, then the Ghidra name when there is one."""
    n = names.get(entry) if mod == 'elf' else None
    return 'rc_%s_%08X' % (mod, entry) + ('_' + n if n else '')


def read_symbols(path):
    """ghidra/symbols.txt: `<hex address> <name> f` lines (functions) -> {address: name}."""
    names = {}
    if path and os.path.exists(path):
        for line in open(path, encoding='utf-8', errors='replace'):
            p = line.split('#', 1)[0].split()
            if len(p) >= 3 and p[2] == 'f' and all(ch.isalnum() or ch == '_' for ch in p[1]):
                try:
                    names[int(p[0], 16)] = p[1]
                except ValueError:
                    pass
    return names


def emit_function(img, entry, entries, mod, ranges, pointed=frozenset(), names={}):
    body, _ = explore(img, entry, entries, ranges)
    if not body:
        return None, [], []
    # Block starts: the entry, branch targets, the instruction after a branch / call + delay slot.
    leaders = {entry}
    slots = slots_of(body)
    # Addresses in data that point into the body (switch tables the analysis can't read, labels
    # stored as pointers): block starts, so calls and jumps through them come straight in.
    leaders.update(a for a in body if a in pointed and a not in slots)
    for pc, ins in body.items():
        if ins.kind in ('br', 'j') and ins.target in body:
            leaders.add(ins.target)
        if is_ctl(ins.kind) and pc + 8 in body:
            leaders.add(pc + 8)
        for t in ins.table or ():
            if t in body:
                leaders.add(t)
        if ins.kind == 'bail':
            leaders.update(t for t in bail_next(pc, ins.w) if t in body)
    # After a load / store through a hardware register's address (a `lui` of 0x1000-0x1FFF in
    # the same straight run): such an access can make the function stop right after it, and
    # the dispatcher can only come back in at a block start.
    sl = slots_of(body)
    hw = set()
    for pc in sorted(body):
        if pc - 4 not in body:
            hw = set()
        ins = body[pc]
        w = ins.w
        if ins.kind == 'mem' and (w >> 21) & 31 in hw and pc + 4 in body and pc not in sl:
            leaders.add(pc + 4)
        op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
        if op == 0x0F:
            if 0x1000 <= (w & 0xFFFF) < 0x2000:
                hw.add(rt)
            else:
                hw.discard(rt)
        elif op in (0x09, 0x0D) and rs == rt:
            pass                                  # (addiu / ori: still the same register block)
        elif dest_reg(w) is not None:
            hw.discard(dest_reg(w))
    order = sorted(body)
    name = fn_name(mod, entry, names)
    out = []
    w = out.append
    w('static int %s(Emu& e, uint32_t at) {' % name)
    w('    Cpu& c = e.cpu; u128* g = c.gpr; (void)g;')
    w('    switch (at) {')
    for l in sorted(leaders):
        w('        case 0x%08Xu: goto L_%08X;' % (l, l))
    w('        default: c.pc = at; return RC_BAIL;')
    w('    }')

    def go(addr):
        """Continue at addr: a block of this function, another function (a tail call), or a stop."""
        if addr in body:
            return 'goto L_%08X;' % addr
        if addr in entries:
            return 'RC_TAIL(0x%08Xu);' % addr
        return '{ c.pc = 0x%08Xu; return RC_BAIL; }' % addr

    def bail(pc_expr, d):
        fix = ' e.steps -= %d;' % d if d else ''
        return '{%s c.pc = %s; return RC_BAIL; }' % (fix, pc_expr)

    def emit_ins(ins, k, n, next_pc, ind):
        """One non-control instruction, k-th of n counted in the block; next_pc: where to go on a stop."""
        d_after = n - k - 1                       # (the count beyond this instruction, once it's done)
        s = []
        if ins.kind == 'nop':
            return s
        if ins.kind == 'alu':
            s.append(ins.c)
        elif ins.kind == 'interp':
            fix = '' if next_pc == '0x%08Xu' % (ins.pc + 4) else 'if (c.pc == 0x%08Xu) c.pc = %s; ' % (ins.pc + 4, next_pc)
            s.append('e.steps -= %d; if (rc_interp(e, 0x%08Xu, 0x%08Xu)) { %sreturn RC_BAIL; } e.steps += %d;'
                     % (n - k, ins.pc, ins.w, fix, d_after))
            return s
        elif ins.kind == 'mem':
            kind, bits, a, cv, r = ins.mem
            d = n - k
            stop = 'if (slow_) %s' % bail(next_pc, d_after)
            if kind == 'ld':   # (a load into r0 still reads: hardware registers can count reads)
                dst = 'g[%d].lo = ' % r if r else '(void)'
                s.append('{ bool slow_ = false; %s%s(rc_r%d(e, %s, %d, slow_)); %s }' % (dst, cv, bits, a, d, stop))
                return s
            elif kind == 'st':
                s.append('{ bool slow_ = false; rc_w%d(e, %s, %s, %d, slow_); %s }' % (bits, a, cv, d, stop))
            elif kind == 'lq':
                s.append('{ bool slow_ = false; uint32_t a_ = %s & ~15u; uint64_t lo_ = rc_r64(e, a_, %d, slow_); '
                         'uint64_t hi_ = rc_r64(e, a_ + 8, %d, slow_); %s %s }' % (a, d, d, 'g[%d].lo = lo_; g[%d].hi = hi_;' % (r, r) if r else '(void)lo_; (void)hi_;', stop))
                return s
            elif kind == 'sq':
                s.append('{ bool slow_ = false; uint32_t a_ = %s & ~15u; rc_w64(e, a_, g[%d].lo, %d, slow_); '
                         'rc_w64(e, a_ + 8, g[%d].hi, %d, slow_); %s }' % (a, r, d, r, d, stop))
            elif kind == 'lwc1':
                s.append('{ bool slow_ = false; uint32_t v_ = rc_r32(e, %s, %d, slow_); std::memcpy(&c.fpr[%d], &v_, 4); %s }' % (a, d, r, stop))
            elif kind == 'swc1':
                s.append('{ bool slow_ = false; uint32_t v_; std::memcpy(&v_, &c.fpr[%d], 4); rc_w32(e, %s, v_, %d, slow_); %s }' % (r, a, d, stop))
        if ins.wr0:
            s.append('g[0].lo = 0; g[0].hi = 0;')
        return s

    ind = '    '
    for pc in sorted(leaders):
        # A block: from pc to a control instruction + its slot, a stop, or the next block start.
        blk = []
        p = pc
        while p in body:
            if p != pc and p in leaders:
                break
            ins = body[p]
            blk.append(ins)
            if is_ctl(ins.kind) or ins.kind == 'bail':
                break
            p += 4
        last = blk[-1]
        ctl = is_ctl(last.kind)
        n = len(blk) + (1 if ctl else 0) - (1 if last.kind == 'bail' else 0)
        w('L_%08X:' % pc)
        if n:
            w(ind + 'if (e.steps + %d > rc_target) { c.pc = 0x%08Xu; return RC_BAIL; }' % (n, pc))
            w(ind + 'e.steps += %d;' % n)
        for k, ins in enumerate(blk):
            if ins is last and (ctl or ins.kind == 'bail'):
                break
            for line in emit_ins(ins, k, n, '0x%08Xu' % (ins.pc + 4), ind):
                w(ind + line)
        if last.kind == 'bail':
            w(ind + 'c.pc = 0x%08Xu; return RC_BAIL;' % last.pc)
        elif ctl:
            k = len(blk) - 1
            slot = body[last.pc + 4]
            nxt = last.pc + 8
            if last.kind == 'br':
                tgt = last.target
                tgo = go(tgt)
                if last.likely:
                    w(ind + 'if (%s) {' % last.cond)
                    for line in emit_ins(slot, k + 1, n, '0x%08Xu' % tgt, ind):
                        w(ind + '    ' + line)
                    w(ind + '    ' + tgo)
                    w(ind + '}')
                    w(ind + 'e.steps -= 1;')
                else:
                    w(ind + '{ const bool t_ = %s;' % last.cond)
                    for line in emit_ins(slot, k + 1, n, '(t_ ? 0x%08Xu : 0x%08Xu)' % (tgt, nxt), ind):
                        w(ind + '  ' + line)
                    w(ind + '  if (t_) %s }' % tgo)
                w(ind + go(nxt))
            elif last.kind in ('j', 'jal'):
                tgt = last.target
                if last.kind == 'jal':
                    w(ind + 'g[31].lo = 0x%08Xu;' % nxt)
                for line in emit_ins(slot, k + 1, n, '0x%08Xu' % tgt, ind):
                    w(ind + line)
                if last.kind == 'j' and tgt in body and not (tgt != entry and tgt in entries):
                    w(ind + 'goto L_%08X;' % tgt)
                elif last.kind == 'j':
                    w(ind + 'RC_TAIL(0x%08Xu);' % tgt)   # tail call: returns where the callee does
                else:
                    w(ind + 'if (rc_call(e, 0x%08Xu, 0x%08Xu)) return RC_BAIL;' % (tgt, nxt))
                    w(ind + go(nxt))
            elif last.kind == 'jr':
                w(ind + '{ const uint32_t t_ = (uint32_t)g[%d].lo;' % last.rs)
                for line in emit_ins(slot, k + 1, n, 't_', ind):
                    w(ind + '  ' + line)
                if last.rs == 31:
                    w(ind + '  c.pc = t_; return RC_RET; }')
                else:
                    cases = sorted({t for t in last.table or () if t in body})
                    if cases:
                        w(ind + '  switch (t_) {')
                        for t in cases:
                            w(ind + '    case 0x%08Xu: goto L_%08X;' % (t, t))
                        w(ind + '  }')
                    w(ind + '  RC_TAIL(t_); }')
            elif last.kind == 'jalr':
                w(ind + '{ const uint32_t t_ = (uint32_t)g[%d].lo; g[%d].lo = 0x%08Xu;%s' % (
                    last.rs, last.rd, nxt, ' g[0].lo = 0; g[0].hi = 0;' if last.rd == 0 else ''))
                for line in emit_ins(slot, k + 1, n, 't_', ind):
                    w(ind + '  ' + line)
                w(ind + '  if (rc_call(e, t_, 0x%08Xu)) return RC_BAIL; }' % nxt)
                w(ind + go(nxt))
        else:
            # Ran into the next block start (or the end of what was explored).
            w(ind + go(p))
    w('}')
    # Spans of code it was made from.
    spans = []
    for pc in order:
        if spans and spans[-1][0] + spans[-1][1] * 4 == pc:
            spans[-1][1] += 1
        else:
            spans.append([pc, 1])
    return '\n'.join(out), spans, sorted(leaders)


def overlay_seeds(img):
    """An overlay's header (docs/NOTES.md "Overlay header"): +0x10 entry, +0x14 another code
    pointer, +0x0C the command table ({id, handler} pairs up to handler 0)."""
    seeds = [img.word(img.base + 0x10), img.word(img.base + 0x14)]
    t = img.word(img.base + 0x0C)
    while img.has(t) and img.has(t + 4) and img.word(t + 4):
        seeds.append(img.word(t + 4))
        t += 8
    return seeds


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('image')
    ap.add_argument('outdir')
    ap.add_argument('--overlay', action='append', default=[], metavar='NAME=FILE')
    ap.add_argument('--shards', type=int, default=16)
    ap.add_argument('--overlay-shards', type=int, default=8)
    ap.add_argument('--symbols', help='ghidra/symbols.txt: function names for the executable')
    a = ap.parse_args()
    names = read_symbols(a.symbols)
    mods = [('elf', Image(open(a.image, 'rb').read(), BASE), [ENTRY], a.shards, False)]
    for spec in a.overlay:
        name, path = spec.split('=', 1)
        img = Image(open(path, 'rb').read(), OVERLAY_BASE)
        mods.append((name, img, overlay_seeds(img), a.overlay_shards, True))
    os.makedirs(a.outdir, exist_ok=True)
    head = '// Generated by tools/ee_recomp.py from the user\'s disc. Do not commit or distribute.\n#include "recomp.h"\n'
    table = [head]
    T = table.append
    T('namespace {\n')
    mod_rows = []
    total = [0, 0, 0]
    # Overlays first: their calls into the executable are entries there too (the executable
    # may reach those functions only through pointers).
    found, into, ranges = {}, set(), {}
    for mod, img, seeds, nsh, is_ovl in mods:
        ranges[mod] = code_ranges(img)
    for mod, img, seeds, nsh, is_ovl in mods[1:]:
        found[mod] = find_functions(img, seeds, into, ranges[mod])
        into.update(x for x in seeds if not img.has(x))   # (command-table handlers in the executable)
    found['elf'] = find_functions(mods[0][1], mods[0][2] + sorted(t for t in into if in_code(ranges['elf'], t)), None, ranges['elf'])
    for mi, (mod, img, seeds, nsh, is_ovl) in enumerate(mods):
        entries = found[mod]
        entry_set = set(entries)
        rg = ranges[mod]
        pointed = {v for k, v in enumerate(struct.unpack('<%dI' % (len(img.data) // 4), img.data[:len(img.data) // 4 * 4]))
                   if in_code(rg, v) and not in_code(rg, img.base + 4 * k)}
        shards = [[] for _ in range(nsh)]
        fns = []          # (entry, spans, leaders, shard)
        for entry in entries:
            code, spans, leaders = emit_function(img, entry, entry_set, mod, ranges[mod], pointed, names)
            if code is None:
                continue
            sh = len(fns) % nsh
            shards[sh].append((entry, code))
            fns.append((entry, spans, leaders, sh))
        for sh in range(nsh):
            with open(os.path.join(a.outdir, 'rc_%s_%02d.cpp' % (mod, sh)), 'w', newline='\n') as f:
                f.write(head)
                for entry, code in shards[sh]:
                    f.write(code + '\n')
                arr = 'rc_%s_shard_%02d' % (mod, sh)
                f.write('extern int (*const %s[])(Emu&, uint32_t);\n' % arr)   # (a const array is internal otherwise)
                f.write('int (*const %s[])(Emu&, uint32_t) = {%s};\n' % (arr, ', '.join(fn_name(mod, e, names) for e, _ in shards[sh]) or 'nullptr'))
        T('}\n')
        for sh in range(nsh):
            T('extern int (*const rc_%s_shard_%02d[])(Emu&, uint32_t);\n' % (mod, sh))
        T('namespace {\n')
        pos = [0] * nsh
        best = {}
        for k, (entry, spans, leaders, sh) in enumerate(fns):
            T('const uint32_t %s_S%d[] = {%s};\n' % (mod, k, ', '.join('0x%X, %d' % (q, c) for q, c in spans)))
            pages = sorted({(q + 4 * j) >> 12 & 0x1FFF for q, c in spans for j in range(c)})
            T('const uint16_t %s_P%d[] = {%s}; uint32_t %s_V%d[%d];\n' % (mod, k, ', '.join(str(x) for x in pages), mod, k, len(pages)))
            for l in leaders:   # (a function's own entry wins over the same pc inside another)
                if l not in best or (entry == l and fns[best[l]][0] != l):
                    best[l] = k
        T('RcFn %s_fns[] = {\n' % mod)
        for k, (entry, spans, leaders, sh) in enumerate(fns):
            pages = sorted({(q + 4 * j) >> 12 & 0x1FFF for q, c in spans for j in range(c)})
            h = code_hash(img.word(q + 4 * j) for q, c in spans for j in range(c))
            T('    {0x%08Xu, rc_%s_shard_%02d[%d], %s_S%d, %d, %s_P%d, %d, %s_V%d, 0x%016Xull, %d, 0, nullptr},\n'
              % (entry, mod, sh, pos[sh], mod, k, len(spans), mod, k, len(pages), mod, k, h, mi))
            pos[sh] += 1
        T('};\nconst RcEntry %s_entries[] = {\n' % mod)
        for l in sorted(best):
            T('    {0x%08Xu, %d},\n' % (l, best[l]))
        T('};\n')
        hdr = [img.word(img.base + 4 * j) for j in range(6)]
        mod_rows.append('    {"%s", 0x%08Xu, %du, %s_fns, %du, %s_entries, %du, %s, {%s}},\n' % (
            mod, img.base, (img.end - img.base) // 4, mod, len(fns), mod, len(best), 'true' if is_ovl else 'false',
            ', '.join('0x%08Xu' % x for x in hdr)))
        n_ins = sum(sum(c for _, c in sp) for _, sp, _, _ in fns)
        total[0] += len(fns); total[1] += len(best); total[2] += n_ins
        print('ee_recomp: %-8s %5d functions, %6d block starts, %7d instructions' % (mod, len(fns), len(best), n_ins))
    T('}\nconst RcModule rc_modules[] = {\n%s};\nconst uint32_t rc_nmodules = %d;\n' % (''.join(mod_rows), len(mods)))
    with open(os.path.join(a.outdir, 'rc_table.cpp'), 'w', newline='\n') as f:
        f.write(''.join(table))
    print('ee_recomp: %d modules, %d functions, %d block starts, %d instructions' % (len(mods), total[0], total[1], total[2]))


if __name__ == '__main__':
    main()
