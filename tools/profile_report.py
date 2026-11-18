"""Turn a MGO_PROFILE sample file into a per-function report.

    python -I tools/profile_report.py <profile.txt> <mgo1-run.exe> [top N]

Addresses are module-relative (RVAs); llvm-symbolizer (from the toolchain)
names them, with the innermost inlined function attributed separately and its
outermost caller shown for context.
"""
import collections
import subprocess
import sys
from pathlib import Path

IMAGE_BASE = 0x140000000   # lld's default for x86-64 executables


def main(argv):
    prof, exe = argv[1], argv[2]
    top = int(argv[3]) if len(argv) > 3 else 40
    hits = []
    total = 0
    for line in open(prof):
        if line.startswith('#'):
            continue
        parts = line.split()
        n = int(parts[0])
        total += n
        if parts[1] == 'outside':
            hits.append((n, None))
        else:
            hits.append((n, int(parts[1], 16)))
    tool = Path(__file__).resolve().parent.parent / 'toolchain' / 'llvm-mingw-20261104-ucrt-x86_64' / 'bin' / 'llvm-symbolizer.exe'
    addrs = [a for _, a in hits if a is not None]
    out = subprocess.run([str(tool), '--obj=' + exe, '--functions=linkage', '--demangle', '--inlining']
                         + [hex(IMAGE_BASE + a) for a in addrs], capture_output=True, text=True).stdout
    # Output: per address, frames as pairs of lines (function, file:line), blank line between addresses.
    blocks = out.strip('\n').split('\n\n')
    inner = collections.Counter()
    outer = collections.Counter()
    by_line = collections.Counter()
    k = 0
    for n, a in hits:
        if a is None:
            inner['(outside the executable: system / driver code)'] += n
            outer['(outside the executable)'] += n
            continue
        lines = blocks[k].split('\n') if k < len(blocks) else ['??']
        k += 1
        funcs = lines[0::2]
        loc = lines[1] if len(lines) > 1 else ''
        inner[funcs[0] + '  [' + loc.split('/')[-1].split('\\')[-1].split(':')[0] + ']'] += n
        outer[funcs[-1]] += n
        by_line[loc.split('/')[-1].split('\\')[-1].rsplit(':', 1)[0]] += n
    print(f'{total} samples\n\nby function (innermost, inlined code counted where it is written):')
    for name, n in inner.most_common(top):
        print(f'{100.0 * n / total:6.2f}%  {name[:150]}')
    print('\nby source line (innermost):')
    for name, n in by_line.most_common(top):
        print(f'{100.0 * n / total:6.2f}%  {name}')
    print('\nby outermost (non-inlined) function:')
    for name, n in outer.most_common(top // 2):
        print(f'{100.0 * n / total:6.2f}%  {name[:150]}')


if __name__ == '__main__':
    main(sys.argv)
