# Autopilot reliability — fundamental redesign analysis

Status: analysis only, no implementation. Written after the South-save
circling bug (vehicle trapped west of a divided-highway median orbited
forever until the stall watchdog aborted it).

## Why the current design keeps failing

Every reliability bug so far — slant-highway aborts, roadless OMT cells,
median-blocked crossings, wrong-carriageway traps, corner-sliver goals,
the circling bug — is the same root cause:

**The global route and the local planner disagree about what is
drivable, and the disagreement is only discovered inside a 2×2-OMT nav
window, one corridor at a time.**

Concretely:

1. `omt_path` is a 4-connected sequence of OMT ids. Even after
   `repair_travel_path_for_roads`, a hop u→v only asserts "some road
   plausibly crosses the shared edge". It says nothing about *where*
   along the edge, which carriageway, whether a median blocks the
   crossing, or whether the road leaves through a different edge.
2. `compute_goal_zone` re-derives the crossing by scanning 24 edge
   tiles with heuristics (crossing counts, sliver detection, relaxed
   union, interior fallback). Each special case is a patch on missing
   data, not a fix.
3. Nothing is remembered. Every corridor recomputes obstacles, valid
   positions and goal zones from scratch; a crossing that failed last
   corridor is retried next corridor; roads already driven are
   "forgotten".
4. Recovery is a reactive cascade (brake → overmap replan → creep →
   abort → stall watchdog). The watchdog stops the bleeding; it does
   not make routes feasible.

The result: the autopilot is only as reliable as the worst local
surprise, and on real highway networks surprises are routine.

## What data already exists (and was declared "moot" too early)

The roadgraph doc concluded stage 2+ is moot because
`overmap::highway_paths` is empty in real saves. True — but that field
was never the useful source. The actually useful data is already being
decoded for `repair_travel_path_for_roads`:

- Every `hw_*` special's mapgen `rows` are decoded into per-cell edge
  masks: which of the four OMT borders the road corridor reaches.
- Those same rows contain the *position along each edge* where the
  corridor crosses — currently discarded.
- `road_*`/`rural_road_*` terrain encodes its absolute edges in the id;
  the road is a straight line, so crossing coordinates are analytic.
- `hw_road_north`/`hw_road_south` pairs encode carriageway direction.
- `map_memory` (mm_submap) already stores terrain/furniture ids for
  every tile the avatar has seen — including all road tiles the vehicle
  has driven on.

So a sub-OMT-resolution road model is derivable **without worldgen
changes and without new savegame layers** for the static case.

## Approach A — road-port graph (recommended first step)

Replace "which edge might have a crossing" with exact data:

**Port graph.** For each OMT, a small set of *ports*: (edge, position
along edge, carriageway/lane side). Derived once per OMT from:

- `hw_slant_*`/bend/trumpet/cloverleaf/diamond mapgen rows (extend the
  existing mask decoder to emit crossing coordinates, not just edge
  booleans),
- `road_*` straight-line geometry,
- `highway_connections` where present.

**Route = sequence of ports.** `omt_path` generalizes to
`(OMT, entry_port, exit_port)` triples. Consecutive OMTs must share a
port pair; the overmap A* gains port-to-port edge costs (including
"wrong carriageway" penalties and median-crossing costs).

**Goal zone becomes exact.** Instead of scanning 24 tiles and ranking
heuristics, `goal_zone`/`goal_points` aim at the known exit port
coordinate (± small radius for lane width). This deletes: the edge
scan, crossing counts, sliver detection, corner-sliver interior
fallback, and most of `relaxed_goal_zone` — the heuristics existed
only because the crossing location was unknown.

**Median/crossover awareness.** The same mapgen data shows where
carriageways are separated and where crossings/gaps exist. The route
planner can then (a) prefer the correct carriageway from the start, or
(b) explicitly route to the nearest crossover when the vehicle is on
the wrong side — turning today's trap-and-creep into a routing
decision.

Effort: medium. The mask decoder already exists; extend it to emit
coordinates. No serialization needed (static, derived). Dynamic changes
(construction, washouts) still fall through to the existing local
checks.

**Status (implemented, stage 1).** `overmapbuffer::road_edge_crossing_mask`
returns the per-edge crossing bitmask for a pair of neighbouring OMTs
(decoded offline from the same mapgen rows as the edge masks, verified
bit-for-bit; rotation applied via `oter.get_dir()`). `compute_goal_zone`'s
edge scan unions these exact positions with the tile-sampling scan, so the
goal zone now knows *where* along an edge the road crosses even when the
tiles are unloaded or guardrail-adjacent. Remaining stages: port-to-port
route triples and median/crossover-aware overmap costs.

## Approach B — persistent drivable graph (the "new map layer")

The user's suggestion, taken seriously: maintain a graph of drivable
tiles (or compressed segments) built lazily from `map_memory` + live
map, serialized per save.

- Nodes: drivable tile segments with surface cost (reuse the
  `veh_drag_cost` model from `pathfinding.cpp`).
- Built once per explored area, updated as the vehicle reveals tiles.
- Global route = shortest path on this graph; tile-level A* demoted to
  local control only.

Pros: feasibility is known *before* committing to a route; negative
and positive results are cached for free; works for arbitrary terrain,
not just `hw_*` roads. Cons: real engineering — memory format,
compression (segment merging), invalidation when terrain changes,
savegame versioning. This is the "right" long-term architecture but
the largest effort.

A cheaper variant: keep the graph **session-local** (in
`overmap_buffer` or the controller), rebuilt from map memory on load.
No save format changes; still gets caching benefits within a trip.

## Approach C — lane-following controller

On open road (the overwhelmingly common case), replace A* corridor
tracking with road-centerline extraction + cross-track-error steering
(pure pursuit / Stanley controller):

- Centerline from `TFLAG_ROAD` morphology (medial axis or
  scanline midpoints between guardrails/shoulders).
- Steering = heading error + cross-track correction; speed from
  curvature ahead.
- A* remains only for obstacles, intersections, and off-road.

Pros: far simpler control law, naturally centered between guardrails,
no (pos × 24-orientations) state space. Cons: needs reliable
centerline extraction (hardest on weaving/slant sections and at
intersections); it's a controller, not a planner — still needs A or B
for route choice. Best as a complement to A, not a replacement.

## Approach D — deliberative recovery (cheap, do regardless)

Independent of A–C, fix the recovery layer:

- **Feasibility cache**: remember per (OMT, entry edge) whether the
  goal zone produced a reachable path. A transition that failed once
  is not retried; the overmap replan must avoid it. Converts creep
  loops into route changes.
- **Committed corridor**: once a route is chosen, commit to its
  port sequence for N OMTs instead of re-deriving goal zones per
  corridor; replan only on infeasibility proof, not periodically.
- **Progress accounting at port granularity**: the stall watchdog
  currently measures OMT hops; with ports it can measure actual
  along-route progress, eliminating false stalls on legitimate
  detours.

## Recommended sequence

1. **A (port graph)** — highest reliability gain per effort; deletes
   the heuristic pile-up in `compute_goal_zone`.
2. **D (feasibility cache + committed corridor)** — cheap; makes
   recovery deliberative instead of reactive.
3. **B-session (session-local drivable graph)** — if A proves
   insufficient for non-highway terrain.
4. **C (lane following)** — optional control-law simplification once
   the route layer is trustworthy.

## References

- `src/vehicle_autodrive.cpp` — `compute_goal_zone`, `compute_path`
  (A* + creep fallback), `do_autodrive` (replan/watchdog/recovery).
- `src/overmapbuffer.cpp` — `repair_travel_path_for_roads`, edge-mask
  tables (`road_edge_mask_at`), `get_travel_path`.
- `src/pathfinding.cpp` — `veh_drag_cost` surface model (reusable for
  approach B).
- `data/json/overmap/overmap_specials.json` + `hw_slant_minor.json`
  etc. — mapgen `rows` with crossing geometry.
- `src/map_memory.h` — memorized tile ids (terrain source for B).
- `Audit/plans/highway-autopilot-roadgraph.md` — prior stages;
  note its "stage 2+ moot" conclusion applies only to the empty
  `highway_paths` field, not to mapgen-derived port data.
