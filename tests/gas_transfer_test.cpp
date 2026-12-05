#include "activity_actor_definitions.h"
#include "avatar.h"
#include "calendar.h"
#include "cata_catch.h"
#include "character.h"
#include "game.h"
#include "item.h"
#include "item_location.h"
#include "map.h"
#include "player_activity.h"
#include "type_id.h"

static const itype_id itype_transfer_pump( "propane_transfer_pump" );
static const itype_id itype_small_propane_tank( "small_propane_tank" );
static const itype_id itype_medium_propane_tank( "medium_propane_tank" );
static const itype_id itype_propane( "propane" );

static void run_transfer( avatar &u, const item_location &pump_loc,
                          const item_location &src_loc, const item_location &dst_loc,
                          int charges_per_pulse = 200 )
{
    u.assign_activity( gas_transfer_activity_actor( pump_loc, src_loc, dst_loc,
                      charges_per_pulse, 1 ) );
    REQUIRE( u.activity );
    for( int turn = 0; turn < 50000 && u.activity; ++turn ) {
        u.activity.do_turn( u );
    }
}

TEST_CASE( "propane_transfer_pump_equalizes_two_same_size_tanks", "[gas_transfer]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    item src_tank( itype_small_propane_tank );
    src_tank.ammo_set( itype_propane, 1000 );
    item dst_tank( itype_small_propane_tank );

    item_location pump_loc = u.i_add( item( itype_transfer_pump ) );
    item_location src_loc = u.i_add( src_tank );
    item_location dst_loc = u.i_add( dst_tank );
    REQUIRE( pump_loc );
    REQUIRE( src_loc );
    REQUIRE( dst_loc );

    // Equal-size tanks equalize at ~500/500: the last half can't be pushed
    // across because the pressure differential vanishes.
    run_transfer( u, pump_loc, src_loc, dst_loc );

    CHECK( !u.activity );
    const int src_left = src_loc->ammo_remaining();
    const int dst_got = dst_loc->ammo_remaining();
    CHECK( src_left + dst_got == 1000 );
    CHECK( src_left >= 440 );
    CHECK( src_left <= 560 );
    CHECK( dst_got >= 440 );
    CHECK( dst_got <= 560 );
}

TEST_CASE( "propane_transfer_pump_big_to_small_fills_the_small_tank", "[gas_transfer]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    item src_tank( itype_medium_propane_tank );
    src_tank.ammo_set( itype_propane, 15000 );
    item dst_tank( itype_small_propane_tank );

    item_location pump_loc = u.i_add( item( itype_transfer_pump ) );
    item_location src_loc = u.i_add( src_tank );
    item_location dst_loc = u.i_add( dst_tank );
    REQUIRE( pump_loc );
    REQUIRE( src_loc );
    REQUIRE( dst_loc );

    // 15000 -> small(3000): pressures equalize near src 12500 / dst 2500,
    // so the small tank ends up almost full while the medium keeps most.
    run_transfer( u, pump_loc, src_loc, dst_loc );

    CHECK( !u.activity );
    const int src_left = src_loc->ammo_remaining();
    const int dst_got = dst_loc->ammo_remaining();
    CHECK( src_left + dst_got == 15000 );
    CHECK( dst_got >= 2250 );
    CHECK( dst_got <= 2750 );
}

TEST_CASE( "propane_transfer_pump_stops_when_pressures_equalize", "[gas_transfer]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    item src_tank( itype_small_propane_tank );
    src_tank.ammo_set( itype_propane, 3000 );
    item dst_tank( itype_small_propane_tank );
    dst_tank.ammo_set( itype_propane, 2900 );

    item_location pump_loc = u.i_add( item( itype_transfer_pump ) );
    item_location src_loc = u.i_add( src_tank );
    item_location dst_loc = u.i_add( dst_tank );
    REQUIRE( pump_loc );
    REQUIRE( src_loc );
    REQUIRE( dst_loc );

    // Nearly equal already: only ~50 charges can move before equalization.
    run_transfer( u, pump_loc, src_loc, dst_loc );

    CHECK( !u.activity );
    CHECK( dst_loc->ammo_remaining() > 2900 );
    CHECK( dst_loc->ammo_remaining() <= 3000 );
    CHECK( src_loc->ammo_remaining() + dst_loc->ammo_remaining() == 5900 );
}
