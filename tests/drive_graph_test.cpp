#include "cata_catch.h"

#include <algorithm>
#include <set>
#include <vector>

#include "drive_graph.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "omdata.h"
#include "overmapbuffer.h"
#include "point.h"
#include "type_id.h"

namespace
{

// Real hw_diamond_interchange placement taken from a live save (overmap
// o.0.0): a "_north" diamond whose cells' id-embedded coordinates equal
// their offsets from the special origin. rel -> terrain id.
const std::vector<std::pair<point, std::string>> diamond_cells_north = {
    { point( -1, -2 ), "hw_diamond_interchange_-1_-2_north" },
    { point(  0, -2 ), "hw_diamond_interchange_0_-2_north" },
    { point(  1, -2 ), "hw_diamond_interchange_1_-2_north" },
    { point(  2, -2 ), "hw_diamond_interchange_2_-2_north" },
    { point( -2, -1 ), "hw_diamond_interchange_-2_-1_north" },
    { point( -1, -1 ), "hw_diamond_interchange_-1_-1_north" },
    { point(  2, -1 ), "hw_diamond_interchange_2_-1_north" },
    { point(  3, -1 ), "hw_diamond_interchange_3_-1_north" },
    { point( -2,  0 ), "hw_diamond_interchange_-2_0_north" },
    { point( -1,  0 ), "hw_diamond_interchange_-1_0_north" },
    { point(  2,  0 ), "hw_diamond_interchange_2_0_north" },
    { point(  3,  0 ), "hw_diamond_interchange_3_0_north" },
};

} // namespace

TEST_CASE( "drive_graph_is_drivable_terrain", "[drive_graph]" )
{
	// ids must be resolved lazily: game data is not loaded at static init
	const ter_id ter_pavement = ter_str_id( "t_pavement" ).id();
	const ter_id ter_wall = ter_str_id( "t_wall" ).id();
	const ter_id ter_water = ter_str_id( "t_water_dp" ).id();
	const ter_id ter_dirt = ter_str_id( "t_dirt" ).id();
	const ter_id ter_lava = ter_str_id( "t_lava" ).id();
	const furn_id furn_null( "f_null" );
	const furn_id furn_chair( "f_chair" );

	const drive_graph::nav_params land{ true, false, false };
	const drive_graph::nav_params boat{ false, true, false };

	REQUIRE( drive_graph::is_drivable_terrain( ter_pavement, furn_null, land ) );
	REQUIRE( drive_graph::is_drivable_terrain( ter_dirt, furn_null, land ) );
	REQUIRE_FALSE( drive_graph::is_drivable_terrain( ter_wall, furn_null, land ) );
	REQUIRE_FALSE( drive_graph::is_drivable_terrain( ter_lava, furn_null, land ) );
	// deep water is not passable for a land vehicle
	REQUIRE_FALSE( drive_graph::is_drivable_terrain( ter_water, furn_null, land ) );
	// a boat can't use non-swimmable pavement, and vice versa
	REQUIRE_FALSE( drive_graph::is_drivable_terrain( ter_pavement, furn_null, boat ) );
	REQUIRE(
	    drive_graph::is_drivable_terrain( ter_water, furn_null, boat ) ==
	    ter_water.obj().has_flag( ter_furn_flag::TFLAG_SWIMMABLE ) );
	// a solid furniture tile blocks driving
	REQUIRE_FALSE( drive_graph::is_drivable_terrain( ter_pavement, furn_chair, land ) );
}

TEST_CASE( "drive_graph_diamond_interchange_connectivity", "[drive_graph][autodrive]" )
{
	// Place a real diamond interchange (cell layout copied from a live save).
	// Coordinates must not overlap regions other tests generate: MAPBUFFER
	// keeps already-generated submaps, so a reused spot would feed the graph
	// stale terrain from a previous test's overmap layout.
	const int bx = 900;
	const int by = 900;
	for( const auto &cell : diamond_cells_north ) {
		overmap_buffer.ter_set( tripoint_abs_omt( bx + cell.first.x,
		                    by + cell.first.y, 0 ), oter_id( cell.second ) );
		// In a real save the crossing highway passes over the interchange on
		// a z=1 deck (segment bridge oters), giving the graph drivable nodes
		// above ground level. Reproduce that by stamping the same cell layout
		// one level up.
		overmap_buffer.ter_set( tripoint_abs_omt( bx + cell.first.x,
		                    by + cell.first.y, 1 ), oter_id( cell.second ) );
	}

	const tripoint_abs_omt min_omt( bx - 2, by - 2, 0 );
	const tripoint_abs_omt max_omt( bx + 3, by + 0, 0 );
	drive_graph::ensure_generated( min_omt, max_omt );

	// z range generous enough for bridge decks and underpasses
	const drive_graph::graph g = drive_graph::graph::build( min_omt, max_omt, -3, 3 );
	REQUIRE_FALSE( g.empty() );

	// The special covers OMTs x in [-2..3], y in [-2..0] relative to origin.
	const int tile_x0 = ( bx - 2 ) * 2 * SEEX;
	const int tile_x1 = ( bx + 3 ) * 2 * SEEX + 2 * SEEX - 1;
	const int tile_y0 = ( by - 2 ) * 2 * SEEX;
	const int tile_y1 = ( by + 0 ) * 2 * SEEX + 2 * SEEX - 1;

	// Collect drivable nodes on the extreme west/east borders of the special.
	std::vector<tripoint_abs_ms> west, east;
	int off_level_nodes = 0;
	for( int z = -3; z <= 3; z++ ) {
		for( int y = tile_y0; y <= tile_y1; y++ ) {
			for( int x = tile_x0; x <= tile_x1; x++ ) {
				const tripoint_abs_ms p( x, y, z );
				if( !g.contains( p ) ) {
					continue;
				}
				if( z != 0 ) {
					off_level_nodes++;
				}
				if( x == tile_x0 ) {
					west.push_back( p );
				}
				if( x == tile_x1 ) {
					east.push_back( p );
				}
			}
		}
	}
	REQUIRE_FALSE( west.empty() );
	REQUIRE_FALSE( east.empty() );
	// ramps/bridges should produce nodes on non-zero z-levels
	CHECK( off_level_nodes > 0 );

	// At least one west-edge node must reach an east-edge node through the
	// interchange (via ramps/loops as needed).
	bool any_path = false;
	size_t best_len = 0;
	for( const tripoint_abs_ms &w : west ) {
		for( const tripoint_abs_ms &e : east ) {
			const std::vector<tripoint_abs_ms> path = g.shortest_path( w, e );
			if( !path.empty() && ( best_len == 0 || path.size() < best_len ) ) {
				best_len = path.size();
				any_path = true;
			}
		}
	}
	CHECK( any_path );
	if( any_path ) {
		// A path straight across would be ~ (tile_x1-tile_x0) tiles; a routed
		// one through the interchange is longer. Just require it is sane.
		CHECK( best_len > static_cast<size_t>( tile_x1 - tile_x0 ) );
	}
}

TEST_CASE( "drive_graph_audit_region_finds_special_clusters", "[drive_graph]" )
{
	// Same real diamond layout at fresh coordinates so MAPBUFFER cannot
	// serve submaps generated by the connectivity test above.
	const int bx = 950;
	const int by = 950;
	for( const auto &cell : diamond_cells_north ) {
		overmap_buffer.ter_set( tripoint_abs_omt( bx + cell.first.x,
		                    by + cell.first.y, 0 ), oter_id( cell.second ) );
	}

	const drive_graph::region_report rep = drive_graph::audit_region(
	        tripoint_abs_omt( bx - 3, by - 3, 0 ), tripoint_abs_omt( bx + 4, by + 1, 0 ) );

	REQUIRE( rep.special_cells == 12 );
	REQUIRE( rep.clusters.size() == 1 );
	const drive_graph::special_cluster_report &c = rep.clusters.front();
	CHECK( c.cells_min == tripoint_abs_omt( bx - 2, by - 2, 0 ) );
	CHECK( c.cells_max == tripoint_abs_omt( bx + 3, by + 0, 0 ) );
	// graph region is the cell bbox plus a one-OMT margin
	CHECK( c.graph_min == tripoint_abs_omt( bx - 3, by - 3, 0 ) );
	CHECK( c.graph_max == tripoint_abs_omt( bx + 4, by + 1, 0 ) );
	CHECK( c.node_count > 0 );
	CHECK( c.edge_count > 0 );
	CHECK( c.component_count >= 1 );
	CHECK( c.largest_component <= c.node_count );
}
