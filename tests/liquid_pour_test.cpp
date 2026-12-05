#include "cata_catch.h"
#include "cata_scope_helpers.h"
#include "character.h"
#include "enums.h"
#include "game.h"
#include "item.h"
#include "item_factory.h"
#include "item_location.h"
#include "map.h"
#include "avatar.h"
#include "map_helpers.h"
#include "messages.h"
#include "output.h"
#include "player_helpers.h"
#include "type_id.h"

// Pouring liquid into a container that is already full of the *same* liquid
// must report NO_SPACE ("filled to brim" / "can't hold any more"), not
// ANOTHER_LIQUID_INSIDE ("won't hold") - the latter only applies when the
// pocket contents can't combine with the poured liquid at all.

TEST_CASE( "liquid_pour_full_container_reports_space_not_wrong_liquid",
           "[liquid][pour]" )
{
    clear_avatar();
    clear_map_without_vision();
    Messages::clear_messages();

    avatar &p = get_avatar();

    const itype_id container_id( "test_watertight_open_sealed_container_1L" );
    const itype_id liquid_id( "water_clean" );

    SECTION( "full of same liquid" )
    {
        item container( container_id );
        item source( liquid_id );
        source.charges = 4; // 1L of 250ml charges

        CHECK( container.fill_with( source, 4 ) == 4 );
        REQUIRE( container.has_item_with( [ &liquid_id ]( const item & it ) {
            return it.typeId() == liquid_id;
        } ) );

        item probe( liquid_id );
        probe.charges = 4;

        rem_cap_return err = rem_cap_return::SUCCESS;
        const int cap = container.get_remaining_capacity_for_liquid( probe, false, &err );
        CHECK( cap == 0 );
        // Regression: was ANOTHER_LIQUID_INSIDE ("won't hold"), which also
        // suppressed the "filled to brim" message in Character::pour_into.
        CHECK( err == rem_cap_return::NO_SPACE );
    }

    SECTION( "full of different liquid" )
    {
        item container( container_id );
        item murky( itype_id( "water" ) );
        murky.charges = 4;
        CHECK( container.fill_with( murky, 4 ) == 4 );

        item probe( liquid_id );
        probe.charges = 4;
        rem_cap_return err = rem_cap_return::SUCCESS;
        container.get_remaining_capacity_for_liquid( probe, false, &err );
        CHECK( err == rem_cap_return::ANOTHER_LIQUID_INSIDE );
    }

    SECTION( "pour_into on full same-liquid container says brim, not won't hold" )
    {
        const tripoint_bub_ms container_pos = p.pos_bub() + tripoint::east;
        get_map().add_item_or_charges( container_pos, item( container_id ) );
        map_stack items_at = get_map().i_at( container_pos );
        REQUIRE( !items_at.empty() );
        item &container = items_at.only_item();

        item source( liquid_id );
        source.charges = 4;
        CHECK( container.fill_with( source, 4 ) == 4 );

        item pour_src( liquid_id );
        pour_src.charges = 1;

        item_location loc( map_cursor( container_pos ), &container );

        Messages::clear_messages();
        p.pour_into( loc, pour_src, false, false );

        bool saw_wont_hold = false;
        bool saw_brim_or_full = false;
        for( const auto &msg : Messages::recent_messages( Messages::size() ) ) {
            const std::string &text = msg.second;
            if( text.find( "won't hold" ) != std::string::npos ) {
                saw_wont_hold = true;
            }
            if( text.find( "brim" ) != std::string::npos ||
                text.find( "can't hold any more" ) != std::string::npos ) {
                saw_brim_or_full = true;
            }
        }
        CHECK_FALSE( saw_wont_hold );
        CHECK( saw_brim_or_full );
    }
}
