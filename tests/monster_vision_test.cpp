#include <string>

#include "avatar.h"
#include "calendar.h"
#include "cata_catch.h"
#include "coordinates.h"
#include "map.h"
#include "map_helpers.h"
#include "map_helpers_tests.h"
#include "monster.h"
#include "point.h"
#include "type_id.h"

static const efftype_id effect_test_audit_m20a_vision_clamped( "test_audit_m20a_vision_clamped" );

static const ter_str_id ter_t_floor( "t_floor" );

static monster &spawn_and_clear( const tripoint_bub_ms &pos, bool set_floor )
{
    if( set_floor ) {
        get_map().set( pos, ter_t_floor, furn_str_id::NULL_ID() );
    }
    return spawn_test_monster( "mon_zombie", pos );
}

static const time_point midday = calendar::turn_zero + 12_hours;

TEST_CASE( "monsters_should_not_see_through_floors", "[vision]" )
{
    const map &here = get_map();

    calendar::turn = midday;
    clear_map( -2, 1 );
    monster &upper = spawn_and_clear( { 5, 5, 0 }, true );
    monster &adjacent = spawn_and_clear( { 5, 6, 0 }, true );
    monster &distant = spawn_and_clear( { 5, 3, 0 }, true );
    monster &lower = spawn_and_clear( { 5, 5, -1 }, true );
    monster &deep = spawn_and_clear( { 5, 5, -2 }, true );
    monster &sky = spawn_and_clear( { 5, 5, 1 }, false );

    // First check monsters whose vision should be blocked by floors.
    // One intervening floor between monsters.
    CHECK( !upper.sees( here, lower ) );
    CHECK( !lower.sees( here, upper ) );
    // Two intervening floors between monsters.
    CHECK( !upper.sees( here, deep ) );
    CHECK( !deep.sees( here,  upper ) );
    // One intervening floor and an open space between monsters.
    CHECK( !sky.sees( here, lower ) );
    CHECK( !lower.sees( here, sky ) );
    // One intervening floor between monsters, and offset one tile horizontally.
    CHECK( !adjacent.sees( here, lower ) );
    CHECK( !lower.sees( here,  adjacent ) );
    // One intervening floor between monsters, and offset two tiles horizontally.
    CHECK( !distant.sees( here, lower ) );
    CHECK( !lower.sees( here, distant ) );
    // Two intervening floors between monsters, and offset one tile horizontally.
    CHECK( !adjacent.sees( here,  deep ) );
    CHECK( !deep.sees( here, adjacent ) );
    // Two intervening floor between monsters, and offset two tiles horizontally.
    CHECK( !distant.sees( here, deep ) );
    CHECK( !deep.sees( here,  distant ) );

    // Then cases where they should be able to see each other.
    // No floor between monsters
    CHECK( upper.sees( here, sky ) );
    CHECK( sky.sees( here, upper ) );
    // Adjacent monsters.
    CHECK( upper.sees( here, adjacent ) );
    CHECK( adjacent.sees( here, upper ) );
    // distant monsters.
    CHECK( upper.sees( here, distant ) );
    CHECK( distant.sees( here, upper ) );
    // One intervening vertical tile and one intervening horizontal tile.
    CHECK( sky.sees( here, adjacent ) );
    CHECK( adjacent.sees( here, sky ) );
    // One intervening vertical tile and two intervening horizontal tiles.
    CHECK( sky.sees( here, distant ) );
    CHECK( distant.sees( here, sky ) );
}

TEST_CASE( "monster-plan-acquires-the-player-only-within-sight-range", "[monster][vision]" )
{
    calendar::turn = midday;
    clear_map( -2, 1 );
    monster &zombie = spawn_and_clear( { 5, 5, 0 }, true );
    zombie.unset_dest();
    avatar &player = get_avatar();

    // Far beyond a zombie's sight range (vision_day is 30): planning must
    // not lock onto the player.
    get_map().set( tripoint_bub_ms( 5, 50, 0 ), ter_t_floor, furn_str_id::NULL_ID() );
    player.setpos( get_map(), tripoint_bub_ms( 5, 50, 0 ), false );
    zombie.plan( false );
    CHECK( zombie.get_dest() != player.pos_abs() );

    // In plain sight: planning targets the player.
    get_map().set( tripoint_bub_ms( 5, 8, 0 ), ter_t_floor, furn_str_id::NULL_ID() );
    player.setpos( get_map(), tripoint_bub_ms( 5, 8, 0 ), false );
    zombie.unset_dest();
    zombie.plan( false );
    CHECK( zombie.get_dest() == player.pos_abs() );
}

TEST_CASE( "monster-plan-keeps-raw-vision-for-all-seeing-and-infrared", "[monster][vision]" )
{
    calendar::turn = midday;
    clear_map( -2, 1 );
    avatar &player = get_avatar();
    player.setpos( get_map(), tripoint_bub_ms( 5, 25, 0 ), false );

    const auto check_plan = [&player]( const std::string &type, bool should_target ) {
        clear_creatures();
        monster &watcher = spawn_test_monster( type, tripoint_bub_ms( 5, 5, 0 ) );
        watcher.unset_dest();
        watcher.add_effect( effect_test_audit_m20a_vision_clamped, 1_hours );
        REQUIRE( watcher.sight_range( 0 ) == 15 );
        watcher.plan( false );
        if( should_target ) {
            CHECK( watcher.get_dest() == player.pos_abs() );
        } else {
            CHECK( watcher.get_dest() != player.pos_abs() );
        }
    };

    SECTION( "clamped watcher does not reach the player" ) {
        check_plan( "mon_audit_m20a_clamped", false );
    }
    SECTION( "ALL_SEEING ignores the VISION_RANGE enchantment" ) {
        check_plan( "mon_audit_m20a_clamped_all_seeing", true );
    }
    SECTION( "INFRARED_VISION ignores the VISION_RANGE enchantment for the warm player" ) {
        check_plan( "mon_audit_m20a_clamped_infrared", true );
    }
}
