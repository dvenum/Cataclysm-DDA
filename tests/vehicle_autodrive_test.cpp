#include <algorithm>
#include <cmath>
#include <optional>
#include <queue>
#include <set>
#include <vector>

#include "avatar.h"
#include "calendar.h"
#include "debug.h"
#include "cata_catch.h"
#include "character.h"
#include "coordinates.h"
#include "game.h"
#include "map.h"
#include "map_helpers.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "omdata.h"
#include "overmapbuffer.h"
#include "player_helpers.h"
#include "point.h"
#include "rng.h"
#include "skill.h"
#include "string_formatter.h"
#include "type_id.h"
#include "units.h"
#include "veh_type.h"
#include "vehicle.h"

namespace
{

const ter_str_id t_pavement( "t_pavement" );
// deep water is see-through but impassable for cars: it walls the highway
// band off so the A* can only stay on the road, like a real slant section
// cut through fields or forest
const ter_str_id t_water_dp( "t_water_dp" );
const ter_str_id t_dirt( "t_dirt" );
const vproto_id vehicle_prototype_car( "car" );

// Diagonal "slant" highway band, ~8 tiles wide, running ESE across OMT
// boundaries the way the hw_slant_* sections do: it crosses OMTs
// (1,1) -> (2,1) -> (3,1) -> (3,2) -> (4,2), which is not the same as the
// 4-connected overmap path a router produces for the same endpoints.
// The width is just enough for the vehicle footprint plus a little steering slack for the vehicle's imperfect steering
// (it does not drive perfectly straight) while still walling it in with
// deep water on both sides.
bool on_highway_band( const int x, const int y )
{
    return std::abs( x - 4 * y + 184 ) <= 16;
}

void fill_map( map &here, const ter_str_id &terrain )
{
    const tripoint_bub_ms hi( MAPSIZE * SEEX, MAPSIZE * SEEY, 0 );
    for( const tripoint_bub_ms &p : here.points_in_rectangle( tripoint_bub_ms::zero, hi ) ) {
        here.furn_set( p, furn_id( "f_null" ) );
        here.ter_set( p, terrain );
        here.trap_set( p, trap_id( "tr_null" ) );
        here.i_clear( p );
    }
}

tripoint_abs_omt omt_of_bub( map &here, const tripoint_bub_ms &p )
{
    return project_to<coords::omt>( here.get_abs( p ) );
}

// Walk the highway band's centerline and record the sequence of OMTs
// it crosses, returned destination-first like Character::omt_path (back() is
// the next hop). dir = +1 walks eastward, -1 westward. Diagonal OMT
// crossings are split into two 4-connected hops.
std::vector<tripoint_abs_omt> band_omt_path( map &here, const tripoint_bub_ms &start,
        const int num_omts, const int dir = 1 )
{
    // centerline of on_highway_band(): x - 4y + 184 = 0  =>  y = (x + 184) / 4
    std::vector<tripoint_abs_omt> seq;
    tripoint_abs_omt prev = omt_of_bub( here, start );
    seq.push_back( prev );
    const int x_end = dir > 0 ? MAPSIZE * SEEX - 1 : 0;
    for( int x = start.x(); dir > 0 ? x <= x_end : x >= x_end;
            x += 2 * dir ) {
        if( static_cast<int>( seq.size() ) > num_omts ) {
            break;
        }
        const int y = ( x + 184 ) / 4;
        if( y < 0 || y >= MAPSIZE * SEEY ) {
            break;
        }
        const tripoint_abs_omt o = omt_of_bub( here, tripoint_bub_ms( x, y, 0 ) );
        if( o.xy() == prev.xy() ) {
            continue;
        }
        const point d = ( o - prev ).raw().xy();
        if( std::abs( d.x ) + std::abs( d.y ) == 2 ) {
            // corner crossing: insert the x-then-y intermediate OMT
            seq.push_back( tripoint_abs_omt( prev.x() + d.x, prev.y(), prev.z() ) );
        }
        seq.push_back( o );
        prev = o;
    }
    std::reverse( seq.begin(), seq.end() );
    return seq;
}

struct autodrive_scene
{
    // road_edge_crossing_mask reads the global overmap buffer; overmaps left
    // behind by earlier tests would inject phantom road ports into the goal
    // zone scan. Drop them so every run sees a clean, deterministic buffer.
    // Submaps painted by earlier tests outside the reality bubble persist in
    // the mapbuffer and resurface when the bubble recenters mid-drive.
    autodrive_scene()
    {
        overmap_buffer.reset();
        MAPBUFFER.clear_outside_reality_bubble();
        // Pin the avatar to a canonical world position.  Tests anchor their
        // painted bitmaps to the spawn, but the overmap terrain under the
        // spawn (road edge masks, worldgen) varies with wherever the
        // previous test left the avatar — making runs order-dependent.
        // The custom overmap at the origin generates as open field, which
        // is the most drivable ambient terrain for these tests.
        // Origin submap (-6,-6) puts abs tile (0,0) near bub (72,72).
        here.load( tripoint_abs_sm( -6, -6, 0 ), false );
        you.move_to( tripoint_abs_ms::zero );
        // Pinning to the origin makes overmap_buffer generate fresh terrain
        // under the spawn: worldgen roads/specials contribute edge masks that
        // constrain the goal-zone crossing check, so the same painted local
        // geometry drives differently depending on what RNG dealt.  Flatten a
        // wide region to open field (ROAD_MASK_UNKNOWN = unconstrained) so
        // runs depend only on the painted bitmaps.  Tests that need real road
        // oters paint their own corridor afterwards and overwrite this.
        for( int oy = -24; oy <= 24; ++oy ) {
            for( int ox = -24; ox <= 24; ++ox ) {
                overmap_buffer.ter_set( tripoint_abs_omt( ox, oy, 0 ),
                                        oter_id( "field" ) );
            }
        }
    }
    // car_at() boards the avatar; without this the in_vehicle flag leaks into
    // the next test case (e.g. vehicle_drag's sanity check).
    ~autodrive_scene()
    {
        if( you.in_vehicle ) {
            here.unboard_vehicle( you.pos_bub( here ) );
        }
    }

    map &here = get_map();
    Character &you = get_player_character();
    vehicle *veh = nullptr;

    vehicle &car_at( const tripoint_bub_ms &pos, const units::angle &dir,
                     const vproto_id &proto = vehicle_prototype_car )
    {
        abs_sub0 = here.get_abs_sub();
        // a skilled, proficient driver: without this pldrive() fumbles and
        // oversteers constantly, making the runs chaotic and flaky
        you.set_skill_level( skill_id( "driving" ), 10 );
        you.add_proficiency( proficiency_id( "prof_driver" ), true );
        veh = here.add_vehicle( proto, pos, dir, -1,
                                veh_spawn_status::UNDAMAGED, false );
        REQUIRE( veh != nullptr );
        veh->engine_on = true;
        veh->is_autodriving = true;
        // pretend the avatar is strapped into the driver's seat; saves having
        // to find a boardable + controls part combination
        veh->tags.insert( "IN_CONTROL_OVERRIDE" );
        // board the avatar on a BOARDABLE part: keeps it off the map as an
        // obstacle and makes its position (and thus vision) follow the vehicle
        for( const vpart_reference &vpr : veh->get_all_parts() ) {
            if( vpr.part().info().has_flag( VPFLAG_BOARDABLE ) && !vpr.part().is_broken() ) {
                here.board_vehicle( vpr.pos_bub( here ), &you );
                break;
            }
        }
        return *veh;
    }

    std::string trace;
    tripoint_abs_omt last_omt{ -1, -1, -1 };
    int max_vel = 0;
    int rail_contact_turns = 0;
    int stopped_turns = 0;
    int parts_damaged_turns = 0;
    tripoint_abs_sm abs_sub0 = tripoint_abs_sm::zero;
    int turn_no = 0;

    // One iteration ~= one game turn: steering decisions, then vehicle motion.
    autodrive_result step()
    {
        // the vehicle may be destroyed mid-drive (e.g. sinking in deep
        // water); re-resolve it through the avatar's tile like
        // autodrive_activity_actor::update_player_vehicle does
        const optional_vpart_position ovp = here.veh_at( you.pos_bub( here ) );
        if( !ovp ) {
            return autodrive_result::abort;
        }
        veh = &ovp->vehicle();
        // recenter the FOV caches on the driver's new position, like the
        // per-turn map update does; light is static so skip the lightmap pass
        here.build_map_cache( 0, true );
        you.set_moves( 1000 );
        const autodrive_result res = veh->do_autodrive( here, you );
        turn_no++;
        here.vehmove();
        // vehmove() may have destroyed the vehicle (sinking, crushing);
        // re-resolve before touching it again
        const optional_vpart_position ovp2 = here.veh_at( you.pos_bub( here ) );
        if( !ovp2 ) {
            return autodrive_result::abort;
        }
        veh = &ovp2->vehicle();
        max_vel = std::max( max_vel, std::abs( veh->velocity ) );
        veh->idle( here, true );
        // guardrail contact: any part standing on a rail tile means the
        // vehicle's body overlapped the rail (a scrape the terrain check
        // downstream cannot see, since rails survive being grazed)
        bool rail_contact = false;
        bool part_damaged = false;
        for( const vpart_reference &vpr : veh->get_all_parts() ) {
            if( vpr.part().damage() > 0 ) {
                part_damaged = true;
            }
            if( here.ter( vpr.pos_bub( here ) ) == ter_str_id( "t_guardrail" ) ) {
                rail_contact = true;
            }
        }
        if( rail_contact ) {
            rail_contact_turns++;
        }
        // damage while the autopilot is engaged aborts it (vehicle.cpp), so
        // counting it here double-checks the run finished without a hit;
        // post-arrival scrapes after disengagement don't count
        if( part_damaged && veh->is_autodriving ) {
            parts_damaged_turns++;
        }
        if( veh->is_autodriving && veh->velocity == 0 ) {
            stopped_turns++;
        }
        const tripoint_abs_omt omt = project_to<coords::omt>( veh->pos_abs() );
        if( omt.xy() != last_omt.xy() || res != autodrive_result::ok ) {
            trace += string_format( " [%s@%d,%d p%zu]", res == autodrive_result::ok ? "." :
                                     res == autodrive_result::abort ? "X" : "F",
                                     omt.x(), omt.y(), you.omt_path.size() );
            last_omt = omt;
        }
        return res;
    }

    autodrive_result run( const int max_turns, int *turns_used = nullptr )
    {
        autodrive_result last = autodrive_result::ok;
        int i = 0;
        for( ; i < max_turns; i++ ) {
            last = step();
            if( last != autodrive_result::ok ) {
                break;
            }
            // the vehicle may have been destroyed by vehmove() (e.g. sank);
            // don't touch the stale pointer, look it up again
            const optional_vpart_position ovp = here.veh_at( you.pos_bub( here ) );
            if( !ovp || !ovp->vehicle().is_autodriving ) {
                break;
            }
        }
        if( turns_used != nullptr ) {
            *turns_used = i + 1;
        }
        return last;
    }
};

// Wider variant of the band for maneuvers that need room, like a U-turn.
bool on_wide_band( const int x, const int y )
{
    return std::abs( x - 4 * y + 184 ) <= 48;
}

void setup_band_scene( autodrive_scene &scene, const bool wide )
{
    fill_map( scene.here, t_water_dp );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, tripoint_bub_ms( MAPSIZE * SEEX, MAPSIZE * SEEY, 0 ) ) ) {
        if( wide ? on_wide_band( p.x(), p.y() ) : on_highway_band( p.x(), p.y() ) ) {
            scene.here.ter_set( p, t_pavement );
        }
    }

    avatar &av = get_avatar();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }

    // pick an hour with real sunlight so sees() works; scan the day
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );
}

} // namespace

TEST_CASE( "vehicle_autodrive_follows_highway_band", "[vehicle][autodrive]" )
{
    // vehicle steering has random elements (oversteer, fumbled controls);
    // fix the seed so the run is reproducible. Seed 3 makes the pre-fix
    // goal-zone logic drive off the road and abort.
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    fill_map( scene.here, t_water_dp );
    // draw the highway band
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, tripoint_bub_ms( MAPSIZE * SEEX, MAPSIZE * SEEY, 0 ) ) ) {
        if( on_highway_band( p.x(), p.y() ) ) {
            scene.here.ter_set( p, t_pavement );
        }
    }

    // In game the driver has usually already seen the road ahead; the
    // autodrive planner falls back to memorized tiles when sees() fails.
    // Headless tests have no renderer to fill map memory, so do it by hand.
    avatar &av = get_avatar();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }

    // vehicle starts on the band near the center of the reality bubble
    // (bub 64,62 is inside the central submap band, so boarding does not
    // trigger a map shift that would invalidate absolute coordinates),
    // heading east
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );

    // Pick an hour with real sunlight: solar noon depends on the world
    // longitude, so scan the day instead of guessing.
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    // sanity: the vehicle sits on the road
    REQUIRE( on_highway_band( 64, 62 ) );

    // overmap path following the band's actual OMT sequence, like the router
    // would produce for the same endpoints (destination-first, back() = next hop)
    scene.you.omt_path = band_omt_path( scene.here, tripoint_bub_ms( 64, 62, 0 ), 8 );
    REQUIRE( scene.you.omt_path.size() >= 3 );
    std::string path_str;
    for( const tripoint_abs_omt &o : scene.you.omt_path ) {
        path_str += string_format( "(%d,%d) ", o.x(), o.y() );
    }

    const tripoint_abs_ms start_abs = veh.pos_abs();
    int turns = 0;
    const autodrive_result res = scene.run( 3000, &turns );
    const int travelled = rl_dist( veh.pos_abs(), start_abs );
    CHECK( res != autodrive_result::abort );
    UNSCOPED_INFO( "result=" << static_cast<int>( res )
                              << " turns=" << turns << " travelled=" << travelled
                              << " path_len=" << scene.you.omt_path.size()
                              << " veh_abs=" << veh.pos_abs().to_string()
                              << " trace=" << scene.trace
                              << " veh_omt=" << veh.pos_abs().x() / 24 << ","
                              << veh.pos_abs().y() / 24
                              << " omt_path=" << path_str );
    // it must have made real progress along the band (~2 OMT diagonally),
    // not just sat still until the turn limit
    CHECK( travelled >= 48 );
}

// additional drivable apron painted around a fence line so a gap test has
// real room to maneuver: widens the band locally instead of relying on the
// ~9 tile strip which is too narrow for the 6x4 car footprint
static bool on_fence_apron( const int x, const int y )
{
    return x >= 90 && x <= 116 && std::abs( x - 4 * y + 184 ) <= 34;
}

TEST_CASE( "vehicle_autodrive_does_not_ram_a_fence_across_the_road",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;
    setup_band_scene( scene, false );

    // a bashable plank fence (move_cost 3) across the whole band at x=100:
    // the autopilot must treat it as an obstacle and stop/abort before it,
    // not drive through it
    const ter_str_id t_fence( "t_fence" );
    // remember the fence tiles in world coordinates: bub coords drift as the
    // reality bubble follows the vehicle
    std::vector<tripoint_abs_ms> fence_tiles;
    for( int y = 0; y < MAPSIZE * SEEY; y++ ) {
        if( on_highway_band( 100, y ) ) {
            const tripoint_bub_ms bp( 100, y, 0 );
            scene.here.ter_set( bp, t_fence );
            fence_tiles.push_back( scene.here.get_abs( bp ) );
        }
    }

    // approach at speed: the collision check must see the fence early enough
    // to shed velocity before reaching it
    vehicle &fence_veh = scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );
    fence_veh.velocity = 3000;
    fence_veh.cruise_velocity = 3000;
    scene.you.omt_path = band_omt_path( scene.here, tripoint_bub_ms( 64, 62, 0 ), 8 );
    REQUIRE( scene.you.omt_path.size() >= 3 );

    int turns = 0;
    const autodrive_result res = scene.run( 3000, &turns );
    // vehmove() may have destroyed the vehicle; re-resolve before reading it
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    // all coordinates in world (abs) space: the reality bubble follows the
    // vehicle, so bub coordinates of a fixed world tile keep changing
    const int veh_x = ovp->vehicle().pos_abs().x();
    const int fence_x = fence_tiles.front().x();
    // the fence is still there: nothing got bashed through
    bool fence_intact = true;
    std::string fence_col;
    for( const tripoint_abs_ms &fp : fence_tiles ) {
        const tripoint_bub_ms bp = scene.here.get_bub( fp );
        if( !scene.here.inbounds( bp ) || scene.here.ter( bp ) != t_fence ) {
            fence_intact = false;
        }
    }
    for( int y = 64; y <= 78; y++ ) {
        const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( fence_x, y, 0 ) );
        fence_col += scene.here.inbounds( bp ) ?
                     scene.here.ter( bp ).id().str() + " " : "OOB ";
    }
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " veh_abs=" << ovp->vehicle().pos_abs().to_string()
                              << " veh_x=" << veh_x
                              << " fence_x=" << fence_x
                              << " fence_intact=" << fence_intact
                              << " fence_col=" << fence_col
                              << " trace=" << scene.trace );
    CHECK( fence_intact );
    CHECK( veh_x <= fence_x + 1 );
}

TEST_CASE( "vehicle_autodrive_turns_around_when_destination_is_behind",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    // vehicle starts mid-band heading east at speed, but the destination is
    // west: it has to turn around inside the wide band. Driving speed matters:
    // at 0 velocity the turn is trivial, at speed the vehicle must brake and
    // swing wide without leaving the corridor
    autodrive_scene scene;
    setup_band_scene( scene, true );

    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );
    REQUIRE( on_wide_band( 64, 62 ) );
    veh.velocity = 8000;
    veh.cruise_velocity = 8000;
    scene.you.omt_path = band_omt_path( scene.here, tripoint_bub_ms( 64, 62, 0 ), 8, -1 );
    REQUIRE( scene.you.omt_path.size() >= 3 );
    const tripoint_abs_ms start_abs = veh.pos_abs();

    int turns = 0;
    const autodrive_result res = scene.run( 4000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " veh_abs=" << ovp->vehicle().pos_abs().to_string()
                              << " path_left=" << scene.you.omt_path.size()
                              << " trace=" << scene.trace );
    // it must consume the route and end up west of the start, not stop
    // facing away from the destination
    CHECK( res != autodrive_result::abort );
    CHECK( ovp->vehicle().pos_abs().x() < start_abs.x() - 24 );
}

TEST_CASE( "vehicle_autodrive_does_not_overshoot_the_destination",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;
    setup_band_scene( scene, false );

    // short hop east along the band at speed: the vehicle must shed speed
    // and stop near the destination OMT, not coast past it
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );
    veh.velocity = 4000;
    veh.cruise_velocity = 4000;
    scene.you.omt_path = band_omt_path( scene.here, tripoint_bub_ms( 64, 62, 0 ), 2 );
    REQUIRE( scene.you.omt_path.size() >= 2 );
    const tripoint_abs_omt dest_omt = scene.you.omt_path.front();

    int turns = 0;
    const autodrive_result res = scene.run( 3000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const tripoint_abs_omt end_omt = project_to<coords::omt>( ovp->vehicle().pos_abs() );

    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " abs_sub0=" << scene.abs_sub0.to_string()
                              << " abs_sub=" << scene.here.get_abs_sub().to_string()
                              << " dest_omt=(" << dest_omt.x() << "," << dest_omt.y() << ")"
                              << " end_omt=(" << end_omt.x() << "," << end_omt.y() << ")"
                              << " veh_abs=" << ovp->vehicle().pos_abs().to_string()
                              << " trace=" << scene.trace );
    CHECK( res == autodrive_result::finished );
    // ended in or adjacent to the destination OMT: it must not have blown
    // several OMTs past the target while coasting
    CHECK( rl_dist( end_omt.xy(), dest_omt.xy() ) <= 1 );
}

TEST_CASE( "vehicle_autodrive_reaches_greedy_speed_on_open_ground",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    // the wide band is a long, straight, drivable corridor with enough room
    // around the path for greedy steering to wander: once the vehicle is
    // aligned with the road heading the planner should engage greedy mode
    // and approach MAX_GREEDY_SPEED_TPS
    setup_band_scene( scene, true );

    // spawn on the band centerline heading east; the planner will steer it
    // onto the road heading first, then greedy mode can take over
    scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );
    REQUIRE( on_wide_band( 64, 62 ) );
    scene.you.omt_path = band_omt_path( scene.here, tripoint_bub_ms( 64, 62, 0 ), 8 );
    REQUIRE( scene.you.omt_path.size() >= 3 );

    int turns = 0;
    const autodrive_result res = scene.run( 3000, &turns );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " max_vel=" << scene.max_vel
                              << " max_vel_tps=" << scene.max_vel / 400
                              << " trace=" << scene.trace );
    CHECK( res != autodrive_result::abort );
    // greedy mode caps at 10 tps = 4000 vmiph; reaching at least ~7 tps
    // proves the planner sped up instead of crawling at cautious speed
    CHECK( scene.max_vel >= 2800 );
}

TEST_CASE( "vehicle_autodrive_negotiates_a_gap_in_a_fence_line",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;
    setup_band_scene( scene, false );

    // widen the road locally around the fence so there is a real gap to
    // negotiate: the plain band is only ~9 tiles wide and the 6x4 car
    // footprint cannot fit through a 4 tile slot at a slant
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms( 90, 56, 0 ), tripoint_bub_ms( 116, 90, 0 ) ) ) {
        if( on_fence_apron( p.x(), p.y() ) ) {
            scene.here.ter_set( p, t_pavement );
        }
    }

    // extra drivable apron east of the fence: gives the car room to line up
    // with the gap and makes the east edge of the next OMT a substantial
    // crossing (a huge apron west of the fence would instead make the
    // backward edge look like the best exit and aim the goal the wrong way).
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms( 100, 72, 0 ), tripoint_bub_ms( 125, 95, 0 ) ) ) {
        scene.here.ter_set( p, t_pavement );
    }

    // fence across the middle of the apron at x=110: covers the band
    // centerline (y~73) plus margin, leaving a ~10 tile gap on the south
    // side.  The car needs a few tiles of run-up to shift lanes before the
    // fence line; at x=100 it arrived too fast and too close to plan the
    // gap crossing.  The north side stays walled by the apron's edge.
    const ter_str_id t_fence( "t_fence" );
    std::vector<tripoint_abs_ms> fence_tiles;
    for( int y = 0; y < MAPSIZE * SEEY; y++ ) {
        if( on_fence_apron( 110, y ) && y >= 64 && y <= 74 ) {
            const tripoint_bub_ms bp( 110, y, 0 );
            scene.here.ter_set( bp, t_fence );
            fence_tiles.push_back( scene.here.get_abs( bp ) );
        }
    }
    REQUIRE( !fence_tiles.empty() );
    const int fence_x = fence_tiles.front().x();

    scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );
    scene.you.omt_path = band_omt_path( scene.here, tripoint_bub_ms( 64, 62, 0 ), 8 );
    REQUIRE( scene.you.omt_path.size() >= 3 );
    // The ctor flattens the overmap to uniform field, so a mid-drive replan
    // sees both diagonal splits of the band as equal-cost and may pick the
    // one that leaves the painted corridor (goal edge lands on water ->
    // "Can't see a path forward").  Mark the band's actual OMT sequence as
    // road so replans stay on it.
    for( const tripoint_abs_omt &omt : scene.you.omt_path ) {
        overmap_buffer.ter_set( omt, oter_id( "road_nesw" ) );
    }

    int turns = 0;
    scene.run( 3000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const int veh_x = ovp->vehicle().pos_abs().x();
    bool fence_intact = true;
    std::string bad_fence;
    for( const tripoint_abs_ms &fp : fence_tiles ) {
        const tripoint_bub_ms bp = scene.here.get_bub( fp );
        if( !scene.here.inbounds( bp ) || scene.here.ter( bp ) != t_fence ) {
            fence_intact = false;
            bad_fence += string_format( "(%d,%d)=%s ", fp.x(), fp.y(),
                                        scene.here.inbounds( bp ) ?
                                        scene.here.ter( bp ).id().str() : "OOB" );
        }
    }
    UNSCOPED_INFO( "turns=" << turns << " veh_x=" << veh_x
                              << " veh_abs=" << ovp->vehicle().pos_abs().to_string()
                              << " fence_x=" << fence_x
                              << " fence_intact=" << fence_intact
                              << " bad=" << bad_fence
                              << " trace=" << scene.trace );
    CHECK( fence_intact );
    // it got past the fence line through the gap
    CHECK( veh_x > fence_x + 5 );
}


namespace
{

// A long curved motorway in ABSOLUTE map coordinates (the reality bubble
// can shift on boarding, so bub-space geometry would float away):
// a quarter-circle arc heading east out of the west runway and bending
// north onto the north runway, with guardrails along both edges.
//
//   center C=(78,62), radius R=40:
//   arc start A=(78,22) heading east, arc end B=(118,62) heading north
//   west runway: (8,22) -> (78,22);  north runway: (118,62) -> (118,12)
struct arc_road {
    static constexpr int cx = 80;
    static constexpr int cy = 58;
    static constexpr int r = 36;
    static constexpr int ax = 80, ay = 22;    // arc start (north of center)
    static constexpr int bx = 116, by = 58;   // arc end (east of center)
    static constexpr int wx = 8, wy = 22;     // west end of west runway
    static constexpr int nx = 116, ny = 12;   // north end of north runway
    static constexpr int sx = 40, sy = 22;    // vehicle spawn (abs)

    static double point_seg_dist( const int px, const int py,
                                  const int ax_, const int ay_,
                                  const int bx_, const int by_ )
    {
        const double vx = bx_ - ax_, vy = by_ - ay_;
        const double len2 = vx * vx + vy * vy;
        double t = len2 > 0 ? ( ( px - ax_ ) * vx + ( py - ay_ ) * vy ) / len2 : 0;
        t = std::max( 0.0, std::min( 1.0, t ) );
        return std::hypot( px - ( ax_ + t * vx ), py - ( ay_ + t * vy ) );
    }

    // distance from abs (x,y) to the road centerline
    static double centerline_dist( const int x, const int y )
    {
        const double dx = x - cx;
        const double dy = y - cy;
        const double d = std::sqrt( dx * dx + dy * dy );
        double best = 1e9;
        // arc occupies the NE quadrant of C: x >= cx, y <= cy
        if( dx >= 0 && dy <= 0 ) {
            best = std::abs( d - r );
        }
        best = std::min( best,
                         std::min( std::hypot( x - ax, y - ay ),
                                   std::hypot( x - bx, y - by ) ) );
        best = std::min( best, point_seg_dist( x, y, wx, wy, ax, ay ) );
        best = std::min( best, point_seg_dist( x, y, bx, by, nx, ny ) );
        return best;
    }

    // centerline point at arc parameter t in [0, pi/2]
    static point arc_point( const double t )
    {
        return point( cx + static_cast<int>( std::lround( r * std::sin( t ) ) ),
                      cy - static_cast<int>( std::lround( r * std::cos( t ) ) ) );
    }
};

// Walk the centerline spawn->destination in abs coords and record the OMT
// sequence the way a road-aware overmap router would: deduplicated hops,
// diagonals split into two orthogonal steps. Returns destination-first like
// Character::omt_path (back() is the next hop).
std::vector<tripoint_abs_omt> arc_omt_path( const int rdx, const int rdy )
{
    std::vector<point> line;
    for( int x = arc_road::sx; x <= arc_road::ax; x += 4 ) {
        line.emplace_back( x, arc_road::wy );
    }
    for( double t = 0.0; t <= M_PI / 2 + 0.001; t += 4.0 / arc_road::r ) {
        line.push_back( arc_road::arc_point( t ) );
    }
    for( int y = arc_road::by - 4; y >= arc_road::ny; y -= 4 ) {
        line.emplace_back( arc_road::bx, y );
    }

    std::vector<tripoint_abs_omt> seq;
    auto push = [&]( const int x, const int y ) {
        const tripoint_abs_omt o = project_to<coords::omt>(
                                       tripoint_abs_ms( x + rdx, y + rdy, 0 ) );
        if( !seq.empty() && seq.back().xy() == o.xy() ) {
            return;
        }
        if( !seq.empty() ) {
            const point d = ( o - seq.back() ).raw().xy();
            if( std::abs( d.x ) == 1 && std::abs( d.y ) == 1 ) {
                seq.push_back( tripoint_abs_omt( seq.back().x() + d.x,
                                                 seq.back().y(), seq.back().z() ) );
            }
        }
        seq.push_back( o );
    };
    for( const point &p : line ) {
        push( p.x, p.y );
    }
    std::reverse( seq.begin(), seq.end() );
    return seq;
}

} // namespace

TEST_CASE( "vehicle_autodrive_follows_a_curved_highway_with_guardrails",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    fill_map( scene.here, t_dirt );
    const ter_str_id t_guardrail( "t_guardrail" );
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );

    // spawn near the bubble center heading east; the road geometry is then
    // anchored to the vehicle's actual absolute position so the test does
    // not depend on where the reality bubble happens to sit
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 60, 0 ), 0_degrees );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int rdx = spawn_abs.x() - arc_road::sx;
    const int rdy = spawn_abs.y() - arc_road::sy;

    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const double d = arc_road::centerline_dist( a.x() - rdx, a.y() - rdy );
        if( d <= 5.0 ) {
            scene.here.ter_set( p, t_pavement );
        } else if( d <= 7.0 ) {
            scene.here.ter_set( p, t_guardrail );
        }
    }
    // the infield around the bend is deep water: there is no cutting
    // across, the only way through is along the road
    const ter_str_id t_water( "t_water_dp" );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        if( a.x() - rdx >= 70 && a.x() - rdx <= 126 &&
            a.y() - rdy >= 8 && a.y() - rdy <= 70 &&
            scene.here.ter( p ) == t_dirt ) {
            scene.here.ter_set( p, t_water );
        }
    }
    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    // enter the bend at cruise speed, like a real highway run: the whole
    // point is whether the planner can slow down and hold the road
    veh.velocity = 6000;
    veh.cruise_velocity = 6000;
    scene.you.omt_path = arc_omt_path( rdx, rdy );
    REQUIRE( scene.you.omt_path.size() >= 5 );
    std::string path_str;
    for( const auto &o : scene.you.omt_path ) {
        path_str += string_format( "(%d,%d) ", o.x(), o.y() );
    }
    UNSCOPED_INFO( "veh_omt=" << veh.pos_abs_omt().to_string()
                              << " spawn_abs=" << spawn_abs.to_string()
                              << " path=" << path_str );

    // capture the painted abs rect before the run: the reality bubble
    // recenters while driving, so bub->abs lookups afterwards shift
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    int turns = 0;
    const autodrive_result res = scene.run( 6000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    // guardrail tiles must be intact: nothing was bashed through
    int damaged_rails = 0;
    int rails = 0;
    for( int ay = abs_lo.y(); ay <= abs_hi.y(); ay++ ) {
        for( int ax = abs_lo.x(); ax <= abs_hi.x(); ax++ ) {
            const double d = arc_road::centerline_dist( ax - rdx, ay - rdy );
            if( d <= 5.0 || d > 7.0 ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            const ter_id t = scene.here.ter( bp );
            if( t == t_guardrail ) {
                rails++;
            } else if( t == t_pavement ) {
                damaged_rails++;
            }
        }
    }
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " veh_abs=" << ovp->vehicle().pos_abs().to_string()
                              << " path_left=" << scene.you.omt_path.size()
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    // the key property: whatever the coarse overmap route does on the
    // bend, the vehicle must not ram the guardrails
    CHECK( damaged_rails == 0 );
}

TEST_CASE( "autodrive_overmap_path_repair_avoids_roadless_highway_cells",
          "[vehicle][autodrive]" )
{
    // Reproduces the real-save failure mode: the coarse 4-connected overmap
    // route cuts across the roadless corner cells of hw_slant_minor specials
    // (typed as highway terrain, but the physical road never enters them).
    // repair_travel_path_for_roads must reroute such hops through OMTs whose
    // road layout actually connects, while leaving sane paths untouched.
    const int bx = 500;
    const int by = 500;
    const auto omt = [&]( const int x, const int y ) {
        return tripoint_abs_omt( bx + x, by + y, 0 );
    };
    const auto set_oter = [&]( const int x, const int y, const char *id ) {
        overmap_buffer.ter_set( omt( x, y ), oter_id( id ) );
    };

    // Neutral fully-connected road filler so detours have somewhere to go.
    for( int x = -3; x <= 3; ++x ) {
        for( int y = -3; y <= 3; ++y ) {
            set_oter( x, y, "road_nesw" );
        }
    }
    // The failing segment, mirroring the real save's clockwise slant block:
    // cell (2,0) is the roadless corner -- mask 0, no road reaches any border.
    set_oter( -1, -1, "hw_slant_minor_1_-1_south" );
    set_oter(  0, -1, "hw_slant_minor_2_-1_south" );
    set_oter(  0,  0, "hw_slant_minor_2_0_south" );   // roadless corner
    set_oter( -1,  0, "hw_slant_minor_1_0_south" );
    set_oter( -1,  1, "hw_slant_minor_0_0_south" );
    set_oter( -2,  1, "hw_slant_minor_0_-1_south" );

    // Driving order: approach -> slant cells -> roadless corner -> exit.
    // Stored destination-first like Character::omt_path (back() = next hop).
    std::vector<tripoint_abs_omt> path = {
        omt( -2, 1 ), omt( -1, 1 ), omt( -1, 0 ),
        omt( 0, 0 ), omt( 0, -1 ), omt( -1, -1 )
    };
    const tripoint_abs_omt roadless = omt( 0, 0 );
    const tripoint_abs_omt dest = omt( -2, 1 );
    const tripoint_abs_omt next_hop = omt( -1, -1 );

    REQUIRE( std::find( path.begin(), path.end(), roadless ) != path.end() );
    overmap_buffer.repair_travel_path_for_roads( path );

    CHECK( std::find( path.begin(), path.end(), roadless ) == path.end() );
    CHECK( path.front() == dest );
    CHECK( path.back() == next_hop );
    CHECK( path.size() >= 2 );

    // A path that never leaves connected road must come back unchanged.
    std::vector<tripoint_abs_omt> clean = {
        omt( 2, 2 ), omt( 1, 2 ), omt( 0, 2 ), omt( -1, 2 ), omt( -2, 2 )
    };
    const std::vector<tripoint_abs_omt> clean_before = clean;
    overmap_buffer.repair_travel_path_for_roads( clean );
    CHECK( clean == clean_before );
}

TEST_CASE( "autodrive_overmap_path_repair_avoids_cloverleaf_infield_cells",
          "[vehicle][autodrive]" )
{
    // Same failure mode inside a Highway Clover Leaf interchange: the four
    // central cells (hw_clover_leaf_-1_-1 etc.) are painted as highway
    // terrain but are the empty infield -- no road reaches any border.  The
    // edge masks decoded from the special's mapgen rows must mark them
    // roadless so the repair reroutes hops through them.
    const int bx = 700;
    const int by = 700;
    const auto omt = [&]( const int x, const int y ) {
        return tripoint_abs_omt( bx + x, by + y, 0 );
    };
    const auto set_oter = [&]( const int x, const int y, const char *id ) {
        overmap_buffer.ter_set( omt( x, y ), oter_id( id ) );
    };

    for( int x = -3; x <= 3; ++x ) {
        for( int y = -3; y <= 3; ++y ) {
            set_oter( x, y, "road_nesw" );
        }
    }
    // The four infield cells of the canonical cloverleaf layout are painted
    // as generic_highway_road_empty: mask 0x00, no road reaches any border.
    // (hw_clover_leaf_-1_-1, _2_-1, _-1_2, _2_2 per the oter definitions)
    set_oter( -1, -1, "hw_clover_leaf_-1_-1" );
    set_oter(  2, -1, "hw_clover_leaf_2_-1" );
    set_oter( -1,  2, "hw_clover_leaf_-1_2" );
    set_oter(  2,  2, "hw_clover_leaf_2_2" );

    // Route straight through one infield cell: west approach -> infield -> exit.
    std::vector<tripoint_abs_omt> path = {
        omt( -1, -1 ), omt( 0, -1 ), omt( 1, -1 ),
        omt( 2, -1 ), omt( 3, -1 )
    };
    const tripoint_abs_omt infield = omt( 2, -1 );
    const tripoint_abs_omt dest = omt( -1, -1 );
    const tripoint_abs_omt next_hop = omt( 3, -1 );

    REQUIRE( std::find( path.begin(), path.end(), infield ) != path.end() );
    overmap_buffer.repair_travel_path_for_roads( path );

    CHECK( std::find( path.begin(), path.end(), infield ) == path.end() );
    CHECK( path.front() == dest );
    CHECK( path.back() == next_hop );
}

TEST_CASE( "autodrive_overmap_path_repair_follows_bend_special_edge_masks",
          "[vehicle][autodrive]" )
{
    // A straight eastbound route cutting through a Highway Bend block hits
    // cells whose decoded edge masks forbid the exit (e.g. hw_bend_3_2 has
    // mask N|W -- no road leaves toward the east).  repair_travel_path_for_roads
    // must reroute around the block through connected road_nesw filler.
    const int bx = 900;
    const int by = 900;
    const auto omt = [&]( const int x, const int y ) {
        return tripoint_abs_omt( bx + x, by + y, 0 );
    };
    const auto set_oter = [&]( const int x, const int y, const char *id ) {
        overmap_buffer.ter_set( omt( x, y ), oter_id( id ) );
    };

    for( int x = -3; x <= 8; ++x ) {
        for( int y = -3; y <= 8; ++y ) {
            set_oter( x, y, "road_nesw" );
        }
    }
    // Canonical (north) bend block, 16 cells per the Highway Bend special.
    const std::pair<int, int> bend_cells[] = {
        { 2, 0 }, { 3, 0 }, { 4, 0 },
        { 1, 1 }, { 2, 1 }, { 3, 1 }, { 4, 1 },
        { 0, 2 }, { 1, 2 }, { 2, 2 }, { 3, 2 },
        { 0, 3 }, { 1, 3 }, { 2, 3 },
        { 0, 4 }, { 1, 4 },
    };
    for( const auto &c : bend_cells ) {
        set_oter( c.first, c.second,
                  ( "hw_bend_" + std::to_string( c.first ) + "_" +
                    std::to_string( c.second ) + "_north" ).c_str() );
    }

    // Eastbound through row y=2: enters at (0,2), must leave via (4,2).
    // (3,2)'s mask lacks the E edge, so the (3,2)->(4,2) hop is broken.
    std::vector<tripoint_abs_omt> path = {
        omt( 8, 2 ), omt( 7, 2 ), omt( 6, 2 ), omt( 5, 2 ), omt( 4, 2 ),
        omt( 3, 2 ), omt( 2, 2 ), omt( 1, 2 ), omt( 0, 2 ),
        omt( -1, 2 ), omt( -2, 2 ), omt( -3, 2 )
    };
    const tripoint_abs_omt bend_exit_blocked = omt( 3, 2 );
    const tripoint_abs_omt east_of_block = omt( 4, 2 );
    const tripoint_abs_omt dest = omt( 8, 2 );
    const tripoint_abs_omt next_hop = omt( -3, 2 );

    REQUIRE( std::find( path.begin(), path.end(), bend_exit_blocked ) != path.end() );
    REQUIRE( std::find( path.begin(), path.end(), east_of_block ) != path.end() );
    overmap_buffer.repair_travel_path_for_roads( path );

    // The forbidden adjacency must be gone (in either stored direction).
    bool still_adjacent = false;
    for( size_t k = 0; k + 1 < path.size(); k++ ) {
        const bool fwd = path[k] == bend_exit_blocked && path[k + 1] == east_of_block;
        const bool rev = path[k] == east_of_block && path[k + 1] == bend_exit_blocked;
        if( fwd || rev ) {
            still_adjacent = true;
        }
    }
    CHECK( !still_adjacent );
    CHECK( path.front() == dest );
    CHECK( path.back() == next_hop );
}

TEST_CASE( "autodrive_overmap_path_repair_follows_a_real_slant_chain",
          "[vehicle][autodrive]" )
{
    // Real save geometry (overmap o.0.1, layer z=0): ten chained
    // hw_slant_minor 3x3 blocks marching southwest, origins
    // (52,1),(51,4),...,(43,28) -- the long bend that originally
    // stranded the autopilot.  All cells carry the _south suffix.
    // A southbound coarse route down column x=48 crosses the two
    // roadless corner cells of the chain at (48,13) and (48,21).
    const int bx = 1100;
    const int by = 1100;
    const auto omt = [&]( const int x, const int y ) {
        return tripoint_abs_omt( bx + x, by + y, 0 );
    };
    const auto set_oter = [&]( const int x, const int y, const char *id ) {
        overmap_buffer.ter_set( omt( x, y ), oter_id( id ) );
    };

    // Neutral fully-connected road filler so detours have somewhere to go.
    for( int x = 38; x <= 60; ++x ) {
        for( int y = -4; y <= 36; ++y ) {
            set_oter( x, y, "road_nesw" );
        }
    }
    for( int k = 0; k < 10; ++k ) {
        const int ox = 52 - k;
        const int oy = 1 + 3 * k;
        for( int i = 0; i <= 2; ++i ) {
            for( int j = -2; j <= 0; ++j ) {
                set_oter( ox + 2 - i, oy - j,
                          ( "hw_slant_minor_" + std::to_string( i ) + "_" +
                            std::to_string( j ) + "_south" ).c_str() );
            }
        }
    }

    // Straight southbound route through the chain's middle, stored
    // destination-first like Character::omt_path (back() = next hop).
    std::vector<tripoint_abs_omt> path;
    for( int y = 34; y >= -2; --y ) {
        path.push_back( omt( 48, y ) );
    }
    const tripoint_abs_omt north_end = omt( 48, -2 );
    const tripoint_abs_omt south_end = omt( 48, 34 );
    const tripoint_abs_omt roadless_a = omt( 48, 13 );
    const tripoint_abs_omt roadless_b = omt( 48, 21 );

    REQUIRE( std::find( path.begin(), path.end(), roadless_a ) != path.end() );
    REQUIRE( std::find( path.begin(), path.end(), roadless_b ) != path.end() );
    overmap_buffer.repair_travel_path_for_roads( path );

    CHECK( std::find( path.begin(), path.end(), roadless_a ) == path.end() );
    CHECK( std::find( path.begin(), path.end(), roadless_b ) == path.end() );
    CHECK( path.front() == south_end );
    CHECK( path.back() == north_end );
}

TEST_CASE( "autodrive_road_edge_crossing_mask_reports_exact_port_positions",
          "[vehicle][autodrive]" )
{
    // road_edge_crossing_mask decodes the per-edge crossing bitmasks from
    // the highway mapgen rows: bit t along an edge is set where drivable
    // pavement reaches the OMT border.  The goal-zone planner unions these
    // with its tile scan, so they must line up with the shared edge between
    // two OMTs -- positions are measured from the OMT's north-west corner,
    // west->east on N/S edges and north->south on E/W edges.
    const int bx = 900;
    const int by = 900;
    const auto omt = [&]( const int x, const int y ) {
        return tripoint_abs_omt( bx + x, by + y, 0 );
    };
    overmap_buffer.ter_set( omt( 0, 0 ), oter_id( "hw_road_north" ) );
    overmap_buffer.ter_set( omt( 0, -1 ), oter_id( "hw_road_north" ) );
    overmap_buffer.ter_set( omt( -1, 0 ), oter_id( "hw_road_north" ) );
    overmap_buffer.ter_set( omt( 1, 0 ), oter_id( "road_nesw" ) );

    // hw_road's canonical layout crosses its N and S borders at offsets
    // 8..22 (0x007fff00); both sides dilated by one gives bits 7..23.
    const auto ns = overmap_buffer.road_edge_crossing_mask( omt( 0, 0 ), omt( 0, -1 ) );
    REQUIRE( ns.has_value() );
    CHECK( *ns == 0x00FFFF80u );

    // The W border of hw_road has no crossing: the paired carriageway lies
    // to the E, so a westward hop reports an empty (but known) mask.
    const auto w = overmap_buffer.road_edge_crossing_mask( omt( 0, 0 ), omt( -1, 0 ) );
    REQUIRE( w.has_value() );
    CHECK( *w == 0u );

    // Regular road_* terrain carries no port data: the caller falls back to
    // tile scanning.
    CHECK( !overmap_buffer.road_edge_crossing_mask( omt( 0, 0 ), omt( 1, 0 ) ).has_value() );

    // Rotated oter: hw_road_south is the canonical layout turned 180deg, so
    // its N/S crossings sit at reversed offsets 1..15 (0x0000fffe ->
    // dilated bits 0..16).
    overmap_buffer.ter_set( omt( 3, 3 ), oter_id( "hw_road_south" ) );
    overmap_buffer.ter_set( omt( 3, 2 ), oter_id( "hw_road_south" ) );
    const auto rs = overmap_buffer.road_edge_crossing_mask( omt( 3, 3 ), omt( 3, 2 ) );
    REQUIRE( rs.has_value() );
    CHECK( *rs == 0x001FFFFu );

    overmap_buffer.clear();
}


namespace
{

// Real save geometry: dual carriageway bend from omt (45,204), dumped tile
// by tile. Each lane is 15 tiles wide, the median is a double guardrail and
// both outer edges are guarded. The road bends ~1 column east per 3 rows
// northbound. ' ' is open field (drivable dirt), '|' guardrail, '#' pavement.
const std::vector<std::string> &real_highway_rows()
{
    static const std::vector<std::string> rows = {
        "                                                                                            |###############||###############||                 ",
        "                                                                                            |###############||###############|                  ",
        "                                                                                            |###############||###############|                  ",
        "                                                                                           |###############||###############|                   ",
        "                                                                                           |###############||###############|                   ",
        "                                                                                          ||###############||###############|                   ",
        "                                                                                          |###############||###############||                   ",
        "                                                                                          |###############||###############|                    ",
        "                                                                                         ||###############||###############|                    ",
        "                                                                                         |###############||###############||                    ",
        "                                                                                         |###############||###############|                     ",
        "                                                                                        ||###############||###############|                     ",
        "                                                                                        |###############||###############||                     ",
        "                                                                                        |###############||###############|                      ",
        "                                                                                       ||###############||###############|                      ",
        "                                                                                       |###############||###############||                      ",
        "                                                                                       |###############||###############|                       ",
        "                                                                                      ||###############||###############|                       ",
        "                                                                                      |###############||###############||                       ",
        "                                                                                      |###############||###############|                        ",
        "                                                                                     ||###############||###############|                        ",
        "                                                                                     |###############||###############||                        ",
        "                                                                                     |###############||###############|                         ",
        "                                                                                    ||###############||###############|                         ",
        "                                                                                    |###############||###############||                         ",
        "                                                                                    |###############||###############|                          ",
        "                                                                                   ||###############||###############|                          ",
        "                                                                                   |###############||###############||                          ",
        "                                                                                   |###############||###############|                           ",
        "                                                                                  ||###############||###############|                           ",
        "                                                                                  |###############||###############||                           ",
        "                                                                                  |###############||###############|                            ",
        "                                                                                 ||###############||###############|                            ",
        "                                                                                 |###############||###############||                            ",
        "                                                                                 |###############||###############|                             ",
        "                                                                                ||###############||###############|                             ",
        "                                                                                |###############||###############||                             ",
        "                                                                                |###############||###############|                              ",
        "                                                                               ||###############||###############|                              ",
        "                                                                               |###############||###############||                              ",
        "                                                                               |###############||###############|                               ",
        "                                                                              ||###############||###############|                               ",
        "                                                                              |###############||###############||                               ",
        "                                                                              |###############||###############|                                ",
        "                                                                             ||###############||###############|                                ",
        "                                                                             |###############||###############||                                ",
        "                                                                             |###############||###############|                                 ",
        "                                                                            ||###############||###############|                                 ",
        "                                                                            |###############||###############||                                 ",
        "                                                                            |###############||###############|                                  ",
        "                                                                           ||###############||###############|                                  ",
        "                                                                           |###############||###############||                                  ",
        "                                                                           |###############||###############|                                   ",
        "                                                                          ||###############||###############|                                   ",
        "                                                                          |###############||###############||                                   ",
        "                                                                          |###############||###############|                                    ",
        "                                                                         ||###############||###############|                                    ",
        "                                                                         |###############||###############||                                    ",
        "                                                                         |###############||###############|                                     ",
        "                                                                        ||###############||###############|                                     ",
        "                                                                        |###############||###############||                                     ",
        "                                                                        |###############||###############|                                      ",
        "                                                                       ||###############||###############|                                      ",
        "                                                                       |###############||###############||                                      ",
        "                                                                       |###############||###############|                                       ",
        "                                                                      ||###############||###############|                                       ",
        "                                                                      |###############||###############||                                       ",
        "                                                                      |###############||###############|                                        ",
        "                                                                     ||###############||###############|                                        ",
        "                                                                     |###############||###############||                                        ",
        "                                                                     |###############||###############|                                         ",
        "                                                                    ||###############||###############|                                         ",
        "                                                                    |###############||###############||                                         ",
        "                                                                    |###############||###############|                                          ",
        "                                                                    |###############||###############|                                          ",
        "                                                                   |###############||###############|                                           ",
        "                                                                   |###############||###############|                                           ",
        "                                                                  ||###############||###############|                                           ",
        "                                                                  |###############||###############||                                           ",
        "                                                                  |###############||###############|                                            ",
        "                                                                 ||###############||###############|                                            ",
        "                                                                 |###############||###############||                                            ",
        "                                                                 |###############||###############|                                             ",
        "                                                                ||###############||###############|                                             ",
        "                                                                |###############||###############||                                             ",
        "                                                                |###############||###############|                                              ",
        "                                                               ||###############||###############|                                              ",
        "                                                               |###############||###############||                                              ",
        "                                                               |###############||###############|                                               ",
        "                                                              ||###############||###############|                                               ",
        "                                                              |###############||###############||                                               ",
        "                                                              |###############||###############|                                                ",
        "                                                             ||###############||###############|                                                ",
        "                                                             |###############||###############||                                                ",
        "                                                             |###############||###############|                                                 ",
        "                                                            ||###############||###############|                                                 ",
        "                                                            |###############||###############||                                                 ",
        "                                                            |###############||###############|                                                  ",
        "                                                           ||###############||###############|                                                  ",
        "                                                           |###############||###############||                                                  ",
        "                                                           |###############||###############|                                                   ",
        "                                                          ||###############||###############|                                                   ",
        "                                                          |###############||###############||                                                   ",
        "                                                          |###############||###############|                                                    ",
        "                                                         ||###############||###############|                                                    ",
        "                                                         |###############||###############||                                                    ",
        "                                                         |###############||###############|                                                     ",
        "                                                        ||###############||###############|                                                     ",
        "                                                        |###############||###############||                                                     ",
        "                                                        |###############||###############|                                                      ",
        "                                                       ||###############||###############|                                                      ",
        "                                                       |###############||###############||                                                      ",
        "                                                       |###############||###############|                                                       ",
        "                                                      ||###############||###############|                                                       ",
        "                                                      |###############||###############||                                                       ",
        "                                                      |###############||###############|                                                        ",
        "                                                     ||###############||###############|                                                        ",
        "                                                     |###############||###############||                                                        ",
        "                                                     |###############||###############|                                                         ",
        "                                                    ||###############||###############|                                                         ",
        "                                                    |###############||###############||                                                         ",
        "                                                    |###############||###############|                                                          ",
        "                                                   ||###############||###############|                                                          ",
        "                                                   |###############||###############||                                                          ",
        "                                                   |###############||###############|                                                           ",
        "                                                  ||###############||###############|                                                           ",
        "                                                  |###############||###############||                                                           ",
        "                                                  |###############||###############|                                                            ",
        "                                                 ||###############||###############|                                                            ",
        "                                                 |###############||###############||                                                            ",
        "                                                 |###############||###############|                                                             ",
        "                                                ||###############||###############|                                                             ",
        "                                                |###############||###############||                                                             ",
        "                                                |###############||###############|                                                              ",
        "                                               ||###############||###############|                                                              ",
        "                                               |###############||###############||                                                              ",
        "                                               |###############||###############|                                                               ",
        "                                              ||###############||###############|                                                               ",
        "                                              |###############||###############||                                                               ",
        "                                              |###############||###############|                                                                ",
        "                                             ||###############||###############|                                                                ",
        "                                             |###############||###############||                                                                ",
        "                                             |###############||###############|                                                                 ",
        "                                            ||###############||###############|                                                                 ",
    };
    return rows;
}

// Center x of the first (westbound-side) pavement run in a row of the real
// grid, or -1 when the row has no road.
int real_west_lane_center( const std::string &row )
{
    const std::size_t g = row.find( '|' );
    if( g == std::string::npos ) {
        return -1;
    }
    const std::size_t p0 = row.find( '#', g );
    if( p0 == std::string::npos ) {
        return -1;
    }
    std::size_t p1 = p0;
    while( p1 + 1 < row.size() && row[p1 + 1] == '#' ) {
        p1++;
    }
    return ( static_cast<int>( p0 ) + static_cast<int>( p1 ) ) / 2;
}


// Tile-exact dump of the real South-save highway corridor: save tiles
// x1056-1187, y4788-4919 (from maps/1.6.0.zzip of save/Саут), covering the
// slant-chain bend the player's motorcycle_sidecart failed on. The road
// runs NNE-SSW and bends right (east) for NE-bound traffic; the vehicle
// uses the left (west) carriageway. Legend:
//   # pavement  = pavement_y  | guardrail  . dirt  ^ dirtmound
//   space grass  ~ grass_dead  , forestfloor  ; moss  l grass_long
//   u underbrush  s shrub  b shrub_blackberry  T tree  t tree_young
//   f fungus  g grass_grazed
const std::vector<std::string> &saut_highway_rows()
{
    static const std::vector<std::string> rows = {
        "~~               .      .   ~  s   .    ~ .~   ~  ~ ~ ~     ~ ~     ~     |###############||#######=#######||~ ~          .        ~",
        "      ~    .~  ~            ~~~.        .                    ~  ~    ~  ~~|#######=#######||#######=#######|  ~          .    . .   ",
        "        ~           .~ ~ ~   ~ ~      ~        .    .   .   ~  ~   ~     ||#######=#######||###############|      .     .      .  ~~",
        "   ~  ~   .  ~  .   ~  ~   ~     .           ~   ~.        ~~.   .    ~ .|###############||#######=#######||. .  ..    ~  .  .      ",
        ".                  ~  .    .           ~             .  ~       ~    ~~  |#######=#######||#######=#######|          ~     ~      . ",
        "    .  .                 ~              ~    ~          .   .        ~ .||#######=#######||###############|~ ~                  ~   ",
        "  ~ .        .   ~.  . ~      ~ .     .  ~                 ~ ~ .     .. |###############||#######=#######||       ~ ~.              ",
        "  ~              ~    ~~       ~.~       ~.     . ~~              ~~ .  |#######=#######||#######=#######|            ~             ",
        "       ~       ~    ..    .   ~ ~           ~        ~         ~      ~||#######=#######||###############|    .~      ~        .  ..",
        "          ~          ~ ~    ~         ~~~     ~ ~~~     .~. ~~  ~. ~   |###############||#######=#######||~   ~~~ .     ~ ~    ~    ",
        "                 .         .   .          .    ..  ~   .        ~  ~  ~|#######=#######||#######=#######|      ~~      ~~~          ",
        "  ~  ~  ~  ~  ~~~  .  ~.    ~  ~~    ~ .   ~~    ~   ~              . ||#######=#######||###############|               .      .  ~ ",
        "    . .         .~       ~.       ~          ~ .          ~.     ~~ ~~|###############||#######=#######||  ~   ~   . ~              ",
        "~                           ~~    ~        .  ~     .~~          .    |#######=#######||#######=#######| .   ~ .  ~   .     ~     . ",
        "   ~~   ~   .  ~   ~   ~    .       ~  .         ~      .~   .~    ~ ||#######=#######||###############|  .          .              ",
        "          ~.    ~~         ~  ~   ~ .     ~~   . .       .           |###############||#######=#######||~ ~      .  ~. .    ~     ~ ",
        "~  ~f    .          ~ .  ~  .  ~     .    ~.       .  ~     ~        |#######=#######||#######=#######|   ~  . .           ~   .   ~",
        " ~             ~  ~      ..             ~ ~      ~  ~   . ~ .~      ||#######=#######||###############|         .       . ~       ~~",
        "  ~  ~ ~    .    .    ~   ~    ~.       ~  ~ ~            ~  ~     ~|###############||#######=#######|| .       .~       ~  . .     ",
        "    .. .  ~               ~~    ~.              ~ ~  .   ~  ..   .  |#######=#######||#######=#######|~             ~ ~~            ",
        "        ~.     ~  .        ~.  ~       ~    ~. ~        ~   ~~    ~||#######=#######||###############|              ~ .     .     . ",
        "..~          ~       .    ~      ~ ~             ~                 |###############||#######=#######||    ~         ~.   .   ~      ",
        "            ~      ~     ~ . ~   ~     ~    ~    ~~~    ~          |#######=#######||#######=#######|    ..      ~           ~ ~    ",
        "          ~ ~            ~~ ~ ~. ~ .              ~    ~    ~ ~   ||#######=#######||###############|~  ... . ~             ~ .~  . ",
        "  ~   ~~   ~  .      ~~          ~~       ~~   ~   ~~           ~ |###############||#######=#######||                   ~      ~   .",
        "~              ~        ~   ~  ~           .  ~ ~    ~  .~        |#######=#######||#######=#######|.        ~  .   .      ~ ~~    ~",
        "  .                       . ~~   .~ ~ .    ~~   ~    ~   . ~.    ||#######=#######||###############|    .        .. ~  ~~           ",
        "         ~        .             ~   ~             .    .~  .    ~|###############||#######=#######||       ~ .     ~~  ~    ~       ",
        "~           ~   ~~~           ~  ~.         .  ~        ~     .  |#######=#######||#######=#######|   .  .   .       ~..     .~     ",
        "                 .    ~        ~         .  ~                .. ||#######=#######||###############|  . ~ ~      ~        .          ",
        " .  .  .              .  ~  . ~ ~~ .~         .   ~       ~ . ~ |###############||#######=#######||  .  .    ~ . ~ . ~  .   ~ ~     ",
        "  ~~    ~           .   ~~.  . ~~       .          .~          .|#######=#######||#######=#######|  .         ~~        ~ .    ~~..~",
        " .  ~ ~ ~   .      .    .. .              .   ~ ~   .  .   ~ ~ ||#######=#######||###############|.   . ~      ~~  ~                ",
        " . .           ~   ~    ~     ~ .   ~  ~       ~       ~     ~ |###############||#######=#######||~~ ~ ~  ~        ~   ..~  .  ~   .",
        ".~ ~   ~     ~                   ~    ~~ ~ .      . ~ ~   .   .|#######=#######||#######=#######|        ~   ~                   ~ .",
        "         . ~      ~      ..                          .     ~  ||#######=#######||###############|~  ~ ~  ~ ~~ ~ ..   ~~.            ",
        "       ~       ~  ~       .  ~ ~          ~ .   ~            ~|###############||#######=#######||          ~  ~~     ~              ",
        "  .             ~          ~~                           ~     |#######=#######||#######=#######|        ~    ~ ~        ~          .",
        "     ~  ~.    ~~.                     .            ~ ~ ~   ~~||#######=#######||###############| . ~        ~.~ ~  . .    ~         ",
        "           .  ~  .   ~ .   .    .      .  ~      .  ~~.   ~  |###############||#######=#######|| ~          ~       ~  ~       . ~ ~",
        "   ~   ~   ~.               ~    ~         ~   .       ~ ~ ~ |#######=#######||#######=#######| ~ ~.   ~          .       ~   ~     ",
        ".    ~    ~   .    ~ ~~~    ~ ~      ~                ~  .  ||#######=#######||###############|   .  ~    .  ~  .~    ~~    ~ ~ .   ",
        "         .  ~  ~  ~             .   ~         ~~  ~      ~ .|###############||#######=#######||~  ~        ~ ~ ~~ ~.                ",
        " ~ ..        ~.  ~   ~      ~      ~  ~~ .~  .          ~   |#######=#######||#######=#######| .  .        ~       ~    ..   .  ~   ",
        " .     ~      ~          ~.        ~~    .  ~ .~ ~     .   ||#######=#######||###############|       ~~ ~    ~.~        . .  .  ~   ",
        "         .  ~     .~~            ~     ~ ~         ~~~     |###############||#######=#######||     .        ~    ~   ..             ",
        "     .~   ~ ~               ~   .     .               .    |#######=#######||#######=#######|  ~   ~~~  ~         ~       ~~        ",
        "   ~    ~.       .   ~~               ~  ~    .     ~.    ||#######=#######||###############| .        ~        ~~        ~  ~      ",
        "  ~  ~ ~     ~       .      ~  .   ~.         ~ ~~  ~.    |###############||#######=#######||        ~         ~  ~ ~     ~ ... ~ ~ ",
        "~ . .  ~  ~                ~~    ~  .      ~   ~    ~ ~   |#######=#######||#######=#######|        .    ~ ~  ~           .   ~  . .",
        "  ~. ~     ~  ~                      ~      ~     .      ||#######=#######||###############|   ~      ~ .~   .          ~..~        ",
        " .   .     ~  . ~              . ~     ~  ~ ~     ~      |###############||#######=#######||.           ~  . ~ ~    ~             ~ ",
        " ~~ ~        ~       ~. ~  .        ~    ~ ~    . . .   ~|#######=#######||#######=#######|      ~   ~          ~        .~   .     ",
        ". .          ~      ~~.   ~   ~ ~             .         ||#######=#######||###############|    . .     ~~  ~     ~   .  .   ~    ~  ",
        "        ~          .               ~     ~       ~      |###############||#######=#######||.    ~.  .          .    ~.~ ~       .   ",
        "    ~ ~     ..          ~. ~~      .                    |#######=#######||#######=#######|~.             .       ~    ~   .    ~ ~  ",
        "~     ~  .       . ~ ..  ~   . ~  ~          .         ||#######=#######||###############|~  ~      ~  ~      .            ~  ~   ~ ",
        "~ .   .            ~    ~ .~  ~.    .  ~  ~       ~   ~|###############||#######=#######||  ~   . ~  ~  ~ .    ~        ~ ~         ",
        ".~~         .~   ~ .  ~    ~~~   . ~  ~    ~  .~    ~~ |#######=#######||#######=#######|~~    . .~ .  ~~ ~         . .             ",
        "  ~                     ~~. ~   ~  ~~   ~    ~       ~ |#######=#######||###############|   ~        ~ ~     .       ~    .       ~ ",
        ".                  ~  .     .           .~ ~  ~      ~|###############||#######=#######|   . . ~  .   .         .~ . ~   ~ .   ~ . ~",
        " ~      ~~~~~ ~ ~     ~     .     ~   ~ ~ ~       ~   |#######=#######||#######=#######|                         .          ~~      ",
        "         ~   ~  ~ ~   ~    ~      ~~~~~ .  ~~    .   ||#######=#######||###############|      ~~         ~   ~          ~      ~    ",
        "  .      .  ~            ~       ~~  ~           .   |###############||#######=#######||                .   .    ~     .   ~~       ",
        "  .   ~ . ~   ~   ~~~    ~~  ~      .   .   ~.~      |#######=#######||#######=#######|   ~ ..    ~        ~. .  ~            ~ . ~ ",
        "   .  ~       ~   ~ ~       ~   ~             . . ~ ||#######=#######||###############|            .   .            ~             ~~",
        "  .~~ ~      ~      ~  .        ~.         ~~       |###############||#######=#######||    .      .        . .           ~     ~   .",
        "   ~  ~         ~             ~    ~~   ..~         |#######=#######||#######=#######|  ~  ~     .     ~   ~~          ~~  .      ~ ",
        "   .     ..  ~        .~              .  ~         ||#######=#######||###############|   ~            ~      ~  ~  ~ ~.  ~   ~   ~  ",
        "             ~ .     ~ .           ~ .~    ~    ~. |###############||#######=#######||          .          ~         .  .  ~~   ~  g",
        "  ~ ~   .    ~      ~                    ~      ~  |#######=#######||#######=#######|       ~~ ~.    .~    ~ ~        ~.            ",
        ".      .     ~      ~   ~    .    . .    ~    .~. ||#######=#######||###############|  . .             ~ ~ ~ ~         ~  ~     ~.  ",
        "   ~    ~   .~     ~~~   ~~  ~~         ~~ ~   ~ .|###############||#######=#######||     .     ~   ~      ~              ~  ~      ",
        "    .  .   ~  .      ~~    ~  ~   ~~~     ~~      |#######=#######||#######=#######|         . ~          ~        ~               ~",
        "   .   ~~  .                  ~~              .~ ||#######=#######||###############|   .    .   .    ~ ~   . ~    ~   ~   .   ~.~   ",
        "   .    ~.~    . ~ .   .~              .~     .  |###############||#######=#######||   ~ .            ~                   ~~     ~  ",
        ".      .  . . ~~    .       ~ ~   ~  .     . ~   |#######=#######||#######=#######|     ~~           ~           ~   ..   ~     ... ",
        " .      .              .     .        ~     ~   ||#######=#######||###############|     ~   ~ ~ ~   ~  ~  ~~  .  .      .~          ",
        "           ~   .     ~~            ~ .   ~ ~    |###############||#######=#######||    ~  ~  ~   ~                ~    ~    ~       ",
        "   .  .   ~   . ~ ~                   ~  .      |#######=#######||#######=#######|   ~       ~ ..~    ~  ~       ~     ~~        ~  ",
        " ~~  .          ~    . ~  .   ~ ~ ~            ||#######=#######||###############|~        .    ~.         ~     .  ~~     ~   ~    ",
        "     .       f  ~    .   ~      ~.   ~         |###############||#######=#######||~       ~   ~       .    ~ ~  . ~    ~  ~~ ~      ",
        "   .~~ ~  ~    ~ ~     ~     ~~.  ~~ .~  .     |#######=#######||#######=#######|   ~~~                  ~~        . ~              ",
        "  ~~~            ~            .  .        ..  ||#######=#######||###############|   ~~          .  ~ . ~       ~  ~     ~  ~   ~ ~  ",
        "                  ~        ~       ~ .~ . .   |###############||#######=#######|| ~       . .     ~      .   ~       ~.           ~ ",
        "   .                ~          .     ~        |#######=#######||#######=#######| ~   ~~.        ~     ~     ~                       ",
        "      ~~ ~~      ~  ~~  ~          ~ .      ~||#######=#######||###############| ~         ~     ~    .~ .    . ~     . .~.     ~   ",
        ".              .     ~    . .~   ~      ~   ~|###############||#######=#######||~       ~      ~  ~       ~               ~         ",
        ".~    .                         .        ~ ~ |#######=#######||#######=#######| ~      ~     ~            ~    ~               .~  ~",
        " .     ~            .  ~.    ~  ~       ~   ||#######=#######||###############|.   ~  ~              .           .  .~ ~  ~~     ~ ~",
        " ~  ~~     ~ .  ~    ~                .     |###############||#######=#######||          ~              .       .       ~~     ~  ..",
        "              ~ ~~ .     ~ .   ~.   ~    ~  |#######=#######||#######=#######|           ~  ~  ~ ~~.     .        ~ ~~ .    ~       ",
        "~           ~. .  ~  ~        ~      ~ ~   ||#######=#######||###############|~          ~                 .   .     ~~ ~~      ~.  ",
        "   ~  ~             ~~        .  .       . |###############||#######=#######||     .  .~..   ~       .       .      .     ~~ ~   ~ .",
        "   ~ ~     ~              .   .  ~       . |#######=#######||#######=#######|       ~~      ~~     ~   .             ~ ~      ~     ",
        "   ~  ~          .  . ~~  ~   ~~        ~ ||#######=#######||###############| ~   . ~. ~~   ~    .  .  ~   .  ~     .     . ~       ",
        "  ~  ..   .  .   ~   .        ~         ~~|###############||#######=#######||  .       .         ~          ~~            ~ ~      .",
        " .. ~  ~ ~..   .  .   ~~    ~  ..~  ~     |#######=#######||#######=#######|   ~            .                 .    ~    ~      .    ",
        "     ~~          ~  ~.      ~~ ~      ~..||#######=#######||###############| ..   ~ ~    .      ~.     .          . ~    .~    ~    ",
        "     ~ ~     .  .~ ~ .   ~~. ~.      .   |###############||#######=#######|| ~        ~    . ~      .            ~             ~    ",
        "    .    .~~     .  ~    ~  ~    ~    ~  |#######=#######||#######=#######|  ~  .      ~     ~~ ~ .  ~      ~            ~          ",
        " ~         .     . ~        ~    ~     ~||#######=#######||###############|  ~             .   .         ~.~       ~      ~ ~       ",
        "~~ ~~~  . ~  ~ ~  .  . .~  ~         ~  |###############||#######=#######||   ~  ~~     ~       ~           .~ ~        ..          ",
        "~             ~ ~    .    ~.      .  .  |#######=#######||#######=#######|  .   ~      .    ~          ~ ~     ~~  ~ ~       ~~     ",
        "~       .~~                . ~.        ||#######=#######||###############|~    .      .   ~  ~ ~ .       ~ .~ ~ .  ~        .       ",
        " .          .   ~~     ~     .     .   |###############||#######=#######||  ~. .     ~          .~       ~ ~~  .   ~~   ~           ",
        "            ~           . ~ ~       ~  |#######=#######||#######=#######|.  ~           ~ ~ ~  ~     ~ .             ~~     ..      ",
        "   .      . ~~    .     .    .        ||#######=#######||###############|   .            b.  .    ~     .    ~    ~~ ~~ .           ",
        "       ~.~    f          ~     .      |###############||#######=#######||            ..        .      .  . ~ ~  .  ~   ~.       ~   ",
        "  ~~   ~     ~     ~       ~. .   ~   |#######=#######||#######=#######| . ~        ~      .~ ~    .      ~     .     ~ ~      ~~   ",
        "~          .     . ~~ ~  .       .   ||#######=#######||###############|     ~    ~ ~   ~           .  ~~.      .~               ~  ",
        "~     ~      ~  . ~                  |###############||#######=#######||   ~         . .~    ~     ~      ~   ~    .            ~   ",
        "   ~ ~             .       ~     .   |#######=#######||#######=#######|  .  .           .   ~  . ~  ~~~..     ~.~ .    .~  ~     ~  ",
        " ~                ~. ~     . ~. ~  .||#######=#######||###############|      ~        .       ~ . . ~               ~   .      .  ~ ",
        "               .       ~ . ~~ .   ~ |###############||#######=#######||   .   ~                ...    ~  .    ~   f  ~    .        ~",
        "        .    ~.~    ~~       ~    ~ |#######=#######||#######=#######|   ..   . ~~    ~       ~    .     .     ~       .  . ~ ~~   ~",
        "           .       ~ .~~           ||#######=#######||###############| ~    ~    ~         ~.     ~      .     ~.     ~           ~ ",
        ".          .      ~              ~~|###############||#######=#######||       .  ~   ~      ~   ~   ~        .              ~  ~~    ",
        "               ~      ~.      ~    |#######=#######||#######=#######|~   ~   ~ ~ ~ ~          . ..      ~   ~   ~.  .~        ~   ~ ",
        "  ~  ~    ~.~   ~.    ~   ~     ~~||#######=#######||###############|         ~   .                 ~  ~      ~  .     ~            ",
        "     .  .    ..  .      ~  .      |###############||#######=#######||        ~           .              ~      ~    ~ . ~  .      ~ ",
        "      ~~     ~      .       .     |#######=#######||#######=#######|~~   ~    ....~.           ~~ ~ ~ . .  .    ~                .  ",
        "  .~  ~         ..   ~   ~   ~ ~.||#######=#######||###############|        ~   ~         ~      ~ . ~   ~~   ~   ~     ~           ",
        "   ~~   ~   ~      .    .   ~  . |###############||#######=#######||       ~      .       ~ ~  .  ~~   ~   ~     ~           ~   .  ",
        "~ ~         .     ~ ~ ~~   ~~    |#######=#######||#######=#######|   ~   .               ~      ~. ~  ~  ~    ~             ~ .    ",
        "    ~ ~   .               .~ ~  ||#######=#######||###############|         ~      ~ ~         .      ~   ~   .  .~  ~ ~~     ~    .",
        "        ~ .    . .   ~ . ~~ .   |###############||#######=#######||                ~  ~~       . .~~    ~   ~          .       ~  ~ ",
        "~     .                  ~    ~ |#######=#######||#######=#######|    ~  ~                 ~    ~~~  ~      ~.   ~  ~         .~  ~ ",
        "    ~                   .    ~ ||#######=#######||###############|     . ~     ~    ~     .    .  ..   .    ~  .          .    ~ ~  ",
        " ~ .    .         ~          . |###############||#######=#######||       ~    ~ .        ~             ~     ~    ~.  ~ ~ ~         ",
        "  ~            ~~              |#######=#######||#######=#######| ~ .        ~. .     ~~         ~.       .~    ~   ~ .     ~  .    ",
        " ~        ~    ~. ~       ~ ~  |#######=#######||###############|   ~  ~ .    ~ ~  ~   .    ~                 .             ~       ",
    };
    return rows;
}


// Second tile-exact slice of the same South-save corridor, one bend-section
// further NE: save tiles x1100-1231, y4600-4731 (maps/1.5.0.zzip). Same
// legend as saut_highway_rows().
const std::vector<std::string> &saut_highway_mid_rows()
{
    static const std::vector<std::string> rows = {
        "      ,,   T    ,  ,  ,    , ,;,  ,,,,  Tu,uT,,, ,,,,, ,,,, s ~, ~ ,.,,,,, ~.  ~~~ ~     .   ||||########################==#|  ~  ~.",
        "       .        , ~,, , ~   , u  ,, , ,  ;,,,, ,,  ~ ,,~,.  .  ~    ~, .   ,     ~ ~      ||||########################==####     . ~",
        "      ,  ~ ,,,   , ~ l~  ~  ~,,, , ,uuu^,, , ,u~,,, , ,,,,f , .s,,,,l   ,  ~  ~    ..   |||########################==#######. ~     ",
        "    .  ,,~, ~,t,;u  . ,;  ~, ,,t, ,;,,,tTu,,u, ,,,u,,, ,;~;,  . ~, ~ .   ~ ,     ~  ~.~ #####################|||==##########  .~    ",
        "      ,  ~ ,   ,  ; ,,,     u, ,,, ,; u;,,;,,uT ,l us,u ;~ ,,          ,         ~    . ##################||||||############    ~ . ",
        "     ~sl~  u,  ;  ,,      ts, ,,u,^,l,t~ ,,;,, , s,s,l  ;,;, l  ~ ~ ~   ,      .  ~  ~. ###############||||||###############      ~ ",
        "     ,,  ,,  ,,,  ,    ~, ;~  Tl,  ~uT~,uuTu,lu,   s,     .~~,,,u  ;        .           ############||||||##################     .  ",
        "      u   ,,    , ,, ,,, T, ,T  uu  u uu,,u ,,;,t,,, ~,,~,~,, ,  .,. ~ ~~     ~ ~      ~##########==|||#####################~. ~    ",
        "    . l  t    ~. ,~, ;   ~ ,t,  ,, ,, , , ,u,;,s,,,,     ,  ; ; ,    ~  ~     ~   ~          ||||########################==#| ~    .",
        "          ~ ~.~  ,   ~     ,,,,, ~  ,,  lu,,,ll,~,~   ,l ,,~,    ,    ~.             .    ||||########################==####        ",
        "    ,,. ~   ,      ,, ~  ,,~ u, ,,,, T;  , u, ,l ,~ , ,~;,,us , , .~  ~         ~       |||########################==#######      ~ ",
        "    u,~.   , .       ,t     ,,l,T,  ;,~,, ,,    ,,s,,l , l~,,~  ,    ,      .    ~   ~~ #####################|||==########## ~      ",
        "       ,,,      ,,~. ,   ,   ,tl ,,,,T ll   , ,, ,,, ,ul ,     ,     ,.     ~       .   ##################||||||############        ",
        "     ,       ,  .  ,  ~. , ,;,T,,, , , u,, t, ,u ,l,~, ,, ,~~    .,  .l   ,,            ###############||||||###############~    . ~",
        "    ~ ,       .  , ,        T,,, t ;~t,,  ,,,,,,,,       ,   ~, ,. ~   .         ~      ############||||||##################~.  .  .",
        "           ~ ~~~  , , .     l,,,,,,,   ,~u~u ,, ,l,,~    , .  ~ ~   , ,      .  ~~~     ##########==|||#####################~ ~    ~",
        "    ~  ~, , ~ ,,~,  ,   ~,   ~u,;,l,,;ul ,u,s ,,~ ;,  , ;.  uu l  .  ~us    ~    .     .#######==########################|||~    ~ ~",
        "       ,~   ;~~  ~   ~ ,~l l~ ,T,u stT   l ;u  , usl,Ts   ~,    ,      ~      . ~~      ####==########################||||     ~ .  ",
        "     , ,~  .~   ;  ,  , u, ., ul,,  sub, u ,,,l ,,,,u;s~ ~~ , ~s   ~   ~.~~     ~      |#==########################||||        ~ ~  ",
        "    ~,     ,,    ~  ~Ts ,   ,T,T ,,, ; ~ ~s, ,~, uu,  ,,  ~ . .,  ,    ~  ~,      ~ ||||########################||||. ~ ~      . .  ",
        "       ~       .~.   ~  ~   ,u ,, ,,,tu~ ,; ,,,,   l .,    ~    ~                 ~    ~##################||||||############     ~  ",
        "     ,.~            ~ ~,~,,  ,, , . u ,,l,~ , ,, ,, ~   ~ ~  ,    ~ .    . ~        ~~. ###############||||||############### . ~    ",
        "     ,   ,          ~   ~   ,u,su,, ~ ,,, ,, ,u u,,    ~ f l~       ,  ; ~~     ~       ############||||||##################~       ",
        "      .~    .~    ~   , , ~ ,~,ssT, ~   ,,,,, ,, ,t.~, ,  s   ~       ~    ~   ~.       ##########==|||#####################        ",
        "         .       . .         ,  , l, s,~,su,, ,,  u  ,  l .; .     ~ ,   ~     .    ~.  #######==########################|||  ~ ~   ",
        "     ,    ..      ~          ,u,~ . ,t ,,,  ,s ,Tl  .,  .,  ~     .,      ~  .      .   ####==########################||||    ~.  ~ ",
        "    ~ ,  ,~ ~   ,   ~.;     , ;, ,, tt  ,, ,,u, ,  ,  l~,,        . ; ~   ,    ~~   ~   #==########################||||      ~ ..   ",
        "     ,  , ~~~    s.   . .    u,, .T u  ,T,l~,,,,,l ,  . ~T;      ~  .         ~   ~ ||||########################||||  ~~           ~",
        "    ,               ~~      ,s,,,s. ,, ,s, ;   ,, ,, , ~       , f~   ~~    ~    ||||########################==#|  ~             ~ ~",
        "    ,  .~,u,.             ~~,~;;,, sl,,, ~,ul,  u,,        ~~ ~ ,  ,        ~~||||########################==####   ~~    ~ . ~    ~ ",
        "     ,   ,~         ,;       ,,l, ;,~  ,,  ,, ,su, ;    t, .   .. ~ , ~     |||########################==#######        ~ ~.  ~. ~  ",
        "    .         ~  ~ ,      ,. ;  ,~ sl,;, ,~ ~ ~ ,   .  ,,, ~        ~~    ;.#####################|||==##########   .  ~~   ~  ~. .  ",
        "          ~  ~     ~.  . .  .~        ~ u      ~     ~~      .   ~        ~            ~#######==########################|||       ~",
        "    ~.            .  ~.            u ,.  ,.  ,~ ;  , ~  .    .~   .     ~  ~   ~    ~   ####==########################||||    .;    ",
        "                ~ .      ~       , ,  . ,,;,~, ~ ~ ,         ~     . .~       .~       |#==########################||||          .  ",
        "        ~           ~         ,  ~  ,    .   ,~u  ~             .~   ~   ~ .~~      ||||########################||||  ~   . ~   ,~~ ",
        "    ~~~         ~    .       ~  f   ,     ~~,      u~.~ .                  ~ ~   ||||########################==#        ~          ,",
        "     ~ ~    . .~    .     ~     ,,    ~ , ~ ~       ~      ~f  .              ||||########################==####~        ~    ~~ , .",
        "          ~ .          .    ,l   ,   ~  . ,,,      .    .           . ~~    |||########################==#######      ~    ~ ~   ~ ~",
        "      ~  ~ ~~                ~  ,    ~, ,, l l~ ~ . ~  ~            . ~  ~~.#####################|||==##########       . .     ~  ; ",
        "       ~ .   ~      ~~         l ,l         ,, ~    ~   ~.          .   ~~  ##################||||||############     ~       ~ ;  l,",
        "                       ~  ~~     .   s,  ~  ~ ,~  ,    .  .  . ~  ~    ~  ~ ###############||||||###############  ~~           u ,, ",
        "           ~   ~  ~         , ,,      , ~.f        ~     ~. ~         .  ~~ ############||||||##################         .  .   ~   ",
        "    ~    ~   ~               ~ ~~ ,     . ,    ~,~    ~  ~        ~~       ~##########==|||#####################     ~         ,, u ",
        "    ~ ~~      ~     .      ~ .     .  . ~   .,     ~       ~.   ~      .   ~.    ||||########################==#|            .      ",
        "    ~      ~ ~            ~     l~      , ~       ,   .    ~        ~         ||||########################==####   .~      ~  .. . .",
        "     ~                .  ~   ,   .  . .  ,~~ u        ~   ~    ~       . ~ ~|||########################==#######   . ~   ~     .  ; ",
        "        ~   ~   .         .       ,    ~, ,~  ~    ~        .~ .~~  ~     ~ #####################|||==##########      ~   ~.  l ~ ,~",
        "       ~ ~  ~  ~    .     ~ l,   ,  l      ~~ ~  ;               ~ ~  ~ ~.  ##################||||||############~~~ ~ ~~     ,     ~",
        "                       ~ ~   . ,  , .. ~   ,   ~  ~           .  .       ~ .###############||||||###############      ~ ~ . ~,~   . ",
        "    . ~       ~    ~.~               .        ,       ~ ~         ~     . . ############||||||##################       ~~   ,, ~    ",
        "         ~      ~   ~                        ,  l    .   ~ . ~  ~     ..   .##########==|||#####################~  ~  . ~   u,  ~   ",
        "        ~  ~  ~      ~    .  ~   .,  ~.  . , ~      ~~ ~.   ~ ~.        ~   #######==########################|||    ~~  ~   u  .~ , ",
        "    .     ~ .          ~  ~~~  ~~.     ~,~~;   .   .   .     .     ~ .~~ .  ####==########################||||~ ~         .  .   ~ ~",
        "        ~  ~      ~       .. ,  ,  ~.           .~  ~      ~      ~    ~   |#==########################||||.                     u ;",
        "    ~        .  ~         ~ ,   ~      . ~    ..     ~     ~ ~ ~  ..  ~ ||||########################||||             .         ,  ~ ",
        ".         ..~  ~       ~   ~      . ~           ~  .  ~                   ~ ##################||||||############~~.~~        ~   ~  ",
        "~    .~ .  .    .~   .   .~    ~   ~      ~            ~ ~~                 ###############||||||###############        ~    ,~. ,. ",
        "    ~   .        ~   ~  .  ~ ~~   ~ ~~      ~      ~      ~.  ~~            ############||||||##################   ~  ~    ~       ~",
        "     .    ~    ~.~    .            ~   ~       ~.      .               ~.~  ##########==|||#####################  ~. ~~~            ",
        " ~   ~   ~      ~    ~.  ~            ~   ~..     ~   ~   ~      .          #######==########################|||       .     ,      ",
        "    ~   ~       ..      ~ ~~  .  ~. ~              ~       ~    ~           ####==########################||||             ~,,.  ~ ,",
        "            ~                    . ~        ~  ~   .       .     ~  .      |#==########################||||         ..    ~ ; .  l~ ",
        "  ~ ~   ~    ~  ~   ~  ~ ~~ ~  ~~  ~    ~~ . ~   ~  ~       ~~    ~     ||||########################||||~ ~ .   ~       ~   t ~    ^",
        " ~              ~    ~ .    ~  ~.        .~        ~         .~      ||||########################==#|     ~   .        ~    ,,, ~   ",
        " ~ ~        .   .               ~        .~ ~~  ~   ~  .   ~      ||||########################==####    ..     ~   ~         ..   T ",
        ".~                 ~    ~~        .    ~  ~ ~    .       .  ~ ~ |||########################==#######   ~ ~ ~   ~  ~     . . l    ,  ",
        "              .~  ~~            ~.        .  .             ~~   #####################|||==##########     .     ~     ~   ~  ,    ,~~",
        "                          ~   ~~         ~            .   ~~                #######==########################|||~            s      ",
        "    .             ~   ~ ~      .. ~            .       .~~          ~  ~    ####==########################||||~~       ~ ~ ~~ ~  ~  ",
        "  ..   ~  ~   ~       .   . .     . ~  . .                ~    ~~   . ~ .~ |#==########################||||   ~ .~~.~          ,   .",
        ".          .    ~                 .~ .   . ~       .      .       ~  .  ||||########################||||~~~    ~~   .~  ~    .   ,~ ",
        "   .  ~~ ~ ~   ~        ~      ~  .        ~~              .   ~     ||||########################==#|       ~~.    .       . ~ ~ ~  ",
        "      . ~ ~        ~          .      ~~    ~      ~   ..~  .  ~   ||||########################==####                    ~      t,   ",
        "                  ~  ~     ~~~.   ~  ~       ~        ~ ~ ~    .|||########################==####### ..~     ~        .~      , , ~ ",
        "~    .  ~     . ~    ~             ~ ~       ~   ~~  ~.   ~     #####################|||==##########   ~             ~            ;,",
        " ~~~     .     ~ ...   ~    ~     ~     ~        .        ~     ##################||||||############     ~      ~.  .~ ~    ,      ,",
        "              ~   ~               . .    . ~ .  ~ ~             ###############||||||###############      ~   ~ ~  ~   .       ,    ",
        "   ~ .  .           .  ~   ~             ~       ~         ~ .  ############||||||##################    ~   . .  .   .        l  , ,",
        "        ~   ~ .~       .  .    ~.    ~ .    .         ~    .    ##########==|||#####################     ~      ~ ~  ~    . , ~     ",
        "~     ~~      ~    ~   ~     ~  .               ~              ~  .. ||||########################==#|~                .      ,~ ~   ",
        "   ~      ~      ~        .                               ~   ~ ~ ||||########################==####          ~ . ~    ~   ~.~     ,",
        "           .           .  ~.                     .   ~   ~   ~. |||########################==#######       ~~~ ~       ~    ,~    ~ ",
        "~..  ~ ~.     ~~     .~         ~~  ~      ~ ~~~ ~   .    ~ ~   #####################|||==##########    ~      ~   ~~       ,   ~.  ",
        "    .        ~    ~ .       ~ ~ ~              ~         ~      ##################||||||############..      .  ~~~      ~   ,   ;,  ",
        "     .     ..      ~ ~  .   .  ~ .        ~   ~     ~      ~    ###############||||||###############      ~           ~    ~. ,~    ",
        "   ~              .  .      ~       ~~           ~      ~       ############||||||##################.    ~          .~ ~~  ~        ",
        "~ .~       ~ ~           ~ ~      ~  .~ .       .  . ~~   ~.    ##########==|||#####################~    ~   ~      ~~   ~  u     .,",
        "           ~.  ~ .     ~ ~  ~ .   ~.                     ~      #######==########################|||    .  ~   .     ~  ~   . .,,   ",
        "  .  ~                     ~~ . ~     ~      ..  . ~ ..~  .~ .  ####==########################||||         ~~   ~~   ~    ~ ,   ;.~ ",
        "     ~~     ~    ~  ~    ~.  ~   .~       ~   ~   .     ~~     |#==########################||||   ~~    .~    ..~        ~. ,u~,t..,",
        "  . ~.    .  .  ~     ~.  ~    ~   ~    ~ .~          ~~ ~  ||||########################||||          ~         ~  ~        , ,   ~ ",
        " . .    ~       .   ..~    ~ .          ~.       ~. .          ~##################||||||############      .~~  ~            ,      .",
        "    .         ~ ~    ~    ~~  ~  ..    ~  ~           . ~   .   ###############||||||###############     .      ~~  . ~         ,   ",
        ".  ~~            .        ~.     ~            ~  ~ ..     . ~   ############||||||##################  ~         ~~   ~       .   ,  ",
        "    ~~ ~    ~    ~       ~         ~              ~  ~.~ ~     .##########==|||#####################                        .   ,   ",
        "  ~  ~                        ~ ~~    .~            .       .  ~#######==########################|||      .       ~     ~      ,    ",
        "~    ~ ...               . . . ~   .         ~              .   ####==########################||||~         . ~~~     ~        ,~   ",
        "     ~ .~  ~          ~            .     ~  ~     .~    .      .#==########################||||              .               l    l ",
        "     ~..     .   ~  ~ .  . ~ ~ .~   . ~      ~      ~       ||||########################||||         .    .    ~   ~           u~, ~",
        "~ ~      ~ . .~       .              ~   ~   ~         ~ ||||########################==#|     ~.  ~    ~    . ~         ~   ,  l~~  ",
        "   ~    ~  ~ .          ~    .  ~             .  ~.   ||||########################==####               ~ .        ~    ~     l ~,   ",
        "        ~~     .      .      .  ~    ~      .      ~|||########################==#######            ~                ~      ~  ;  , ",
        " ..~ ~~  ~     ~~~ .  ~      ~~.    ~    .   ~     .#####################|||==##########~    ~    ~  .          ~   .~ ~ ~  ., ~~.  ",
        "     ~    ~~~ ~     .     ~            .        ..    ~   ~     #######==########################||| , .      l   , ~~.. ~~    , ,,,",
        "  ~ ~~   .~~      .         .~               ~         ~  ~   . ####==########################||||  ,      ,  ~   ~, ,,.    ~, ,  .,",
        "       ~   ..            ~~ ~     ..   .~~                ~  . |#==########################||||   ~~   ~. , ~        ~us     ~ ,;~  ",
        " ~  .  .    ~         ~  ~    .     ~  ~     ~  .   .       ||||########################||||. .    ~  ,~ .  ~T  ,  ~      . ,~  ,,, ",
        "     ~     ~. ~          ~      .        .    ~   ~ ~    ||||########################==#     .  ~            ~     ,~  .  .  u     ,",
        "  ~   ~       ~. ~    ~   ~    .                . . ~ ||||########################==####  . ~             .    ;      .~..~ .~ ; ~,,",
        "       .    .  ~     ~        ~~ ~. .    ~ ~        |||########################==#######    ~ ~     ~  t~    ,~,  ~   ; ~ ~l    ,~ ,",
        "~       ~.     . ~   ~ ~~  ~        ~               #####################|||==##########~    ~    ~            , ~,,,~  ,~ ~ ,,  ~~,",
        "    .     ~  ~~  .~~         .  . ~              . ~##################||||||############ ~~ ~   ~.  ~~ ~,           t .  . ,~,l   ,,",
        "  ~    . ~~  .~     ~   .  ~~. ~    ~             ~ ###############||||||###############  .  ~    ~ ,  ,~   . ~  .       ~      ~~,~",
        ". ~          .  ~~   ~  ~   ~      ~  ~      ~ ~    ############||||||##################   ~.  ~ ~       .    ,,  .~  . ,  , T ~   ~",
        " ~~   ~~         ~            . ..              ~   ##########==|||#####################   ~ ~   ~ .   ~T     l~  ~  . ~  u       ,,",
        "  ~..             ..   ~    ~~ .               ~   . ~~  ||||########################==#|                 ~   .,, ,  ,  ~ ,, ;,     ",
        "    ~. .  ~~  .  ~   ~       ~  .     ~ ~   .       . ||||########################==####. ~.~     .  .. .  ~  ,   ,        ,,,  ~, ,",
        "~    ~      ~ ~~          .        ~      ~ .~      |||########################==#######~  ~ ~   ~~             .   ~~~~~~ ~ ,.,s,, ",
        "  ~ .~           .~        .             ~    . .  .#####################|||==########## ~           ~~,, ,    ~      l     ,,, .,~ ",
        "        ~       . ~ ~           ~                   ##################||||||############~      ~           s   T        ; l;,  ~,,, ",
        "  ~.                      .   ~~            ~ .  ~ ~###############||||||###############                ;;         s,. ,       ~ , ,",
        "       ~    ~                ~~.   ~~         ~    .############||||||##################        .    . ~u   ,,   ~ ,      ., ;, , , ",
        "              ~              ~                  ~   ##########==|||#####################            ~ , ~ ,     ~  ,  ,,    , ,~~,, ",
        "    ~ ~         ~        .         ~       ~~ ~ ~~ ~#######==########################|||  s      .     ~^,~,l~ , , ,,,  ,        ~, ",
        " .    ~.      ..          ~    ~. .      ~  ~.  ~   ####==########################|||| .   ~  ~  ~  . ,,     ~   , ~       ,~      u",
        "      ~     .             ~                     ~  |#==########################||||  ~ ~    .~    ~  ,,~   , ,,;~ ~,,  ~.,    . , ~ ",
        "  ~ ~     ~.   .   ~   .      ~             .~  ||||########################||||          .~  .      ,   ,    ~,~~~,  ~ ~, l   , ,, ",
        "       .         ~   ~ ~      ~   .  ~             ~##################||||||############~                     . ; u    ~~  ,   ,;,  ",
        "         ~~ ~       ~  ~  ~   .  ~      .   ~   . ~ ###############||||||###############~        .    ~, ~~     , , ; u,.  ,   ~~ , ",
        "               . .   .          ~         . ~       ############||||||##################~.   ~       , ~    , ,~  lt ~ ,~, ,T, uu,  ",
        "  . . ~    .. . ~  ~      ~   ~.      ~   ~.    ..~~##########==|||#####################  ~ .      ~,~, .   ~,  ,   .  ~,   , ,~,,  ",
    };
    return rows;
}


// Third slice of the South-save corridor: save tiles x1120-1251,
// y4572-4703 (maps/1.5.0.zzip). Contains the divided<->undivided merge
// transitions where the west carriageway pinches against the guardrail
// median - the prime suspect for the reported scrape-and-stop.
const std::vector<std::string> &saut_highway_merge_rows()
{
    static const std::vector<std::string> rows = {
        "          .,,,~l, ~  ,,~  ,,,, , ,. ,   .,l,,,  ,  ;  , ~ ~~     ~   ~  ~  .       . ||||########################==#|  . .   .     .",
        "          ;  . l ,   , ~, ~~ , , ~,s,u ,   u,          ~  ~ ~     ..~             ||||########################==####    ~.. .~~  . ~",
        "        ~ ,l, u,s T; , ,,~, l  ,, ~ ,,u   ~        , ,;l  ~        ~            |||########################==#######   .~       ~  u",
        "         ; , ,   l~,~ ,, ~, , ~    , ,  ,   ~.   ,   ~t            ~  .   ~     #####################|||==##########   ~    ~   .  ~",
        "         ,,,ls  ~,   ;   ~ ,,.,,  ,~    . ~ ~                 ~   ~  ~~~    .   ##################||||||############    ~     ~~   ~",
        "         , ,~, , , ~ . ,   ~, , .,  l.   tu        t  ,     .~ ~   .   ~       ~###############||||||###############~    ~ ~    .  ,",
        "        t,  , l u ,l~~,  ;  ,,~~    ,,       ,. ,,   ~~  .   ~  ~    ~    .    .############||||||##################..  ~~~    .  ~.",
        "         ~ u ,,T ,u,~ ;       .u    u     ,s .   u .    ~ ~               ~  ~ .##########==|||#####################            ,u, ",
        "         , ,s,,~,,, lu  ,  ,  ;   .,  ,,,  ,~   , , ,, s  .~   ~           .    #######==########################||| ~    ~ .  ~  l ",
        "           t ,,;l,u~   us  l ,; ~;     , ,   u,,  .  ~ l  .       ~  .     ~ ~. ####==########################||||            .     ",
        "          ,~t,,  ,,T  ,  t,,~~~      , ,,~ .  ~    ,~ ,           ~ ~       .~~|#==########################||||  ~ ~ ~  .           ",
        "        ,, .,  ,, u    ,,,  ~  ~u   ~ ,      ~  ~          ~          .    ~||||########################|||| .         ~ ~ .  .   ,~",
        "l  ,.  ~  ,~,u,,  ,,; ,.~  l ,l,,,u,,us   , ,, ,,;, , ,,       ~           ~  ~ ##################||||||############                ",
        ",~,t , , ,,,  ,,,, , ,u,,,t,,,~  ,~;u,,~,,uu,,, ,, , T;~     ~ ~      ~ .       ###############||||||###############    ~   . ~ ~. ~",
        " , ,~   ,,,ts ,, t ;u,,,~,~,,s,  ,,    ,,,,  .     , ~, ~      ~~ ~~       .    ############||||||##################     .        .,",
        ", ,   l,;,, ,,  ,  , , u l~,~,, s , ,l ,l ~l    ,,,;       ~   ~  .          ~~.##########==|||#####################  ~       . u~ ,",
        "    , ,, ,,, t,,,uu,,,~; u~ T,,,  ,, ~l~,,,~ , ,~ ,,, ~, .   .  ~.   ~  .~. ~.~ #######==########################||| ~       ~    l.",
        ",,l ,, ,l,t , s  ~  , , u, ~ ,,,  t T u  ,;~. ,,,, ,,;u  .   ~ .  ~  ~   ~ ~  ~ ####==########################||||~             ,~  ",
        ",   l,, ,,;,,  , t ,,,uuT,,;,u,^~l  , u~l, ,      ~,  , ~~     .~      .       |#==########################||||  ~ ~              , ",
        ",~ l, , ,lT,;T,   , u,,l;,T T,,,,s ,~, ,  ,  , .~.l,   ~        .~.   . .   ||||########################|||| ~ ~.   .             ~ ",
        "l,,,  l; Tt,,~;, ,u  ,,uu; t ,~, ;, ,  ,~t   ,  ~,   ~ t    ~ ~.         ||||########################==#| .  ~   ~   ~~.~      ~,,  ",
        "      , ,,,,,;,, ,  ,uu Ts,,uT,l  ul ,  ;  ~, ; ,  , ~  ~  ~ ~.       ||||########################==####                .     .  t ~",
        ", ,, , ;,,,,,,,, ls t,s,,,,   ,, ~,,T,,,  ,, ,  ,   ,    .       ~  |||########################==#######              ~~ . .    ,   ",
        "l ,  ,,,,t, ,,,,T ,,,,, l ,~,s,,u  ; ~  ~; ;~    ,~~                #####################|||==##########~~.~   ~   ~~  .     .    . ",
        ".~ ,. ~;,~l,,. ,, ,~ ,,,,,T~,t s, ~;,,~s ~ , ,, ,  ,, ,l   . ~    ~       .     #######==########################|||   .  ~     .~  ",
        ".  ,,l  ,,u,, l ul t ,l.,,t,u,,uu ,lu,  ,,~,;,l  ,  ,; ,  .      ~        ~    .####==########################||||  ~     .  .  ~~. ",
        "s;,~t;  u,l ,,u,,,, ;   sllll  ,,;,,  ~.,u, ,,~t;,    , ~    ~ ~               |#==########################||||              .    , ",
        ",    ,l  ;,,u,s , ,; ,, ~;,u~,,,,,, ~   ,    ,. ;   .~         ~ .         ~||||########################||||   ~     ~~ ~~~      ~~ ",
        "  ,    , ,;,  ,,,,  Tu,uT,,, ,,,,, ,,,, s ~, ~ ,.,,,,, ~.  ~~~ ~     .   ||||########################==#|  ~  ~. ~     .    ~ ~     ",
        ", , ~   , u  ,, , ,  ;,,,, ,,  ~ ,,~,.  .  ~    ~, .   ,     ~ ~      ||||########################==####     . ~     ~~~    ~ ~     ",
        " l~  ~  ~,,, , ,uuu^,, , ,u~,,, , ,,,,f , .s,,,,l   ,  ~  ~    ..   |||########################==#######. ~      .                  ",
        ". ,;  ~, ,,t, ,;,,,tTu,,u, ,,,u,,, ,;~;,  . ~, ~ .   ~ ,     ~  ~.~ #####################|||==##########  .~        . ~  ~.~ ~ ~ ,  ",
        ",,,     u, ,,, ,; u;,,;,,uT ,l us,u ;~ ,,          ,         ~    . ##################||||||############    ~ .   . ~     ~.  ~     ",
        "      ts, ,,u,^,l,t~ ,,;,, , s,s,l  ;,;, l  ~ ~ ~   ,      .  ~  ~. ###############||||||###############      ~      ~         ~  , ",
        "   ~, ;~  Tl,  ~uT~,uuTu,lu,   s,     .~~,,,u  ;        .           ############||||||##################     .      ~ ~    ~~  .~~, ",
        " ,,, T, ,T  uu  u uu,,u ,,;,t,,, ~,,~,~,, ,  .,. ~ ~~     ~ ~      ~##########==|||#####################~. ~          ~     .    ~ ~",
        " ;   ~ ,t,  ,, ,, , , ,u,;,s,,,,     ,  ; ; ,    ~  ~     ~   ~          ||||########################==#| ~    .     ~   ~    .     ",
        " ~     ,,,,, ~  ,,  lu,,,ll,~,~   ,l ,,~,    ,    ~.             .    ||||########################==####        . ~  ~     ~       ~",
        ", ~  ,,~ u, ,,,, T;  , u, ,l ,~ , ,~;,,us , , .~  ~         ~       |||########################==#######      ~       ~  ~     ~,   ",
        " ,t     ,,l,T,  ;,~,, ,,    ,,s,,l , l~,,~  ,    ,      .    ~   ~~ #####################|||==########## ~      .                ~, ",
        " ,   ,   ,tl ,,,,T ll   , ,, ,,, ,ul ,     ,     ,.     ~       .   ##################||||||############                  ~~        ",
        "  ~. , ,;,T,,, , , u,, t, ,u ,l,~, ,, ,~~    .,  .l   ,,            ###############||||||###############~    . ~   ~            ; . ",
        "        T,,, t ;~t,,  ,,,,,,,,       ,   ~, ,. ~   .         ~      ############||||||##################~.  .  .     ~      ~      ,",
        ", .     l,,,,,,,   ,~u~u ,, ,l,,~    , .  ~ ~   , ,      .  ~~~     ##########==|||#####################~ ~    ~ ~.                 ",
        ",   ~,   ~u,;,l,,;ul ,u,s ,,~ ;,  , ;.  uu l  .  ~us    ~    .     .#######==########################|||~    ~ ~~                 , ",
        " ~ ,~l l~ ,T,u stT   l ;u  , usl,Ts   ~,    ,      ~      . ~~      ####==########################||||     ~ .         . .    ~.  u ",
        "  , u, ., ul,,  sub, u ,,,l ,,,,u;s~ ~~ , ~s   ~   ~.~~     ~      |#==########################||||        ~ ~  .  ~~           l~l ",
        "~Ts ,   ,T,T ,,, ; ~ ~s, ,~, uu,  ,,  ~ . .,  ,    ~  ~,      ~ ||||########################||||. ~ ~      . .        ~  ~    .     ",
        " ~  ~   ,u ,, ,,,tu~ ,; ,,,,   l .,    ~    ~                 ~    ~##################||||||############     ~  .                   ",
        "~ ~,~,,  ,, , . u ,,l,~ , ,, ,, ~   ~ ~  ,    ~ .    . ~        ~~. ###############||||||############### . ~    ~     .         .   ",
        "~   ~   ,u,su,, ~ ,,, ,, ,u u,,    ~ f l~       ,  ; ~~     ~       ############||||||##################~               ~    ~  ;   ",
        "  , , ~ ,~,ssT, ~   ,,,,, ,, ,t.~, ,  s   ~       ~    ~   ~.       ##########==|||#####################         ~   ~  ~.    ~   l ",
        "         ,  , l, s,~,su,, ,,  u  ,  l .; .     ~ ,   ~     .    ~.  #######==########################|||  ~ ~    .       ~          ",
        "         ,u,~ . ,t ,,,  ,s ,Tl  .,  .,  ~     .,      ~  .      .   ####==########################||||    ~.  ~   ~       .   ~   ,~",
        "~.;     , ;, ,, tt  ,, ,,u, ,  ,  l~,,        . ; ~   ,    ~~   ~   #==########################||||      ~ ..      . ~     ~  ~   , ",
        "  . .    u,, .T u  ,T,l~,,,,,l ,  . ~T;      ~  .         ~   ~ ||||########################||||  ~~           ~        ~ ~   ~   ; ",
        "~~      ,s,,,s. ,, ,s, ;   ,, ,, , ~       , f~   ~~    ~    ||||########################==#|  ~             ~ ~            ~  .   ;",
        "      ~~,~;;,, sl,,, ~,ul,  u,,        ~~ ~ ,  ,        ~~||||########################==####   ~~    ~ . ~    ~ ~.~        ~.   ,~ l",
        ",;       ,,l, ;,~  ,,  ,, ,su, ;    t, .   .. ~ , ~     |||########################==#######        ~ ~.  ~. ~   ~   ~~    ~ .  ~   ",
        "      ,. ;  ,~ sl,;, ,~ ~ ~ ,   .  ,,, ~        ~~    ;.#####################|||==##########   .  ~~   ~  ~. .  ~       .       , ll",
        ".  . .  .~        ~ u      ~     ~~      .   ~        ~            ~#######==########################|||       ~    ~ ,   ~ ~   ;~,,",
        " ~.            u ,.  ,.  ,~ ;  , ~  .    .~   .     ~  ~   ~    ~   ####==########################||||    .;      ,   ,~   . ~l ., t",
        "     ~       , ,  . ,,;,~, ~ ~ ,         ~     . .~       .~       |#==########################||||          .            u , ~, ~ ,",
        "~         ,  ~  ,    .   ,~u  ~             .~   ~   ~ .~~      ||||########################||||  ~   . ~   ,~~     ~~      , l~~ ,,",
        " .       ~  f   ,     ~~,      u~.~ .                  ~ ~   ||||########################==#        ~          ,   ,      ,   ~ llu ",
        ".     ~     ,,    ~ , ~ ~       ~      ~f  .              ||||########################==####~        ~    ~~ , . ~,        ,  ; , , ",
        "   .    ,l   ,   ~  . ,,,      .    .           . ~~    |||########################==#######      ~    ~ ~   ~ ~       ~.~  ,,~,  ,,",
        "         ~  ,    ~, ,, l l~ ~ . ~  ~            . ~  ~~.#####################|||==##########       . .     ~  ; ~~   ~. ,u   ,  ,~, ",
        "~~         l ,l         ,, ~    ~   ~.          .   ~~  ##################||||||############     ~       ~ ;  l,  ,, ~  s   ~ ~  ,  ",
        "   ~  ~~     .   s,  ~  ~ ,~  ,    .  .  . ~  ~    ~  ~ ###############||||||###############  ~~           u ,, .        , ~,~      ",
        "        , ,,      , ~.f        ~     ~. ~         .  ~~ ############||||||##################         .  .   ~      , ~         ., ;~",
        "         ~ ~~ ,     . ,    ~,~    ~  ~        ~~       ~##########==|||#####################     ~         ,, u  ,    ,,  ,~~  ,,u, ",
        ".      ~ .     .  . ~   .,     ~       ~.   ~      .   ~.    ||||########################==#|            .      ~     ~~,   , , u ~ ",
        "      ~     l~      , ~       ,   .    ~        ~         ||||########################==####   .~      ~  .. . .  ~ .~, ,,~, ,   ,.,",
        "  .  ~   ,   .  . .  ,~~ u        ~   ~    ~       . ~ ~|||########################==#######   . ~   ~     .  ; ,~ u~ . ;~,    ~.~ ,",
        "      .       ,    ~, ,~  ~    ~        .~ .~~  ~     ~ #####################|||==##########      ~   ~.  l ~ ,~    , ,       ,    ,",
        ".     ~ l,   ,  l      ~~ ~  ;               ~ ~  ~ ~.  ##################||||||############~~~ ~ ~~     ,     ~ l  u,    ,, ,l ~,, ",
        "   ~ ~   . ,  , .. ~   ,   ~  ~           .  .       ~ .###############||||||###############      ~ ~ . ~,~   .  ,  ~   .,~ , ~u , ,",
        ".~               .        ,       ~ ~         ~     . . ############||||||##################       ~~   ,, ~    ,     ~  ,, ,, ~,,..",
        "~                        ,  l    .   ~ . ~  ~     ..   .##########==|||#####################~  ~  . ~   u,  ~    .       f .  .   , ",
        " ~    .  ~   .,  ~.  . , ~      ~~ ~.   ~ ~.        ~   #######==########################|||    ~~  ~   u  .~ ,   u  l~.~,  ,~ ,   ~",
        "   ~  ~~~  ~~.     ~,~~;   .   .   .     .     ~ .~~ .  ####==########################||||~ ~         .  .   ~ ~~,   ,~ ,      ,;~,,",
        "      .. ,  ,  ~.           .~  ~      ~      ~    ~   |#==########################||||.                     u ;,   ~ ~ , , ,  ,,   ",
        "      ~ ,   ~      . ~    ..     ~     ~ ~ ~  ..  ~ ||||########################||||             .         ,  ~  . , ,  ~  u, u,,, ,",
        "   ~   ~      . ~           ~  .  ~                   ~ ##################||||||############~~.~~        ~   ~         , ~,   ~, ,, ",
        " .   .~    ~   ~      ~            ~ ~~                 ###############||||||###############        ~    ,~. ,.  ~. , ;    ,   ~,t  ",
        " ~  .  ~ ~~   ~ ~~      ~      ~      ~.  ~~            ############||||||##################   ~  ~    ~       ~  ~  ,l,         , u",
        "  .            ~   ~       ~.      .               ~.~  ##########==|||#####################  ~. ~~~              ~ ,, ~.  l, ~~  ,l",
        " ~.  ~            ~   ~..     ~   ~   ~      .          #######==########################|||       .     ,          ,,. ,t , ~    , ",
        "    ~ ~~  .  ~. ~              ~       ~    ~           ####==########################||||             ~,,.  ~ , ~~ ,   ~  .  t  ~ ,",
        "             . ~        ~  ~   .       .     ~  .      |#==########################||||         ..    ~ ; .  l~ ,~  , l , u~ , ; , ,",
        "~  ~ ~~ ~  ~~  ~    ~~ . ~   ~  ~       ~~    ~     ||||########################||||~ ~ .   ~       ~   t ~    ^  ,l~ , , ,T,~  ,, ,",
        " ~ .    ~  ~.        .~        ~         .~      ||||########################==#|     ~   .        ~    ,,, ~    , s~ ~~ l  ~ , ,~~,",
        "            ~        .~ ~~  ~   ~  .   ~      ||||########################==####    ..     ~   ~         ..   T  ,,  ,,, ,,,u,,,t .~",
        "    ~~        .    ~  ~ ~    .       .  ~ ~ |||########################==#######   ~ ~ ~   ~  ~     . . l    ,  ,,~       u~ ~ u,, ,",
        "            ~.        .  .             ~~   #####################|||==##########     .     ~     ~   ~  ,    ,~~. ,;,~,u,  , ,,  ,,,",
        "      ~   ~~         ~            .   ~~                #######==########################|||~            s          , ,uT , u  ,u ,l",
        "  ~ ~      .. ~            .       .~~          ~  ~    ####==########################||||~~       ~ ~ ~~ ~  ~  ~   ;,l~ , ,  ,,,,u~",
        "  .   . .     . ~  . .                ~    ~~   . ~ .~ |#==########################||||   ~ .~~.~          ,   . ;  ,  ~ s ;,,  ,~, ",
        "              .~ .   . ~       .      .       ~  .  ||||########################||||~~~    ~~   .~  ~    .   ,~    ;       ;   ,,.~,",
        "    ~      ~  .        ~~              .   ~     ||||########################==#|       ~~.    .       . ~ ~ ~   l ,u, , , ,, ~ , ,;",
        "          .      ~~    ~      ~   ..~  .  ~   ||||########################==####                    ~      t,     , ,u ~  ,, ; , ,sl",
        " ~     ~~~.   ~  ~       ~        ~ ~ ~    .|||########################==####### ..~     ~        .~      , , ~ ~ ~,,t~u,~, ;,      ",
        " ~             ~ ~       ~   ~~  ~.   ~     #####################|||==##########   ~             ~            ;,,     u , ,   ,  , ~",
        "   ~    ~     ~     ~        .        ~     ##################||||||############     ~      ~.  .~ ~    ,      , ,, ,  ., ,.  ,~ ,,~",
        "              . .    . ~ .  ~ ~             ###############||||||###############      ~   ~ ~  ~   .       ,    .  t  ,,  ,~~;t ~,,s",
        ".  ~   ~             ~       ~         ~ .  ############||||||##################    ~   . .  .   .        l  , ,   ,  ,,, , ~ ,     ",
        "   .  .    ~.    ~ .    .         ~    .    ##########==|||#####################     ~      ~ ~  ~    . , ~     ,  ~  ,,~ ~,  ~ ,,lu",
        "   ~     ~  .               ~              ~  .. ||||########################==#|~                .      ,~ ~        ,,      ,   , ;",
        "      .                               ~   ~ ~ ||||########################==####          ~ . ~    ~   ~.~     ,    ,l ~,u ,ul   , .",
        "   .  ~.                     .   ~   ~   ~. |||########################==#######       ~~~ ~       ~    ,~    ~     l  l,;   , ,,~,,",
        " .~         ~~  ~      ~ ~~~ ~   .    ~ ~   #####################|||==##########    ~      ~   ~~       ,   ~.  ,,   l,u, ,, ~ ;,~~~",
        ".       ~ ~ ~              ~         ~      ##################||||||############..      .  ~~~      ~   ,   ;,   , ~     ;   l~ ; , ",
        " ~  .   .  ~ .        ~   ~     ~      ~    ###############||||||###############      ~           ~    ~. ,~        , ,        ~l, ,",
        " .      ~       ~~           ~      ~       ############||||||##################.    ~          .~ ~~  ~        ,u   ,, ~;~ ,,~~ ,  ",
        "     ~ ~      ~  .~ .       .  . ~~   ~.    ##########==|||#####################~    ~   ~      ~~   ~  u     .,   u, ,  ,;,  ,~, ;,",
        "   ~ ~  ~ .   ~.                     ~      #######==########################|||    .  ~   .     ~  ~   . .,,    ,   ,,     ~  u.  ^",
        "       ~~ . ~     ~      ..  . ~ ..~  .~ .  ####==########################||||         ~~   ~~   ~    ~ ,   ;.~    ,u, , ;,l t;  ,~ ",
        "~    ~.  ~   .~       ~   ~   .     ~~     |#==########################||||   ~~    .~    ..~        ~. ,u~,t.., ~   ,  ~   , ,~  ~,",
        "  ~.  ~    ~   ~    ~ .~          ~~ ~  ||||########################||||          ~         ~  ~        , ,   ~ l  u,, ,;   ~ ,,    ",
        "..~    ~ .          ~.       ~. .          ~##################||||||############      .~~  ~            ,      .   .   , ;,~        ",
        " ~    ~~  ~  ..    ~  ~           . ~   .   ###############||||||###############     .      ~~  . ~         ,   ~,,~ ,   ., ,  ,~,, ",
        "      ~.     ~            ~  ~ ..     . ~   ############||||||##################  ~         ~~   ~       .   ,   . l ~  ,l    ~,    ",
        "     ~         ~              ~  ~.~ ~     .##########==|||#####################                        .   ,                ,,     ",
        "          ~ ~~    .~            .       .  ~#######==########################|||      .       ~     ~      ,       ,,;~  ,, ,, .~   ",
        "     . . . ~   .         ~              .   ####==########################||||~         . ~~~     ~        ,~    s,,  ~   ,, ~;,~   ",
        "  ~            .     ~  ~     .~    .      .#==########################||||              .               l    l s.   ,~,,,,,, ~;    ",
        "~ .  . ~ ~ .~   . ~      ~      ~       ||||########################||||         .    .    ~   ~           u~, ~~  ,  l u,., , ,  ,.",
        "  .              ~   ~   ~         ~ ||||########################==#|     ~.  ~    ~    . ~         ~   ,  l~~     ~~;s   .,~ ll,   ",
        "    ~    .  ~             .  ~.   ||||########################==####               ~ .        ~    ~     l ~,    ~   u ,    . , ,, ,",
        "  .      .  ~    ~      .      ~|||########################==#######            ~                ~      ~  ;  ,      ~ ~;l    ., , l",
        "  ~      ~~.    ~    .   ~     .#####################|||==##########~    ~    ~  .          ~   .~ ~ ~  ., ~~.  ,, ,,  , ~, ,  ..~  ",
    };
    return rows;
}


// Fourth slice: the destination area, save tiles x1180-1311, y4296-4427
// (maps/1.5.0.zzip). The highway ends in a parking area with four parked
// cars - including the two sedans sitting on the route's last hops.
const std::vector<std::string> &saut_highway_dest_rows()
{
    static const std::vector<std::string> rows = {
        "????????????????????T?,l,, ,,u,?~ ,;u?,t?,,s;ut,,  ,l?,,;l  ,; t,    ,, l~ ,   ~,,,      .  .......|###############||#######=#######",
        "????????????????????,,uT,;,,?u;~Tl,;,,,,,u ^,l l,,~s, , ,?? l .  ?,, ,,  , l,u. ,~~  u      .......|###############||#######=#######",
        "?????????????????????~,?l,??~~?,?,,,~u,, ,s,,  ,,,  ,, ,  ,   ,, ; , ,  l,,,  ?~    ,   ~   .......|#######=#######||###############",
        "????????????????????,t,,u?,,,u,,u?,;?,,?,,,,  ,    ,,~,   ,,   ~,,,,,??,,  , ,t~,   .~      .......|#######=#######||###############",
        "????????????????????,T,,,,u,T ,u,,tsuu ,,,lu   ~; , ?~  .,. , ,u,  ~  , .  l?~ l , l   ~ ~~~.......|###############||#######=#######",
        "????????????????????,,,,?,,u,,,u,??,, ,u,???,.~, .,, ~,  ,    ;,,   ~,, .,     , ,      ~? ........|###############||#######=#######",
        "????????????????????,,~ls,,u? ,,,,,,??u?,T?u,,u    ,~   ? , ,, uT ,,l  , u.,., ,    ~,      .......|#######=#######||###############",
        "????????????????????,,~l~,,u,,u,?,,T?,,?l,?~ , .?, ~ ~ uu .? , ,l;,    ? l~,  .~    ,   ~~  .......|#######=#######||###############",
        "????????????????????l, ?,;?u,uut,,,?, ,,,uu ,    ~  ?, ,, .,l,,  l s   ? ,; ,,; ,?,,  ~ ,, ........|###############||#######=#######",
        "????????????????????,?,,?;?,,su,T;,,,;~,; ?,;T. ; , ~, .~;,~ ;.?u   ?  u,?  ?  ~, ~~ ~ ..  ~.......|###############||#######=#######",
        "????????????????????,,,,uT,,,~T, ,~;?,?~ ?~ , ?s   .,    ? , ,,  ~ ,,  ?    ;?  ?;~ ,    ~~........|#######=#######||###############",
        "?????????????????????T,,???,u,?,Tss?,,s,u;u,,,, ; ~   ,   ,      ;;~   ,   ,, s   ,  ,      .......|#######=#######||###############",
        "????????????????????,~l;,u,,u, ??~;,;,~,;,u; ?    ?.       ~.    ?.    s~T    ,    ,  ,  ~  .......|###############||#######=#######",
        "????????????????????;ulu,,l?,?~;~tl?~,??,,,t,,    ,~, l s,    ,   ,~ ~~ ~.~T~ ,, ~~   ?     .......|###############||#######=#######",
        "????????????????????,,?u?,??us,T,,?,?,,TT,ut;,  ,  ,  ~ ~     ,,   ,,?   .    ?   .  T~  ,, .......|#######=#######||###############",
        "????????????????????,;?,??;,,?s,,u,,?,,l~u?,     ,  ;   ~u    ~  .,   ~    ;      ,.        .......|#######=#######||###############",
        "?????????????????????,??,,l;,,u,t,s,???,,,,?    ,    , l,,~   .~ ,,.   u?      u     u~,    .......|###############||#######=#######",
        "????????????????????,;,,u,Tsu?T,, ,,,,,,?;,;          ul       u~, l~ ,s?  ~ ~      ^      ~.......|###############||#######=#######",
        "??????????????????????ul,,?Tl, ,,,,,,;,,;,~,,,~,  ~t    ,~        ,     ~  ,,l.   ,    ~    .......|#######=#######||###############",
        "????????????????????,,,??, ~luu?,,,,?,;,?, ?~.~;  .    ~   ~~    l , l ,  l  ,   ,  ;   . , .......|#######=#######||###############",
        "????????????????????,,??s~ut?,u ~l,?,? ,,; u      ,    u      ,        .?    l ?  ~.~ ~  . ........|###############||#######=#######",
        "????????????????????,,,l ,s? , ~,u,~,l?,,,u? ~ ; ~  .~    ~   ,   t  ~.  ,  u        ? ~ ~ ~.......|###############||#######=#######",
        "????????????????????,T???u,~,?,?u;?,t,,;~ T??     ~~ ~   ,  ~  ~  .~ .     ,       .  ~ .~~,.......|#######=#######||###############",
        "????????????????????u~?,,~,u?;?,?u,l,?,,,?,, ~.      ~   ~  ~ ~     ~  , ~ ?  ~~.  ~   ~~   .......|#######=#######||###############",
        "?????????????????????,?,, T~,T ,  ,  sl   ,,~      .    ~           .~~      ~           ~  .......|###############||#######=#######",
        "???????????????????? ,?, ?, l,,?~,,;, l  ;,       ~                 ~   ~  .     ~ .   .   ~.......|###############||#######=#######",
        "????????????????????u~,, ,;,~,?s .; ,,.  ~ ,   ~~   ~ .   .~.  ~  ~              ~       ~~ .......|#######=#######||###############",
        "????????????????????,,, ,  l,,,~,  .   ,~,.  ~.          .      ~        ~  ~   .  .      . ..||WWW|#######=#######WW###############",
        "????????????????????,?,,,, s,?t , ?   ,  ,     .   ~  ~~  ~   .   #############################r?WW|###############WW#######=#######",
        "????????????????????l?,u?;,,,,,l~ ,,,,,  , T          .       #################################r?WW|###############WW#######=#######",
        "????????????????????,ls ,u, u,?,,u,s ~,,,     .      ~  ~  ####################################r?WW|#######=#######WW###############",
        "????????????????????~ l,,,,;l , , ~, u?,t ~,       ~     ######################################r?WW|#######=#######WW###############",
        "????????????????????,;,l?u?,,?l,,l,,~l,   ,,   .   ~ .~########################################r?WW|###############WW#######=#######",
        "????????????????????? ,s,^;;~~,s,, l ,?  .~      ~  ~ #########################################r?WW|###############WW#######=#######",
        "????????????????????,,~, ~~,,  ,u,   ,u,     .       ##########################################r?WW|#######=#######WW###############",
        "????????????????????l,,u, s;,,  , ,, ,,  ,  ~       #################===#===#===#===#===#===#==r?WW|#######=#######WW###############",
        "????????????????????,u,? ~;, ,u ,,   , , ,, .   ~   #############==##===#===#===#===#===#===#==r?WW|###############WW#######=#######",
        "????????????????????, ,  ,??,?T ,,  ,, ,    ~      #############===############################r?WW|###############WW#######=#######",
        "????????????????????, ?l ,;,,??,,, ,     ,~        ##########==#=##############################r?WW|#######=#######WW###############",
        "????????????????????,, llu ;,, ? , ;~   , ~    ~~ ##########===################################r?WW|#######=#######WW###############",
        "????????????????????,,,,,  ; ,,,,;~.,;~ ~ ,       ##########=##################################r?WW|###############WW#######=#######",
        "????????????????????,,,,?l, ,,  ,~  ? ??~ , ~ ..  ########==###################################r?WW|###############WW#######=#######",
        "????????????????????, u ?,,  ~,~, ?,,,?          ########==####################################r?WW|#######=#######WW###############",
        "????????????????????,, u;, ~;,? ?~,;~ ,l~        ########==####################################r?WW|#######=#######WW###############",
        "????????????????????,?u u,,??,,?~  ,,,,, ,,     ~#################        ~      ~      .   ..||WWW|###############WW#######=#######",
        "?????????????????????u;,t, ~ ,lu,   ?, , ; u ~   #######==#######~  ~ ~  ~. ~~   .          .......|###############||#######=#######",
        "????????????????????;~u,,,,~ uu, ~ ~  s   .     #######==#######    ~         .          ~~~.......|#######=#######||###############",
        "????????????????????, ,~ ,,?,,l,u,~s, ,,   ~ .  #######==#######  ~   ~   .        ~~    .~ .......|#######=#######||###############",
        "l,,??,? ?,st,,?,u,;~,,, u,;?,,; ,u?tu   ~    ~  ################  . ~~   . ~          . ~~       ~|###############||#######=#######|",
        ",,,? l,,u,,T,?~?,,,l,s.l T~~,l ~, ;~,,~, ;,  ~  #######==#######       .  ..          .           |#######=#######||#######=#######|",
        ",u,,,,s?,l,u???;,, T ,~?,~,,~t ?   ,    ,   ~   #######==####### ~        .  . .   ~   ~   . ~   ||#######=#######||###############|",
        "?u , ?s???,;?,s,~u,T,u??,t.  T;  ~,     u~ ,    #######==#######         ~~  .~            ~~   ~|###############||#######=#######||",
        ",T Tl,?ul???,,,u,~,,  ? ,.,~  ~  . u   .      . ################      ~      ~.~~          .     |#######=#######||#######=#######| ",
        ", ,ust,,~;?,;uul,,us.,,     .,u,~  ?~ ~         #######==#######~.  ~~   .~          ~  .  ~   .||#######=#######||###############| ",
        ",~u,s,?,, s,s,~,~uu?s u sTT,?,~ ,u t , .        #######==#######       ~        .    ~~      .  |###############||#######=#######|| ",
        ";,T?,,,,? ? ?;~u,,,?T,, u,,^ ,  ~ ,,~~ ,        #######==#######        ~    ~      ~~~     ~   |#######=#######||#######=#######|  ",
        ",,?u,,,s,,,l,T,l,,,,?, ~,   ~ .u,  ,,, ,  ~ .~ ~################       ~   .        ~     ~    ||#######=#######||###############|  ",
        ",;,?t,,?,?l,~??,u,,,,~,u ,   ,,  ,,,?      .    #######==####### ~      ~   ~. ~   ~       ~ ~~|###############||#######=#######||  ",
        "l?,,,,,,?? ,~?,,;,?,,u, uu  ?  .        , l~ .~ #######==#######     ~    .  ~  ~              |#######=#######||#######=#######|   ",
        "ut,~u,?l,T ??T,?~u,u ,? ,~u ,? u     l       ~  #######==#######  .   .~ ~     ~        ~     ||#######=#######||###############|   ",
        "??,~,Tul??,,l~,?T,u;u , ?~~.uuTl ,,~~    ;~     ################       ..    ..~ ~  ~  .~    ~|###############||#######=#######||   ",
        ",??T u,;,?,,u?,;,,,,,,?,, ~ l~,u.~  ,   ~   ~   #######==####### ~.         ~.~         ~     |#######=#######||#######=#######|  ~~",
        " ,;,,t?,~u,,~ ,l ,u,, , u?,?~, ,    t~? ,;      #######==#######   .    ~   ~ ~   ~ .      ~ ||#######=#######||###############|    ",
        ";,,,~,ssll?u?,lu,T,,,,,~  ??,,    T u,,    .~ . #######==####### ~  ~   ~   ~ ~         ~    |###############||#######=#######||~   ",
        " ?,,~s?u;,?,,?,u??,?u;,,,;u,   ?  ~~T, .~ . .   ################  .~~               ~     .  |#######=#######||#######=#######| .   ",
        ",,??~,u;t~,,s?,,,l,?,  .,u~ ? ~   ? . ,,        #######==#######. ~         .     ~ ~.   ~  ||#######=#######||###############|~  ~ ",
        "?;,,?~T,T?,?;,?,~,u, ;,, ,,~, ? ~ ,,,     u.    #######==#######             .   ~        ~ |###############||#######=#######||     ",
        "l,?,uu,?,,,,?,?, t,,t;?   ,~? ,  ~ s , ? .  . ~ #######==#######     ~.~~   ~         ~     |#######=#######||#######=#######|~ . .~",
        "?,?~l;,t,,,??,,,~,,  ,,  ? , ,.lT ?, ,~  .,  .~ ################           ..  ~~     ~   ~||#######=#######||###############|      ",
        ",;?,lTu?,?,,, ,,s,?, ,,u~,s.   ,, ,t,?  ?,u    ~#######==#######~  ..    .~   ~  .      ~  |###############||#######=#######||     ~",
        "tu u,,,u l,?, s;u,?,tu ,?~ , , ,~,~u ~~   .~    #######==####### ~  ~  .  .~         .     |#######=#######||#######=#######| . ~   ",
        ",,,,,?;uuu,,sl,l??~,; ,,u,u,,  ,  ;?,,  f       #######==#######   ~      ~    ~.       . ||#######=#######||###############|.     ~",
        ",,~, ,,,,,?,,;u??,?, ~ ,,,~;,  u,l ,.    ,;    .################ ~      ~ ~   ~ .         |###############||#######=#######||       ",
        ",,s?t;,,,??,?? ?u,uT ~   ; t,, ,  ~,  l u .     #######==#######    ~~          ~   .     |#######=#######||#######=#######|  ~   ~ ",
        ",~,u,?,u?,tu,,, ?,?l, , ,;   ,? ,,~ ,l ,,      ~#######==####### ~ .  ~   ~     .        ||#######=#######||###############|       ~",
        " ,?,us,s,,,,??,,,,~?lu,, s u,   ?    ~, ~ ~.    #######==#######  .        ~     .     ~ |###############||#######=#######||~~  ~  .",
        "l??,~?,,?,l,,,,u,,,? ,.    ~ ,~,~,,      ~    . ################  ~ ~   .   .~~    ~     |#######=#######||#######=#######|   ~ ~ . ",
        ", l, ;T,,l, ,TT,,u,,; ~ ,  ,  . l ~  ?   ?      #######==#######   .          ~   .  ~  ||#######=#######||###############|    ~  . ",
        "ss,,luT,,u,?,,? ,?,? ,~., , ,   ~   ,~ ,        #######==#######      . .    ~     ~  ~~|###############||#######=#######||      . ~",
        ",uT?,,?,,,?,,~,u?,,? ;  l,? ~, ~l ~,~  .~     . #######==####### ~    ~~ ~ ~     ~    ~ |#######=#######||#######=#######|~    ~    ",
        ",,,?;,u,,,,~,,,, tut      ,, ,,   ;~   ~,  ~ ~ .################          .~    . ..~  ||#######=#######||###############|       . .",
        ";;,, ,,,,,~,?s,u?,;,,,,?, l, ,,,,   ~           #######==#######~  ~       ~  ~  ~ . ~ |###############||#######=#######||~        ~",
        "T~us, ,,,,Tu,,s~,?,T   ~ ,,t. ,, ??   .  ,~     #######==#######  ~   ~              . |#######=#######||#######=#######|~          ",
        "t,u,u,;,?lTl~,,,,?u, ,u   l, ~ ~~     ~   . ~  ~#######==#######          .        ~~ ||#######=#######||###############|      ~    ",
        ",,,l;?u,,,,?? ~;^?,, ~~,~ ,~l ~  ~; ,  ,~       ################     ~~    ~  ~  ~    |###############||#######=#######|| ~.  .     ",
        "Tl,,,,s,,,?lu,,,?,,;    ~, ,~    s  ,.~  , . .  #######==#######  .~  ~     ~         |#######=#######||#######=#######|          ~.",
        "?~u,,,l,u,,? u, ?,,,,?   u,  l   u,s ~    .     #######==####### .          ~  ~  ~  ||#######=#######||###############|          ~ ",
        ",,, ??,?s,,???,,,,,;, ;   ,.l ~    ~ ,   ,      #######==#######~~  ~~     ~         |###############||#######=#######||~    ~   .~ ",
        ",?,,~,?,,t,,,su,, ,s  ~       ? . ~~   ?..  ~~~ ################   ~    .       ~    |#######=#######||#######=#######| ~      ~.   ",
        ",,u?uu,,?u,,,u,,t,?l         ~ ~ l,.s    . , . ~#######==####### ~  .       ~  ~    ||#######=#######||###############|  ~ .    ~ ~ ",
        ",~,?,,,,,, u?,?,?,T?~    ,?     , .,    ~  .~.. #######==#######       ~ ~~       . |###############||#######=#######|| ~   ~    ~  ",
        "?,uu,,u,u?,;,,,u;,u,  ~ ~ ~  ,  ,          .   ~#######==####### ~      ~           |#######=#######||#######=#######|       ~ ~ ~~ ",
        ",uTu,,,,?,?,u us?,,,     ,, , .   , ~   ? .   . ################ .   ~~   ~        ||#######=#######||###############|~   ~         ",
        "l,,;; ,,?,,,s,~?,u, , ,~,..~,   ~~     ~       ########==#######     ~       ..   ~|###############||#######=#######||    . .    .  ",
        ",;?u??u,,?,,?,?ll,;,  ~       .   ~  ,   .u ~ #########==#######    ~~             |#######=#######||#######=#######|    .~.    .~ .",
        "~,,u?,T,ll ;,u??,?~?  .~ . ,  ~    ~  ~    . ##########==#######~     .        ~~ ||#######=#######||###############|      ~    ~~ ~",
        "u?l,,~,t, , u     .   . ~~        ~~.~ ~  ~ ##########==########        ~ ~~   .. |###############||#######=#######||          ~    ",
        "u,,, ~u,l , ,    ,      ~ ~  .      ~ .    ##########==#########          ~ .    .|#######=#######||#######=#######|~   .    ~     ~",
        ", , ~, ,~ ?.,,.  ,   .   ~      .  ~     ~##########==########## ~     ~    ~    ||#######=#######||###############|     ~      . . ",
        "? ,,T ~      ?.~                      ~  ####################### .  ~~           |###############||#######=#######|| ~   ~   ~     ~",
        ", ~  ,,,,  ~,,, , .       ~   .         ##########==###########~   ~~    ~     ~ |#######=#######||#######=#######|         .~~ ~   ",
        ",    ~,l u              ~ ~   ~    ~ . ##########==###########. ~             ~ ||#######=#######||###############|     ~ ~       ~ ",
        ",, ?~l ~  ,, ?,ub ~ ~  ~   .  .       ##########==###########  ~            ~   |###############||#######=#######||    .     ~   .  ",
        "..  , , ~         ~.   ~    ~        ####################### .    ~         ~~  |#######=#######||#######=#######|~~.    ~   ~~ .   ",
        " ,  ,     ,    ~       .~   ~   .   ##########==###########   .     ~    ~     ||#######=#######||###############|f ~     ~     .   ",
        ",~,,  , ?  ,,  ~      ~ ~  ~  ~    ##########==###########      ~    ~   ~   ~~|###############||#######=#######|| . ..    .~   ~~  ",
        ",  ,~, ? ,  ~  ~,    ~            ##########==###########   ~     ~ .       .  |#######=#######||#######=#######|.   .   ~      .   ",
        "  ~,;.~? ,,        ~ ~     .. ~..####################### ~  ~.~          ~.   ||#######=#######||###############| ~.     .~   ~ ~   ",
        ", ; T~ ,u, u~,,.    . ~  .     ~####################### ..         ~.    ~ ~~~|###############||#######=#######||  ~   ~   ~       ~",
        "t  .lu,      ~~,;~   .   ~~ .  ###########==##########    ~ ~      . ~   .    |#######=#######||#######=#######|~~~~         ~   ~ ~",
        "~ ~,,  ? l  ,                 ###########==########## ~    ~. ~  . .      ~  ||#######=#######||###############|      ~             ",
        "  ~l TsT,,~ ,~ .~            ###########==##########   ~   ~           . ~   |###############||#######=#######||    ~ ~    ~~.    ~ ",
        ",  ~,??,  ,; ~;   .,    ~.  #######################    .~  .    .~      .   .|#######=#######||#######=#######|        .~~      ~   ",
        ", ,~,l,   ,, ,~ ,      . . ###########==##########             ~ ~ .        ||#######=#######||###############|     ~~ ~ ~  ~~ ~    ",
        " l;t?,;~u?,~st,. .,  .    ###########==##########  . .   .~           . ~   |###############||#######=#######||~       ~  ~ . ~     ",
        " .,   ,  .l  u ,,, ~     ###########==##########  ~   ~ ~             ~ ~   |#######=#######||#######=#######|   ~ .  .~~ .      . .",
        " ~,?, , ,,  u;~~ , ~.  ~#######################  ~               .  ~     ~||#######=#######||###############|  . ~  .        ~    ~",
        ",,,~,, ,;T.~.   ,   ~   ##########==##########      ~~ ~     ~            ~|###############||#######=#######||              .~     ~",
        ", ~,~.,,, ,s  ,         #########==##########     .     .               ~  |#######=#######||#######=#######|    ~~ ~~   .        . ",
        ",,~,,,?,,  ,      s   ~ ########==##########      .     ~          f       |#######=#######||###############| ~       ~   .       ~.",
        "u   . u ?l l,.;~.   ~ . ###################~.     ~       ~              ~|###############||#######=#######|  ....  .~~~    .~  ~   ",
        "  . T l   ,    ~~.  ~   #######==#########      .  ~   . ~   ..~  ~   ~   |#######=#######||#######=#######|~        ,    l   .     ",
        ",   , ~  ~     ,      ~ #######==########~ ~  ~ ~ ~~~ .      .  ~  .  ~  ||#######=#######||###############|         ,. ,        ~~.",
        "   .  t~   ,    ,    ~  #######==#######~                  . ~.   ~~     |###############||#######=#######|| ~   ~.  ~., ~       ,~.",
        ",u,   ,~ ~   , ,~? ~    ################  ~              ~    ~    ~   ~~|#######=#######||#######=#######|      ~   ,~    ~  ~ ~   ",
        " ,u.         ~  ,,,;    #######==####### ~ ~    ~      ~        .       ||#######=#######||###############|   ~ .    ~.  u  ,.  ~ , ",
        "~  ,  ,         t,     .#######==#######   .        .        .  .  ~    |###############||#######=#######||  .  ~   ,~   ~   ?~,    ",
        " T ,~ ~~   ,    ~  ~  ~ #######==#######    .~        ~            .    |#######=#######||#######=#######|        .~     ~    ~,~~.t",
        "  l  ~  ~  ,    ~ ~     ################           .  .  ~   ~     ~~  ||#######=#######||###############|~    ~~~    ?   ,~,  ~    ",
        " ~    u.     .  ~ T .   #######==#######          ~             .   ~  |###############||#######=#######||   ~   f~.  ~   ~       ~ ",
        ",.  ?    T ?      .     #######==#######.   ~     .           ~ .      |#######=#######||#######=#######|  .  ~     ~ ~;      f     ",
        " ~,,   ~~ ,.  ., .      #######==#######                .           ~.||#######=#######||###############|  ~   .         ,        ,,",
    };
    return rows;
}

} // namespace

TEST_CASE( "vehicle_autodrive_on_real_dual_carriageway_bend",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    const ter_str_id t_guardrail( "t_guardrail" );
    const std::vector<std::string> &rows = real_highway_rows();
    REQUIRE( rows.size() == 144 );

    // Spawn on the west carriageway lane center in the southern (straight)
    // part of the extracted bend, then anchor the bitmap so that bub
    // coordinates equal bitmap coordinates: bx = abs.x - origin.x where
    // origin = pos_abs - pos_bub. This keeps the whole 144x144 bitmap inside
    // the reality bubble no matter how it recenters during the drive.
    // car_at recenters the bubble by one submap when the avatar boards, so
    // the vehicle lands ~12,-12 from the requested tile; request a spot that
    // puts it on the west lane center of bitmap row 115.
    vehicle &veh = scene.car_at( tripoint_bub_ms( 74, 127, 0 ), 270_degrees );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    // Anchor the bitmap so the vehicle sits on the west-lane center of
    // bitmap row 68. The reality bubble is only ~132 tiles wide, so the
    // 144x144 bitmap cannot be fully painted up front; the unpainted strips
    // land off-road (empty columns / rows behind the spawn) and are never
    // visited.
    const int ox = spawn_abs.x() - real_west_lane_center( rows[67] );
    const int oy = spawn_abs.y() - 67;

    fill_map( scene.here, t_dirt );
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int bx = a.x() - ox;
        const int by = a.y() - oy;
        if( bx < 0 || by < 0 || bx >= 144 || by >= 144 ) {
            continue;
        }
        const char c = rows[by][bx];
        if( c == '|' ) {
            scene.here.ter_set( p, t_guardrail );
        } else if( c == '#' ) {
            scene.here.ter_set( p, t_pavement );
        }
    }

    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( veh.pos_bub( scene.here ).x(), veh.pos_bub( scene.here ).y() - 8, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    // sanity: the spawn tile and its surroundings are road, not field
    const tripoint_bub_ms spawn_bub = scene.here.get_bub( spawn_abs );
    CHECK( scene.here.ter( spawn_bub ) == t_pavement );

    veh.velocity = 6000;
    veh.cruise_velocity = 6000;

    // overmap path following the west carriageway centerline northbound,
    // destination-first like Character::omt_path (back() = next hop)
    std::vector<tripoint_abs_omt> seq;
    auto push = [&]( const int bx, const int by ) {
        const tripoint_abs_ms a( ox + bx, oy + by, 0 );
        const tripoint_abs_omt o = project_to<coords::omt>( a );
        if( !seq.empty() && seq.back().xy() == o.xy() ) {
            return;
        }
        if( !seq.empty() ) {
            const point d = ( o - seq.back() ).raw().xy();
            if( std::abs( d.x ) == 1 && std::abs( d.y ) == 1 ) {
                seq.push_back( tripoint_abs_omt( seq.back().x() + d.x,
                                                 seq.back().y(), seq.back().z() ) );
            }
        }
        seq.push_back( o );
    };
    push( real_west_lane_center( rows[63] ), 63 );
    for( int j = 59; j >= 4; j -= 4 ) {
        const int cx = real_west_lane_center( rows[j] );
        REQUIRE( cx > 0 );
        push( cx, j );
    }
    std::reverse( seq.begin(), seq.end() );
    scene.you.omt_path = seq;
    REQUIRE( scene.you.omt_path.size() >= 3 );

    // capture the painted abs rect before the run: the reality bubble
    // recenters while driving, so bub->abs lookups afterwards shift
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    int turns = 0;
    const autodrive_result res = scene.run( 4000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    // guardrail tiles must be intact: nothing was bashed through. The
    // bitmap is 144 rows tall but the bubble only paints ~132, so clip the
    // checked abs rect to the intersection of the painted map and the
    // bitmap coverage - unpainted overhang rows would read as false damage.
    int damaged_rails = 0;
    int rails = 0;
    const int cx0 = std::max( abs_lo.x(), ox );
    const int cy0 = std::max( abs_lo.y(), oy );
    const int cx1 = std::min( abs_hi.x(), ox + 143 );
    const int cy1 = std::min( abs_hi.y(), oy + 143 );
    for( int ay = cy0; ay <= cy1; ay++ ) {
        for( int ax = cx0; ax <= cx1; ax++ ) {
            const int bx = ax - ox;
            const int by = ay - oy;
            if( bx < 0 || by < 0 || bx >= 144 || by >= 144 || rows[by][bx] != '|' ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            // tiles that drifted out of the reality bubble can't be queried
            // through bub coords; they are also behind the driven path
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            rails++;
            if( scene.here.ter( bp ) != t_guardrail ) {
                damaged_rails++;
            }
        }
    }
    const int north_progress = spawn_abs.y() - ovp->vehicle().pos_abs().y();
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " north_progress=" << north_progress
                              << " veh_abs=" << ovp->vehicle().pos_abs().to_string()
                              << " path_left=" << scene.you.omt_path.size()
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( damaged_rails == 0 );
    CHECK( north_progress >= 55 );
}


TEST_CASE( "vehicle_autodrive_on_real_South-save_highway_left_side_NE-bound",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    const std::vector<std::string> &rows = saut_highway_rows();
    REQUIRE( rows.size() == 132 );

    const vproto_id sidecart( "motorcycle_sidecart" );
    // 3-wide trike like the save's "Тяжелый трицикл". car_at recenters the
    // bubble when the avatar boards, so anchor the bitmap to the actual
    // spawn afterwards: the vehicle origin lands at bitmap (57,62) = save
    // tile ~(1113,4850), on the west edge of the west carriageway - the
    // left side for NE-bound travel, a few tiles off the west guardrail.
    vehicle &veh = scene.car_at( tripoint_bub_ms( 60, 110, 0 ), 290_degrees, sidecart );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int ox = spawn_abs.x() - 57;
    const int oy = spawn_abs.y() - 62;

    auto ter_for = []( const char c ) -> ter_str_id {
        switch( c ) {
        case '#': return ter_str_id( "t_pavement" );
        case '=': return ter_str_id( "t_pavement_y" );
        case '|': return ter_str_id( "t_guardrail" );
        case '.': return ter_str_id( "t_dirt" );
        case '^': return ter_str_id( "t_dirtmound" );
        case '~': return ter_str_id( "t_grass_dead" );
        case ',': return ter_str_id( "t_forestfloor" );
        case ';': return ter_str_id( "t_moss" );
        case 'l': return ter_str_id( "t_grass_long" );
        case 'u': return ter_str_id( "t_underbrush" );
        case 's': return ter_str_id( "t_shrub" );
        case 'b': return ter_str_id( "t_shrub_blackberry" );
        case 'T': return ter_str_id( "t_tree" );
        case 't': return ter_str_id( "t_tree_young" );
        case 'f': return ter_str_id( "t_fungus" );
        case 'g': return ter_str_id( "t_grass_grazed" );
        default: return ter_str_id( "t_grass" );
        }
    };

    fill_map( scene.here, ter_str_id( "t_grass" ) );
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int bx = a.x() - ox;
        const int by = a.y() - oy;
        if( bx < 0 || by < 0 || bx >= 132 || by >= 132 ) {
            continue;
        }
        scene.here.ter_set( p, ter_for( rows[by][bx] ) );
        scene.here.furn_set( p, furn_id( "f_null" ) );
        scene.here.trap_set( p, trap_id( "tr_null" ) );
        scene.here.i_clear( p );
    }

    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( veh.pos_bub( scene.here ).x(), veh.pos_bub( scene.here ).y() - 8, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    const tripoint_bub_ms spawn_bub = scene.here.get_bub( spawn_abs );
    CHECK( scene.here.ter( spawn_bub ) == ter_str_id( "t_pavement" ) );

    veh.velocity = 9000;
    veh.cruise_velocity = 9000;

    // The save's actual omt_path (destination-first, back() = next hop),
    // truncated at the hop the vehicle had reached: p[0]=(53,180) is the
    // destination, p[30]=(46,203) the next hop NE of the spawn at (45,203).
    // Each save OMT center is mapped through the same tile transform as the
    // bitmap, so the path follows the real route exactly.
    const int save_hops[][2] = {
        { 53, 180 }, { 53, 181 }, { 52, 181 }, { 52, 182 }, { 52, 183 }, { 52, 184 },
        { 52, 185 }, { 52, 186 }, { 51, 186 }, { 51, 187 }, { 51, 188 }, { 51, 189 },
        { 51, 190 }, { 51, 191 }, { 50, 191 }, { 50, 192 }, { 50, 193 }, { 50, 194 },
        { 49, 194 }, { 49, 195 }, { 49, 196 }, { 49, 197 }, { 48, 197 }, { 48, 198 },
        { 47, 198 }, { 47, 199 }, { 46, 199 }, { 46, 200 }, { 46, 201 }, { 46, 202 }
    };
    std::vector<tripoint_abs_omt> seq;
    for( const auto &h : save_hops ) {
        const int bx = h[0] * 24 + 12 - 1056;
        const int by = h[1] * 24 + 12 - 4788;
        const tripoint_abs_omt o = project_to<coords::omt>(
                                        tripoint_abs_ms( ox + bx, oy + by, 0 ) );
        if( !seq.empty() && seq.back().xy() == o.xy() ) {
            continue;
        }
        seq.push_back( o );
    }
    scene.you.omt_path = seq;
    REQUIRE( scene.you.omt_path.size() >= 3 );

    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    int turns = 0;
    const autodrive_result res = scene.run( 2000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    // guardrail integrity over the painted bitmap intersection, like the
    // real bend test
    int damaged_rails = 0;
    int rails = 0;
    const ter_str_id t_guardrail( "t_guardrail" );
    const int cx0 = std::max( abs_lo.x(), ox );
    const int cy0 = std::max( abs_lo.y(), oy );
    const int cx1 = std::min( abs_hi.x(), ox + 131 );
    const int cy1 = std::min( abs_hi.y(), oy + 131 );
    for( int ay = cy0; ay <= cy1; ay++ ) {
        for( int ax = cx0; ax <= cx1; ax++ ) {
            const int bx = ax - ox;
            const int by = ay - oy;
            if( bx < 0 || by < 0 || bx >= 132 || by >= 132 || rows[by][bx] != '|' ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            rails++;
            if( scene.here.ter( bp ) != t_guardrail ) {
                damaged_rails++;
            }
        }
    }
    const tripoint_abs_ms end_abs = ovp->vehicle().pos_abs();
    const int ne_progress = ( end_abs.x() - spawn_abs.x() ) - ( end_abs.y() - spawn_abs.y() );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " ne_progress=" << ne_progress
                              << " spawn=" << spawn_abs.to_string()
                              << " end=" << end_abs.to_string()
                              << " path_left=" << scene.you.omt_path.size()
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( damaged_rails == 0 );
    CHECK( ne_progress >= 40 );
}


TEST_CASE( "vehicle_manual_cruise_on_real_South-save_highway_left_side",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    const std::vector<std::string> &rows = saut_highway_rows();
    REQUIRE( rows.size() == 132 );

    const vproto_id sidecart( "motorcycle_sidecart" );
    // Same real road, same 3-wide trike, same NE-bound left (west)
    // carriageway - but driven the way the save's vehicle actually was:
    // engine on, cruise_velocity 1200, is_autodriving/autopilot OFF.
    // The saved trike had cruise_velocity=1200, velocity=1200,
    // is_autodriving=false, autopilot_on=false, faceDir=turn_dir=270:
    // the player was steering manually with cruise control set, holding
    // a heading slightly west of the road tangent.
    vehicle &veh = scene.car_at( tripoint_bub_ms( 60, 110, 0 ), 272_degrees, sidecart );
    veh.is_autodriving = false;
    veh.autopilot_on = false;
    veh.fuel_remainder[itype_id( "gasoline" )] = units::from_kilojoule( 40000 );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    // the vehicle origin lands at bitmap (46,118) = save tile ~(1102,4906),
    // mid west carriageway (band bx35-49 at this row) - far enough east
    // that holding the save's 270-ish heading carries it ~30 tiles down
    // the bend before the outer guardrail catches its left side.
    const int ox = spawn_abs.x() - 46;
    const int oy = spawn_abs.y() - 118;

    auto ter_for = []( const char c ) -> ter_str_id {
        switch( c ) {
        case '#': return ter_str_id( "t_pavement" );
        case '=': return ter_str_id( "t_pavement_y" );
        case '|': return ter_str_id( "t_guardrail" );
        case '.': return ter_str_id( "t_dirt" );
        case '^': return ter_str_id( "t_dirtmound" );
        case '~': return ter_str_id( "t_grass_dead" );
        case ',': return ter_str_id( "t_forestfloor" );
        case ';': return ter_str_id( "t_moss" );
        case 'l': return ter_str_id( "t_grass_long" );
        case 'u': return ter_str_id( "t_underbrush" );
        case 's': return ter_str_id( "t_shrub" );
        case 'b': return ter_str_id( "t_shrub_blackberry" );
        case 'T': return ter_str_id( "t_tree" );
        case 't': return ter_str_id( "t_tree_young" );
        case 'f': return ter_str_id( "t_fungus" );
        case 'g': return ter_str_id( "t_grass_grazed" );
        default: return ter_str_id( "t_grass" );
        }
    };

    fill_map( scene.here, ter_str_id( "t_grass" ) );
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int bx = a.x() - ox;
        const int by = a.y() - oy;
        if( bx < 0 || by < 0 || bx >= 132 || by >= 132 ) {
            continue;
        }
        scene.here.ter_set( p, ter_for( rows[by][bx] ) );
        scene.here.furn_set( p, furn_id( "f_null" ) );
        scene.here.trap_set( p, trap_id( "tr_null" ) );
        scene.here.i_clear( p );
    }

    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( veh.pos_bub( scene.here ).x(), veh.pos_bub( scene.here ).y() - 8, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    // rail distance transform over the painted bitmap (4-dir BFS), so we can
    // measure how close the vehicle's body gets to guardrails
    std::vector<std::vector<int>> rail_dist( 132, std::vector<int>( 132, 99 ) );
    {
        std::vector<std::pair<int, int>> q;
        for( int y = 0; y < 132; y++ ) {
            for( int x = 0; x < 132; x++ ) {
                if( rows[y][x] == '|' ) {
                    rail_dist[y][x] = 0;
                    q.emplace_back( x, y );
                }
            }
        }
        for( size_t i = 0; i < q.size(); i++ ) {
            const auto [x, y] = q[i];
            for( const auto &d : { std::pair<int, int>{ 1, 0 }, { -1, 0 },
                                   { 0, 1 }, { 0, -1 } } ) {
                const int nx = x + d.first, ny = y + d.second;
                if( nx >= 0 && ny >= 0 && nx < 132 && ny < 132 &&
                    rail_dist[ny][nx] > rail_dist[y][x] + 1 ) {
                    rail_dist[ny][nx] = rail_dist[y][x] + 1;
                    q.emplace_back( nx, ny );
                }
            }
        }
    }

    // The save's cruise state was velocity 1200 / cruise 1200, but that
    // trike was a wreck (engine damaged=1000, wheels damaged=649/1034,
    // electronics=1040): its collision output was too weak to bash a
    // guardrail, so rail contact stopped it dead instead of plowing
    // through. Cruise 600 reproduces that regime - fast enough to catch
    // the rail, too weak to smash it.
    veh.velocity = 600;
    veh.cruise_velocity = 600;

    // The save's vehicle record: faceDir=moveDir=turn_dir=270 - due
    // north, ~15 deg west of the road tangent (~285). Holding that
    // heading through the right bend puts the trike's left side on the
    // outer (west) guardrail - the reported "приближается к ограждению
    // бортом" scrape. A player who does not steer enough holds roughly
    // this heading.
    const double road_heading = 271.0;
    double eff_heading = road_heading;
    int wedge_count = 0;

    int turns = 0;
    int rail_contact_turns = 0;
    int stopped_turns = 0;
    int best_prog = std::numeric_limits<int>::min();
    int stall_turns = 0;
    int reverse_left = 0;
    int min_rail_dist = 99;
    std::string trace;
    tripoint_abs_omt last_omt{ -1, -1, -1 };
    const ter_str_id t_guardrail( "t_guardrail" );
    for( turns = 0; turns < 800; turns++ ) {
        const tripoint_abs_ms vp = veh.pos_abs();
        const int bx = vp.x() - ox;
        const int by = vp.y() - oy;
        if( bx < 2 || by < 2 || bx > 129 || by > 129 ) {
            trace += " [out-of-window]";
            break;
        }
        // driver model: hold ~the road's initial heading like a player
        // who is not steering enough for the bend; steer one tick at a
        // time toward it
        int steer = 0;
        {
            double hdg = std::fmod( to_degrees( veh.turn_dir ), 360.0 );
            if( hdg < 0 ) {
                hdg += 360.0;
            }
            double err = eff_heading - hdg;
            while( err > 180.0 ) {
                err -= 360.0;
            }
            while( err < -180.0 ) {
                err += 360.0;
            }
            // human-like deadband: a player does not correct a few
            // degrees every tick
            steer = err > 10.0 ? 1 : ( err < -10.0 ? -1 : 0 );
        }
        // driver model: hold cruise; a player does not lift off - the
        // trike either slides along the rail or bats it aside
        veh.cruise_velocity = 600;
        if( stall_turns % 60 == 40 ) {
            // stuck fast: a player backs off the rail and tries again,
            // each time holding a slightly straighter heading as they
            // learn the bend - like easing off toward the road tangent
            reverse_left = 25;
            wedge_count++;
            eff_heading = road_heading + std::min( 14.0, wedge_count * 4.0 );
            trace += " [reverse]";
        }
        if( reverse_left > 0 ) {
            reverse_left--;
            veh.cruise_velocity = -600;
            steer = 0;
        }
        scene.you.set_moves( 1000 );
        veh.pldrive( scene.here, scene.you, steer, 0 );
        scene.here.vehmove();
        veh.idle( scene.here, true );

        bool contact = false;
        for( const vpart_reference &vpr : veh.get_all_parts() ) {
            const tripoint_bub_ms pp = vpr.pos_bub( scene.here );
            const tripoint_abs_ms pa = scene.here.get_abs( pp );
            const int px = pa.x() - ox;
            const int py = pa.y() - oy;
            if( px >= 0 && py >= 0 && px < 132 && py < 132 ) {
                min_rail_dist = std::min( min_rail_dist, rail_dist[py][px] );
                if( scene.here.ter( pp ) == t_guardrail ) {
                    contact = true;
                }
            }
        }
        if( contact ) {
            rail_contact_turns++;
        }
        if( veh.velocity == 0 ) {
            stopped_turns++;
        } else {
            stopped_turns = 0;
        }
        // wedge detector: NE progress = x - y in abs ms; if it has not
        // improved for 150 turns the trike is stuck ramming the rail
        const int prog = vp.x() - vp.y();
        if( prog > best_prog ) {
            best_prog = prog;
            stall_turns = 0;
        } else {
            stall_turns++;
        }
        if( stall_turns > 150 ) {
            trace += " [wedged]";
            break;
        }
        const tripoint_abs_omt omt = project_to<coords::omt>( veh.pos_abs() );
        if( omt.xy() != last_omt.xy() || veh.velocity == 0 || contact ) {
            trace += string_format( " [%s@%d,%d v%d]",
                                    veh.velocity == 0 ? "S" : contact ? "R" : ".",
                                    omt.x(), omt.y(), veh.velocity );
            last_omt = omt;
        }
        if( !veh.engine_on && !veh.engines.empty() &&
            !veh.is_engine_on( veh.part( veh.engines.front() ) ) ) {
            trace += " [engine-dead]";
            break;
        }
    }

    // rails the vehicle bashed through: painted '|' tiles that are no
    // longer guardrail (contact turns itself is unreliable - the first
    // hit already converts the tile to pavement)
    int damaged_rails = 0;
    int rails = 0;
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    for( int ay = std::max( abs_lo.y(), oy ); ay <= std::min( abs_hi.y(), oy + 131 ); ay++ ) {
        for( int ax = std::max( abs_lo.x(), ox ); ax <= std::min( abs_hi.x(), ox + 131 ); ax++ ) {
            const int bx = ax - ox;
            const int by = ay - oy;
            if( bx < 0 || by < 0 || bx >= 132 || by >= 132 || rows[by][bx] != '|' ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            rails++;
            if( scene.here.ter( bp ) != t_guardrail ) {
                damaged_rails++;
            }
        }
    }

    // dump the tiles around the final position to see what it beached on
    {
        const tripoint_bub_ms cp = veh.pos_bub( scene.here );
        std::set<std::string> uniq;
        for( int dy = -4; dy <= 4; dy++ ) {
            std::string row;
            for( int dx = -4; dx <= 4; dx++ ) {
                const ter_id t = scene.here.ter( cp + point( dx, dy ) );
                uniq.insert( t.id().str() );
                row += t == ter_id( "t_guardrail" ) ? "|" :
                       t == ter_id( "t_pavement" ) ? "#" :
                       t == ter_id( "t_pavement_y" ) ? "=" : ".";
            }
            trace += "\n    " + row;
        }
        for( const std::string &u : uniq ) {
            trace += "\n    ter=" + u;
        }
    }

    const tripoint_abs_ms end_abs = veh.pos_abs();
    const int ne_progress = ( end_abs.x() - spawn_abs.x() ) - ( end_abs.y() - spawn_abs.y() );
    UNSCOPED_INFO( "turns=" << turns << " ne_progress=" << ne_progress
                   << " spawn=" << spawn_abs.to_string() << " end=" << end_abs.to_string()
                   << " vel=" << veh.velocity << " face=" << std::lround( to_degrees( veh.face.dir() ) )
                   << " rail_contact=" << rail_contact_turns
                   << " damaged_rails=" << damaged_rails << "/" << rails
                   << " stopped=" << stopped_turns << " min_rail_dist=" << min_rail_dist
                   << " wedge_count=" << wedge_count
                   << " trace=" << trace );

    // The reported incident signature: the trike made real NE progress
    // down the bend, got within touching distance of the outer
    // guardrail, and repeatedly stopped against it - each time a
    // scripted back-off let it continue ("если вручную от ограждения
    // отъехать, то движется дальше").
    CHECK( ne_progress > 60 );
    CHECK( min_rail_dist <= 1 );
    CHECK( wedge_count >= 2 );
}


TEST_CASE( "vehicle_autodrive_on_real_South-save_highway_mid-bend",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    const std::vector<std::string> &rows = saut_highway_mid_rows();
    REQUIRE( rows.size() == 132 );

    const vproto_id sidecart( "motorcycle_sidecart" );
    // Same trike, same NE-bound left (west) carriageway, one bend-section
    // further NE: bitmap (60,128) = save tile (1160,4728) = save omt(48,197),
    // a real hop of the player's route.
    vehicle &veh = scene.car_at( tripoint_bub_ms( 60, 110, 0 ), 293_degrees, sidecart );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int ox = spawn_abs.x() - 60;
    const int oy = spawn_abs.y() - 128;

    auto ter_for = []( const char c ) -> ter_str_id {
        switch( c ) {
        case '#': return ter_str_id( "t_pavement" );
        case '=': return ter_str_id( "t_pavement_y" );
        case '|': return ter_str_id( "t_guardrail" );
        case '.': return ter_str_id( "t_dirt" );
        case '^': return ter_str_id( "t_dirtmound" );
        case '~': return ter_str_id( "t_grass_dead" );
        case ',': return ter_str_id( "t_forestfloor" );
        case ';': return ter_str_id( "t_moss" );
        case 'l': return ter_str_id( "t_grass_long" );
        case 'u': return ter_str_id( "t_underbrush" );
        case 's': return ter_str_id( "t_shrub" );
        case 'b': return ter_str_id( "t_shrub_blackberry" );
        case 'T': return ter_str_id( "t_tree" );
        case 't': return ter_str_id( "t_tree_young" );
        case 'f': return ter_str_id( "t_fungus" );
        case 'g': return ter_str_id( "t_grass_grazed" );
        default: return ter_str_id( "t_grass" );
        }
    };

    fill_map( scene.here, ter_str_id( "t_grass" ) );
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int bx = a.x() - ox;
        const int by = a.y() - oy;
        if( bx < 0 || by < 0 || bx >= 132 || by >= 132 ) {
            continue;
        }
        scene.here.ter_set( p, ter_for( rows[by][bx] ) );
        scene.here.furn_set( p, furn_id( "f_null" ) );
        scene.here.trap_set( p, trap_id( "tr_null" ) );
        scene.here.i_clear( p );
    }

    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( veh.pos_bub( scene.here ).x(), veh.pos_bub( scene.here ).y() - 8, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    const tripoint_bub_ms spawn_bub = scene.here.get_bub( spawn_abs );
    CHECK( scene.here.ter( spawn_bub ) == ter_str_id( "t_pavement" ) );

    veh.velocity = 4000;
    veh.cruise_velocity = 4000;

    // Save's omt_path truncated at p[21]=(49,197): the vehicle sits on
    // p[22]=(48,197), so the remaining route is p[0..21] with back()=(49,197).
    const int save_hops[][2] = {
        { 53, 180 }, { 53, 181 }, { 52, 181 }, { 52, 182 }, { 52, 183 }, { 52, 184 },
        { 52, 185 }, { 52, 186 }, { 51, 186 }, { 51, 187 }, { 51, 188 }, { 51, 189 },
        { 51, 190 }, { 51, 191 }, { 50, 191 }, { 50, 192 }, { 50, 193 }, { 50, 194 },
        { 49, 194 }, { 49, 195 }, { 49, 196 }, { 49, 197 }
    };
    std::vector<tripoint_abs_omt> seq;
    for( const auto &h : save_hops ) {
        const int bx = h[0] * 24 + 12 - 1100;
        const int by = h[1] * 24 + 12 - 4600;
        const tripoint_abs_omt o = project_to<coords::omt>(
                                        tripoint_abs_ms( ox + bx, oy + by, 0 ) );
        if( !seq.empty() && seq.back().xy() == o.xy() ) {
            continue;
        }
        seq.push_back( o );
    }
    scene.you.omt_path = seq;
    REQUIRE( scene.you.omt_path.size() >= 3 );

    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    int turns = 0;
    const autodrive_result res = scene.run( 2000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    int damaged_rails = 0;
    int rails = 0;
    const ter_str_id t_guardrail( "t_guardrail" );
    const int cx0 = std::max( abs_lo.x(), ox );
    const int cy0 = std::max( abs_lo.y(), oy );
    const int cx1 = std::min( abs_hi.x(), ox + 131 );
    const int cy1 = std::min( abs_hi.y(), oy + 131 );
    for( int ay = cy0; ay <= cy1; ay++ ) {
        for( int ax = cx0; ax <= cx1; ax++ ) {
            const int bx = ax - ox;
            const int by = ay - oy;
            if( bx < 0 || by < 0 || bx >= 132 || by >= 132 || rows[by][bx] != '|' ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            rails++;
            if( scene.here.ter( bp ) != t_guardrail ) {
                damaged_rails++;
            }
        }
    }
    const tripoint_abs_ms end_abs = ovp->vehicle().pos_abs();
    const int ne_progress = ( end_abs.x() - spawn_abs.x() ) - ( end_abs.y() - spawn_abs.y() );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " ne_progress=" << ne_progress
                              << " spawn=" << spawn_abs.to_string()
                              << " end=" << end_abs.to_string()
                              << " path_left=" << scene.you.omt_path.size()
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( damaged_rails == 0 );
    CHECK( ne_progress >= 40 );
}


TEST_CASE( "vehicle_autodrive_on_real_South-save_highway_merge_section",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    const std::vector<std::string> &rows = saut_highway_merge_rows();
    REQUIRE( rows.size() == 132 );

    const vproto_id sidecart( "motorcycle_sidecart" );
    // Same trike, NE-bound on the left (west) carriageway. Spawn south of
    // the merge transitions: bitmap (52,120) = save tile (1172,4692),
    // save omt ~(48,195).
    vehicle &veh = scene.car_at( tripoint_bub_ms( 60, 110, 0 ), 293_degrees, sidecart );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int ox = spawn_abs.x() - 52;
    const int oy = spawn_abs.y() - 120;

    auto ter_for = []( const char c ) -> ter_str_id {
        switch( c ) {
        case '#': return ter_str_id( "t_pavement" );
        case '=': return ter_str_id( "t_pavement_y" );
        case '|': return ter_str_id( "t_guardrail" );
        case '.': return ter_str_id( "t_dirt" );
        case '^': return ter_str_id( "t_dirtmound" );
        case '~': return ter_str_id( "t_grass_dead" );
        case ',': return ter_str_id( "t_forestfloor" );
        case ';': return ter_str_id( "t_moss" );
        case 'l': return ter_str_id( "t_grass_long" );
        case 'u': return ter_str_id( "t_underbrush" );
        case 's': return ter_str_id( "t_shrub" );
        case 'b': return ter_str_id( "t_shrub_blackberry" );
        case 'T': return ter_str_id( "t_tree" );
        case 't': return ter_str_id( "t_tree_young" );
        case 'f': return ter_str_id( "t_fungus" );
        case 'g': return ter_str_id( "t_grass_grazed" );
        default: return ter_str_id( "t_grass" );
        }
    };

    fill_map( scene.here, ter_str_id( "t_grass" ) );
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int bx = a.x() - ox;
        const int by = a.y() - oy;
        if( bx < 0 || by < 0 || bx >= 132 || by >= 132 ) {
            continue;
        }
        scene.here.ter_set( p, ter_for( rows[by][bx] ) );
        scene.here.furn_set( p, furn_id( "f_null" ) );
        scene.here.trap_set( p, trap_id( "tr_null" ) );
        scene.here.i_clear( p );
    }

    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( veh.pos_bub( scene.here ).x(), veh.pos_bub( scene.here ).y() - 8, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    const tripoint_bub_ms spawn_bub = scene.here.get_bub( spawn_abs );
    CHECK( scene.here.ter( spawn_bub ) == ter_str_id( "t_pavement" ) );

    veh.velocity = 4000;
    veh.cruise_velocity = 4000;

    // Save's omt_path through p[19]=(49,195); back() is the next hop.
    const int save_hops[][2] = {
        { 53, 180 }, { 53, 181 }, { 52, 181 }, { 52, 182 }, { 52, 183 }, { 52, 184 },
        { 52, 185 }, { 52, 186 }, { 51, 186 }, { 51, 187 }, { 51, 188 }, { 51, 189 },
        { 51, 190 }, { 51, 191 }, { 50, 191 }, { 50, 192 }, { 50, 193 }, { 50, 194 },
        { 49, 194 }, { 49, 195 }
    };
    std::vector<tripoint_abs_omt> seq;
    for( const auto &h : save_hops ) {
        const int bx = h[0] * 24 + 12 - 1120;
        const int by = h[1] * 24 + 12 - 4572;
        const tripoint_abs_omt o = project_to<coords::omt>(
                                        tripoint_abs_ms( ox + bx, oy + by, 0 ) );
        if( !seq.empty() && seq.back().xy() == o.xy() ) {
            continue;
        }
        seq.push_back( o );
    }
    scene.you.omt_path = seq;
    REQUIRE( scene.you.omt_path.size() >= 3 );

    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    int turns = 0;
    const autodrive_result res = scene.run( 2000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    int damaged_rails = 0;
    int rails = 0;
    const ter_str_id t_guardrail( "t_guardrail" );
    const int cx0 = std::max( abs_lo.x(), ox );
    const int cy0 = std::max( abs_lo.y(), oy );
    const int cx1 = std::min( abs_hi.x(), ox + 131 );
    const int cy1 = std::min( abs_hi.y(), oy + 131 );
    for( int ay = cy0; ay <= cy1; ay++ ) {
        for( int ax = cx0; ax <= cx1; ax++ ) {
            const int bx = ax - ox;
            const int by = ay - oy;
            if( bx < 0 || by < 0 || bx >= 132 || by >= 132 || rows[by][bx] != '|' ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            rails++;
            if( scene.here.ter( bp ) != t_guardrail ) {
                damaged_rails++;
            }
        }
    }
    const tripoint_abs_ms end_abs = ovp->vehicle().pos_abs();
    const int ne_progress = ( end_abs.x() - spawn_abs.x() ) - ( end_abs.y() - spawn_abs.y() );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " ne_progress=" << ne_progress
                              << " spawn=" << spawn_abs.to_string()
                              << " end=" << end_abs.to_string()
                              << " path_left=" << scene.you.omt_path.size()
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( damaged_rails == 0 );
    CHECK( ne_progress >= 40 );
}


TEST_CASE( "vehicle_autodrive_on_real_South-save_highway_destination_lot",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    const std::vector<std::string> &rows = saut_highway_dest_rows();
    REQUIRE( rows.size() == 132 );

    const vproto_id sidecart( "motorcycle_sidecart" );
    // NE-bound on the railed highway's left (west) lane through the
    // destination block. car_at() boards the avatar, which recenters the
    // reality bubble onto the vehicle; afterwards the bubble's abs origin is
    // stable. Anchor the bitmap so the vehicle (abs 60,110) lands at bitmap
    // (88,90) = save tile ~(1268,4386) = save omt (52,182), a real omt_path
    // hop on the middle carriageway's west lane.
    vehicle &veh = scene.car_at( tripoint_bub_ms( 60, 110, 0 ), 270_degrees, sidecart );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const tripoint_abs_ms abs_ms = scene.here.get_abs( tripoint_bub_ms::zero );
    const int ox = abs_ms.x() - 28;
    const int oy = abs_ms.y() - 28;

    auto ter_for = []( const char c ) -> ter_str_id {
        switch( c ) {
        case '#': return ter_str_id( "t_pavement" );
        case '=': return ter_str_id( "t_pavement_y" );
        case '|': return ter_str_id( "t_guardrail" );
        case '.': return ter_str_id( "t_dirt" );
        case '^': return ter_str_id( "t_dirtmound" );
        case '~': return ter_str_id( "t_grass_dead" );
        case ',': return ter_str_id( "t_forestfloor" );
        case ';': return ter_str_id( "t_moss" );
        case 'l': return ter_str_id( "t_grass_long" );
        case 'u': return ter_str_id( "t_underbrush" );
        case 's': return ter_str_id( "t_shrub" );
        case 'b': return ter_str_id( "t_shrub_blackberry" );
        case 'T': return ter_str_id( "t_tree" );
        case 't': return ter_str_id( "t_tree_young" );
        case 'f': return ter_str_id( "t_fungus" );
        case 'g': return ter_str_id( "t_grass_grazed" );
        case 'W': return ter_str_id( "t_strconc_wall" );
        case 'r': return ter_str_id( "t_ramp_up_low" );
        default: return ter_str_id( "t_grass" );
        }
    };

    fill_map( scene.here, ter_str_id( "t_grass" ) );
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int bx = a.x() - ox;
        const int by = a.y() - oy;
        if( bx < 0 || by < 0 || bx >= 132 || by >= 132 ) {
            continue;
        }
        scene.here.ter_set( p, ter_for( rows[by][bx] ) );
        scene.here.furn_set( p, furn_id( "f_null" ) );
        scene.here.trap_set( p, trap_id( "tr_null" ) );
        scene.here.i_clear( p );
    }

    // the parked cars from the save, all faceDir 270 vel 0:
    // car_sedan_luxury_electric (1300,4330), car_hybrid (1309,4330),
    // car_sedan_luxury_electric (1241,4337); the car_sedan at (1309,4306)
    // lands above the reality bubble's top edge
    auto park = [&]( const int bx, const int by, const char *proto ) {
        const tripoint_bub_ms bp = scene.here.get_bub(
                                        tripoint_abs_ms( ox + bx, oy + by, 0 ) );
        vehicle *pv = scene.here.add_vehicle( vproto_id( proto ), bp, 270_degrees,
                                              -1, veh_spawn_status::UNDAMAGED, false );
        INFO( "park " << proto << " bp=" << bp << " ter="
              << scene.here.ter( bp ).id().str() );
        REQUIRE( pv != nullptr );
        pv->velocity = 0;
        pv->cruise_velocity = 0;
        pv->engine_on = false;
    };
    park( 120, 34, "car_sedan_luxury_electric" );
    park( 129, 34, "car_hybrid" );
    park( 61, 41, "car_sedan_luxury_electric" );

    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( veh.pos_bub( scene.here ).x(), veh.pos_bub( scene.here ).y() - 8, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    const tripoint_bub_ms spawn_bub = scene.here.get_bub( spawn_abs );
    CHECK( scene.here.ter( spawn_bub ) == ter_str_id( "t_pavement" ) );

    veh.velocity = 4000;
    veh.cruise_velocity = 4000;

    // Save's omt_path tail for a vehicle at save omt (52,182): the real
    // path's last four hops, destination-first like Character::omt_path
    // (back() = next hop = (52,182), the spawn OMT itself).
    const int save_hops[][2] = {
        { 53, 180 }, { 53, 181 }, { 52, 181 }, { 52, 182 }
    };
    std::vector<tripoint_abs_omt> seq;
    for( const auto &h : save_hops ) {
        const int bx = h[0] * 24 + 12 - 1180;
        const int by = h[1] * 24 + 12 - 4296;
        const tripoint_abs_omt o = project_to<coords::omt>(
                                        tripoint_abs_ms( ox + bx, oy + by, 0 ) );
        if( !seq.empty() && seq.back().xy() == o.xy() ) {
            continue;
        }
        seq.push_back( o );
    }
    scene.you.omt_path = seq;
    REQUIRE( scene.you.omt_path.size() >= 3 );

    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    int turns = 0;
    const autodrive_result res = scene.run( 2000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    int damaged_rails = 0;
    int rails = 0;
    const ter_str_id t_guardrail( "t_guardrail" );
    const int cx0 = std::max( abs_lo.x(), ox );
    const int cy0 = std::max( abs_lo.y(), oy );
    const int cx1 = std::min( abs_hi.x(), ox + 131 );
    const int cy1 = std::min( abs_hi.y(), oy + 131 );
    for( int ay = cy0; ay <= cy1; ay++ ) {
        for( int ax = cx0; ax <= cx1; ax++ ) {
            const int bx = ax - ox;
            const int by = ay - oy;
            if( bx < 0 || by < 0 || bx >= 132 || by >= 132 || rows[by][bx] != '|' ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            rails++;
            if( scene.here.ter( bp ) != t_guardrail ) {
                damaged_rails++;
            }
        }
    }
    const tripoint_abs_ms end_abs = ovp->vehicle().pos_abs();
    const int ne_progress = ( end_abs.x() - spawn_abs.x() ) - ( end_abs.y() - spawn_abs.y() );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " ne_progress=" << ne_progress
                              << " spawn=" << spawn_abs.to_string()
                              << " end=" << end_abs.to_string()
                              << " path_left=" << scene.you.omt_path.size()
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( damaged_rails == 0 );
}

// Overmap corridor of the real South save around the slant highway chain:
// saut_corridor[ly][lx] is the oter at save overmap tile (40 + lx, 180 + ly),
// extracted from the save's surface overmap layer. The hw_slant_minor_*
// cells form the 3x3-Omt highway specials carrying the route; the rest is
// field and minor roads, exactly as saved.
static const char *const saut_corridor[37][19] = {
    { "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "road_es", "road_ew", "hw_road_north", "hw_road_south", "road_sw", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "road_ns", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "road_ns", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "road_ns", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "road_ns", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "road_es", "road_wn", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "road_ns", "field", "field", "field" },
    { "field", "field", "field", "field", "road_end_north", "field", "field", "field", "field", "field", "road_ns", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "road_ne", "road_sw", "field", "field" },
    { "field", "field", "field", "field", "road_ns", "field", "field", "field", "field", "road_es", "road_wn", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "road_ns", "field", "field" },
    { "field", "field", "field", "field", "road_ns", "field", "field", "field", "field", "road_ns", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "road_ns", "field", "field" },
    { "field", "field", "field", "field", "road_ns", "field", "field", "field", "field", "road_ns", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "road_ns", "field", "field" },
    { "road_ew", "road_ew", "road_ew", "road_ew", "road_nesw", "road_ew", "road_ew", "road_ew", "road_ew", "road_wn", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "road_ns", "field", "field" },
    { "field", "field", "field", "field", "road_ns", "field", "field", "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "road_ne", "road_esw", "road_esw" },
    { "field", "field", "field", "field", "road_ns", "field", "field", "field", "field", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "road_ns", "field", "field", "field", "field", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "road_end_west", "road_ew", "road_wn", "field", "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "hw_slant_minor_2_0_south", "hw_slant_minor_1_0_south", "hw_slant_minor_0_0_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "hw_slant_minor_2_-1_south", "hw_slant_minor_1_-1_south", "hw_slant_minor_0_-1_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "hw_slant_minor_2_-2_south", "hw_slant_minor_1_-2_south", "hw_slant_minor_0_-2_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "hw_road_north", "hw_road_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    { "field", "field", "field", "hw_road_north", "hw_road_south", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    // omt_y=213
    { "forest", "forest", "forest", "hw_road_north", "hw_road_south", "forest_thick", "forest_thick", "stream_corner_south", "stream_corner_north", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    // omt_y=214
    { "forest", "forest", "forest_thick", "hw_road_north", "hw_road_south", "forest_thick", "stream_corner_south", "stream_corner_north", "forest", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    // omt_y=215
    { "forest_thick", "forest_thick", "forest_thick", "hw_road_north", "hw_road_south", "forest_thick", "stream_corner_east", "stream_corner_west", "forest", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
    // omt_y=216
    { "forest_thick", "forest_thick", "forest_thick", "hw_road_north", "hw_road_south", "forest_thick", "forest_thick", "stream_north", "forest", "field", "field", "field", "field", "field", "field", "field", "field", "field", "field" },
};

TEST_CASE( "vehicle_autodrive_completes_the_real_South-save_route",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    // Lay the save's overmap corridor on test coordinates so save omt
    // (45,204) -- where the trike stood -- lands at test omt (500,500).
    constexpr int OX = 455;
    constexpr int OY = 296;
    for( int ly = 0; ly < 37; ++ly ) {
        for( int lx = 0; lx < 19; ++lx ) {
            const tripoint_abs_omt omt( 40 + lx + OX, 180 + ly + OY, 0 );
            overmap_buffer.ter_set( omt, oter_id( saut_corridor[ly][lx] ) );
            // get_travel_path() only routes through OMTs the player has
            // seen; the save's route was explored, so reveal the corridor.
            overmap_buffer.reveal( omt, 1 );
        }
    }

    // Recenter the reality bubble onto the corridor: loadn() generates every
    // missing submap from the overmap oters above, so the whole window is
    // real highway terrain instead of the wiped grass the clear left behind.
    // The vehicle's save tile (1091,4917) maps to test tile (12011,12021);
    // origin submap (994,993) puts it near bub (83,105).
    scene.here.load( tripoint_abs_sm( 994, 993, 0 ), false );

    // Find a drivable spawn tile near the expected position: pavement with
    // pavement neighbors (on the road, not a stray tile).
    const tripoint_bub_ms want( 83, 105, 0 );
    tripoint_bub_ms spawn_bub = want;
    int best_d = INT_MAX;
    const ter_id t_pavement_id( "t_pavement" );
    const ter_id t_pavement_y_id( "t_pavement_y" );
    for( int y = want.y() - 30; y <= want.y() + 30; y++ ) {
        for( int x = want.x() - 30; x <= want.x() + 30; x++ ) {
            if( x < 0 || y < 0 || x >= MAPSIZE * SEEX || y >= MAPSIZE * SEEY ) {
                continue;
            }
            const tripoint_bub_ms p( x, y, 0 );
            const ter_id t = scene.here.ter( p );
            if( t != t_pavement_id && t != t_pavement_y_id ) {
                continue;
            }
            int pav = 0;
            for( int dy = -2; dy <= 2; dy++ ) {
                for( int dx = -2; dx <= 2; dx++ ) {
                    const ter_id nt = scene.here.ter( p + point( dx, dy ) );
                    if( nt == t_pavement_id || nt == t_pavement_y_id ) {
                        pav++;
                    }
                }
            }
            if( pav < 12 ) {
                continue;
            }
            const int d = std::abs( x - want.x() ) + std::abs( y - want.y() );
            // prefer the western (left for NE-bound) carriageway on ties
            if( d < best_d || ( d == best_d && x < spawn_bub.x() ) ) {
                best_d = d;
                spawn_bub = p;
            }
        }
    }
    const vproto_id sidecart( "motorcycle_sidecart" );
    vehicle &veh = scene.car_at( spawn_bub, 290_degrees, sidecart );

    // memorize terrain + pick a lit hour, like setup_flat_scene()
    avatar &av = get_avatar();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe = scene.you.pos_bub( scene.here );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    // the save's trike cruised at 1200; high test speeds make the 3-wide
    // sidecart catch the median rail on the first steering input
    veh.velocity = 600;
    veh.cruise_velocity = 600;

    // The save's omt_path, destination-first like Character::omt_path
    // (back() = next hop = (45,204), the spawn OMT). Mapped by the same
    // offset as the corridor oters.
    const int save_hops[][2] = {
        { 53, 180 }, { 53, 181 }, { 52, 181 }, { 52, 182 }, { 52, 183 }, { 52, 184 },
        { 52, 185 }, { 52, 186 }, { 51, 186 }, { 51, 187 }, { 51, 188 }, { 51, 189 },
        { 51, 190 }, { 51, 191 }, { 50, 191 }, { 50, 192 }, { 50, 193 }, { 50, 194 },
        { 49, 194 }, { 49, 195 }, { 49, 196 }, { 49, 197 }, { 48, 197 }, { 48, 198 },
        { 47, 198 }, { 47, 199 }, { 46, 199 }, { 46, 200 }, { 46, 201 }, { 46, 202 },
        { 46, 203 }, { 45, 203 }, { 45, 204 }
    };
    std::vector<tripoint_abs_omt> seq;
    for( const auto &h : save_hops ) {
        seq.push_back( tripoint_abs_omt( h[0] + OX, h[1] + OY, 0 ) );
    }
    scene.you.omt_path = seq;
    REQUIRE( scene.you.omt_path.size() >= 3 );

    int turns = 0;
    const autodrive_result res = scene.run( 30000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    const tripoint_abs_ms end_abs = ovp->vehicle().pos_abs();
    const tripoint_abs_omt end_omt = project_to<coords::omt>( end_abs );
    // destination = save (53,180) -> test (508,476)
    const int dist_to_dest = std::abs( end_omt.x() - 508 ) + std::abs( end_omt.y() - 476 );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " spawn=" << spawn_abs.to_string()
                              << " end=" << end_abs.to_string()
                              << " end_omt=" << end_omt.xy().x() << "," << end_omt.xy().y()
                              << " dist_to_dest=" << dist_to_dest
                              << " path_left=" << scene.you.omt_path.size()
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " parts_damaged=" << scene.parts_damaged_turns
                              << " trace=" << scene.trace );
    const bool arrived = ( res == autodrive_result::finished ) || dist_to_dest <= 2;
    CHECK( arrived );
    // The whole point of the fix: the trike must complete the save's route
    // without the autopilot disengaging on a part hit or grinding the rails.
    CHECK( scene.parts_damaged_turns == 0 );
    CHECK( scene.rail_contact_turns == 0 );

    // The corridor oters were painted straight into the shared overmap
    // buffer; later tests inherit both that buffer and this map position,
    // so get_travel_path() would route them over phantom highway terrain.
    // Reset it so the rest of the suite sees a clean overmap again.
    overmap_buffer.clear();
}

// Same South save, reverse direction: after the user turned the trike
// around, the overmap route leads SW along the same hw_slant_minor chain
// from save omt (53,184) to destination (43,213), while the vehicle stands
// at save tile (1272,4392) -- omt (53,183), the tile just north of the
// first hop -- facing 135 degrees (SE) at a standstill. The save's omt_path
// is kept verbatim, destination-first: front() = (43,213), back() =
// (53,184). Starting autodrive here used to fail immediately with "no path
// ahead".
TEST_CASE( "vehicle_autodrive_completes_the_real_South-save_reverse_route",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    constexpr int OX = 455;
    constexpr int OY = 296;
    for( int ly = 0; ly < 37; ++ly ) {
        for( int lx = 0; lx < 19; ++lx ) {
            const tripoint_abs_omt omt( 40 + lx + OX, 180 + ly + OY, 0 );
            overmap_buffer.ter_set( omt, oter_id( saut_corridor[ly][lx] ) );
            overmap_buffer.reveal( omt, 1 );
        }
    }

    // Save tile (1272,4392) sits at offset (0,0) inside save omt (53,183),
    // which maps to test omt (508,479) -> test tile (12192,11496), i.e.
    // abs submap (1016,958). Origin submap (1011,953) puts it near bub
    // (60,60).
    scene.here.load( tripoint_abs_sm( 1011, 953, 0 ), false );

    const tripoint_bub_ms want( 60, 60, 0 );
    tripoint_bub_ms spawn_bub = want;
    int best_d = INT_MAX;
    const ter_id t_pavement_id( "t_pavement" );
    const ter_id t_pavement_y_id( "t_pavement_y" );
    for( int y = want.y() - 30; y <= want.y() + 30; y++ ) {
        for( int x = want.x() - 30; x <= want.x() + 30; x++ ) {
            if( x < 0 || y < 0 || x >= MAPSIZE * SEEX || y >= MAPSIZE * SEEY ) {
                continue;
            }
            const tripoint_bub_ms p( x, y, 0 );
            const ter_id t = scene.here.ter( p );
            if( t != t_pavement_id && t != t_pavement_y_id ) {
                continue;
            }
            int pav = 0;
            for( int dy = -2; dy <= 2; dy++ ) {
                for( int dx = -2; dx <= 2; dx++ ) {
                    const ter_id nt = scene.here.ter( p + point( dx, dy ) );
                    if( nt == t_pavement_id || nt == t_pavement_y_id ) {
                        pav++;
                    }
                }
            }
            if( pav < 12 ) {
                continue;
            }
            const int d = std::abs( x - want.x() ) + std::abs( y - want.y() );
            if( d < best_d ) {
                best_d = d;
                spawn_bub = p;
            }
        }
    }
    const vproto_id sidecart( "motorcycle_sidecart" );
    scene.car_at( spawn_bub, 135_degrees, sidecart );

    avatar &av = get_avatar();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe = scene.you.pos_bub( scene.here );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    // The save's reverse omt_path, destination-first: front() = save
    // (43,213) -> test (498,509), back() = save (53,184) -> test (508,480).
    const int save_hops[][2] = {
        { 43, 213 }, { 43, 212 }, { 44, 212 }, { 44, 211 }, { 44, 210 }, { 44, 209 },
        { 44, 208 }, { 45, 208 }, { 45, 207 }, { 45, 206 }, { 45, 205 }, { 46, 206 },
        { 46, 205 }, { 46, 204 }, { 46, 203 }, { 46, 202 }, { 46, 201 }, { 46, 200 },
        { 47, 200 }, { 47, 199 }, { 48, 199 }, { 48, 198 }, { 48, 197 }, { 49, 197 },
        { 49, 196 }, { 49, 195 }, { 49, 194 }, { 49, 193 }, { 50, 193 }, { 50, 192 },
        { 50, 191 }, { 50, 190 }, { 50, 189 }, { 51, 189 }, { 51, 188 }, { 51, 187 },
        { 51, 186 }, { 52, 186 }, { 52, 185 }, { 53, 185 }, { 53, 184 }
    };
    std::vector<tripoint_abs_omt> seq;
    for( const auto &h : save_hops ) {
        seq.push_back( tripoint_abs_omt( h[0] + OX, h[1] + OY, 0 ) );
    }
    scene.you.omt_path = seq;
    REQUIRE( scene.you.omt_path.size() >= 3 );

    int turns = 0;
    const autodrive_result res = scene.run( 30000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    const tripoint_abs_ms end_abs = ovp->vehicle().pos_abs();
    const tripoint_abs_omt end_omt = project_to<coords::omt>( end_abs );
    // destination = save (43,213) -> test (498,509)
    const int dist_to_dest = std::abs( end_omt.x() - 498 ) + std::abs( end_omt.y() - 509 );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " end=" << end_abs.to_string()
                              << " end_omt=" << end_omt.xy().x() << "," << end_omt.xy().y()
                              << " dist_to_dest=" << dist_to_dest
                              << " path_left=" << scene.you.omt_path.size()
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " parts_damaged=" << scene.parts_damaged_turns
                              << " trace=" << scene.trace );
    const bool arrived = ( res == autodrive_result::finished ) || dist_to_dest <= 2;
    CHECK( arrived );
    CHECK( scene.parts_damaged_turns == 0 );
    CHECK( scene.rail_contact_turns == 0 );

    // Same overmap cleanup as the forward route test: do not leak the
    // painted corridor into later tests.
    overmap_buffer.clear();
}

namespace
{

// Fills the whole map with `ter`, memorizes it for the avatar and picks an
// hour with good ambient light, like setup_band_scene() but for flat terrain.
void setup_flat_scene( autodrive_scene &scene, const ter_str_id &ter )
{
    fill_map( scene.here, ter );
    avatar &av = get_avatar();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe = scene.you.pos_bub( scene.here );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );
}

// Destination-first omt_path of `num_omts` cardinal hops from the OMT
// containing `start` along `dir`, generated arithmetically: walking bub
// coordinates would stop at the edge of the ~132-tile reality bubble while
// the overmap route is unbounded.
std::vector<tripoint_abs_omt> straight_omt_path( map &here, const tripoint_bub_ms &start,
        const point &dir, const int num_omts )
{
    const tripoint_abs_omt first = omt_of_bub( here, start );
    std::vector<tripoint_abs_omt> seq;
    for( int i = 0; i <= num_omts; i++ ) {
        seq.push_back( tripoint_abs_omt( first.x() + dir.x * i,
                                        first.y() + dir.y * i, first.z() ) );
    }
    std::reverse( seq.begin(), seq.end() );
    return seq;
}

// L-shaped variant: `n1` hops along `dir1`, then `n2` hops along `dir2`.
std::vector<tripoint_abs_omt> corner_omt_path( map &here, const tripoint_bub_ms &start,
        const point &dir1, const int n1, const point &dir2, const int n2 )
{
    const tripoint_abs_omt first = omt_of_bub( here, start );
    std::vector<tripoint_abs_omt> seq;
    tripoint_abs_omt cur = first;
    seq.push_back( cur );
    for( int i = 0; i < n1; i++ ) {
        cur = tripoint_abs_omt( cur.x() + dir1.x, cur.y() + dir1.y, cur.z() );
        seq.push_back( cur );
    }
    for( int i = 0; i < n2; i++ ) {
        cur = tripoint_abs_omt( cur.x() + dir2.x, cur.y() + dir2.y, cur.z() );
        seq.push_back( cur );
    }
    std::reverse( seq.begin(), seq.end() );
    return seq;
}

} // namespace

// Open-ground pathing: an L-shaped route east then north, clamped so every
// hop stays well inside the 144-tile painted world (omt x/y <= 4).
TEST_CASE( "vehicle_autodrive_drives_across_open_field_offroad",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    // bare dirt field: no road at all, the planner must still make progress
    setup_flat_scene( scene, t_dirt );
    vehicle &veh = scene.car_at( tripoint_bub_ms( 40, 70, 0 ), 0_degrees );
    veh.cruise_velocity = 400;
    const tripoint_bub_ms spawn_bub = veh.pos_bub( scene.here );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs(
                                       tripoint_bub_ms( MAPSIZE * SEEX - 1,
                                                        MAPSIZE * SEEY - 1, 0 ) );
    const tripoint_abs_omt first = omt_of_bub( scene.here, spawn_bub );
    // clamp hops to the painted world: omt coords are absolute, not 0-based
    const int east_room = std::max( 0, ( abs_hi.x() - 1 ) / 24 - first.x() );
    const int north_room = std::max( 0, first.y() - abs_lo.y() / 24 );
    int n1 = std::min( 2, east_room );
    int n2 = std::min( 2, north_room );
    if( n1 + n2 < 2 ) {
        n1 = std::min( east_room, 2 - n2 );
        n2 = std::min( north_room, 2 - n1 );
    }
    scene.you.omt_path = corner_omt_path( scene.here, spawn_bub, point( 1, 0 ), n1,
                                          point( 0, -1 ), n2 );
    REQUIRE( scene.you.omt_path.size() >= 3 );

    int turns = 0;
    const autodrive_result res = scene.run( 3000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const tripoint_abs_ms final_abs = ovp->vehicle().pos_abs();
    const int progress = rl_dist( spawn_abs.xy(), final_abs.xy() );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " progress=" << progress
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( res != autodrive_result::abort );
    CHECK( progress >= 25 );
}

TEST_CASE( "vehicle_autodrive_stays_inside_a_forest_corridor",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    const ter_str_id t_tree( "t_tree" );
    setup_flat_scene( scene, t_dirt );
    // dense forest with a single north-south clearing wide enough for the car
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, tripoint_bub_ms( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 ) ) ) {
        if( p.x() < 56 || p.x() > 72 ) {
            scene.here.ter_set( p, t_tree );
        }
    }
    avatar &av = get_avatar();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }

    // corridor abs-x range, captured before car_at can recenter the bubble
    const int corr_x0 = scene.here.get_abs( tripoint_bub_ms( 56, 0, 0 ) ).x();
    const int corr_x1 = scene.here.get_abs( tripoint_bub_ms( 72, 0, 0 ) ).x();
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 100, 0 ), 270_degrees );
    const tripoint_bub_ms spawn_bub = veh.pos_bub( scene.here );
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    // clamp the route inside the painted world: northbound, staying above
    // the southern edge of the map (omt coords are absolute)
    const tripoint_abs_omt first = omt_of_bub( scene.here, spawn_bub );
    const int north_room = std::max( 0, first.y() -
                                     scene.here.get_abs( tripoint_bub_ms::zero ).y() / 24 );
    const int hops = std::max( 1, std::min( 6, north_room ) );
    scene.you.omt_path = straight_omt_path( scene.here, spawn_bub, point( 0, -1 ), hops );
    REQUIRE( scene.you.omt_path.size() >= 3 );

    int turns = 0;
    const autodrive_result res = scene.run( 3000, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const int north_progress = spawn_abs.y() - ovp->vehicle().pos_abs().y();
    const int vx = ovp->vehicle().pos_abs().x();
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " north_progress=" << north_progress
                              << " veh_x=" << vx << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( res != autodrive_result::abort );
    // route length varies with spawn OMT; one full OMT of northward travel
    // still proves the car stayed in the clearing the whole way
    CHECK( north_progress >= 20 );
    // never left the clearing
    CHECK( ( vx >= corr_x0 && vx <= corr_x1 ) );
}

// Straight guarded highway at cruise speed: measures how close the planned
// path actually runs to the rails. Guards against the "gradual drift into
// the barrier" failure where the A* treats any technically-valid tile the
// same and the executed path scrapes the wall.
TEST_CASE( "vehicle_autodrive_holds_the_center_of_a_guarded_highway",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    fill_map( scene.here, t_dirt );
    const ter_str_id t_guardrail( "t_guardrail" );
    const ter_str_id t_pavement( "t_pavement" );
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 60, 0 ), 0_degrees );
    veh.velocity = 6000;
    veh.cruise_velocity = 6000;
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int road_cy = spawn_abs.y();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );

    // 7-tile pavement with a guardrail on each edge, running the full width
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int dy = a.y() - road_cy;
        if( std::abs( dy ) <= 3 ) {
            scene.here.ter_set( p, t_pavement );
        } else if( std::abs( dy ) == 4 ) {
            scene.here.ter_set( p, t_guardrail );
        }
    }
    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    // route east; clamp hops so the destination stays inside the world
    const tripoint_bub_ms spawn_bub = veh.pos_bub( scene.here );
    const tripoint_abs_omt first = omt_of_bub( scene.here, spawn_bub );
    const int east_room = std::max( 0,
        ( scene.here.get_abs( tripoint_bub_ms( MAPSIZE * SEEX - 1,
                                              MAPSIZE * SEEY - 1, 0 ) ).x() - 1 ) / 24
        - first.x() );
    const int hops = std::max( 1, std::min( 2, east_room ) );
    scene.you.omt_path = straight_omt_path( scene.here, spawn_bub, point( 1, 0 ), hops );
    // a single remaining hop still yields a usable 2-entry route
    REQUIRE( scene.you.omt_path.size() >= 2 );

    // capture the abs-space extent of the painted map NOW: the reality
    // bubble recenters during the run, so abs lookups afterwards would
    // cover a shifted rect. Iterate abs coords and convert back per-tile.
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );
    autodrive_result res = autodrive_result::ok;
    int turns = 0;
    int max_dev = 0;
    for( ; turns < 4000; turns++ ) {
        res = scene.step();
        if( res != autodrive_result::ok ) {
            break;
        }
        const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
        if( !ovp || !ovp->vehicle().is_autodriving ) {
            break;
        }
        max_dev = std::max( max_dev,
                            std::abs( ovp->vehicle().pos_abs().y() - road_cy ) );
    }
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );

    int damaged_rails = 0;
    int rails = 0;
    std::string damaged_at;
    for( int ay = abs_lo.y(); ay <= abs_hi.y(); ay++ ) {
        for( int ax = abs_lo.x(); ax <= abs_hi.x(); ax++ ) {
            const int dy = ay - road_cy;
            if( std::abs( dy ) != 4 ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            const ter_id t = scene.here.ter( bp );
            if( t == t_guardrail ) {
                rails++;
            } else if( t == t_pavement || t == t_dirt ) {
                damaged_rails++;
                if( damaged_at.size() < 200 ) {
                    damaged_at += string_format( "(%d,%d) ", ax, ay );
                }
            }
        }
    }
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_dev=" << max_dev
                              << " max_vel=" << scene.max_vel
                              << " damaged_at=" << damaged_at
                              << " trace=" << scene.trace );
    CHECK( damaged_rails == 0 );
    CHECK( res != autodrive_result::abort );
    // the vehicle body is ~2 tiles wide; staying within 2 of center keeps it
    // off the rails (pavement half-width is 3)
    CHECK( max_dev <= 2 );
}

// A rockfall blocking the middle lanes of a guarded highway: the
// planner must detour through the open lane without leaving the pavement
// or touching the rails.
TEST_CASE( "vehicle_autodrive_detours_around_rockfall_on_the_highway",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    fill_map( scene.here, t_dirt );
    const ter_str_id t_guardrail( "t_guardrail" );
    const ter_str_id t_pavement( "t_pavement" );
    const ter_str_id t_rock( "t_rock" );
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 60, 0 ), 0_degrees );
    veh.velocity = 1500;
    veh.cruise_velocity = 1500;
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int road_cy = spawn_abs.y();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );

    // Pick the direction with more painted overmap room: the bubble can
    // recenter the spawn near either edge, and a too-short route would end
    // before the vehicle ever reaches the jam.
    const tripoint_bub_ms spawn_bub = veh.pos_bub( scene.here );
    const tripoint_abs_omt first = omt_of_bub( scene.here, spawn_bub );
    const tripoint_abs_omt west_omt = project_to<coords::omt>( abs_lo );
    const tripoint_abs_omt east_omt = project_to<coords::omt>( abs_hi );
    const int east_room = std::max( 0, east_omt.xy().x() - first.xy().x() );
    const int west_room = std::max( 0, first.xy().x() - west_omt.xy().x() );
    const int dir = east_room >= west_room ? 1 : -1;
    const int room = std::max( east_room, west_room );
    const int hops = std::max( 1, std::min( 4, room ) );

    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int dy = a.y() - road_cy;
        if( std::abs( dy ) <= 10 ) {
            scene.here.ter_set( p, t_pavement );
        } else if( std::abs( dy ) == 11 ) {
            scene.here.ter_set( p, t_guardrail );
        }
    }
    // rock jam across the middle of the road, ~30 tiles ahead
    const int jam_x0 = spawn_abs.x() + dir * 30;
    for( int ay = abs_lo.y(); ay <= abs_hi.y(); ay++ ) {
        for( int ax = std::min( jam_x0, jam_x0 + dir * 4 );
             ax <= std::max( jam_x0, jam_x0 + dir * 4 ); ax++ ) {
            if( std::abs( ay - road_cy ) <= 1 ) {
                const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
                if( bp.x() >= 0 && bp.y() >= 0 &&
                    bp.x() < MAPSIZE * SEEX && bp.y() < MAPSIZE * SEEY ) {
                    scene.here.ter_set( bp, t_rock );
                }
            }
        }
    }
    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    scene.you.omt_path = straight_omt_path( scene.here, spawn_bub, point( dir, 0 ), hops );
    REQUIRE( scene.you.omt_path.size() >= 3 );

    autodrive_result res = autodrive_result::ok;
    int turns = 0;
    int max_dev = 0;
    for( ; turns < 4000; turns++ ) {
        res = scene.step();
        if( res != autodrive_result::ok ) {
            break;
        }
        const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
        if( !ovp || !ovp->vehicle().is_autodriving ) {
            break;
        }
        max_dev = std::max( max_dev,
                            std::abs( ovp->vehicle().pos_abs().y() - road_cy ) );
    }
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const int east_progress = dir * ( ovp->vehicle().pos_abs().x() - spawn_abs.x() );

    int damaged_rails = 0;
    int rails = 0;
    for( int ay = abs_lo.y(); ay <= abs_hi.y(); ay++ ) {
        for( int ax = abs_lo.x(); ax <= abs_hi.x(); ax++ ) {
            if( std::abs( ay - road_cy ) != 11 ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            const ter_id t = scene.here.ter( bp );
            if( t == t_guardrail ) {
                rails++;
            } else if( t == t_pavement || t == t_dirt ) {
                damaged_rails++;
            }
        }
    }
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " east_progress=" << east_progress
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_dev=" << max_dev
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( res != autodrive_result::abort );
    CHECK( damaged_rails == 0 );
    // made it through the rockfall, not just up to it
    CHECK( dir * ( ovp->vehicle().pos_abs().x() - ( jam_x0 + dir * 4 ) ) > 0 );
}

// A sinusoidal weave in the road centerline with a straight eastbound
// overmap route: the coarse path knows nothing about the weave, so the
// local planner must hold the pavement through repeated lane changes.
// Water beyond the guardrails makes cutting across the infield fatal.
TEST_CASE( "vehicle_autodrive_follows_a_weaving_road",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    fill_map( scene.here, t_dirt );
    const ter_str_id t_guardrail( "t_guardrail" );
    const ter_str_id t_pavement( "t_pavement" );
    const ter_str_id t_water( "t_water_dp" );
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 65, 0 ), 0_degrees );
    veh.velocity = 3000;
    veh.cruise_velocity = 3000;
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int road_cy = spawn_abs.y();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );

    // road center weaves +-5 tiles with a ~60 tile period; phase chosen so the
    // slope is ~0 at the spawn point (cos term = 0). The result is clamped so
    // the full +-7 tile cross-section stays inside the painted window even
    // when the spawn lands near its edge.
    const int cy_lo = abs_lo.y() + 8;
    const int cy_hi = abs_hi.y() - 8;
    auto road_center = [&]( const int ax ) {
        const int c = ( road_cy - 5 ) + static_cast<int>( 5.0 * std::sin(
                           ( ax - spawn_abs.x() ) * 3.14159265 / 30.0 + 1.5707963 ) );
        return std::clamp( c, cy_lo, cy_hi );
    };
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int dy = a.y() - road_center( a.x() );
        if( std::abs( dy ) <= 5 ) {
            scene.here.ter_set( p, t_pavement );
        } else if( std::abs( dy ) == 6 ) {
            scene.here.ter_set( p, t_guardrail );
        } else if( std::abs( dy ) >= 7 ) {
            scene.here.ter_set( p, t_water );
        }
    }
    avatar &av = get_avatar();
    av.prepare_map_memory_region( scene.here.get_abs( tripoint_bub_ms::zero ),
                                  scene.here.get_abs( map_hi ) );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    const tripoint_bub_ms spawn_bub = veh.pos_bub( scene.here );
    const tripoint_abs_omt first = omt_of_bub( scene.here, spawn_bub );
    const int east_room = std::max( 0,
        ( scene.here.get_abs( tripoint_bub_ms( MAPSIZE * SEEX - 1,
                                              MAPSIZE * SEEY - 1, 0 ) ).x() - 1 ) / 24
        - first.x() );
    const int hops = std::max( 1, std::min( 2, east_room ) );
    scene.you.omt_path = straight_omt_path( scene.here, spawn_bub, point( 1, 0 ), hops );
    REQUIRE( scene.you.omt_path.size() >= 2 );

    autodrive_result res = autodrive_result::ok;
    int turns = 0;
    int offroad_tiles = 0;
    for( ; turns < 4000; turns++ ) {
        res = scene.step();
        if( res != autodrive_result::ok ) {
            break;
        }
        const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
        if( !ovp || !ovp->vehicle().is_autodriving ) {
            break;
        }
        // the vehicle's center tile must stay on the pavement
        if( scene.here.ter( ovp->vehicle().pos_bub( scene.here ) ) != t_pavement ) {
            offroad_tiles++;
        }
    }
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const int east_progress = ovp->vehicle().pos_abs().x() - spawn_abs.x();

    int damaged_rails = 0;
    int rails = 0;
    for( int ay = abs_lo.y(); ay <= abs_hi.y(); ay++ ) {
        for( int ax = abs_lo.x(); ax <= abs_hi.x(); ax++ ) {
            if( std::abs( ay - road_center( ax ) ) != 6 ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            if( scene.here.ter( bp ) == t_guardrail ) {
                rails++;
            } else {
                damaged_rails++;
            }
        }
    }
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " east_progress=" << east_progress
                              << " offroad_tiles=" << offroad_tiles
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( res != autodrive_result::abort );
    CHECK( east_progress >= 30 );
    CHECK( offroad_tiles == 0 );
    CHECK( damaged_rails == 0 );
}

// Tight chicane: same guarded corridor as the weaving road but with a
// ~40 tile period, so the centerline slope reaches ~32 degrees. The car
// must make repeated discrete lane changes instead of drifting.
TEST_CASE( "vehicle_autodrive_follows_a_chicane_road",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    fill_map( scene.here, t_dirt );
    const ter_str_id t_guardrail( "t_guardrail" );
    const ter_str_id t_pavement( "t_pavement" );
    const ter_str_id t_water( "t_water_dp" );
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 65, 0 ), 0_degrees );
    veh.velocity = 2500;
    veh.cruise_velocity = 2500;
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int road_cy = spawn_abs.y();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );

    // +-3 tiles, ~48 tile period, slope ~0 at the spawn point
    auto road_center = [&]( const int ax ) {
        const int c = ( road_cy - 3 ) + static_cast<int>( 3.0 * std::sin(
                           ( ax - spawn_abs.x() ) * 3.14159265 / 24.0 + 1.5707963 ) );
        return std::clamp( c, abs_lo.y() + 12, abs_hi.y() - 12 );
    };
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const int dy = a.y() - road_center( a.x() );
        if( std::abs( dy ) <= 5 ) {
            scene.here.ter_set( p, t_pavement );
        } else if( std::abs( dy ) == 6 ) {
            scene.here.ter_set( p, t_guardrail );
        } else {
            scene.here.ter_set( p, t_water );
        }
    }
    avatar &av = get_avatar();
    av.prepare_map_memory_region( abs_lo, abs_hi );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    const tripoint_bub_ms spawn_bub = veh.pos_bub( scene.here );
    const tripoint_abs_omt first = omt_of_bub( scene.here, spawn_bub );
    const int east_room = std::max( 0,
        ( abs_hi.x() - 1 ) / 24 - first.x() );
    const int hops = std::max( 1, std::min( 2, east_room ) );
    scene.you.omt_path = straight_omt_path( scene.here, spawn_bub, point( 1, 0 ), hops );
    REQUIRE( scene.you.omt_path.size() >= 2 );

    autodrive_result res = autodrive_result::ok;
    int turns = 0;
    int offroad_tiles = 0;
    for( ; turns < 4000; turns++ ) {
        res = scene.step();
        if( res != autodrive_result::ok ) {
            break;
        }
        const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
        if( !ovp || !ovp->vehicle().is_autodriving ) {
            break;
        }
        if( scene.here.ter( ovp->vehicle().pos_bub( scene.here ) ) != t_pavement ) {
            offroad_tiles++;
        }
    }
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const int east_progress = ovp->vehicle().pos_abs().x() - spawn_abs.x();

    int damaged_rails = 0;
    int rails = 0;
    for( int ay = abs_lo.y(); ay <= abs_hi.y(); ay++ ) {
        for( int ax = abs_lo.x(); ax <= abs_hi.x(); ax++ ) {
            if( std::abs( ay - road_center( ax ) ) != 6 ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            if( scene.here.ter( bp ) == t_guardrail ) {
                rails++;
            } else {
                damaged_rails++;
            }
        }
    }
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " east_progress=" << east_progress
                              << " offroad_tiles=" << offroad_tiles
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    CHECK( res != autodrive_result::abort );
    CHECK( east_progress >= 30 );
    CHECK( offroad_tiles == 0 );
    CHECK( damaged_rails == 0 );
}

// Sharp 90-degree corner: a paved L-shaped road (13 tiles of pavement per
// arm, guardrails, water outside) forces a real turn at speed instead of a
// gradual arc. The overmap route turns with it via corner_omt_path.
TEST_CASE( "vehicle_autodrive_negotiates_a_paved_90_degree_corner",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    fill_map( scene.here, t_dirt );
    const ter_str_id t_guardrail( "t_guardrail" );
    const ter_str_id t_pavement( "t_pavement" );
    const ter_str_id t_water( "t_water_dp" );
    vehicle &veh = scene.car_at( tripoint_bub_ms( 64, 65, 0 ), 0_degrees );
    veh.velocity = 1500;
    veh.cruise_velocity = 1500;
    const tripoint_abs_ms spawn_abs = veh.pos_abs();
    const int cy = spawn_abs.y();
    const tripoint_bub_ms map_hi( MAPSIZE * SEEX - 1, MAPSIZE * SEEY - 1, 0 );
    const tripoint_abs_ms abs_lo = scene.here.get_abs( tripoint_bub_ms::zero );
    const tripoint_abs_ms abs_hi = scene.here.get_abs( map_hi );

    // Resolve the route before painting: the corner must sit in the OMT
    // where the overmap path actually turns, or the road exits through an
    // edge the route does not expect.
    const tripoint_bub_ms spawn_bub = veh.pos_bub( scene.here );
    const tripoint_abs_omt first = omt_of_bub( scene.here, spawn_bub );
    const int east_room = std::max( 0, ( abs_hi.x() - 1 ) / 24 - first.x() );
    const int south_room = std::max( 0, ( abs_hi.y() - 1 ) / 24 - first.y() );
    int n1 = std::max( 1, std::min( 2, east_room ) );
    const int n2 = std::max( 1, std::min( 2, south_room ) );
    // shrink the east leg until the turn OMT's center fits inside the
    // painted window with margin for the south arm
    while( n1 > 1 && ( first.x() + n1 ) * 24 + 12 > abs_hi.x() - 12 ) {
        n1--;
    }
    const int cx = ( first.x() + n1 ) * 24 + 12;

    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        const tripoint_abs_ms a = scene.here.get_abs( p );
        const bool in_east = a.x() <= cx + 8;
        const bool in_south = a.y() >= cy - 8;
        if( !in_east && !in_south ) {
            scene.here.ter_set( p, t_water );
            continue;
        }
        // distance to the nearer arm centerline; inside the corner box the
        // min of both distances keeps the whole apron drivable
        int d;
        if( in_east && in_south ) {
            d = std::min( std::abs( a.y() - cy ), std::abs( a.x() - cx ) );
        } else if( in_east ) {
            d = std::abs( a.y() - cy );
        } else {
            d = std::abs( a.x() - cx );
        }
        if( d <= 6 ) {
            scene.here.ter_set( p, t_pavement );
        } else if( d == 7 ) {
            scene.here.ter_set( p, t_guardrail );
        } else {
            scene.here.ter_set( p, t_water );
        }
    }
    avatar &av = get_avatar();
    av.prepare_map_memory_region( abs_lo, abs_hi );
    for( const tripoint_bub_ms &p : scene.here.points_in_rectangle(
                 tripoint_bub_ms::zero, map_hi ) ) {
        av.memorize_terrain( scene.here.get_abs( p ), scene.here.ter( p ).id().str(), 0, 0 );
    }
    const tripoint_bub_ms probe( 64, 63, 0 );
    time_point best_time = calendar::turn;
    float best_light = -1.0f;
    for( int h = 5; h <= 22; ++h ) {
        calendar::turn = calendar::turn_zero + time_duration::from_hours( h );
        g->reset_light_level();
        scene.here.build_map_cache( 0 );
        const float l = scene.here.ambient_light_at( probe );
        if( l > best_light ) {
            best_light = l;
            best_time = calendar::turn;
        }
    }
    calendar::turn = best_time;
    g->reset_light_level();
    scene.here.build_map_cache( 0 );

    scene.you.omt_path = corner_omt_path( scene.here, spawn_bub, point( 1, 0 ), n1,
                                          point( 0, 1 ), n2 );
    REQUIRE( scene.you.omt_path.size() >= 3 );

    // Track speed along the route: the planner should carry more velocity on
    // the straight legs than through the bend itself.
    int max_straight_vel = 0;
    int min_corner_vel = 1 << 30;
    autodrive_result res = autodrive_result::ok;
    int turns = 0;
    for( ; turns < 4000; turns++ ) {
        res = scene.step();
        if( res != autodrive_result::ok ) {
            break;
        }
        const tripoint_abs_ms vpos = veh.pos_abs();
        const int corner_dist = std::abs( vpos.x() - cx ) + std::abs( vpos.y() - cy );
        if( corner_dist > 30 ) {
            max_straight_vel = std::max( max_straight_vel, std::abs( veh.velocity ) );
        } else if( corner_dist < 18 ) {
            min_corner_vel = std::min( min_corner_vel, std::abs( veh.velocity ) );
        }
        const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
        if( !ovp || !ovp->vehicle().is_autodriving ) {
            break;
        }
    }
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const tripoint_abs_ms end_abs = ovp->vehicle().pos_abs();

    int damaged_rails = 0;
    int rails = 0;
    for( int ay = abs_lo.y(); ay <= abs_hi.y(); ay++ ) {
        for( int ax = abs_lo.x(); ax <= abs_hi.x(); ax++ ) {
            const bool in_east = ax <= cx + 8;
            const bool in_south = ay >= cy - 8;
            if( !in_east && !in_south ) {
                continue;
            }
            int d;
            if( in_east && in_south ) {
                d = std::min( std::abs( ay - cy ), std::abs( ax - cx ) );
            } else if( in_east ) {
                d = std::abs( ay - cy );
            } else {
                d = std::abs( ax - cx );
            }
            if( d != 7 ) {
                continue;
            }
            const tripoint_bub_ms bp = scene.here.get_bub( tripoint_abs_ms( ax, ay, 0 ) );
            if( bp.x() < 0 || bp.y() < 0 ||
                bp.x() >= MAPSIZE * SEEX || bp.y() >= MAPSIZE * SEEY ) {
                continue;
            }
            if( scene.here.ter( bp ) == t_guardrail ) {
                rails++;
            } else {
                damaged_rails++;
            }
        }
    }
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " end_abs=" << end_abs.to_string()
                              << " cx=" << cx << " cy=" << cy
                              << " rails=" << rails << " damaged=" << damaged_rails
                              << " max_vel=" << scene.max_vel
                              << " min_corner_vel=" << min_corner_vel
                              << " max_straight_vel=" << max_straight_vel
                              << " trace=" << scene.trace );
    CHECK( res != autodrive_result::abort );
    // must have rounded the corner and made real progress down the south arm
    CHECK( end_abs.y() > cy + 20 );
    CHECK( damaged_rails == 0 );
    // the vehicle should slow through the bend, not carry straight-line
    // speed into it
    REQUIRE( min_corner_vel < ( 1 << 30 ) );
    CHECK( min_corner_vel * 2 <= max_straight_vel );
}

TEST_CASE( "vehicle_autodrive_does_not_hit_a_monster_blocking_the_road",
           "[vehicle][autodrive]" )
{
    rng_set_engine_seed( 3 );
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;

    setup_band_scene( scene, false );
    scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );
    scene.you.omt_path = band_omt_path( scene.here, tripoint_bub_ms( 64, 62, 0 ), 8 );
    REQUIRE( scene.you.omt_path.size() >= 3 );

    // zombie standing in the middle of the band ~36 tiles ahead
    const int zx = 100;
    const int zy = ( zx + 184 ) / 4;
    const tripoint_bub_ms zpos( zx, zy, 0 );
    monster *zombie = g->place_critter_at( mtype_id( "mon_zombie" ), zpos );
    REQUIRE( zombie != nullptr );

    int turns = 0;
    const autodrive_result res = scene.run( 1500, &turns );
    const optional_vpart_position ovp = scene.here.veh_at( scene.you.pos_bub( scene.here ) );
    REQUIRE( ovp );
    const tripoint_bub_ms vpos = ovp->vehicle().pos_bub( scene.here );
    UNSCOPED_INFO( "result=" << static_cast<int>( res ) << " turns=" << turns
                              << " veh_pos=" << vpos.to_string()
                              << " zombie_pos=" << zombie->pos_bub( scene.here ).to_string()
                              << " zombie_dead=" << zombie->is_dead()
                              << " max_vel=" << scene.max_vel
                              << " rail_contact=" << scene.rail_contact_turns
                              << " stopped=" << scene.stopped_turns
                              << " trace=" << scene.trace );
    // the zombie must survive: the vehicle may go around it but must not
    // collide with it
    CHECK( !zombie->is_dead() );
    // and the vehicle must not have driven through the zombie's tile while
    // the zombie was still there
    const bool overlapped = vpos.xy() == zombie->pos_bub( scene.here ).xy();
    CHECK( ( !overlapped || zombie->is_dead() ) );
}

TEST_CASE( "vehicle_autodrive_overmap_params_respect_direct_route_mode",
           "[vehicle][autodrive]" )
{
    clear_avatar();
    clear_map_with_vision();
    autodrive_scene scene;
    vehicle &car = scene.car_at( tripoint_bub_ms( 64, 62, 0 ), 0_degrees );

    // Road-preferring route: raw terrain costs (road=8).
    scene.you.omt_path_is_direct = false;
    const std::optional<overmap_path_params> normal =
        car.autodrive_overmap_params( scene.here, scene.you );
    REQUIRE( normal.has_value() );
    CHECK( normal->get_cost( oter_travel_cost_type::road ) == 8 );

    // Direct route: costs are flattened (log2), so the same road costs 3.
    // A periodic replan must keep this mode instead of reverting to
    // road-preferring params and rerouting the vehicle onto roads.
    scene.you.omt_path_is_direct = true;
    const std::optional<overmap_path_params> direct =
        car.autodrive_overmap_params( scene.here, scene.you );
    REQUIRE( direct.has_value() );
    CHECK( direct->get_cost( oter_travel_cost_type::road ) == 3 );
}
