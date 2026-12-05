# Highway-aware vehicle autopilot — design

Status: stage 1 implemented (`f7d16ef466`). Stage 2-lite implemented:
`compute_goal_zone` evaluates every exit edge of `next_omt` for a road
crossing instead of only the edge facing `next_next_omt`. Since then the
nav window was widened to two OMTs tall (`43bb73aa0f`), planned speed is
capped through sustained turns (`29d71139d1`), and stage 1.5 path repair
was extended with decoded edge-mask tables for every highway special
(`2145774410`). `get_overmap_path_to` repairs all driving routes up
front (`b27d142a92`).

Stage 2+ road graph is moot: `overmap::highway_paths` is empty in real
saves (verified against `save/Саут` — all arrays length 0, connections
are invalid sentinels), so there is no serialized highway graph to
consume. Lane/direction awareness and diagonal `omt_path` hops remain
open but unblocked-by-data.
Context: user report — on diagonal (slant) highway sections autopilot aborts
with "can't see path ahead"; overmap route zigzags because `omt_path` is
4-connected while the road runs at an arbitrary angle.

## Background

- `overmapbuffer::get_travel_path` / `for_land_vehicle`
  (`src/overmapbuffer.cpp:1020,1118`) produces `omt_path`: a 4-connected
  (`allow_diagonal=false`) sequence of `tripoint_abs_omt`. It knows nothing
  about where a road actually crosses an OMT boundary.
- `vehicle::autodrive_controller` (`src/vehicle_autodrive.cpp`) navigates a
  2-OMT nav window. `compute_goal_zone()` places the goal on the whole edge
  of the nav window facing `next_next_omt` (or the edge between cur/next OMT
  at path end). `compute_coordinates()` orients the window via
  `to_quad_rotation` — 90° rotations only.
- On `hw_slant_*` specials the road runs diagonally through a 3×3 OMT block,
  corridor ~3 tiles wide between continuous guardrails. The road can cross an
  OMT edge anywhere — including corners — or leave through a side edge the
  orthogonal hop didn't anticipate. If `goal_zone` lands off-road or outside
  the corridor, A* finds nothing → abort.
- Already committed mitigations:
  - `78975ae067` drag_cost surface penalty in A* node cost.
  - `3fbd5b27f5` omt_path re-anchor when vehicle slides into an OMT missing
    from the path (|dx|+|dy|==1 neighbour of path back()).
  - `fe96753767` lateral-deviation penalty vs start→goal line (tile scale,
    does NOT fix OMT-scale zigzag).

## Data we already have (serialized)

- `overmap::highway_connections`: `std::array<tripoint_om_omt, 4>` — for each
  cardinal direction (N/E/S/W), the OMT-local point (`point_om_omt`, 0..180)
  where a highway crosses this overmap's edge. Filled in
  `overmap_highway.cpp:916` (`highway_connections = end_points`), neighbor
  overmaps mirror each other (`:687` reads the opposite edge with `(i+2)%4`).
  Serialized in `savegame.cpp:641,1453`.
- `overmap::highway_paths`: `std::vector<Highway_path>` where
  `Highway_path = std::vector<intrahighway_node>`; each node has
  `pf::directed_node<tripoint_om_omt>` (pos + om_direction), `placed_special`,
  `is_segment`, `is_ramp`, `is_interchange`, `ramp_down`. Captured post-
  `finalize_highways` in `overmap.cpp:1022`, serialized compactly
  (`savegame.cpp:646,1458`). Transient during worldgen by design.

## Stage 1 — connection-aware goal zone (this task)

**Implemented differently** (`f7d16ef466`): instead of querying
`highway_connections` (OMT-granular, tile-exactness doubtful — see open
questions), `compute_goal_zone(map &here)` now scans the 24 tiles along the
goal edge in map space and keeps only goal positions where
`TFLAG_ROAD` terrain is found within ±2 tiles perpendicular to the edge
(≥3 of 5 samples, dilated ±1 along the edge). `goal_points[1]` moves to the
centre of the crossing band. No road found → full edge as before. This is
tile-exact, needs no overmap data, and covers regular roads too, not only
`hw_*` specials. `highway_connections`/`highway_paths` remain relevant for
stage 2 (direction/lane awareness, entry→exit edges).

Original plan (kept for reference):

Goal: for the current `(current_omt → next_omt)` hop, if both OMTs are
connected by a highway, place `goal_zone`/`goal_points` at the actual road
crossing point instead of the whole OMT edge. Fallback to current behaviour
when no highway connection is found (regular roads, ambiguous cases).

### Steps

1. **Lookup helper** (overmapbuffer or new file): given
   `tripoint_abs_omt a → b` (4-neighbours), find the highway crossing point:
   - Determine direction `d` from `a` to `b`.
   - In overmap of `a`: `highway_connections[d]` gives the om_omt crossing
     point on `a`'s edge; in overmap of `b`: `highway_connections[opp(d)]`
     gives the matching point on `b`'s edge. They describe the same physical
     crossing from two sides (verify wrap/`point_om_omt` semantics).
   - Convert `point_om_omt` → absolute map-square position: the crossing sits
     on the shared edge between the two OMTs; local tile = edge coordinate
     along the edge + 0/OMT_SIZE offset depending on side.
   - Sanity-check the point is actually road terrain (`ter_t` road-ish or
     within `hw_*` special footprint); otherwise fallback.
2. **Wire into autodrive**: in `precompute_data`/`compute_goal_zone`, query
   the helper for `(data.current_omt → data.next_omt)`. If a crossing point
   `p` (in nav coords) is found:
   - `goal_zone` = valid positions within a small radius (~3–4 tiles) of `p`
     on the nav window edge, instead of the full edge line.
   - `goal_points` = `{ start-ish reference, p }` so `compute_node_score`'s
     waypoint logic and the lateral penalty aim at the real crossing.
3. **Keep fallback**: no connection / invalid / non-road → existing
   `compute_goal_zone` path unchanged.

### Open questions to resolve during implementation

- `point_om_omt` → tile conversion: is the connection point the OMT *index*
  on the edge or a sub-tile coordinate? Check `place_highway_line` usage of
  `end_points` (they feed `place_highway_reserved_path(p1, p2, ...)` as
  `tripoint_om_omt`, i.e. OMT granularity, not tiles). If connections are
  OMT-granular, the crossing "point" is really "which edge OMTs of the
  180×180 overmap border" — then stage 1 goal becomes "the border OMT region"
  rather than a tile. `highway_paths` nodes are also `tripoint_om_omt`
  granularity. **Tile-exact crossing may require reading the placed
  `hw_slant_*`/segment mapgen footprints instead** — evaluate both sources.
- Slant specials span 3×3 OMTs: the road may cross the *current→next* OMT
  boundary at a point belonging to a slant block whose `omt_path` hop is
  orthogonal but geometrically diagonal. The crossing lookup must handle
  "road enters next OMT through a side edge", not just the shared edge.
- `to_quad_rotation` only supports 90°: if the true crossing direction is
  diagonal relative to the hop, the nav window orientation may still be
  wrong. Stage 1 keeps window orientation; if goal remains unreachable,
  stage 2 may need window re-anchoring by actual crossing bearing.

### Stage 2-lite — multi-edge goal zone (implemented, uncommitted)

`compute_goal_zone` builds up to four candidate exit edges of `next_omt`:
the edge facing `next_next_omt` (preferred), the straight-ahead edge
(`next_omt + (next_omt - current_omt)`), and the two perpendicular edges —
excluding the edge back toward `current_omt`. Each candidate gets the same
±2-tile `TFLAG_ROAD` crossing scan as stage 1. Attempt order: preferred edge
with a crossing first, then all other crossings sorted by `hops_ahead`
(position of the OMT beyond the edge in `omt_path`, off-path = last), then
the full preferred edge as fallback. An attempt whose `goal_zone` comes out
empty (crossing against a guardrail) falls through to the next candidate.

Known remaining gap (now closed): the nav window was exactly
`current + next` OMTs wide and one OMT tall, so a road drifting
perpendicular to travel left the planner's window entirely. It is now
`NAV_MAP_NUM_OMT` OMTs wide and two OMTs tall (`43bb73aa0f`), which
covers weaving roads; tighter S-curves still need the local planner to
hold the line between guardrails.

### Stage 2+ (later, mostly moot)

- Road graph from `highway_paths`: **moot** — the field is empty in real
  saves (worldgen transient, never persisted with content).
- Lane/direction awareness: could still bias A* toward the correct-way
  carriageway on `hw_road_north`/`hw_road_south` pairs; the edge masks
  already keep routes on *a* carriageway, just not necessarily the
  legal-direction one.
- Diagonal `omt_path` hops or 45°-capable nav windows for slant sections:
  the two-OMT-tall window plus edge-mask repair covers the observed
  failures; a true diagonal hop would remove the remaining staircase
  artifacts.

## References

- `src/vehicle_autodrive.cpp` — `compute_goal_zone` (~L943),
  `compute_coordinates` (~L662, `to_quad_rotation` ~L537),
  `compute_next_nodes` (~L1071), re-anchor (~L1483).
- `src/overmap.h:407-431` — `intrahighway_node`, `Highway_path`.
- `src/overmap.h:681-689` — `highway_connections`, `highway_paths` members.
- `src/overmap_highway.cpp:916` — connections captured; `:687` neighbor
  mirroring; `:188-352` path placement.
- `src/savegame.cpp:641-660,1453-1470` — serialization.
- `src/overmapbuffer.cpp:1020,1118` — travel path generation.

### Stage 1.5 — road-aware overmap path repair (implemented)

`overmapbuffer::repair_travel_path_for_roads` rewrites `omt_path`-style
routes (destination-first) so consecutive OMT hops follow real road
crossings. Per-OMT "edge masks" (which of the four borders the physical
road reaches) are derived from the overmap terrain id:

- `hw_slant_minor[_cc]_<i>_<j>[_dir]` — hardcoded 3x3 cell tables decoded
  from `hw_slant_minor.json` mapgen rows, verified 90/90 against real
  save tile data. The two `0x00` cells per layout are roadless corners.
- `hw_bend`, `hw_trumpet[_bridge]`, `hw_clover_leaf`, `hw_diamond_interchange`,
  `hw_rest_area_parking` — per-cell tables decoded the same way from their
  mapgen `rows` (road corridor within ~2 tiles of an OMT border counts as
  a crossing; `rotate: false` specials like the cloverleaf are
  rotation-invariant, `NO_ROTATE` cells included). Zeros that fall outside
  a special's painted footprint can never appear as overmap terrain.
- `hw_road[_bridge|_empty]` — N|E|S in canonical orientation (paired
  carriageway lies E); `hw_three_lane*` — all edges.
- `road_*`/`rural_road_*` — letters after `road_` encode absolute edges;
  `road_end*` left unconstrained.
- Everything else (fields, `hw_reserved`, `hw_supports`, ramps,
  `road_end`) → unknown, i.e. unconstrained, so offroad routing is
  unaffected.

A hop u→v is "broken" when u's road never reaches the shared edge or v is
a known-roadless cell. Broken hops are replaced by a bounded Dijkstra
detour (Manhattan radius 14, shared expansion budget) that rejoins the
route at the cheapest later hop; entry-side mask misses are only a soft
penalty because border sampling can be marginal.

Call sites: `get_overmap_path_to` (all driving route queries, including
the on-map preview), `try_travel_to_destination` (initial drive route),
`replan_overmap_path` (autodrive replan on failure), and the periodic
replan every 120 turns in `do_autodrive`.

Validated against the real save (`save/Саут`, motorcycle on the slant
bend): the stored 33-hop `omt_path` had 4 broken hops through the two
roadless corner cells; repair rerouted both via single-OMT side steps,
leaving a fully road-consistent route of the same length. A regression
test replays the save's actual ten-block slant chain extracted from the
overmap `layers` RLE (`67dc1c7add`).

## Stage 3 — interchange traversal via drive graph (in progress)

### What exists today

- Overmap route (`omt_path`) + `repair_travel_path_for_roads` gives
  OMT-level connectivity; road "ports" (`edge_port_masks`) give
  sub-OMT crossing positions per OMT edge. All derived statically from
  overmap terrain ids — **no save data needed, works on any existing
  save retroactively**.
- Local planner already handles ramps/z-levels (`enqueue_if_ramp`,
  `ground_z`, `adjust_z`) and aims goal zones at port crossings.

### The gap

Inside a multi-OMT special (diamond 6x3, cloverleaf 12x12, trumpet
11x8 OMTs) the OMT-level route does not say *which* ramp sequence
connects the entry port to the exit port. The local A* beelines to the
next edge crossing and picks whatever ramp is geometrically closest —
wrong loop, wrong direction, or a dead end at a gore point.

### Key fact: full tile layouts are static JSON

Every highway special's tile canvas lives in
`data/json/mapgen/highway/**`: `rows` (ASCII) + `palettes` +
`om_terrain` grid. Each OMT cell renders its own 24x24 slice
(`m_offset = grid_offset * mapgensize`, mapgen.cpp:1142). Palette maps
chars to terrain incl. ramps (`_`/`<` up, `>`/`‾` down) and bridge
deck (`'`). So tile-level connectivity — including z-transitions — is
fully derivable without any save migration.

`highway_paths`/`highway_connections` are worldgen extras and stay
empty/unneeded; do NOT build routing on them.

### Design: lazy drive graph over live maps

`drive_graph` module (src/drive_graph.{h,cpp}):

- `build( map&, omt_min, omt_max )` — for each OMT in range, ensure its
  submaps are loaded/generated (`map::load`), extract drivable tiles
  with the same terrain rules as `check_drivable_physical` (movecost,
  open_air, swimmable, furniture) plus ramp links
  (TFLAG_RAMP_UP/DOWN → z±1 neighbour when drivable).
- Nodes = `tripoint_bub_ms`; edges = 4-adjacency + ramp z-links +
  OMT-border crossings (edge tiles connect to the neighbour OMT's
  matching edge tile — ports already predict where).
- `route( entry_pos, exit_pos )` → waypoint list for the local planner.

Autopilot wiring (later stage): when `omt_path` traverses cells whose
terrain is a known special, compute the portal sequence
(entry port → … → exit port) through the graph and feed waypoints into
the nav controller instead of raw edge goals.

### "Recompute the map in the save" — answer

Nothing to recompute: the graph derives from overmap terrain ids which
are already serialized. `highway_paths`/`highway_connections` can be
rebuilt by scanning terrain if ever needed, but the drive graph does
not consume them.
