#include "activity_actor_definitions.h"
#include "avatar.h"
#include "calendar.h"
#include "cata_catch.h"
#include "character.h"
#include "enums.h"
#include "flag.h"
#include "game.h"
#include "item.h"
#include "item_location.h"
#include "map.h"
#include "player_activity.h"
#include "type_id.h"
#include "units.h"
#include "vehicle.h"
#include "vehicle_selector.h"

static const itype_id itype_compressor( "propane_compressor" );
static const itype_id itype_small_tank( "small_propane_tank" );
static const itype_id itype_medium_tank( "medium_propane_tank" );
static const itype_id itype_propane( "propane" );
static const itype_id itype_battery_cell( "heavy_battery_cell" );
static const itype_id itype_battery_ammo( "battery" );
static const itype_id itype_medium_vtank( "medium_pressure_tank" );

static void run_compression( avatar &u, const item_location &pump_loc,
                             const item_location &dst_loc, int gas_per_pulse = 500,
                             int battery_per_pulse = 10 )
{
    u.assign_activity( gas_compressor_activity_actor( pump_loc, dst_loc,
                      gas_per_pulse, battery_per_pulse, 1 ) );
    REQUIRE( u.activity );
    for( int turn = 0; turn < 50000 && u.activity; ++turn ) {
        u.activity.do_turn( u );
    }
}

// Compressor loaded with a battery cell and a donor cylinder, plus receiver.
struct compressor_fixture {
    item_location pump;
    item_location donor;
    item_location battery;
    item_location receiver;
};

static compressor_fixture make_loaded_compressor( avatar &u, int donor_charges,
        int battery_charges = 259 )
{
    compressor_fixture f;
    item tool( itype_compressor );
    item cell( itype_battery_cell );
    cell.ammo_set( itype_battery_ammo, battery_charges );
    item tank( itype_medium_tank );
    tank.ammo_set( itype_propane, donor_charges );
    REQUIRE( tool.put_in( cell, pocket_type::MAGAZINE_WELL ).success() );
    REQUIRE( tool.put_in( tank, pocket_type::MAGAZINE_WELL ).success() );

    f.pump = u.i_add( tool );
    f.receiver = u.i_add( item( itype_small_tank ) );
    REQUIRE( f.pump );
    REQUIRE( f.receiver );

    // Locate the loaded magazine items inside the tool for assertions.
    for( item_pocket *pk : f.pump->get_pockets( []( const item_pocket &p ) {
        return p.is_type( pocket_type::MAGAZINE_WELL );
    } ) ) {
        item *mag = pk->magazine_current();
        REQUIRE( mag != nullptr );
        if( mag->has_flag( flag_GAS_TANK ) ) {
            f.donor = item_location( f.pump, mag );
        } else {
            f.battery = item_location( f.pump, mag );
        }
    }
    REQUIRE( f.donor );
    REQUIRE( f.battery );
    return f;
}

TEST_CASE( "gas_compressor_fills_receiver_and_drains_battery", "[gas_compress]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    compressor_fixture f = make_loaded_compressor( u, 5000 );

    // Receiver small tank (3000) fills up long before the donor (2000 left)
    // or the battery (259 charges) runs out.
    run_compression( u, f.pump, f.receiver );

    CHECK( !u.activity );
    CHECK( f.receiver->ammo_remaining() == 3000 );
    CHECK( f.donor->ammo_remaining() == 2000 );
    CHECK( f.battery->ammo_remaining() == 259 - 60 );
}

TEST_CASE( "gas_compressor_stops_when_battery_dies", "[gas_compress]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    // Receiver is a medium tank (15000) so the small battery runs out first:
    // 259 charges / 50 per pulse = 5 full pulses + one partial, ~3000 gas moved.
    compressor_fixture f = make_loaded_compressor( u, 15000, 259 );
    f.receiver = u.i_add( item( itype_medium_tank ) );
    REQUIRE( f.receiver );

    run_compression( u, f.pump, f.receiver, 500, 50 );

    CHECK( !u.activity );
    CHECK( f.battery->ammo_remaining() == 0 );
    CHECK( f.receiver->ammo_remaining() > 0 );
    CHECK( f.receiver->ammo_remaining() < 15000 );
    CHECK( f.donor->ammo_remaining() + f.receiver->ammo_remaining() == 15000 );
}

TEST_CASE( "gas_compressor_empties_donor_into_large_receiver", "[gas_compress]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    compressor_fixture f = make_loaded_compressor( u, 4000, 2000 );
    // Swap receiver for a medium tank (15000) so donor empties first.
    f.receiver = u.i_add( item( itype_medium_tank ) );
    REQUIRE( f.receiver );

    run_compression( u, f.pump, f.receiver, 500, 10 );

    CHECK( !u.activity );
    CHECK( f.donor->ammo_remaining() == 0 );
    CHECK( f.receiver->ammo_remaining() == 4000 );
}

TEST_CASE( "gas_compressor_fills_a_vehicle_gas_tank", "[gas_compress]" )
{
    avatar &u = get_avatar();
    map &here = get_map();
    u.setpos( here, tripoint_bub_ms::zero );

    vehicle *veh = here.add_vehicle( vproto_id( "none" ), u.pos_bub( here ), 0_degrees, 0,
                                     veh_spawn_status::UNDAMAGED );
    REQUIRE( veh != nullptr );
    REQUIRE( veh->install_part( here, point_rel_ms::zero, vpart_id( "frame" ) ) != -1 );
    const int tank_idx = veh->install_part( here, point_rel_ms::zero,
                                            vpart_id( "medium_pressure_tank" ),
                                            item( itype_medium_tank ) );
    REQUIRE( tank_idx != -1 );

    compressor_fixture f = make_loaded_compressor( u, 5000 );
    item_location veh_tank( vehicle_cursor( *veh, tank_idx ), &veh->part( tank_idx ).get_base() );
    REQUIRE( veh_tank );

    run_compression( u, f.pump, veh_tank, 500, 10 );

    CHECK( !u.activity );
    // Vehicle medium tank (15000) takes all 5000 donor charges.
    CHECK( veh->part( tank_idx ).get_base().ammo_remaining() == 5000 );
    CHECK( f.donor->ammo_remaining() == 0 );
}
