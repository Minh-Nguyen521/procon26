#!/usr/bin/env python3
"""fuel_classify.py — Pre-match fuel classifier + engine selector.

Computes fuel tightness τ BEFORE the match starts (all inputs are public in
the problem spec: fuelLimits, daySteps, agents, terrain) and decides which
engine binary to run:

  LOOSE (τ < 1.5)  : fuel non-binding → our engine's portions machinery
                     (SEEN_GAIN=2000 tier) wins outright (was +179 vs P37,
                     cfg_02 +120 / cfg_04 +153 / cfg_05 +382).
  TIGHT (τ >= 1.5) : fuel binds → P37's tanker coordination wins
                     (cfg_03: ours 447→341 vs P37; all observed P37
                     blowouts were fuel-tight boards).

τ = (Σ daySteps × c̄) / (K_patrol × F_max), c̄ ≈ average fuel per patrol step
estimated FROM TERRAIN MIX (plain 1, mountain 2, road 2 — server charges by
departure cell; roads jam-adjust upward, ignored pre-match).

Modes:
  classify <board.json>          → prints τ + class + recommendation
  wrap   <board.json> <cmd-tight> <cmd-loose> [args...]
                                 → executes the chosen engine command
                                   (stdout passthrough, exit code propagated)
Used by run wrappers / cron BEFORE spawning the client so the right binary
spends the match budget.
"""

import json, subprocess, sys

# Empirical fuels-per-step by terrain (departure-cell pricing)
FUEL_PER_TERRAIN = {0: 1.0, 1: 2.0, 2: 2.0, 3: 2.0}  # plain/road/mtn/pond


def classify(problem: dict):
    H, W = problem["height"], problem["width"]
    cells = problem["cells"]
    # cells: flat list, nested rows (board.json format), or string rows
    flat = []
    for row in cells:
        if isinstance(row, str):
            flat.extend(ord(c) - 48 if c.isdigit() else 0 for c in row)
        elif isinstance(row, list):
            flat.extend(row)
        else:
            flat.append(row)
    n_cells = H * W
    cost_sum = 0.0
    for t in flat:
        t = int(t)
        cost_sum += FUEL_PER_TERRAIN.get(t, 2.0)
    cbar = cost_sum / max(1, n_cells)

    day_steps = problem["daySteps"]
    total_steps = sum(day_steps)
    F = problem["fuelLimits"]
    n_agents = len(problem["agentStarts"])

    # Patrol count mirrors the bridge default heuristic: K = A-1 (A>=3),
    # else K = A (no tanker). A tanker is only worth deducting a patrol on
    # multi-agent boards; on A<3 all agents patrol.
    K = max(1, n_agents - 1) if n_agents >= 3 else n_agents

    tau = (total_steps * cbar) / (K * F)
    # fuel carries over between days, so what matters is the WHOLE-MATCH
    # budget vs whole-match demand — τ close to 1 means demand ≈ supply;
    # τ >> 1 means patrols collectively NEED most refuels to keep moving.
    if tau >= 1.5:
        cls = "TIGHT"
    elif tau >= 1.0:
        cls = "MED"
    else:
        cls = "LOOSE"
    return {
        "tau": round(tau, 3),
        "avg_fuel_per_step": round(cbar, 3),
        "total_steps": total_steps,
        "F_max": F,
        "agents": n_agents,
        "K_patrol": K,
        "class": cls,
    }


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    mode = sys.argv[1]
    data = json.load(open(sys.argv[2]))
    problem = data["problem"] if "problem" in data else data
    info = classify(problem)
    print("[fuel-classify]", json.dumps(info), file=sys.stderr)

    if mode == "classify":
        print(
            f"τ={info['tau']} class={info['class']} F={info['F_max']} "
            f"steps={info['total_steps']} K={info['K_patrol']}"
        )
        print(
            "recommendation: "
            + (
                "P37 (tanker coordination dominates)"
                if info["class"] == "TIGHT"
                else "OURS (portions machinery wins)"
            )
        )
        return

    if mode == "wrap":
        if len(sys.argv) < 5:
            print("wrap needs: <board.json> <cmd-tight> <cmd-loose>")
            sys.exit(2)
        cmd = sys.argv[3] if info["class"] == "TIGHT" else sys.argv[4]
        # cmd strings may carry args; split naively like a shell
        rest = sys.argv[3:]
        picked = rest[0] if info["class"] == "TIGHT" else rest[1]
        argv = picked.split()
        print(
            f"[fuel-classify] τ={info['tau']} ({info['class']}) → {picked}",
            file=sys.stderr,
        )
        sys.exit(subprocess.call(argv))


if __name__ == "__main__":
    main()
