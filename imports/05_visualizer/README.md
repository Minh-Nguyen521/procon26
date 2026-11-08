# 05_visualizer — Browser plan/match viewer

Sources: KabutoEbi `visualizer/` (GUI), procon37kyogi `viewer/` (browser).

## Features worth copying

- Step slider + play/pause, 0.25×–8× speed
- Fuel gauge per vehicle (patrol = number + bar; refuel = full)
- Remaining stock in spot circles, dim at 0
- Click a road cell → breakdown of traffic computation for the day
  (which days' stay counts summed, how many players divided by)
- Auto-reload latest record files on open

## Plan

Serve static HTML+JS from a tiny Python http.server; read plan/record JSON
produced by our solver (emit via `SimResult::timelines` which we already have).
Zero dependencies, like procon37kyogi's viewer.

## Status

- [ ] JSON export of SimResult timelines from solver runs
- [ ] index.html + main.js canvas renderer (hex grid)
- [ ] Traffic-cell inspector
