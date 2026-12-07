#!/usr/bin/env python3
"""Static recompiler for the EE (R5900) code of MGS3_N.ELF: game code -> C++ against the runtime.

    python -I tools/ee_recomp.py disc/MGS3_N.unpacked.bin OUTDIR [--shards N]

Reads the unpacked executable image (tools/unpack_elf.py; loaded at 0x00100000), finds
functions by recursive descent from the entry point, `jal` targets and code pointers in data,
and writes OUTDIR/rc_NN.cpp (the functions) and OUTDIR/rc_table.cpp (tables and the image the
code was made from). The output is derived from the user's own disc: it stays in the build
directory and is never committed or distributed.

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
MAX_FN_WORDS = 1 << 15


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


class Ins:
    __slots__ = ('pc', 'w', 'kind', 'c', 'target', 'cond', 'likely', 'rs', 'rd', 'wr0', 'mem')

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
    def __init__(self, data):
        self.data = data
        self.end = BASE + len(data) // 4 * 4

    def has(self, a):
        return BASE <= a < self.end and not a & 3

    def word(self, a):
        return struct.unpack_from('<I', self.data, a - BASE)[0]


def explore(img, entry, entries):
    """Instructions reachable from entry inside one function: {pc: Ins}, and its calls."""
    body, todo, calls = {}, [entry], set()
    while todo and len(body) < MAX_FN_WORDS:
        pc = todo.pop()
        while img.has(pc) and pc not in body:
            ins = decode(pc, img.word(pc))
            body[pc] = ins
            if is_ctl(ins.kind):
                slot_pc = pc + 4
                if not img.has(slot_pc) or is_ctl(decode(slot_pc, img.word(slot_pc)).kind):
                    ins.kind = 'bail'             # (a jump in a delay slot, or none: the interpreter)
                    break
                body[slot_pc] = decode(slot_pc, img.word(slot_pc))
                if ins.kind == 'br':
                    if img.has(ins.target):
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
                break                             # jr
            if ins.kind == 'bail':
                break
            pc += 4
    return body, calls


def find_functions(img):
    """Function entries: the entry point, jal targets (followed recursively) and code
    pointers found in data that start right after a function's end."""
    entries = {ENTRY}
    # Code pointers: words in the image that point into it, at an address preceded by
    # `jr ra` + delay slot or by padding (zero), and starting with a decodable instruction.
    for off in range(0, len(img.data) - 3, 4):
        v = struct.unpack_from('<I', img.data, off)[0]
        if not img.has(v) or v < BASE + 8:
            continue
        prev, prev2 = img.word(v - 4), img.word(v - 8)
        if prev2 == 0x03E00008 or prev == 0:
            if decode(v, img.word(v)).kind != 'bail':
                entries.add(v)
    # jal targets, by recursive descent.
    todo = sorted(entries)
    done = set()
    while todo:
        e = todo.pop()
        if e in done:
            continue
        done.add(e)
        _, calls = explore(img, e, entries)
        for t in calls:
            if img.has(t) and t not in entries:
                entries.add(t)
                todo.append(t)
    return sorted(e for e in entries if img.has(e))


def emit_function(img, entry, entries, fidx):
    body, _ = explore(img, entry, entries)
    if not body:
        return None, [], []
    # Block starts: the entry, branch targets, the instruction after a branch / call + delay slot.
    leaders = {entry}
    for pc, ins in body.items():
        if ins.kind in ('br', 'j') and ins.target in body:
            leaders.add(ins.target)
        if is_ctl(ins.kind) and pc + 8 in body:
            leaders.add(pc + 8)
    slots = {pc + 4 for pc, ins in body.items() if is_ctl(ins.kind)}
    order = sorted(body)
    name = 'rc_%08X' % entry
    out = []
    w = out.append
    w('static int %s(Emu& e, uint32_t at) {' % name)
    w('    Cpu& c = e.cpu; u128* g = c.gpr; (void)g;')
    w('    switch (at) {')
    for l in sorted(leaders):
        w('        case 0x%08Xu: goto L_%08X;' % (l, l))
    w('        default: c.pc = at; return RC_BAIL;')
    w('    }')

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
            stop = 'if (slow_ && rc_ep_changed(e)) %s' % bail(next_pc, d_after)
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
                tgo = ('goto L_%08X;' % tgt) if tgt in body else ('{ c.pc = 0x%08Xu; return RC_BAIL; }' % tgt)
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
                w(ind + ('goto L_%08X;' % nxt if nxt in body else 'c.pc = 0x%08Xu; return RC_BAIL;' % nxt))
            elif last.kind in ('j', 'jal'):
                tgt = last.target
                if last.kind == 'jal':
                    w(ind + 'g[31].lo = 0x%08Xu;' % nxt)
                for line in emit_ins(slot, k + 1, n, '0x%08Xu' % tgt, ind):
                    w(ind + line)
                if last.kind == 'j' and tgt in body and not (tgt != entry and tgt in entries):
                    w(ind + 'goto L_%08X;' % tgt)
                elif last.kind == 'j':
                    w(ind + 'return rc_call(e, 0x%08Xu, 0);' % tgt)   # tail call: returns where the callee does
                else:
                    w(ind + 'if (rc_call(e, 0x%08Xu, 0x%08Xu)) return RC_BAIL;' % (tgt, nxt))
                    w(ind + ('goto L_%08X;' % nxt if nxt in body else 'c.pc = 0x%08Xu; return RC_BAIL;' % nxt))
            elif last.kind == 'jr':
                w(ind + '{ const uint32_t t_ = (uint32_t)g[%d].lo;' % last.rs)
                for line in emit_ins(slot, k + 1, n, 't_', ind):
                    w(ind + '  ' + line)
                if last.rs == 31:
                    w(ind + '  c.pc = t_; return RC_RET; }')
                else:
                    w(ind + '  return rc_call(e, t_, 0); }')
            elif last.kind == 'jalr':
                w(ind + '{ const uint32_t t_ = (uint32_t)g[%d].lo; g[%d].lo = 0x%08Xu;%s' % (
                    last.rs, last.rd, nxt, ' g[0].lo = 0; g[0].hi = 0;' if last.rd == 0 else ''))
                for line in emit_ins(slot, k + 1, n, 't_', ind):
                    w(ind + '  ' + line)
                w(ind + '  if (rc_call(e, t_, 0x%08Xu)) return RC_BAIL; }' % nxt)
                w(ind + ('goto L_%08X;' % nxt if nxt in body else 'c.pc = 0x%08Xu; return RC_BAIL;' % nxt))
        else:
            # Ran into the next block start (or the end of what was explored).
            w(ind + ('goto L_%08X;' % p if p in body else 'c.pc = 0x%08Xu; return RC_BAIL;' % p))
    w('}')
    # Spans of code it was made from.
    spans = []
    for pc in order:
        if spans and spans[-1][0] + spans[-1][1] * 4 == pc:
            spans[-1][1] += 1
        else:
            spans.append([pc, 1])
    return '\n'.join(out), spans, sorted(leaders)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('image')
    ap.add_argument('outdir')
    ap.add_argument('--shards', type=int, default=16)
    a = ap.parse_args()
    data = open(a.image, 'rb').read()
    img = Image(data)
    entries = find_functions(img)
    entry_set = set(entries)
    os.makedirs(a.outdir, exist_ok=True)
    head = '// Generated by tools/ee_recomp.py from the user\'s disc. Do not commit or distribute.\n#include "recomp.h"\n'
    shards = [[] for _ in range(a.shards)]
    fns = []          # (entry, spans, leaders, shard)
    for n, entry in enumerate(entries):
        code, spans, leaders = emit_function(img, entry, entry_set, n)
        if code is None:
            continue
        s = len(fns) % a.shards
        shards[s].append((entry, code))
        fns.append((entry, spans, leaders, s))
    for s in range(a.shards):
        with open(os.path.join(a.outdir, 'rc_%02d.cpp' % s), 'w', newline='\n') as f:
            f.write(head)
            for entry, code in shards[s]:
                f.write(code + '\n')
            f.write('extern int (*const rc_shard_%02d[])(Emu&, uint32_t);\n' % s)   # (a const array is internal otherwise)
            f.write('int (*const rc_shard_%02d[])(Emu&, uint32_t) = {%s};\n' % (
                s, ', '.join('rc_%08X' % e for e, _ in shards[s]) or 'nullptr'))
    with open(os.path.join(a.outdir, 'rc_table.cpp'), 'w', newline='\n') as f:
        f.write(head)
        for s in range(a.shards):
            f.write('extern int (*const rc_shard_%02d[])(Emu&, uint32_t);\n' % s)
        pos = [0] * a.shards
        entries_out = []
        for k, (entry, spans, leaders, s) in enumerate(fns):
            f.write('static const uint32_t S%d[] = {%s};\n' % (k, ', '.join('0x%X, %d' % (p, c) for p, c in spans)))
            pages = sorted({(p + 4 * j) >> 12 & 0x1FFF for p, c in spans for j in range(c)})
            f.write('static const uint16_t P%d[] = {%s}; static uint32_t V%d[%d];\n' % (k, ', '.join(str(x) for x in pages), k, len(pages)))
            for l in leaders:
                entries_out.append((l, k))
        f.write('RcFn rc_fns[] = {\n')
        for k, (entry, spans, leaders, s) in enumerate(fns):
            pages = sorted({(p + 4 * j) >> 12 & 0x1FFF for p, c in spans for j in range(c)})
            f.write('    {0x%08Xu, rc_shard_%02d[%d], S%d, %d, P%d, %d, V%d, 0},\n' % (entry, s, pos[s], k, len(spans), k, len(pages), k))
            pos[s] += 1
        f.write('};\nconst uint32_t rc_nfns = %d;\n' % len(fns))
        # Block starts: a function's own entry wins over the same pc inside another function.
        best = {}
        for l, k in entries_out:
            if l not in best or fns[k][0] == l:
                best[l] = k
        f.write('const RcEntry rc_entries[] = {\n')
        for l in sorted(best):
            f.write('    {0x%08Xu, %d},\n' % (l, best[l]))
        f.write('};\nconst uint32_t rc_nentries = %d;\n' % len(best))
        words = len(data) // 4
        f.write('const uint32_t rc_image_base = 0x%08Xu, rc_image_words = %d;\nconst uint32_t rc_image[] = {\n' % (BASE, words))
        for off in range(0, words, 8):
            f.write(', '.join('0x%08X' % x for x in struct.unpack_from('<%dI' % min(8, words - off), data, off * 4)) + ',\n')
        f.write('};\n')
    n_ins = sum(sum(c for _, c in sp) for _, sp, _, _ in fns)
    print('ee_recomp: %d functions, %d block starts, %d instructions' % (len(fns), len(best), n_ins))


if __name__ == '__main__':
    main()
