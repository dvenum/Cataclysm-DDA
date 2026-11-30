# Design: Overmap caravans — traveling NPC parties on vehicles (draft)

**Status:** draft for discussion, 2026-11-30. Not yet decided with the owner. Trigger use-case: a trader agrees to visit the player's base; the caravan is spawned at the trader's camp, visible on the overmap / through binoculars as it approaches, drives its own route (with scheduled stops), and — for hostile factions — raids whatever it finds, including the player's camp.

## What exists today (verified against source)

### Global-scale entities: the horde rail

`horde_map` / `horde_entity` (src/horde_map.h, src/horde_entity.h) already implement "entity lives on the overmap, materializes in the reality bubble":

- `overmap::hordes` stores per-overmap buckets of `horde_entity` (active / idle / dormant / immobile flavors).
- `overmapbuffer::spawn_monster(submap)` (src/overmapbuffer.cpp:2443) extracts every entity in a chunk and places real monsters via `place_critter_around`; failures are re-inserted.
- `game::despawn_monster` → `overmapbuffer::despawn_monster` (src/overmapbuffer.cpp:2529) saves the monster back as a `horde_entity` **with a full state snapshot** (`monster_data` unique_ptr) — HP, effects, destination all round-trip.
- `overmap::move_hordes()` (src/overmap.cpp) ticks every turn from `do_turn.cpp:695` with its own rate limiting; entities move toward `destination` via `squares_closer_to` + `overmap_buffer.passable`, and migrate between neighboring overmaps.

A horde zombie that enters the bubble becomes a real monster; when it leaves, it goes back into `horde_map`. **This is exactly the lifecycle a caravan needs**, with a heavier payload.

### NPCs on the overmap

- `overmap::npcs` (src/overmap.h:671) stores `shared_ptr_fast<npc>`; `overmap::insert_npc`/`erase_npc`/`find_npc` exist.
- `game::load_npcs()` / `unload_npcs()` (src/game.cpp:1190,1329) activate/deactivate overmap NPCs by distance to the player; `npc::is_active()` distinguishes live from dormant entries. `place_on_map` puts them in the world.
- Companion missions already store an abstract "caravan": `set_companion_mission(omt_pos, role)` (src/npc.h:1908) — currently a timer only; `caravan_dist` is commented "Could be expanded to actually path to the site" (src/mission_companion.cpp).

### Routing on the overmap

- `overmap_path_params::for_land_vehicle(offroad_coeff, tiny, amphibious)` (src/overmapbuffer.cpp:1020) — terrain costs for vehicles (highway/road/field/water for amphibious), `allow_diagonal=false`.
- `overmap_path_params::for_npc()` and `for_player()` — walking costs.
- `Character::omt_path` (src/character.h:1987) + `ACT_TRAVELLING` (`travel_do_turn`, src/activity_handlers.cpp:648) — waypoint-by-waypoint overmap travel for the avatar; the field exists on every Character.

### Driving

`vehicle::do_autodrive(map&, Character &driver)` (src/vehicle_autodrive.cpp:1447), `vehicle::pldrive(map&, Character&, ...)`, `vehicle::start_engines(map&, Character *driver, ...)` are all `Character`-generic; `vehicle::player_in_control(here, Character&)` works for any controller. The player autopilot (`autodrive_activity_actor`) computes `omt_path`-following local navigation, collision checks, and speed control.

**Known gap (assessed separately):** `vehicle::player_is_driving_this_veh` is avatar-only, so cruise/thrust (`vehicle.cpp:7046`), skidding and ~6 `vehicle_move.cpp` sites treat an NPC-driven vehicle as uncontrolled. `controlling_vehicle` is only set from player UI paths. NPCs can board and sit at controls but have no "drive" task. Estimated glue: a few hundred lines + point fixes at the `pl_control` call sites.

### Vehicle persistence

`vehicle::serialize` is complete; `map::detach_vehicle`/`place_vehicle` exist (used by dimension travel, `game::travel_to_dimension` src/game.cpp:10333, which also round-trips NPCs through `overmap::insert_npc`).

## Design

### 1. `caravan_entity` — the global representation

New struct alongside `horde_map`, stored per-overmap (or in a buffer-level registry keyed by overmap — TBD). Payload:

```cpp
struct caravan_entity {
    // identity & behavior
    faction_id faction;              // or caravan_type enum: trader / raider / patrol
    std::string name;                // "Dust Devil Traders"
    // route
    std::vector<tripoint_abs_omt> omt_path;   // like Character::omt_path
    point_abs_ms pos;                // ms-precision position (NOT just OMT — must spawn on roads)
    // schedule
    time_point next_leg;             // when movement resumes (rest stops)
    // payload — only meaningful while unmanifested
    std::string vehicle_state;       // serialized vehicle blob (or vehicle* when manifested)
    std::vector<shared_ptr_fast<npc>> members;
    std::vector<std::pair<character_id, int>> seats; // member -> part index
};
```

- **Serialization** in overmap save, next to `hordes`.
- **ms-precision position** is required: an OMT-only position would materialize the vehicle "in a field". The route stores OMT waypoints; intra-OMT position tracks along the local road/terrain the vehicle actually drives.
- Members are `shared_ptr_fast<npc>` — the same objects `overmap::npcs` already stores, so NPC serialization is free.

### 2. Global tick — `overmapbuffer::move_caravans()`

Cloned from `move_hordes`, hooked into the same `do_turn` site:

- Each caravan has `speed` (tiles/turn equivalent derived from vehicle type: truck vs. horse cart) and `next_leg`.
- Movement consumes a per-leg budget; position advances along `omt_path` using `overmap_path_params::for_land_vehicle` costs. When a leg completes, pick the next waypoint; if the route is exhausted → arrive (see §5).
- **Scheduled stops**: timetable entries ("half a day at the water source") set `next_leg`; the caravan is `idle` flavor during the stop — visible but not moving.
- **Raiders**: destination is dynamic — nearest hostile/neutral faction camp, or the player's camp if known/visible. Recompute `omt_path` when the target changes. This is the only mode that needs re-routing mid-journey; traders use fixed contracts.
- Manifested caravans (inside the bubble) do NOT tick here — their position comes from the real vehicle.

### 3. Manifest / unmanifest — the critical choreography

The bubble-boundary transition, mirroring `spawn_monster`/`despawn_monster`:

**Spawn (global → local)**, when the caravan's position enters the reality-bubble radius:

1. Deserialize `vehicle_state` → `vehicle` object; `map::place_vehicle` at the ms-precise position (snapped to the nearest road/legal tile — the route should keep it on drivable terrain, but a final `route()`-based adjustment may be needed).
2. For each member NPC: `place_on_map` inside/near the vehicle, restore `in_vehicle` + seat assignment (part index stored in `seats`).
3. Mark entity `manifested`; the vehicle's `omt_path` continues to drive local motion (§4).
4. Caravan NPCs must be excluded from `game::load_npcs` static spawning while manifested — they are already live `active_npc`s, so the existing `getID()` dedup in `load_npcs` likely covers this, but `unload_npcs` needs a caravan-aware path (see below).

**Despawn (local → global)**, when the vehicle leaves the bubble:

1. Serialize the vehicle → `vehicle_state`; record member seats.
2. Remove member NPCs from `critter_tracker->active_npc`, store shared_ptrs back into the entity (they keep their NPC state — injuries, traits, inventory).
3. `map::detach_vehicle` so the vehicle leaves the map cleanly.
4. Entity position = vehicle's last ms position; resume ticking.

**Hard edges to design for:**

- Save/load while manifested — the entity must not double-store the vehicle; the vehicle serializes with the map as usual, the entity stores only the route/schedule/members-are-active flag. On load, reconcile by checking whether member NPCs are active.
- Save/load while unmanifested — entity blob is self-contained.
- Player watches the caravan leave: unboarded caravan NPCs standing at the roadside must not be picked up by `unload_npcs` as ordinary overmap NPCs (they'd lose their seat/seats context). Either keep them in the entity until the vehicle is fully out of bubble, or tag them `caravan_member` and let `unload_npcs` route them back into the entity.
- Z-level: caravans are z=0 surface only for MVP.

### 4. Local driving — NPC at the wheel

Once manifested, the caravan drives itself with the existing autopilot:

1. **Driver selection**: one member (highest `handling_skill`, or designated role) boards the controls part. `npc.controlling_vehicle = true` — new code path; today only player UI sets it.
2. **Plumbing fix**: generalize `player_is_driving_this_veh` / the `pl_control` checks in `vehicle_move.cpp`/`vehicle.cpp` to "any Character at controls" (pattern already exists in `talker_vehicle.cpp::is_driven`, MATH-J09). Without this the vehicle won't thrust to `cruise_velocity`.
3. **Navigation**: reuse `vehicle::do_autodrive` — it already reads `driver.omt_path` and does local navigation + collision checks. The caravan driver gets `omt_path` = remaining global route; each OMT completion pops waypoints exactly like the player's autopilot. Stops = `stop_autodriving` + idle timer, then resume.
4. **Passengers**: other members stay seated (existing board/seat logic); the "follow embarked player" seating code is player-specific — caravan members need a simpler "stay in assigned seat" behavior, or they can just remain passengers since vehicle movement doesn't require them to act.
5. **`autodrive_activity_actor` reuse**: it is already `Character`-generic; likely works for the NPC driver as-is (guard the `ui::omap::force_quit()` calls with `is_avatar()`).

### 5. Arrival, trade, raid

- **Trader**: route ends at player's camp/base OMT → final leg drives to the actual base tile → disembark → members become ordinary active NPCs with trader missions (existing camp/trade dialogue). Departure = new caravan_entity spawned back toward home, or members re-board and reverse route.
- **Raider**: on arrival at target OMT → disembark → NPCs are normal hostile NPCs; camp assault, looting and combat are all existing systems. "Raids the player if he gets in the way" falls out of normal NPC aggro once materialized.
- **Rest stops**: entity-level `next_leg` pause; if materialized, vehicle parks and members idle/wander near it (existing NPC free-time goals).

### 6. Visibility & contract

- **Overmap marker**: caravan renders as a blip on the omap (pattern: `showhordes` horde blips, src/overmap_ui). Name/faction glyph for traders vs. raiders (raiders maybe hidden until closer — design decision).
- **"Visible in binoculars"**: when the caravan's OMT is within binocular/notes range of explored overmap, show name + last known position + ETA. Implementation: omap note or a dedicated marker layer — TBD whether binoculars are a real item mechanic here or just "omap shows it".
- **Contract**: trader camp dialogue option → creates `caravan_entity` with route trader_camp → player_camp, schedule, cargo manifest (trade goods as item list on the entity → becomes vehicle cargo / NPC inventory on materialization). This replaces/extends the abstract `companion_mission` caravan stub.

## Open questions for the owner

1. **Scope of MVP**: trader-only fixed route, or include raiders from the start? (Recommend trader-only; raider retargeting is the riskiest AI piece.)
2. **Position precision**: is ms-precision tracking worth it vs. OMT + "drive to nearest road" on materialization? (Recommend ms — cheap to store, avoids ugly spawn snapping.)
3. **Multiple simultaneous caravans**: per-overmap storage (like hordes) vs. global registry? Affects save format and lookup.
4. **Caravan vs. world time**: should caravan speed scale with calendar (e.g., a 3-OMT trip takes real hours/days) or tick-based like hordes? Hordes already move every turn — caravans can share the tick.
5. **What happens to the vehicle when the player is far away for a long time**: does the caravan keep circulating its route forever (ambient world life) or despawn after N loops? (Recommend: keep circulating; it's the point of the feature.)
6. **Binoculars**: real item with range, or omap visibility gated by exploration/fog?

## Staged plan

- **Stage 1 — skeleton**: `caravan_entity` + serialization + global tick + manifest/unmanifest for a *parked* vehicle (no driving yet — caravan "arrives" by materializing already at destination edge). Validates the round-trip without the driving risk.
- **Stage 2 — driving**: NPC driver plumbing (`controlling_vehicle`, `pl_control` fixes), autodrive reuse, stops.
- **Stage 3 — behavior**: trader contract → spawn; arrival → trade → depart. Raider mode with retargeting.
- **Stage 4 — presentation**: omap marker, binoculars/notes, name/flavor, cargo manifest → trade goods.

## Main risks

- **Manifest/unmanifest edge cases** (save/load at boundary, unload_npcs interference, seat restoration) — the bulk of the debugging will live here.
- **`pl_control` avatar-assumption** — small surface but scattered; a missed site means subtle physics bugs (no thrust, false skidding).
- **Vehicle state fidelity**: a serialized-then-respawned vehicle must keep fuel, damage, cargo, attached parts, and any NPC-modified state — `vehicle::serialize` covers the vehicle, but member-cargo links (items in vehicle pockets owned by NPCs) need checking.
- **Perf**: caravans are few (tens), so per-tick cost is trivial; the risk is only if manifest/unmanifest triggers full-map rescans — keep it scoped to the caravan's submaps like `spawn_monster` does.
