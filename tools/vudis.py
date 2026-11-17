"""Minimal VU micro-mode disassembler (upper + lower pairs) for debugging.

Usage: python tools/vudis.py <code.bin> <start_hex> <count> [--base HEX]
  code.bin: VU micro memory (e.g. the first 16 KB of runtime --vu1-hang-dump output)
  start/count in instruction pairs' byte address / number of pairs.
"""
import struct
import sys

DEST = lambda d: ''.join(c for i, c in enumerate('xyzw') if d & (8 >> i)) or '-'
BC = 'xyzw'

UP1 = {0x00: 'addbc', 0x04: 'subbc', 0x08: 'maddbc', 0x0C: 'msubbc', 0x10: 'maxbc', 0x14: 'minibc', 0x18: 'mulbc'}
UP1S = {0x1C: 'mulq', 0x1D: 'maxi', 0x1E: 'muli', 0x1F: 'minii', 0x20: 'addq', 0x21: 'maddq', 0x22: 'addi', 0x23: 'maddi',
        0x24: 'subq', 0x25: 'msubq', 0x26: 'subi', 0x27: 'msubi', 0x28: 'add', 0x29: 'madd', 0x2A: 'mul', 0x2B: 'max',
        0x2C: 'sub', 0x2D: 'msub', 0x2E: 'opmsub', 0x2F: 'mini'}
UP2 = {0x00: 'addabc', 0x04: 'subabc', 0x08: 'maddabc', 0x0C: 'msubabc', 0x18: 'mulabc'}
UP2S = {0x10: 'itof0', 0x11: 'itof4', 0x12: 'itof12', 0x13: 'itof15', 0x14: 'ftoi0', 0x15: 'ftoi4', 0x16: 'ftoi12',
        0x17: 'ftoi15', 0x1C: 'mulaq', 0x1D: 'abs', 0x1E: 'mulai', 0x1F: 'clipw', 0x20: 'addaq', 0x21: 'maddaq',
        0x22: 'addai', 0x23: 'maddai', 0x24: 'subaq', 0x25: 'msubaq', 0x26: 'subai', 0x27: 'msubai', 0x28: 'adda',
        0x29: 'madda', 0x2A: 'mula', 0x2C: 'suba', 0x2D: 'msuba', 0x2E: 'opmula', 0x2F: 'nop', 0x2B: 'nop?'}
LO2 = {0x30: 'move', 0x31: 'mr32', 0x34: 'lqi', 0x35: 'sqi', 0x36: 'lqd', 0x37: 'sqd', 0x38: 'div', 0x39: 'sqrt',
       0x3A: 'rsqrt', 0x3B: 'waitq', 0x3C: 'mtir', 0x3D: 'mfir', 0x3E: 'ilwr', 0x3F: 'iswr', 0x40: 'rnext', 0x41: 'rget',
       0x42: 'rinit', 0x43: 'rxor', 0x64: 'mfp', 0x68: 'xtop', 0x69: 'xitop', 0x6C: 'xgkick', 0x70: 'esadd',
       0x71: 'ersadd', 0x72: 'eleng', 0x73: 'erleng', 0x74: 'eatanxy', 0x75: 'eatanxz', 0x76: 'esum', 0x78: 'esqrt',
       0x79: 'ersqrt', 0x7A: 'ercpr', 0x7B: 'waitp', 0x7C: 'esin', 0x7D: 'eatan', 0x7E: 'eexp'}
LO = {0x00: 'lq', 0x01: 'sq', 0x04: 'ilw', 0x05: 'isw', 0x08: 'iaddiu', 0x09: 'isubiu', 0x10: 'fceq', 0x11: 'fcset',
      0x12: 'fcand', 0x13: 'fcor', 0x14: 'fseq', 0x15: 'fsset', 0x16: 'fsand', 0x17: 'fsor', 0x18: 'fmeq', 0x1A: 'fmand',
      0x1B: 'fmor', 0x1C: 'fcget', 0x20: 'b', 0x21: 'bal', 0x24: 'jr', 0x25: 'jalr', 0x28: 'ibeq', 0x29: 'ibne',
      0x2C: 'ibltz', 0x2D: 'ibgtz', 0x2E: 'iblez', 0x2F: 'ibgez'}


def sext(v, b):
    return v - (1 << b) if v & (1 << (b - 1)) else v


def upper(w):
    d, ft, fs, fd, fn = (w >> 21) & 15, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
    flags = ''.join(f for f, b in (('I', 31), ('E', 30), ('M', 29), ('D', 28), ('T', 27)) if w >> b & 1)
    if fn < 0x3C:
        base = fn & ~3
        if fn < 0x1C and base in UP1:
            s = f'{UP1[base][:-2]}{BC[fn & 3]}.{DEST(d)} vf{fd}, vf{fs}, vf{ft}{BC[fn & 3]}'
        elif fn in UP1S:
            s = f'{UP1S[fn]}.{DEST(d)} vf{fd}, vf{fs}, vf{ft}'
        else:
            s = f'?up {w:08X}'
    else:
        op2 = ((w >> 6) & 0x1F) << 2 | (w & 3)
        base = op2 & ~3
        if op2 < 0x1C and base in UP2 and not (0x10 <= op2 < 0x18):
            s = f'{UP2[base][:-2]}{BC[op2 & 3]}.{DEST(d)} acc, vf{fs}, vf{ft}{BC[op2 & 3]}'
        elif op2 in UP2S:
            s = f'{UP2S[op2]}.{DEST(d)} vf{ft}, vf{fs}' if op2 != 0x2F else 'nop'
        else:
            s = f'?up2 {w:08X}'
    return s, flags


def lower(w, pc):
    op = w >> 25
    d, it, is_, id_ = (w >> 21) & 15, (w >> 16) & 15, (w >> 11) & 15, (w >> 6) & 15
    imm11 = sext(w & 0x7FF, 11)
    tgt = pc + 8 + imm11 * 8
    if op == 0x40:
        fn = w & 63
        if fn == 0x30: return f'iadd vi{id_}, vi{is_}, vi{it}'
        if fn == 0x31: return f'isub vi{id_}, vi{is_}, vi{it}'
        if fn == 0x32: return f'iaddi vi{it}, vi{is_}, {sext((w >> 6) & 31, 5)}'
        if fn == 0x34: return f'iand vi{id_}, vi{is_}, vi{it}'
        if fn == 0x35: return f'ior vi{id_}, vi{is_}, vi{it}'
        op2 = ((w >> 6) & 0x1F) << 2 | (w & 3)
        n = LO2.get(op2, f'?lo2 {w:08X}')
        fsf, ftf = BC[(w >> 21) & 3], BC[(w >> 23) & 3]
        if n in ('div', 'rsqrt'): return f'{n} q, vf{is_ | (w >> 11) & 16}{fsf}, vf{(w >> 16) & 31}{ftf}'
        return f'{n}.{DEST(d)} ft=vf{(w >> 16) & 31}/vi{it}, fs=vf{(w >> 11) & 31}/vi{is_}'
    n = LO.get(op, f'?lo {w:08X}')
    if n in ('lq',): return f'lq.{DEST(d)} vf{(w >> 16) & 31}, {imm11}(vi{is_})'
    if n in ('sq',): return f'sq.{DEST(d)} vf{(w >> 11) & 31}, {imm11}(vi{it})'
    if n in ('ilw', 'isw'): return f'{n}.{DEST(d)} vi{it}, {imm11}(vi{is_})'
    if n in ('iaddiu', 'isubiu'): return f'{n} vi{it}, vi{is_}, 0x{((w >> 10) & 0x7800) | (w & 0x7FF):X}'
    if n in ('b', 'bal'): return f'{n} vi{it}, 0x{tgt:04X}' if n == 'bal' else f'b 0x{tgt:04X}'
    if n in ('ibeq', 'ibne'): return f'{n} vi{it}, vi{is_}, 0x{tgt:04X}'
    if n.startswith('ib'): return f'{n} vi{is_}, 0x{tgt:04X}'
    if n in ('jr',): return f'jr vi{is_}'
    if n in ('jalr',): return f'jalr vi{it}, vi{is_}'
    if n.startswith('fm'): return f'{n} vi{it}, vi{is_}'
    if n.startswith('fs'): return f'{n} vi{it}, 0x{((w >> 10) & 0x800) | (w & 0x7FF):X}'
    if n.startswith('fc'): return f'{n} 0x{w & 0xFFFFFF:06X}' if n != 'fcget' else f'fcget vi{it}'
    return n


def main(argv):
    code = open(argv[1], 'rb').read()[:16384]
    start, count = int(argv[2], 16), int(argv[3])
    for k in range(count):
        pc = (start + k * 8) & 0x3FFF
        lo, up = struct.unpack_from('<II', code, pc)
        us, flags = upper(up)
        ls = f'loi 0x{lo:08X}' if up >> 31 & 1 else lower(lo, pc)
        print(f'{pc:04X}: {up:08X} {lo:08X}  {flags:3} {us:40} | {ls}')


if __name__ == '__main__':
    main(sys.argv)
