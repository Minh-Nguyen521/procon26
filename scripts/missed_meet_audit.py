#!/usr/bin/env python3
"""missed_meet_audit.py — audit emitted plans for tanker/patrol arrival skew.

For each patrol standing segment (WAIT) and tanker segment sharing a cell,
checks whether a Phase-2-intended meet actually overlaps (PATROL_IDLE).
Reports: parked-but-no-tanker (missed), tanker-waited-but-no-patrol (ghost
duty), and successful refuels. Usage:
    python3 missed_meet_audit.py <stdin> <plan.json>
"""

import json, sys, importlib.util, os

spec = importlib.util.spec_from_file_location(
    "oc", os.path.join(os.path.dirname(__file__), "ours_client.py")
)
oc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(oc)


def parse_stdin(path):
    lines = open(path).read().splitlines()
    H, W = map(int, lines[0].split()[1:])
    flat = [int(x) for x in lines[1].split()]
    cells = [[flat[r * W + c] for c in range(W)] for r in range(H)]
    i = 2
    nSp = int(lines[i])
    i += 1 + nSp
    A = int(lines[i])
    i += 1
    starts = list(map(int, lines[i].split()))
    i += 1
    fuels = list(map(int, lines[i].split()[1:]))
    i += 1
    Fmax = int(lines[i])
    i += 2
    # daySteps may be 1 line
    i += 1
    S = int(lines[i].split()[1])
    i += 1
    tf = {}
    parts = lines[i].split()
    for j in range(1, len(parts) - 1, 2):
        tf[int(parts[j])] = int(parts[j + 1])
    return H, W, cells, A, starts, fuels, Fmax, S, tf


def build(acts, start, cells, W, tf, S):
    pos = start
    t = 0
    seg = []
    for act in acts:
        if act["t"] == "WAIT":
            seg.append((pos, t, t + act["k"], False))
            t += act["k"]
            continue
        terr = cells[pos // W][pos % W]
        sc = 2 if terr == 0 else 3 if terr == 2 else ((1, 2, 4)[tf.get(pos, 0)])
        seg.append((pos, t, t + sc, True))
        t += sc
        pos = act["target"]
    if t < S:
        seg.append((pos, t, S, False))
    return seg


def main():
    stdin_path, plan_path = sys.argv[1], sys.argv[2]
    H, W, cells, A, starts, fuels, Fmax, S, tf = parse_stdin(stdin_path)
    plan = json.load(open(plan_path))
    segs = [
        build(plan["agents"][a]["actions"], starts[a], cells, W, tf, S)
        for a in range(A)
    ]
    # kinds: last agent = tanker is NOT guaranteed; infer: tanker = agents with no WAIT? Use kinds from stdin order? For cfg_05: [0]*5+[1].
    # Detect: patrol count from plan fuel semantics is unreliable; assume caller passes kinds via env
    kinds = [
        int(x) for x in os.environ.get("AUDIT_KINDS", "0," * (A - 1) + "1").split(",")
    ]
    tankers = [a for a in range(A) if kinds[a] == 1]
    patrols = [a for a in range(A) if kinds[a] == 0]
    refills = {p: [] for p in patrols}
    for p in patrols:
        for c, t0, t1, mv in segs[p]:
            if mv:
                continue
            for r in tankers:
                for c2, u0, u1, mv2 in segs[r]:
                    if c != c2:
                        continue
                    lo, hi = max(t0, u0), min(t1, u1)
                    if hi > lo:
                        refills[p].append((c, lo))
    served = sum(1 for p in patrols if refills[p])
    print(f"A={A} patrols={len(patrols)} served={served}/{len(patrols)}")
    for p in patrols:
        f0 = fuels[p]
        est = f0
        # fuel walk with refills
        rts = sorted(x[1] for x in refills[p])
        ri = 0
        for c, t0, t1, mv in segs[p]:
            while ri < len(rts) and rts[ri] < t0:
                est = Fmax
                ri += 1
            if mv:
                terr = cells[c // W][c % W]
                est -= 1 if terr == 0 else 2
                if est < 0:
                    print(f"  p{p}: DIES at t={t0} (no overlap saved it)")
                    break
        else:
            print(f"  p{p}: refills={[(c, t) for c, t in refills[p]]} endfuel~{est}")
    # ghost duty detection: tanker standing alone at spots with no patrol overlap
    for r in tankers:
        ghost = 0
        for c, u0, u1, mv in segs[r]:
            if mv:
                continue
            overlap = any(
                c == c2 and min(t1, u1) > max(t0, u0)
                for p in patrols
                for (c2, t0, t1, _) in segs[p]
                if not mv
            )
            if not overlap and u1 - u0 >= 2:
                ghost += 1
        print(f"  tanker a{r}: lone-idle windows >=2 steps: {ghost}")


if __name__ == "__main__":
    main()
