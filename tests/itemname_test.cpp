#include <initializer_list>
#include <set>
#include <string>

#include "calendar.h"
#include "cata_catch.h"
#include "character.h"
#include "color.h"
#include "output.h"
#include "flag.h"
#include "item.h"
#include "options_helpers.h"
#include "player_helpers.h"
#include "pocket_type.h"
#include "ret_val.h"
#include "subbodypart.h"
#include "type_id.h"

static const itype_id itype_9mm( "9mm" );
static const itype_id itype_backpack( "backpack" );
static const itype_id itype_bookplate( "bookplate" );
static const itype_id itype_bootsheath( "bootsheath" );
static const itype_id itype_bottle_plastic( "bottle_plastic" );
static const itype_id itype_butter_test( "butter_test" );
static const itype_id itype_cash_card_test( "cash_card_test" );
static const itype_id itype_charcoal( "charcoal" );
static const itype_id itype_flour( "flour" );
static const itype_id itype_glockmag( "glockmag" );
static const itype_id itype_hammer( "hammer" );
static const itype_id itype_money( "money" );
static const itype_id itype_test_arrow_wood( "test_arrow_wood" );
static const itype_id itype_test_quiver( "test_quiver" );
static const itype_id itype_tunic( "tunic" );
static const itype_id itype_water_clean( "water_clean" );
static const itype_id itype_wrapper( "wrapper" );

static const trait_id trait_HUGE_OK( "HUGE_OK" );
static const trait_id trait_SMALL_OK( "SMALL_OK" );

static std::string gray_separator()
{
    return " " + colorize( ">", c_light_gray ) + " ";
}

TEST_CASE( "item_sizing_display", "[item][iteminfo][display_name][sizing]" )
{
    Character &player_character = get_player_character();
    GIVEN( "player is a normal size" ) {
        player_character.clear_mutations();

        WHEN( "the item is a normal size" ) {
            std::string name = item( itype_bookplate ).display_name();
            THEN( "the item name has no qualifier" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0bookplate" );
            }
        }

        WHEN( "the item is oversized" ) {
            std::string name = item( itype_bootsheath ).display_name();
            THEN( "the item name has no qualifier" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0ankle sheath" );
            }
        }

        WHEN( "the item is undersized" ) {
            item i = item( itype_tunic );
            i.set_flag( flag_UNDERSIZE );
            i.set_flag( flag_FIT );
            std::string name = i.display_name();

            THEN( "we have the correct sizing" ) {
                const item::sizing sizing_level = i.get_sizing( player_character );
                CHECK( sizing_level == item::sizing::small_sized_human_char );
            }

            THEN( "the item name says its too small" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0tunic (too small)" );
            }
        }

    }

    GIVEN( "player is a huge size" ) {
        player_character.clear_mutations();
        player_character.toggle_trait( trait_HUGE_OK );

        WHEN( "the item is a normal size" ) {
            std::string name = item( itype_bookplate ).display_name();
            THEN( "the item name says its too small" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0bookplate (too small)" );
            }
        }

        WHEN( "the item is oversized" ) {
            std::string name = item( itype_bootsheath ).display_name();
            THEN( "the item name has no qualifier" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0ankle sheath" );
            }
        }

        WHEN( "the item is undersized" ) {
            item i = item( itype_tunic );
            i.set_flag( flag_UNDERSIZE );
            i.set_flag( flag_FIT );
            std::string name = i.display_name();

            THEN( "we have the correct sizing" ) {
                const item::sizing sizing_level = i.get_sizing( player_character );
                CHECK( sizing_level == item::sizing::small_sized_big_char );
            }

            THEN( "the item name says its tiny" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0tunic (tiny!)" );
            }
        }

    }

    GIVEN( "player is a small size" ) {
        player_character.clear_mutations();
        player_character.toggle_trait( trait_SMALL_OK );

        WHEN( "the item is a normal size" ) {
            std::string name = item( itype_bookplate ).display_name();
            THEN( "the item name says its too big" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0bookplate (too big)" );
            }
        }

        WHEN( "the item is oversized" ) {
            std::string name = item( itype_bootsheath ).display_name();
            THEN( "the item name has no qualifier" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0ankle sheath (huge!)" );
            }
        }

        WHEN( "the item is undersized" ) {
            item i = item( itype_tunic );
            i.set_flag( flag_UNDERSIZE );
            i.set_flag( flag_FIT );
            std::string name = i.display_name();

            THEN( "we have the correct sizing" ) {
                const item::sizing sizing_level = i.get_sizing( player_character );
                CHECK( sizing_level == item::sizing::small_sized_small_char );
            }

            THEN( "the item name has no qualifier" ) {
                CHECK( name == "<color_c_green>++</color>\u00A0tunic" );
            }
        }
    }
}

TEST_CASE( "display_name_includes_item_contents", "[item][display_name][contents]" )
{
    clear_avatar();

    item arrow( itype_test_arrow_wood, calendar::turn_zero, item::default_charges_tag{} );
    // Arrows are ammo with a default count of 10
    REQUIRE( arrow.is_ammo() );
    REQUIRE( arrow.count() == 10 );

    item quiver( itype_test_quiver );
    // Quivers are not magazines, nor do they have magazines
    REQUIRE_FALSE( quiver.is_magazine() );
    REQUIRE_FALSE( quiver.magazine_current() );
    // But they do have ammo types and can contain ammo
    REQUIRE_FALSE( quiver.ammo_types().empty() );
    REQUIRE( quiver.can_contain( arrow ).success() );

    // Check empty quiver display
    CHECK( quiver.display_name() ==
           "<color_c_green>++</color>\u00A0"
           "test quiver [0]" );

    // Insert one arrow
    quiver.put_in( arrow, pocket_type::CONTAINER );
    // Expect 1 arrow remaining and displayed
    CHECK( quiver.ammo_remaining( ) == 10 );
    std::string const arrow_color = get_tag_from_color( arrow.color_in_inventory() );
    std::string const color_end_tag = "</color>";
    CHECK( quiver.display_name() ==
           "<color_c_green>++</color>\u00A0"
           "test quiver" + gray_separator() + arrow_color + "test wooden broadhead arrow" + color_end_tag +
           " [10]" );
}

TEST_CASE( "display_name_rotten_food", "[item][display_name][contents]" )
{
    clear_avatar();

    item wrapper( itype_wrapper );
    item butter_std( itype_butter_test );
    item butter_rot1( itype_butter_test );
    item butter_rot2( itype_butter_test );
    butter_std.set_relative_rot( 0.5 );
    butter_rot1.set_relative_rot( 1.01 );
    butter_rot2.set_relative_rot( 1.02 );

    const std::string butter_std_tname =
        colorize( butter_std.tname(), butter_std.color_in_contents_summary() );
    const std::string butter_rot_tname =
        colorize( butter_rot1.tname(), butter_rot1.color_in_contents_summary() );
    REQUIRE( butter_std_tname == "<color_c_light_cyan>butter</color>" );
    REQUIRE( butter_rot_tname == "<color_c_brown>butter (rotten)</color>" );
    REQUIRE_FALSE( butter_std.stacks_with( butter_rot1 ) );
    REQUIRE( butter_rot1.stacks_with( butter_rot2 ) );

    REQUIRE( wrapper.put_in( butter_rot1, pocket_type::CONTAINER ).success() );
    CHECK( wrapper.display_name() ==
           "paper wrapper" + gray_separator() + butter_rot_tname );

    REQUIRE( wrapper.put_in( butter_rot2, pocket_type::CONTAINER ).success() );
    CHECK( wrapper.display_name() ==
           "paper wrapper" + gray_separator() + butter_rot_tname + item::bracketed_quantity( "x2", true ) );

    REQUIRE( wrapper.put_in( butter_std, pocket_type::CONTAINER ).success() );
    CHECK( wrapper.display_name() ==
           "paper wrapper" + gray_separator() + butter_std_tname + item::bracketed_quantity( "x3", true ) );
}

static std::string plain( const item &it, unsigned int quantity = 0 )
{
    return remove_color_tags( it.display_name( quantity ) );
}

static std::string base_name( const item &it )
{
    return remove_color_tags( it.tname( 1 ) );
}

TEST_CASE( "display_name_count_items", "[item][display_name][quantity]" )
{
    const item hammer( itype_hammer );
    REQUIRE_FALSE( hammer.count_by_charges() );
    REQUIRE_FALSE( hammer.is_measured_quantity() );

    CHECK( plain( hammer ) == base_name( hammer ) );
    CHECK( plain( hammer, 2 ) == base_name( hammer ) + " [x2]" );
    CHECK( plain( hammer, 15 ) == base_name( hammer ) + " [x15]" );
}

TEST_CASE( "display_name_charge_counted_items", "[item][display_name][quantity]" )
{
    item arrow( itype_test_arrow_wood, calendar::turn_zero, item::default_charges_tag{} );
    REQUIRE( arrow.count_by_charges() );

    arrow.charges = 1;
    CHECK( plain( arrow ) == base_name( arrow ) );
    arrow.charges = 2;
    CHECK( plain( arrow ) == base_name( arrow ) + " [x2]" );
    CHECK( plain( arrow, 7 ) == base_name( arrow ) + " [x7]" );
    CHECK( plain( arrow, 1 ) == base_name( arrow ) );
}

TEST_CASE( "display_name_measured_items", "[item][display_name][quantity]" )
{
    SECTION( "stacked items" ) {
        const item flour( itype_flour );
        REQUIRE( flour.is_measured_quantity() );
        REQUIRE_FALSE( flour.count_by_charges() );
        CHECK( plain( flour ) == base_name( flour ) + " [" + flour.quantity_text( 1 ) + "]" );
        CHECK( plain( flour, 100 ) == base_name( flour ) + " [" + flour.quantity_text( 100 ) + "]" );
    }

    SECTION( "solid charges" ) {
        item charcoal( itype_charcoal );
        REQUIRE( charcoal.count_by_charges() );
        for( const int charges : {
                 1, 1837
             } ) {
            charcoal.charges = charges;
            CHECK( plain( charcoal ) ==
                   base_name( charcoal ) + " [" + charcoal.quantity_text( charges ) + "]" );
        }
    }

    SECTION( "liquid charges" ) {
        item water( itype_water_clean );
        REQUIRE( water.count_by_charges() );
        REQUIRE( water.is_measured_quantity() );
        for( const int charges : {
                 1, 4
             } ) {
            water.charges = charges;
            CHECK( plain( water ) ==
                   base_name( water ) + " [" + water.quantity_text( charges ) + "]" );
        }
    }

    SECTION( "a tiny weight in pounds is never shown as zero" ) {
        override_option weight_units_option( "USE_METRIC_WEIGHTS", "lbs" );
        item charcoal( itype_charcoal );
        charcoal.charges = 1;
        CHECK( plain( charcoal ) == base_name( charcoal ) + " [0.01lbs]" );
    }
}

TEST_CASE( "display_name_magazines", "[item][display_name][quantity][magazine]" )
{
    override_option ammo_names( "AMMO_IN_NAMES", "false" );
    item magazine( itype_glockmag );

    CHECK( plain( magazine ) == base_name( magazine ) + " [0/15]" );
    CHECK( plain( magazine, 2 ) == base_name( magazine ) + " [0/15] [x2]" );

    magazine.ammo_set( itype_9mm, 4 );
    CHECK( plain( magazine ) == base_name( magazine ) + " [4/15]" );
    CHECK_THAT( magazine.display_name(), Catch::Contains( get_tag_from_color( c_red ) ) );

    magazine.ammo_set( itype_9mm, 15 );
    CHECK( plain( magazine ) == base_name( magazine ) + " [15/15]" );
}

TEST_CASE( "display_name_money_keeps_its_format", "[item][display_name][quantity]" )
{
    item card( itype_cash_card_test );
    card.ammo_set( itype_money, 500 );

    CHECK_THAT( plain( card ), Catch::Contains( format_money( 500 ) ) );
    CHECK_THAT( plain( card ), !Catch::Contains( "[" ) );
}

TEST_CASE( "display_name_body_side_stays_in_parentheses", "[item][display_name]" )
{
    item sheath( itype_bootsheath );
    REQUIRE( sheath.set_side( side::LEFT ) );

    CHECK_THAT( plain( sheath ), Catch::Contains( "(left)" ) );
    CHECK_THAT( plain( sheath, 2 ), Catch::Contains( "(left) [x2]" ) );
}

TEST_CASE( "display_name_quantity_color", "[item][display_name][quantity]" )
{
    const item hammer( itype_hammer );
    const std::string gray = colorize( "[x2]", c_light_gray );

    CHECK_THAT( hammer.display_name_colored( 2 ), Catch::Contains( gray ) );
    CHECK_THAT( hammer.display_name( 2 ), !Catch::Contains( gray ) );
    CHECK( item::bracketed_quantity( "x2", false ) == " [x2]" );
    CHECK( item::bracketed_quantity( "x2", true ) == " " + gray );
}

TEST_CASE( "display_name_with_quantity_replaces_own_quantity", "[item][display_name][quantity]" )
{
    const item hammer( itype_hammer );
    CHECK( remove_color_tags( hammer.display_name_with_quantity( "1 of 2" ) ) ==
           base_name( hammer ) + " [1 of 2]" );

    item arrow( itype_test_arrow_wood, calendar::turn_zero, item::default_charges_tag{} );
    CHECK( remove_color_tags( arrow.display_name_with_quantity( "1 of 10" ) ) ==
           base_name( arrow ) + " [1 of 10]" );
}

TEST_CASE( "contents_summary_quantity", "[item][display_name][contents]" )
{
    clear_avatar();
    item backpack( itype_backpack );
    const item hammer( itype_hammer );
    const std::string bare = remove_color_tags( backpack.tname() );

    SECTION( "empty" ) {
        CHECK( remove_color_tags( backpack.tname() ) == bare );
    }

    SECTION( "one count item" ) {
        REQUIRE( backpack.put_in( hammer, pocket_type::CONTAINER ).success() );
        CHECK_THAT( remove_color_tags( backpack.tname() ),
                    Catch::EndsWith( "> " + base_name( hammer ) ) );
    }

    SECTION( "several of one kind" ) {
        REQUIRE( backpack.put_in( hammer, pocket_type::CONTAINER ).success() );
        REQUIRE( backpack.put_in( hammer, pocket_type::CONTAINER ).success() );
        CHECK_THAT( remove_color_tags( backpack.tname() ),
                    Catch::EndsWith( "> " + base_name( hammer ) + " [x2]" ) );
    }

    SECTION( "one measured item" ) {
        const item flour( itype_flour );
        REQUIRE( backpack.put_in( flour, pocket_type::CONTAINER ).success() );
        CHECK_THAT( remove_color_tags( backpack.tname() ),
                    Catch::EndsWith( "> " + base_name( flour ) + " [" + flour.quantity_text( 1 ) + "]" ) );
    }

    SECTION( "liquid" ) {
        item bottle( itype_bottle_plastic );
        item water( itype_water_clean );
        water.charges = 2;
        REQUIRE( bottle.put_in( water, pocket_type::CONTAINER ).success() );
        CHECK_THAT( remove_color_tags( bottle.tname() ),
                    Catch::EndsWith( "> " + base_name( water ) + " [" + water.quantity_text( 2 ) + "]" ) );
    }

    SECTION( "loose ammo" ) {
        const item arrow( itype_test_arrow_wood, calendar::turn_zero, item::default_charges_tag{} );
        REQUIRE( backpack.put_in( arrow, pocket_type::CONTAINER ).success() );
        CHECK_THAT( remove_color_tags( backpack.tname() ),
                    Catch::EndsWith( "> " + base_name( arrow ) + " [x10]" ) );
    }

    SECTION( "mixed contents" ) {
        REQUIRE( backpack.put_in( hammer, pocket_type::CONTAINER ).success() );
        REQUIRE( backpack.put_in( hammer, pocket_type::CONTAINER ).success() );
        REQUIRE( backpack.put_in( item( itype_butter_test ), pocket_type::CONTAINER ).success() );
        CHECK_THAT( remove_color_tags( backpack.tname() ),
                    Catch::EndsWith( "> " + base_name( hammer ) + " [x2] / items [x3]" ) );
    }

    SECTION( "no dominant kind" ) {
        REQUIRE( backpack.put_in( hammer, pocket_type::CONTAINER ).success() );
        REQUIRE( backpack.put_in( item( itype_butter_test ), pocket_type::CONTAINER ).success() );
        REQUIRE( backpack.put_in( item( itype_bookplate ), pocket_type::CONTAINER ).success() );
        CHECK_THAT( remove_color_tags( backpack.tname() ), Catch::EndsWith( "> items [x3]" ) );
    }
}
