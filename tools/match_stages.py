"""Match the stage overlays' functions across stages (docs/RECOMP.md "One copy of the stage code").

    python -I tools/match_stages.py [--overlays disc/overlays] [--out disc/overlays/stage_map.txt]

Every stage overlay is the same engine linked again with the stage's own code, so a function
sits at a slightly different address in every stage and its absolute references to the
overlay (calls, `lui` / `%lo` pairs) differ with it. Functions are compared with those
references masked (references to the executable are the same everywhere and stay), then
matched:

1. by that normalized code, where it is unique within each stage;
2. through the call graph: two matched functions make the same calls in the same order, so
   their overlay call targets are the same functions too;
3. by position: stages are linked in the same order, so between two matched neighbours the
   functions left over in two stages are aligned by their normalized code (this places code
   that appears several times in a stage);

repeating 2 and 3 until nothing changes.

Writes one line per function found in more than one stage: a number, the stages it is in
and its address in each, its size in instructions, and `same` when its normalized code is
identical everywhere (else `differs`). The map holds addresses only, but it describes the
game's code: it stays under disc/ (git-ignored).
"""
import argparse
import bisect
import collections
import difflib
import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ee_recomp as R  # noqa: E402


OVERLAY_AREA = (0x002D0000, 0x00800000)   # (every stage's overlay, its data and zero-filled area)


def in_ovl(a):
    return OVERLAY_AREA[0] <= a < OVERLAY_AREA[1]


def normalize(img, body):
    """(hash of the code with overlay addresses masked, overlay call targets in order)."""
    hi = {}
    toks = []
    calls = []
    for pc in sorted(body):
        w = img.word(pc)
        op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
        tok = w
        if op in (2, 3):
            t = (pc + 4) & 0xF0000000 | (w & 0x3FFFFFF) << 2
            if in_ovl(t):
                tok = op << 26
                calls.append(t)
        elif op == 0x0F:
            v = (w & 0xFFFF) << 16
            hi[rt] = v
            if in_ovl(v) or in_ovl(v + 0xFFFF):
                tok = w & 0xFFFF0000
            toks.append(tok)
            continue
        elif (op in (0x09, 0x0D) or 0x1A <= op <= 0x3F) and rs in hi:
            a = (hi[rs] + R.sx16(w & 0xFFFF)) if op != 0x0D else (hi[rs] | (w & 0xFFFF))
            if in_ovl(a & 0xFFFFFFFF):
                tok = w & 0xFFFF0000
        toks.append(tok)     # (a `lui` is remembered until the next one into that register:
                             # masking too much loses nothing, the same way in every stage)
    rel = tuple(pc - min(body) for pc in sorted(body))
    return hash((tuple(toks), rel)), calls


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--overlays', default=os.path.join('disc', 'overlays'))
    ap.add_argument('--out', default=os.path.join('disc', 'overlays', 'stage_map.txt'))
    a = ap.parse_args()
    stages = {}
    for p in sorted(glob.glob(os.path.join(a.overlays, '*.bin'))):
        name = os.path.splitext(os.path.basename(p))[0]
        img = R.Image(open(p, 'rb').read(), R.OVERLAY_BASE)
        ranges = R.code_ranges(img)
        ents = R.find_functions(img, R.overlay_seeds(img), None, ranges)
        es = set(ents)
        fns = {}
        for e in ents:
            body, _ = R.explore(img, e, es, ranges)
            if body:
                h, calls = normalize(img, body)
                fns[e] = (h, calls, len(body))
        stages[name] = fns
        print('%-8s %5d functions, %7d instructions' % (name, len(fns), sum(v[2] for v in fns.values())), flush=True)

    # Groups: union-find over (stage, entry).
    parent = {}

    def find(x):
        while parent.setdefault(x, x) != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    members_of = {}   # root -> the stages in its group

    def union(x, y):
        """Join two groups, unless that would put two functions of one stage together (code
        that is the same after masking but calls different functions)."""
        x, y = find(x), find(y)
        if x == y:
            return False
        sx = members_of.get(x, {x[0]})
        sy = members_of.get(y, {y[0]})
        if sx & sy:
            return False
        parent[y] = x
        members_of[x] = sx | sy
        members_of.pop(y, None)
        return True

    # 1. Unique normalized code within each stage.
    by_hash = collections.defaultdict(list)
    for st, fns in stages.items():
        per = collections.Counter(h for h, _, _ in fns.values())
        for e, (h, _, _) in fns.items():
            if per[h] == 1:
                by_hash[h].append((st, e))
    for h, members in by_hash.items():
        for m in members[1:]:
            union(members[0], m)

    def call_graph():
        """2. Members of a group with the same code call the same functions in order."""
        changed = False
        groups = collections.defaultdict(list)
        for st, fns in stages.items():
            for e in fns:
                groups[find((st, e))].append((st, e))
        for members in groups.values():
            if len(members) < 2:
                continue
            by_code = collections.defaultdict(list)
            for st, e in members:
                by_code[stages[st][e][0]].append((st, e))
            for same in by_code.values():
                st0, e0 = same[0]
                c0 = stages[st0][e0][1]
                for st, e in same[1:]:
                    c = stages[st][e][1]
                    if len(c) != len(c0):
                        continue
                    for t0, t in zip(c0, c):
                        if t0 in stages[st0] and t in stages[st] and union((st0, t0), (st, t)):
                            changed = True
        return changed

    def positions():
        """3. Between matched neighbours, align what's left in two stages by code."""
        changed = False
        names = sorted(stages)
        order = {st: sorted(stages[st]) for st in names}
        for i, A in enumerate(names):
            for B in names[i + 1:]:
                inB = {}
                for e in order[B]:
                    inB.setdefault(find((B, e)), e)
                anchors = []       # (address in A, address in B), increasing in both
                for e in order[A]:
                    t = inB.get(find((A, e)))
                    if t is not None and (not anchors or t > anchors[-1][1]):
                        anchors.append((e, t))
                aa = [x for x, _ in anchors]
                bb = [y for _, y in anchors]
                left_a = collections.defaultdict(list)
                left_b = collections.defaultdict(list)
                for e in order[A]:
                    if inB.get(find((A, e))) is None:
                        left_a[bisect.bisect(aa, e)].append(e)
                inA = {find((A, e)) for e in order[A]}
                for e in order[B]:
                    if find((B, e)) not in inA:
                        left_b[bisect.bisect(bb, e)].append(e)
                for gap, xs in left_a.items():
                    ys = left_b.get(gap)
                    if not ys:
                        continue
                    ha = [stages[A][x][0] for x in xs]
                    hb = [stages[B][y][0] for y in ys]
                    for blk in difflib.SequenceMatcher(None, ha, hb, autojunk=False).get_matching_blocks():
                        for k in range(blk.size):
                            if union((A, xs[blk.a + k]), (B, ys[blk.b + k])):
                                changed = True
        return changed

    rounds = 0
    while True:
        rounds += 1
        c1 = call_graph()
        c2 = positions()
        if not (c1 or c2):
            break

    groups = collections.defaultdict(list)
    for st, fns in stages.items():
        for e in fns:
            groups[find((st, e))].append((st, e))
    names = sorted(stages)
    multi = [g for g in groups.values() if len(g) > 1]
    single = [g for g in groups.values() if len(g) == 1]
    size = lambda g: max(stages[st][e][2] for st, e in g)
    same = lambda g: len({stages[st][e][0] for st, e in g}) == 1
    total = sum(v[2] for fns in stages.values() for v in fns.values())
    print('\n%d rounds of call-graph and position matching' % rounds)
    print('functions in all stages:  %d, %d instructions (once each)' % (
        sum(1 for g in multi if len({st for st, _ in g}) == len(names)),
        sum(size(g) for g in multi if len({st for st, _ in g}) == len(names))))
    print('in several stages:        %d, %d instructions; %d of them differ somewhere' % (
        len(multi), sum(size(g) for g in multi), sum(1 for g in multi if not same(g))))
    print('in one stage only:        %d, %d instructions' % (len(single), sum(size(g) for g in single)))
    print('all stages together:      %d instructions -> %d to decompile (%.1f%%)' % (
        total, sum(size(g) for g in groups.values()), 100 * sum(size(g) for g in groups.values()) / total))
    per_stage = collections.Counter(g[0][0] for g in single)
    print('stage-only functions per stage: ' + ', '.join('%s %d' % (st, per_stage[st]) for st in names))
    os.makedirs(os.path.dirname(a.out) or '.', exist_ok=True)
    with open(a.out, 'w', newline='\n') as f:
        f.write('# function  size  same/differs  stage=address...  (tools/match_stages.py)\n')
        order = sorted(multi, key=lambda g: (-len(g), min(e for _, e in g)))
        for k, g in enumerate(order):
            where = ' '.join('%s=%08X' % (st, e) for st, e in sorted(g))
            f.write('F%05d %5d %s %s\n' % (k, size(g), 'same' if same(g) else 'differs', where))
    print('map: %s (%d functions)' % (a.out, len(multi)))


if __name__ == '__main__':
    main()
