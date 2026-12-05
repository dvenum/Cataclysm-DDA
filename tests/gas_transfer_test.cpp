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

static const itype_id itype_gas_transfer_pump( "gas_transfer_pump" );
static const itype_id itype_small_propane_tank( "small_propane_tank" );
static const itype_id itype_propane( "propane" );

TEST_CASE( "gas_transfer_pump_moves_charges_between_gas_tanks", "[gas_transfer]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    item src_tank( itype_small_propane_tank );
    src_tank.ammo_set( itype_propane, 1000 );
    item dst_tank( itype_small_propane_tank );

    item_location pump_loc = u.i_add( item( itype_gas_transfer_pump ) );
    item_location src_loc = u.i_add( src_tank );
    item_location dst_loc = u.i_add( dst_tank );
    REQUIRE( pump_loc );
    REQUIRE( src_loc );
    REQUIRE( dst_loc );
    REQUIRE( src_loc->ammo_remaining() == 1000 );
    REQUIRE( dst_loc->ammo_remaining() == 0 );

    // 50 charges every 10 turns: 1000 charges need 20 pulses = 200 turns.
    u.assign_activity( gas_transfer_activity_actor( pump_loc, src_loc, dst_loc, 50, 10 ) );
    REQUIRE( u.activity );

    for( int turn = 0; turn < 250 && u.activity; ++turn ) {
        u.activity.do_turn( u );
    }

    CHECK( !u.activity );
    CHECK( src_loc->ammo_remaining() == 0 );
    CHECK( dst_loc->ammo_remaining() == 1000 );
}

TEST_CASE( "gas_transfer_pump_tops_up_a_partially_filled_tank", "[gas_transfer]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    item src_tank( itype_small_propane_tank );
    src_tank.ammo_set( itype_propane, 3000 );
    item dst_tank( itype_small_propane_tank );
    dst_tank.ammo_set( itype_propane, 2900 );

    item_location pump_loc = u.i_add( item( itype_gas_transfer_pump ) );
    item_location src_loc = u.i_add( src_tank );
    item_location dst_loc = u.i_add( dst_tank );
    REQUIRE( pump_loc );
    REQUIRE( src_loc );
    REQUIRE( dst_loc );

    u.assign_activity( gas_transfer_activity_actor( pump_loc, src_loc, dst_loc, 100, 1 ) );
    REQUIRE( u.activity );

    // Destination has room for only 100 charges (3000 capacity).
    for( int turn = 0; turn < 50 && u.activity; ++turn ) {
        u.activity.do_turn( u );
    }

    CHECK( !u.activity );
    CHECK( dst_loc->ammo_remaining() == 3000 );
    CHECK( src_loc->ammo_remaining() == 2900 );
}
