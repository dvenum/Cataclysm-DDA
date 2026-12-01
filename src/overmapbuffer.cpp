#include "overmapbuffer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>

#include "basecamp.h"
#include "calendar.h"
#include "cata_assert.h"
#include "cata_utility.h"
#include "character.h"
#include "character_id.h"
#include "city.h"
#include "color.h"
#include "coordinates.h"
#include "cuboid_rectangle.h"
#include "debug.h"
#include "filesystem.h"
#include "flexbuffer_json.h"
#include "game.h"
#include "horde_entity.h"
#include "horde_map.h"
#include "imgui/imgui.h"
#include "json.h"
#include "line.h"
#include "map.h"
#include "mapgendata.h"
#include "memory_fast.h"
#include "messages.h"
#include "mod_manager.h"
#include "mongroup.h"
#include "monster.h"
#include "mtype.h"
#include "npc.h"
#include "omdata.h"
#include "overmap.h"
#include "overmap_connection.h"
#include "overmap_types.h"
#include "path_info.h"
#include "perf.h"
#include "point.h"
#include "rng.h"
#include "simple_pathfinding.h"
#include "string_formatter.h"
#include "text.h"
#include "translations.h"
#include "vehicle.h"
#include "worldfactory.h"

static const int default_search_range = OMAPX * 5;
// How many rings of overmaps around the origin's a search for a mission's overmap special may
// generate when no overmap made so far holds one (1: the eight around it at most).
static const int special_search_generated_rings = 1;

// Moved from obsolete coordinate_conversions.h to its only remaining user.
static int omt_to_sm_copy( int a )
{
    return 2 * a;
}

overmapbuffer overmap_buffer;

overmapbuffer::overmapbuffer()
    : last_requested_overmap( nullptr )
{
}

const city_reference city_reference::invalid{ nullptr, tripoint_abs_sm(), -1 };

int city_reference::get_distance_from_bounds() const
{
    cata_assert( city != nullptr );
    return distance - omt_to_sm_copy( city->size );
}

int camp_reference::get_distance_from_bounds() const
{
    cata_assert( camp != nullptr );
    return distance - omt_to_sm_copy( 4 );
}

std::string overmapbuffer::terrain_filename( const point_abs_om &p )
{
    return string_format( "o.%d.%d", p.x(), p.y() );
}

cata_path overmapbuffer::player_filename( const point_abs_om &p )
{
    return PATH_INFO::current_dimension_player_save_path() + string_format( ".seen.%d.%d", p.x(),
            p.y() );
}

overmap &overmapbuffer::get( const point_abs_om &p )
{
    if( last_requested_overmap != nullptr && last_requested_overmap->pos() == p ) {
        return *last_requested_overmap;
    }

    const auto it = overmaps.find( p );
    if( it != overmaps.end() ) {
        return *( last_requested_overmap = it->second.get() );
    }

    // That constructor loads an existing overmap or creates a new one.
    overmap &new_om = *( overmaps[ p ] = std::make_unique<overmap>( p ) );
    global_state.overmap_count++;
    new_om.populate();
    // Note: fix_mongroups might load other overmaps, so overmaps.back() is not
    // necessarily the overmap at (x,y)
    fix_mongroups( new_om );
    fix_npcs( new_om );

    last_requested_overmap = &new_om;
    return new_om;
}

void overmapbuffer::create_custom_overmap( const point_abs_om &p, overmap_special_batch &specials )
{
    if( last_requested_overmap != nullptr ) {
        auto om_iter = overmaps.find( p );
        if( om_iter != overmaps.end() && om_iter->second.get() == last_requested_overmap ) {
            last_requested_overmap = nullptr;
        }
    }
    overmap &new_om = *( overmaps[ p ] = std::make_unique<overmap>( p ) );
    global_state.overmap_count++;
    new_om.populate( specials );
}

void overmapbuffer::fix_mongroups( overmap &new_overmap )
{
    for( auto it = new_overmap.zg.begin(); it != new_overmap.zg.end(); ) {
        mongroup &mg = it->second;
        // spawn related code simply sets population to 0 when they have been
        // transformed into spawn points on a submap, the group can then be removed
        if( mg.empty() ) {
            new_overmap.zg.erase( it++ );
            continue;
        }
        // Inside the bounds of the overmap?
        point_abs_om omp;
        point_om_sm sm_rem;
        std::tie( omp, sm_rem ) = project_remain<coords::om>( mg.abs_pos.xy() );
        if( omp == new_overmap.pos() ) {
            ++it;
            continue;
        }
        if( !has( omp ) ) {
            // Don't generate new overmaps, as this can be called from the
            // overmap-generating code.
            ++it;
            continue;
        }
        overmap &om = get( omp );
        om.spawn_mon_group( mg, 1 );
        new_overmap.zg.erase( it++ );
    }
}

void overmapbuffer::fix_nemesis( overmap &new_overmap )
{
    for( std::multimap<tripoint_om_sm, mongroup>::iterator it = new_overmap.zg.begin();
         it != new_overmap.zg.end(); ) {
        mongroup &mg = it->second;

        //if it's not the nemesis, continue
        if( mg.behaviour != mongroup::horde_behaviour::nemesis ) {
            ++it;
            continue;
        }

        point_abs_om omp;
        point_om_sm sm_rem;
        std::tie( omp, sm_rem ) = project_remain<coords::om>( mg.abs_pos.xy() );
        //if the nemesis's abs coordinates put it in this overmap, it belongs here
        if( omp == new_overmap.pos() ) {
            ++it;
            continue;
        }

        //otherwise, place it in the overmap that corresponds to its abs_sm coords
        overmap &om = get( omp );
        om.spawn_mon_group( mg, 1 );
        new_overmap.zg.erase( it++ );
        //there should only be one nemesis, so we can break after finding it
        break;
    }
}

void overmapbuffer::fix_npcs( overmap &new_overmap )
{
    // First step: move all npcs that are located outside of the given overmap
    // into a separate container. After that loop, new_overmap.npcs is no
    // accessed anymore!
    decltype( overmap::npcs ) to_relocate;
    for( auto it = new_overmap.npcs.begin(); it != new_overmap.npcs.end(); ) {
        npc &np = **it;
        const tripoint_abs_omt npc_omt_pos = np.pos_abs_omt();
        const point_abs_om npc_om_pos = project_to<coords::om>( npc_omt_pos.xy() );
        if( npc_om_pos == new_overmap.pos() ) {
            // NPC is still in the same overmap (common case), nothing to do
            ++it;
            continue;
        }
        to_relocate.push_back( *it );
        it = new_overmap.npcs.erase( it );
    }
    // Second step: put them back where they belong. This step involves loading
    // new overmaps (via `get`), which does in turn call this function for the
    // newly loaded overmaps. This in turn may move NPCs from the second overmap
    // back into the first overmap. This messes up the iteration of it. The
    // iteration is therefore done in a separate step above (which does *not*
    // involve loading new overmaps).
    for( auto &ptr : to_relocate ) {
        npc &np = *ptr;
        const tripoint_abs_omt npc_omt_pos = np.pos_abs_omt();
        const point_abs_om npc_om_pos = project_to<coords::om>( npc_omt_pos.xy() );
        const point_abs_om loc = new_overmap.pos();
        if( !has( npc_om_pos ) ) {
            // This can't really happen without save editing
            // Just move the NPC back into the bounds of new_overmap, as close
            // as possible to where they were supposed to be.
            debugmsg( "NPC %s is out of bounds at %s, on non-generated overmap %s",
                      np.get_name(), npc_omt_pos.to_string(), loc.to_string() );
            // bounding box for new_overmap in omt coords
            const half_open_rectangle<point_abs_omt> om_bounds( project_to<coords::omt>( loc ),
                    project_to<coords::omt>( loc + point( 1, 1 ) ) ); // NOLINT(cata-use-named-point-constants)
            const tripoint_abs_omt adjusted_omt_pos( clamp( npc_omt_pos.xy(), om_bounds ),  npc_omt_pos.z() );
            np.spawn_at_omt( adjusted_omt_pos );
            new_overmap.npcs.push_back( ptr );
            continue;
        }

        // Simplest case: just move the pointer
        get( npc_om_pos ).insert_npc( ptr );
    }
}

void overmapbuffer::save()
{
    for( auto &omp : overmaps ) {
        // Note: this may throw io errors from std::ofstream
        omp.second->save();
    }
}

void overmapbuffer::reset()
{
    overmaps.clear();
    global_state.highway_intersections.clear();
    last_requested_overmap = nullptr;
}

void overmapbuffer::clear()
{
    overmaps.clear();
    known_non_existing.clear();
    global_state.clear();
    last_requested_overmap = nullptr;
}

void overmap_global_state::clear()
{
    placed_unique_specials.clear();
    unique_special_count.clear();
    unique_special_decks.clear();
    highway_intersections.clear();
    placed_regions.clear();
    overmap_count = 0;
    major_river_count = 0;
}

const region_settings &overmapbuffer::get_settings( const tripoint_abs_omt &p )
{
    return *get_overmap_region( project_to<coords::om>( p ) );
}

void overmapbuffer::add_note( const tripoint_abs_omt &p, const std::string &message )
{
    overmap_with_local_coords om_loc = get_om_global( p );
    om_loc.om->add_note( om_loc.local, message );
}

void overmapbuffer::delete_note( const tripoint_abs_omt &p )
{
    if( has_note( p ) ) {
        overmap_with_local_coords om_loc = get_om_global( p );
        om_loc.om->delete_note( om_loc.local );
    }
}

void overmapbuffer::mark_note_dangerous( const tripoint_abs_omt &p, int radius, bool is_dangerous )
{
    if( has_note( p ) ) {
        overmap_with_local_coords om_loc = get_om_global( p );
        om_loc.om->mark_note_dangerous( om_loc.local, radius, is_dangerous );
    }
}

void overmapbuffer::add_extra( const tripoint_abs_omt &p, const map_extra_id &id )
{
    overmap_with_local_coords om_loc = get_om_global( p );
    om_loc.om->add_extra( om_loc.local, id );
}

void overmapbuffer::add_extra_note( const tripoint_abs_omt &p, const bool force_add )
{
    overmap_with_local_coords om_loc = get_om_global( p );
    om_loc.om->add_extra_note( om_loc.local, force_add );
}

void overmapbuffer::delete_extra( const tripoint_abs_omt &p )
{
    if( has_extra( p ) ) {
        overmap_with_local_coords om_loc = get_om_global( p );
        om_loc.om->delete_extra( om_loc.local );
    }
}

overmap *overmapbuffer::get_existing( const point_abs_om &p )
{
    if( last_requested_overmap && last_requested_overmap->pos() == p ) {
        return last_requested_overmap;
    }
    const auto it = overmaps.find( p );
    if( it != overmaps.end() ) {
        return last_requested_overmap = it->second.get();
    }
    if( known_non_existing.count( p ) > 0 ) {
        // This overmap does not exist on disk (this has already been
        // checked in a previous call of this function).
        return nullptr;
    }

    cata_path path;

    const std::string terfilename = overmapbuffer::terrain_filename( p );
    const std::filesystem::path terfilename_path = std::filesystem::u8path( terfilename );

    if( world_generator->active_world->has_compression_enabled() ) {
        assure_dir_exist( PATH_INFO::current_dimension_save_path() / zzip_overmap_directory );
        path = PATH_INFO::current_dimension_save_path() / zzip_overmap_directory / terfilename_path
               +
               zzip_suffix;
    } else {
        assure_dir_exist( PATH_INFO::current_dimension_save_path() );
        path = PATH_INFO::current_dimension_save_path() / terfilename_path;
    }

    if( file_exist( path ) ) {
        // File exists, load it normally (the get function
        // indirectly call overmap::open to do so).
        return &get( p );
    }
    // File does not exist (or not readable which is essentially
    // the same for our usage). A second call of this function with
    // the same coordinates will not check the file system, and
    // return early.
    // If the overmap had been created in the mean time, the previous
    // loop would have found and returned it.
    known_non_existing.insert( p );
    return nullptr;
}

bool overmapbuffer::has( const point_abs_om &p )
{
    return get_existing( p ) != nullptr;
}

overmap_with_local_coords
overmapbuffer::get_om_global( const point_abs_omt &p )
{
    return get_om_global( tripoint_abs_omt( p, 0 ) );
}

overmap_with_local_coords
overmapbuffer::get_om_global( const tripoint_abs_omt &p )
{
    point_abs_om om_pos;
    point_om_omt local;
    std::tie( om_pos, local ) = project_remain<coords::om>( p.xy() );
    overmap *om = &get( om_pos );
    return { om, tripoint_om_omt( local, p.z() ) };
}

overmap_with_local_coords
overmapbuffer::get_existing_om_global( const point_abs_omt &p )
{
    return get_existing_om_global( tripoint_abs_omt( p, 0 ) );
}

overmap_with_local_coords
overmapbuffer::get_existing_om_global( const tripoint_abs_omt &p )
{
    point_abs_om om_pos;
    point_om_omt local;
    std::tie( om_pos, local ) = project_remain<coords::om>( p.xy() );
    overmap *om = get_existing( om_pos );
    if( om == nullptr ) {
        return overmap_with_local_coords{ nullptr, tripoint_om_omt() };
    }

    return overmap_with_local_coords{ om, tripoint_om_omt( local, p.z() ) };
}

bool overmapbuffer::is_omt_generated( const tripoint_abs_omt &loc )
{
    if( overmap_with_local_coords om_loc = get_existing_om_global( loc ) ) {
        return om_loc.om->is_omt_generated( om_loc.local );
    }

    // If the overmap doesn't exist, then for sure the local mapgen
    // hasn't happened.
    return false;
}

bool overmapbuffer::has_note( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->has_note( om_loc.local );
    }
    return false;
}

bool overmapbuffer::is_marked_dangerous( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->is_marked_dangerous( om_loc.local );
    }
    return false;
}

const std::string &overmapbuffer::note( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->note( om_loc.local );
    }
    static const std::string empty_string;
    return empty_string;
}

int overmapbuffer::note_danger_radius( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->note_danger_radius( om_loc.local );
    }
    return -1;
}

bool overmapbuffer::has_extra( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->has_extra( om_loc.local );
    }
    return false;
}

const map_extra_id &overmapbuffer::extra( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->extra( om_loc.local );
    }
    static const map_extra_id id;
    return id;
}

bool overmapbuffer::is_explored( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->is_explored( om_loc.local );
    }
    return false;
}

void overmapbuffer::toggle_explored( const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    om_loc.om->explored( om_loc.local ) = !om_loc.om->explored( om_loc.local );
}

bool overmapbuffer::distance_limit( const int distance, const tripoint_abs_omt &origin_pos,
                                    const tripoint_abs_omt &picked_pos )
{
    return rl_dist( origin_pos, picked_pos ) <= distance;
}

bool overmapbuffer::distance_limit_line( const int distance, const tripoint_abs_omt &origin_pos,
        const tripoint_abs_omt &picked_pos )
{
    return rl_dist( origin_pos, picked_pos ) == distance;
}

bool overmapbuffer::has_horde( const tripoint_abs_omt &p )
{
    for( mongroup * const &m : overmap_buffer.monsters_at( p ) ) {
        if( m->horde ) {
            return true;
        }
    }

    return false;
}

int overmapbuffer::get_horde_size( const tripoint_abs_omt &p, int filter )
{
    int horde_size = 0;
    std::vector<std::unordered_map<tripoint_abs_ms, horde_entity>*> hordes = overmap_buffer.hordes_at(
                p, filter );
    for( std::unordered_map<tripoint_abs_ms, horde_entity> *horde_group : hordes ) {
        horde_size += horde_group->size();
    }

    return horde_size;
}

bool overmapbuffer::has_camp( const tripoint_abs_omt &p )
{
    if( p.z() ) {
        return false;
    }

    const auto camp = find_camp( p.xy() );
    return !!camp;
}

bool overmapbuffer::has_vehicle( const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_existing_om_global( p );
    if( !om_loc ) {
        return false;
    }

    for( const auto &v : om_loc.om->vehicles ) {
        if( v.second.p.xy() == om_loc.local.xy() ) {
            return true;
        }
    }

    return false;
}

std::vector<om_vehicle> overmapbuffer::get_vehicle( const tripoint_abs_omt &p )
{
    std::vector<om_vehicle> result;
    const overmap_with_local_coords om_loc = get_existing_om_global( p );
    if( !om_loc ) {
        return result;
    }
    for( const auto &ov : om_loc.om->vehicles ) {
        if( ov.second.p.xy() == om_loc.local.xy() ) {
            result.push_back( ov.second );
        }
    }
    return result;
}

std::string overmapbuffer::get_vehicle_ter_sym( const tripoint_abs_omt &omt )
{
    std::string ter_sym;
    std::vector<om_vehicle> vehicles = overmap_buffer.get_vehicle( omt );
    int distance = std::max( OVERMAP_DEPTH, OVERMAP_HEIGHT ) + 1;
    for( om_vehicle vehicle : vehicles ) {
        int temp_distance = std::abs( vehicle.p.z() - omt.z() );
        if( temp_distance < distance ) {
            distance = temp_distance;
            if( vehicle.p.z() == omt.z() ) {
                return "c"; // Break to always show vehicles on current level first
            } else if( vehicle.p.z() > omt.z() ) {
                ter_sym = "^";
            } else {
                ter_sym = "v";
            }
        }
    }

    return ter_sym;
}

std::string overmapbuffer::get_vehicle_tile_id( const tripoint_abs_omt &omt )
{
    std::string tile_id;
    std::vector<om_vehicle> vehicles = overmap_buffer.get_vehicle( omt );
    int distance = std::max( OVERMAP_DEPTH, OVERMAP_HEIGHT ) + 1;
    for( om_vehicle vehicle : vehicles ) {
        int temp_distance = std::abs( vehicle.p.z() - omt.z() );
        if( temp_distance < distance ) {
            distance = temp_distance;
            if( vehicle.p.z() == omt.z() ) {
                return "overmap_remembered_vehicle"; // Break to always show vehicles on current level first
            } else if( vehicle.p.z() > omt.z() ) {
                tile_id = "overmap_remembered_vehicle_above";
            } else {
                tile_id = "overmap_remembered_vehicle_below";
            }
        }
    }

    return tile_id;
}

bool overmapbuffer::passable( const tripoint_abs_ms &p )
{
    point_abs_om loc;
    tripoint_om_ms offset;
    std::tie( loc, offset ) = project_remain<coords::om>( p );
    overmap *om = get_existing( loc );
    if( om == nullptr ) {
        return false;
    }
    return om->passable( offset );
}

std::shared_ptr<map_data_summary> overmapbuffer::get_omt_summary( const tripoint_abs_omt &p )
{
    point_abs_om loc;
    tripoint_om_omt offset;
    std::tie( loc, offset ) = project_remain<coords::om>( p );
    overmap *om = get_existing( loc );
    if( om == nullptr ) {
        return {};
    }
    return om->get_omt_summary( offset );
}

void overmapbuffer::set_passable( const tripoint_abs_ms &p, bool new_passable )
{
    point_abs_om loc;
    tripoint_om_ms offset;
    std::tie( loc, offset ) = project_remain<coords::om>( p );
    overmap *om = get_existing( loc );
    if( om == nullptr ) {
        return;
    }
    om->set_passable( offset, new_passable );
}

void overmapbuffer::set_passable( const tripoint_abs_omt &p,
                                  const std::bitset<24 * 24> &new_passable )
{
    const tripoint_abs_om loc = project_to<coords::om>( p );
    overmap *om = get_existing( loc.xy() );
    if( om == nullptr ) {
        return;
    }
    om->set_passable( p, new_passable );
}

void overmapbuffer::signal_hordes( const tripoint_abs_sm &center, const int sig_power )
{
    for( overmap *&om : get_overmaps_near( center, sig_power ) ) {
        om->signal_hordes( project_to<coords::ms>( center ), sig_power );
    }
}

void overmapbuffer:: alert_entity( const tripoint_abs_ms &location,
                                   const tripoint_abs_ms &destination, int intensity )
{
    point_abs_om loc;
    tripoint_om_ms offset;
    std::tie( loc, offset ) = project_remain<coords::om>( location );
    overmap *om = get_existing( loc );
    if( om == nullptr ) {
        return;
    }
    om->alert_entity( offset, destination, intensity );
}

void overmapbuffer::signal_nemesis( const tripoint_abs_sm &p )
{

    for( std::pair<const point_abs_om, std::unique_ptr<overmap>> &omp : overmaps ) {
        omp.second->signal_nemesis( p );
    }

}

void overmapbuffer::add_nemesis( const tripoint_abs_omt &p )
{
    //takes location from kill_nemesis mission and adds a nemesis monstergroup into the overmap

    const tripoint_abs_om loc = project_to<coords::om>( p );
    overmap *om = get_existing( loc.xy() );
    om->place_nemesis( p );

}

void overmapbuffer::clear_mongroups()
{
    for( std::pair<const point_abs_om, std::unique_ptr<overmap>> &omp : overmaps ) {
        omp.second->clear_mon_groups();
        omp.second->hordes.clear();
    }
}

void overmapbuffer::process_mongroups()
{
    // arbitrary radius to include nearby overmaps (aside from the current one)
    const int radius = MAPSIZE * 2;
    const tripoint_abs_sm center = get_player_character().pos_abs_sm();
    for( overmap *&om : get_overmaps_near( center, radius ) ) {
        om->process_mongroups();
    }
}

void overmapbuffer::move_hordes()
{
    cata_timer horde_timer( "move hordes" );
    // arbitrary radius to include nearby overmaps (aside from the current one)
    const int radius = MAPSIZE * 2;
    const tripoint_abs_sm center = get_player_character().pos_abs_sm();
    for( overmap *&om : get_overmaps_near( center, radius ) ) {
        cata_timer horde_timer_om( string_format( "move hordes at %d/%d", om->global_base_point().x(),
                                   om->global_base_point().y() ) );
        om->move_hordes();
    }
}

void overmapbuffer::move_nemesis()
{
    for( std::pair<const point_abs_om, std::unique_ptr<overmap>> &omp : overmaps ) {
        omp.second->move_nemesis();
        fix_nemesis( *omp.second );
    }
}

void overmapbuffer::remove_nemesis()
{
    for( std::pair<const point_abs_om, std::unique_ptr<overmap>> &omp : overmaps ) {
        bool nemesis_removed = omp.second->remove_nemesis();
        if( nemesis_removed ) {
            break;
        }
    }
}

std::vector<mongroup *> overmapbuffer::monsters_at( const tripoint_abs_omt &p )
{
    // (x,y) are overmap terrain coordinates, they spawn 2x2 submaps,
    // but monster groups are defined with submap coordinates.
    tripoint_abs_sm p_sm = project_to<coords::sm>( p );
    std::vector<mongroup *> result;
    for( const point &offset : std::array<point, 4> { { { point::zero }, { point::south }, { point::east }, { point::south_east } } } ) {
        std::vector<mongroup *> tmp = groups_at( p_sm + offset );
        result.insert( result.end(), tmp.begin(), tmp.end() );
    }
    return result;
}

std::vector<mongroup *> overmapbuffer::groups_at( const tripoint_abs_sm &p )
{
    std::vector<mongroup *> result;
    point_om_sm sm_within_om;
    point_abs_om omp;
    std::tie( omp, sm_within_om ) = project_remain<coords::om>( p.xy() );
    if( !has( omp ) ) {
        return result;
    }
    overmap &om = get( omp );
    auto groups_range = om.zg.equal_range( tripoint_om_sm( sm_within_om, p.z() ) );
    for( auto it = groups_range.first; it != groups_range.second; ++it ) {
        mongroup &mg = it->second;
        if( mg.empty() ) {
            continue;
        }
        result.push_back( &mg );
    }
    return result;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-noreturn"
std::array<std::array<scent_trace, 3>, 3> overmapbuffer::scents_near( const tripoint_abs_omt
        &origin )
{
    std::array<std::array<scent_trace, 3>, 3> found_traces;

    for( int x = -1; x <= 1 ; ++x ) {
        for( int y = -1; y <= 1; ++y ) {
            tripoint_abs_omt iter = origin + point( x, y );
            found_traces[x + 1][y + 1] = scent_at( iter );
        }
    }

    return found_traces;
}
#pragma GCC diagnostic pop

scent_trace overmapbuffer::scent_at( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->scent_at( p );
    }
    return scent_trace();
}

void overmapbuffer::set_scent( const tripoint_abs_omt &loc, int strength )
{
    const overmap_with_local_coords om_loc = get_om_global( loc );
    scent_trace new_scent( calendar::turn, strength );
    om_loc.om->set_scent( loc, new_scent );
}

void overmapbuffer::move_vehicle( vehicle *veh, const point_abs_ms &old_msp )
{
    const point_abs_ms new_msp = veh->pos_abs().xy();
    const point_abs_omt old_omt = project_to<coords::omt>( old_msp );
    const point_abs_omt new_omt = project_to<coords::omt>( new_msp );
    const overmap_with_local_coords old_om_loc = get_om_global( old_omt );
    const overmap_with_local_coords new_om_loc = get_om_global( new_omt );
    if( old_om_loc.om == new_om_loc.om ) {
        new_om_loc.om->vehicles[veh->om_id].p = new_om_loc.local;
    } else {
        old_om_loc.om->vehicles.erase( veh->om_id );
        add_vehicle( veh );
    }
}

void overmapbuffer::remove_camp( const point_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_existing_om_global( p );
    if( !!om_loc.om ) {
        om_loc.om->remove_camp( p );
    }
}

void overmapbuffer::remove_vehicle( const vehicle *veh )
{
    const tripoint_abs_omt omt = veh->pos_abs_omt();
    const overmap_with_local_coords om_loc = get_existing_om_global( omt );
    if( !om_loc.om ) {
        debugmsg( "Can't find overmap for vehicle at %s", omt.to_string_writable() );
        return;
    }
    om_loc.om->vehicles.erase( veh->om_id );
}

void overmapbuffer::add_vehicle( vehicle *veh )
{
    const tripoint_abs_omt omt = veh->pos_abs_omt();
    const overmap_with_local_coords om_loc = get_existing_om_global( omt );
    if( !om_loc.om ) {
        debugmsg( "Can't find overmap for vehicle at %s", omt.to_string_writable() );
        return;
    }
    int id = om_loc.om->vehicles.size() + 1;
    // this *should* be unique but just in case
    while( om_loc.om->vehicles.count( id ) > 0 ) {
        id++;
    }
    om_vehicle &tracked_veh = om_loc.om->vehicles[id];
    tracked_veh.p = om_loc.local;
    tracked_veh.name = veh->name;
    veh->om_id = id;
}

void overmapbuffer::add_camp( const basecamp &camp )
{
    const point_abs_omt omt = camp.camp_omt_pos().xy();
    const overmap_with_local_coords om_loc = get_om_global( omt );
    om_loc.om->add_camp( omt, camp );
}

om_vision_level overmapbuffer::seen( const tripoint_abs_omt &p )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->seen( om_loc.local );
    }
    return om_vision_level::unseen;
}

void overmapbuffer::set_seen( const tripoint_abs_omt &p, om_vision_level seen )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    om_loc.om->set_seen( om_loc.local, seen );
}

bool overmapbuffer::seen_more_than( const tripoint_abs_omt &p, om_vision_level test )
{
    if( const overmap_with_local_coords om_loc = get_existing_om_global( p ) ) {
        return om_loc.om->seen( om_loc.local ) > test;
    }
    return false;
}

const oter_id &overmapbuffer::ter( const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    return om_loc.om->ter( om_loc.local );
}

const oter_id &overmapbuffer::ter_existing( const tripoint_abs_omt &p )
{
    static const oter_id ot_null;
    const overmap_with_local_coords om_loc = get_existing_om_global( p );
    if( !om_loc.om ) {
        return ot_null;
    }
    return om_loc.om->ter( om_loc.local );
}

void overmapbuffer::ter_set( const tripoint_abs_omt &p, const oter_id &id )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    om_loc.om->ter_set( om_loc.local, id );
}

std::optional<mapgen_arguments> *overmapbuffer::mapgen_args( const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    return om_loc.om->mapgen_args( om_loc.local );
}

std::vector<pp_resolved_generator> *overmapbuffer::pp_decisions( const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    return om_loc.om->pp_decisions( om_loc.local );
}

std::string *overmapbuffer::join_used_at( const std::pair<tripoint_abs_omt, cube_direction> &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p.first );
    return om_loc.om->join_used_at( { om_loc.local, p.second } );
}

std::vector<oter_id> overmapbuffer::predecessors( const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    return om_loc.om->predecessors( om_loc.local );
}

int overmapbuffer::highest_omt_point( tripoint_abs_omt loc )
{
    for( int i = OVERMAP_HEIGHT; i >= OVERMAP_DEPTH * -1; i-- ) {
        loc.z() = i;
        if( !ter( loc )->can_see_down_through() ) {
            return i;
        }
    }

    return 0;
}

bool overmapbuffer::reveal( const point_abs_omt &center, int radius, int z )
{
    return reveal( tripoint_abs_omt( center, z ), radius );
}

bool overmapbuffer::reveal( const tripoint_abs_omt &center, int radius )
{
    return reveal( center, radius, []( const oter_id & ) {
        return true;
    } );
}

bool overmapbuffer::reveal( const tripoint_abs_omt &center, int radius,
                            const std::function<bool( const oter_id & )> &filter )
{
    int radius_squared = radius * radius;
    bool result = false;
    for( int i = -radius; i <= radius; i++ ) {
        for( int j = -radius; j <= radius; j++ ) {
            const tripoint_abs_omt p = center + point( i, j );
            if( seen( p ) == om_vision_level::full ) {
                continue;
            }
            if( trigdist && i * i + j * j > radius_squared ) {
                continue;
            }
            if( !filter( ter( p ) ) ) {
                continue;
            }
            result = true;
            set_seen( p, om_vision_level::full );
        }
    }
    return result;
}

overmap_path_params overmap_path_params::for_player()
{
    overmap_path_params ret;
    // 24 tiles = 24 seconds walking
    ret.set_cost( oter_travel_cost_type::highway, 24 );
    ret.set_cost( oter_travel_cost_type::road, 24 );
    ret.set_cost( oter_travel_cost_type::dirt_road, 24 );
    ret.set_cost( oter_travel_cost_type::field, 36 );
    ret.set_cost( oter_travel_cost_type::crop_field, 54 );
    ret.set_cost( oter_travel_cost_type::trail, 43 );
    ret.set_cost( oter_travel_cost_type::shore, 48 );
    ret.set_cost( oter_travel_cost_type::forest, 72 );
    ret.set_cost( oter_travel_cost_type::swamp, 240 );
    ret.set_cost( oter_travel_cost_type::other, 72 );
    ret.set_cost( oter_travel_cost_type::structure, 60 );
    ret.set_cost( oter_travel_cost_type::roof, 36 );
    ret.set_cost( oter_travel_cost_type::basement, 60 );
    ret.set_cost( oter_travel_cost_type::tunnel, 30 );
    ret.allow_diagonal = true;
    return ret;
}

overmap_path_params overmap_path_params::for_npc()
{
    overmap_path_params ret = overmap_path_params::for_player();
    ret.only_known_by_player = false;
    ret.avoid_danger = false;
    return ret;
}

overmap_path_params overmap_path_params::for_land_vehicle( float offroad_coeff, bool tiny,
        bool amphibious )
{
    const bool can_offroad = offroad_coeff >= 0.05;
    overmap_path_params ret;
    ret.set_cost( oter_travel_cost_type::highway, 3 );
    ret.set_cost( oter_travel_cost_type::road, 8 ); // limited by vehicle autodrive speed
    const int field_cost = can_offroad ? std::lround( 12 / std::min( 1.0f, offroad_coeff ) ) : -1;
    ret.set_cost( oter_travel_cost_type::field, field_cost );
    ret.set_cost( oter_travel_cost_type::crop_field,
                  can_offroad ? std::lround( 36 / std::min( 1.0f, offroad_coeff ) ) : -1 );
    ret.set_cost( oter_travel_cost_type::dirt_road, field_cost );
    ret.set_cost( oter_travel_cost_type::trail,
                  ( can_offroad && tiny ) ? field_cost + 8 : -1 );
    if( amphibious ) {
        const overmap_path_params boat_params = overmap_path_params::for_watercraft();
        ret.set_cost( oter_travel_cost_type::water, boat_params.get_cost( oter_travel_cost_type::water ) );
        ret.set_cost( oter_travel_cost_type::shore, boat_params.get_cost( oter_travel_cost_type::shore ) );
    }
    ret.allow_diagonal = false;
    return ret;
}

overmap_path_params overmap_path_params::for_watercraft()
{
    overmap_path_params ret;
    ret.set_cost( oter_travel_cost_type::water, 8 ); // limited by vehicle autodrive speed
    ret.set_cost( oter_travel_cost_type::shore, 16 );
    ret.allow_diagonal = true;
    return ret;
}

overmap_path_params overmap_path_params::for_aircraft()
{
    overmap_path_params ret;
    ret.set_cost( oter_travel_cost_type::air, 8 ); // limited by vehicle autodrive speed
    ret.allow_diagonal = false;
    return ret;
}

int overmap_path_params::min_cost() const
{
    std::optional<int> lowest;
    for( const std::pair<const oter_travel_cost_type, int> &cost : travel_cost_per_type ) {
        if( cost.second >= 0 && ( !lowest || cost.second < *lowest ) ) {
            lowest = cost.second;
        }
    }
    return lowest.value_or( 0 );
}

// For the for-loop in the below function.
using enum_traits_int = std::underlying_type_t<oter_travel_cost_type>;
static constexpr enum_traits_int max = static_cast<enum_traits_int>
                                       ( enum_traits<oter_travel_cost_type>::last );
overmap_path_params overmap_path_params::flatten_pathfinding_costs( overmap_path_params orig )
{
    overmap_path_params ret = std::move( orig );

    for( enum_traits_int i = 0; i < max; ++i ) {
        // In order to make a more direct path we take the logarithm (base 2) of the existing travel cost.
        // This allows the pathfinding to consider most passable terrains as 'close enough', while still
        // avoiding any really bad routes, and never pathing into impassable terrains.

        oter_travel_cost_type checked = static_cast<oter_travel_cost_type>( i );

        if( ret.travel_cost_per_type.find( checked ) == ret.travel_cost_per_type.end() ) {
            continue; // Value doesn't already exist in the map, skip.
        }
        if( ret.travel_cost_per_type[checked] < 1 ) {
            continue; // Impassable, skip.
        }
        ret.travel_cost_per_type[checked] = log2( ret.travel_cost_per_type[checked] );
    }

    return ret;
}

static int get_terrain_cost( const tripoint_abs_omt &omt_pos, const overmap_path_params &params )
{
    if( params.only_known_by_player &&
        !overmap_buffer.seen_more_than( omt_pos, om_vision_level::vague ) ) {
        return -1;
    }
    if( params.avoid_danger && overmap_buffer.is_marked_dangerous( omt_pos ) ) {
        return -1;
    }
    const oter_id &oter = overmap_buffer.ter_existing( omt_pos );
    return params.get_cost( oter->get_travel_cost_type() );
}

// OMAP-J13: terrain flagged RAMP (bridgeheads), not a fixed list of ids.
static bool is_ramp( const tripoint_abs_omt &omt_pos )
{
    const oter_id &oter = overmap_buffer.ter_existing( omt_pos );
    return oter->has_flag( oter_flags::ramp );
}

pf::simple_path<tripoint_abs_omt> overmapbuffer::get_travel_path(
    const tripoint_abs_omt &src, const tripoint_abs_omt &dest, const overmap_path_params &params )
{
    if( src.is_invalid() || dest.is_invalid() ) {
        return {};
    }

    const pf::omt_scoring_fn estimate = [&]( tripoint_abs_omt pos ) {
        int cur_cost = get_terrain_cost( pos, params );
        if( cur_cost < 0 ) {
            if( pos == src ) {
                cur_cost = 0;
            } else {
                return pf::omt_score::rejected;
            }
        }
        return pf::omt_score( cur_cost, is_ramp( pos ) );
    };

    constexpr int radius = 4 * OMAPX; // radius of search in OMTs = 4 overmaps
    const pf::simple_path<tripoint_abs_omt> &path = pf::find_overmap_path( src, dest, radius, estimate,
            game::display_om_pathfinding_progress, std::nullopt, params.allow_diagonal,
            params.min_cost() );
    return path;
}

namespace {

// Edge bitmask of an OMT: which cardinal borders have a road crossing them.
// Bit values follow the N/E/S/W clockwise order used by om_direction.
constexpr int ROAD_EDGE_N = 1;
constexpr int ROAD_EDGE_E = 2;
constexpr int ROAD_EDGE_S = 4;
constexpr int ROAD_EDGE_W = 8;
constexpr int ROAD_EDGES_ALL = ROAD_EDGE_N | ROAD_EDGE_E | ROAD_EDGE_S | ROAD_EDGE_W;
// Returned when the overmap terrain carries no usable road layout: the
// caller must not constrain routing through such OMTs.
constexpr int ROAD_MASK_UNKNOWN = -1;

int rotate_edge_mask( int mask, int steps )
{
    // om_direction rotates clockwise: N -> E -> S -> W -> N.  The bit
    // position of each edge equals its direction index, so rotating the
    // mask is a plain bit rotation.
    steps = ( ( steps % 4 ) + 4 ) % 4;
    int out = 0;
    for( int i = 0; i < 4; i++ ) {
        if( mask & ( 1 << i ) ) {
            out |= 1 << ( ( i + steps ) % 4 );
        }
    }
    return out;
}

// Edge masks of the 3x3 OMT cells of the "Highway Slant Minor" specials,
// decoded from data/json/mapgen/highway/specials/hw_slant_minor.json and
// verified against real save tile data: for each cell, which OMT borders
// the physical road band actually reaches.  Cells marked 0 are the
// roadless corners of the special -- the overmap types them as highway
// terrain, but no road tile enters the OMT.
// Layout A ("hw_slant_minor", clockwise): i in [0,2], j in [-2,0].
constexpr int SLANT_CW[3][3] = {
    { 0x00, 0x06, 0x07 },
    { 0x0f, 0x0f, 0x0f },
    { 0x0d, 0x0d, 0x00 }
};
// Layout B ("hw_slant_minor_cc", counterclockwise): i in [-1,1], j in [-2,0].
constexpr int SLANT_CC[3][3] = {
    { 0x07, 0x03, 0x00 },
    { 0x0f, 0x0f, 0x0f },
    { 0x00, 0x0d, 0x0d }
};

// Edge masks for the large highway interchange/bend specials, decoded from
// their mapgen "rows" (data/json/mapgen/highway/specials/*.json) with the
// same method verified against real save tiles for the slant specials: a
// cell's OMT edge counts as road-bearing when pavement tiles (. or *) come
// within 2 tiles of that border.  Cells absent from a special's om_terrain
// footprint read as 0x00 but can never appear as overmap terrain ids.
// Tables are indexed [j - j_min][i - i_min] in the id's canonical
// coordinates; rotation is applied by the caller via oter.get_dir().
struct highway_special_mask_table {
    std::string_view prefix;
    int i_min;
    int j_min;
    int width;
    int height;
    const int *masks;
};

// hw_bend: i in [0,4], j in [0,4]
constexpr int HW_BEND_MASKS[] = {
    0x00, 0x00, 0x06, 0x0e, 0x0e,
    0x00, 0x06, 0x0f, 0x0f, 0x0b,
    0x06, 0x0f, 0x0f, 0x09, 0x00,
    0x07, 0x0f, 0x09, 0x00, 0x00,
    0x07, 0x0d, 0x00, 0x00, 0x00,
};
// hw_trumpet: i in [-3,7], j in [-3,4]
constexpr int HW_TRUMPET_MASKS[] = {
    0x00, 0x00, 0x00, 0x00, 0x0e, 0x0f, 0x0f, 0x0c, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x07, 0x0f, 0x09, 0x03, 0x0f, 0x0c, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x07, 0x0d, 0x00, 0x06, 0x0f, 0x0f, 0x0c, 0x00,
    0x00, 0x00, 0x00, 0x07, 0x0d, 0x00, 0x00, 0x0f, 0x0f, 0x0f, 0x0e,
    0x0b, 0x0f, 0x0f, 0x07, 0x0d, 0x0f, 0x0f, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x03, 0x0f, 0x0f, 0x0f, 0x0f, 0x09, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x03, 0x0f, 0x0f, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x07, 0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
// hw_trumpet_bridge: i in [0,1], j in [0,1]
constexpr int HW_TRUMPET_BRIDGE_MASKS[] = {
    0x07, 0x0d,
    0x03, 0x09,
};
// hw_clover_leaf: i in [-5,6], j in [-5,6]
constexpr int HW_CLOVER_LEAF_MASKS[] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x06, 0x0e, 0x0f, 0x0f, 0x0f, 0x0f, 0x0e, 0x0c, 0x00, 0x00,
    0x00, 0x06, 0x0f, 0x0f, 0x0e, 0x0f, 0x0f, 0x0e, 0x0f, 0x0f, 0x0c, 0x00,
    0x00, 0x07, 0x0f, 0x00, 0x03, 0x0f, 0x0f, 0x09, 0x00, 0x0f, 0x0d, 0x00,
    0x00, 0x0f, 0x07, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x06, 0x0d, 0x0f, 0x00,
    0x00, 0x0f, 0x0f, 0x0f, 0x0d, 0x00, 0x00, 0x07, 0x00, 0x0f, 0x0f, 0x0f,
    0x0f, 0x0f, 0x0f, 0x0f, 0x0d, 0x00, 0x00, 0x07, 0x00, 0x0f, 0x0f, 0x00,
    0x00, 0x0f, 0x07, 0x09, 0x00, 0x00, 0x00, 0x00, 0x03, 0x0d, 0x0f, 0x00,
    0x00, 0x07, 0x0f, 0x00, 0x06, 0x00, 0x00, 0x0c, 0x00, 0x0f, 0x0d, 0x00,
    0x00, 0x03, 0x0f, 0x0f, 0x0b, 0x0f, 0x0f, 0x0b, 0x0f, 0x0f, 0x09, 0x00,
    0x00, 0x00, 0x03, 0x0b, 0x0f, 0x0f, 0x0f, 0x0f, 0x0b, 0x09, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00,
};
// hw_clover_leaf_bridge: i in [-1,2], j in [0,1]
constexpr int HW_CLOVER_LEAF_BRIDGE_MASKS[] = {
    0x07, 0x0f, 0x00, 0x0d,
    0x07, 0x0f, 0x00, 0x0d,
};
// hw_diamond_interchange: i in [-2,3], j in [-2,0]
constexpr int HW_DIAMOND_INTERCHANGE_MASKS[] = {
    0x00, 0x07, 0x0f, 0x0f, 0x0d, 0x00,
    0x06, 0x0d, 0x00, 0x00, 0x07, 0x0c,
    0x0f, 0x0f, 0x00, 0x00, 0x0f, 0x0f,
};
// hw_rest_area_parking: i in [-2,-1], j in [-2,3]
constexpr int HW_REST_AREA_PARKING_MASKS[] = {
    0x00, 0x07,
    0x06, 0x0f,
    0x07, 0x0f,
    0x00, 0x00,
    0x03, 0x0f,
    0x00, 0x07,
};

constexpr highway_special_mask_table HIGHWAY_SPECIAL_MASK_TABLES[] = {
    { "hw_bend_", 0, 0, 5, 5, HW_BEND_MASKS },
    { "hw_trumpet_bridge_", 0, 0, 2, 2, HW_TRUMPET_BRIDGE_MASKS },
    { "hw_trumpet_", -3, -3, 11, 8, HW_TRUMPET_MASKS },
    { "hw_clover_leaf_bridge_", -1, 0, 4, 2, HW_CLOVER_LEAF_BRIDGE_MASKS },
    { "hw_clover_leaf_", -5, -5, 12, 12, HW_CLOVER_LEAF_MASKS },
    { "hw_diamond_interchange_", -2, -2, 6, 3, HW_DIAMOND_INTERCHANGE_MASKS },
    { "hw_rest_area_parking_", -2, -2, 2, 6, HW_REST_AREA_PARKING_MASKS },
};


// ---------------------------------------------------------------------------
// Road "ports": per-edge crossing bitmasks decoded from the same mapgen rows
// as the edge masks above.  Bit t of edges[k] is set when drivable pavement
// reaches within 3 tiles of that OMT border at offset t along the edge
// (t runs west->east on N/S edges, north->south on E/W edges).  Edge order is
// N, E, S, W -- indices 0..3, matching the bit positions of ROAD_EDGE_*.
// Unlike the edge masks these carry sub-OMT resolution: they say *where*
// along an edge the road crosses, which the autopilot uses to aim its goal
// zone at exact crossing coordinates instead of scanning tiles heuristically.
// Decoding method identical to the masks and verified bit-for-bit against
// real save tiles (see Audit/plans/autopilot-reliability-analysis.md).

bool parse_slant_cell( const std::string &id, const std::string &prefix,
                       int &i, int &j );

using edge_port_masks = std::array<uint32_t, 4>;

// SLANT_CW_PORTS: prefix=hw_slant_minor_ i[0,2] j[-2,0] cells=9
constexpr std::array<uint32_t, 4> SLANT_CW_PORTS[] = {
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x007fff00u, 0x00ffffffu, 0x00fcfffeu, 0x00fc0000u}, {0x0000fffeu, 0x00000000u, 0x000001ffu, 0x00ffffffu},
    {0x00000000u, 0x00fffff8u, 0x00fe0000u, 0x00000000u}, {0x00fe7fffu, 0x00ffffffu, 0x00fffcffu, 0x00ffffffu}, {0x000000ffu, 0x00000000u, 0x00000001u, 0x00ffffffu},
    {0x00ff0000u, 0x00ffffffu, 0x00fffe00u, 0x00000000u}, {0x00fffe7fu, 0x000001ffu, 0x0001fffcu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
};

// SLANT_CC_PORTS: prefix=hw_slant_minor_cc_ i[-1,1] j[-2,0] cells=9
constexpr std::array<uint32_t, 4> SLANT_CC_PORTS[] = {
    {0x00fffe00u, 0x00ffffffu, 0x00ff0000u, 0x00000000u}, {0x0001fffcu, 0x00ff8000u, 0x00fffe7fu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00fe0000u, 0x001fffffu, 0x00000000u, 0x00000000u}, {0x00fffcffu, 0x00ffffffu, 0x00fe7fffu, 0x00ffffffu}, {0x00000001u, 0x00000000u, 0x000000ffu, 0x00ffffffu},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fcfffeu, 0x00ffffffu, 0x007fff00u, 0x0000003fu}, {0x000001ffu, 0x00000000u, 0x0000fffeu, 0x00ffffffu},
};

// HW_BEND_PORTS: prefix=hw_bend_ i[0,4] j[0,4] cells=16
constexpr std::array<uint32_t, 4> HW_BEND_PORTS[] = {
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00f80000u, 0x00ff8000u, 0x00000000u}, {0x00000000u, 0x00fff800u, 0x00ffffffu, 0x00fc0000u}, {0x00000000u, 0x007fff00u, 0x00ffffffu, 0x00fffc00u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00fff800u, 0x00fff800u, 0x00000000u}, {0x00fffc00u, 0x00ffdfffu, 0x00ffffffu, 0x00ffff00u}, {0x00ffffffu, 0x000ffff7u, 0x0003ffffu, 0x00fff7ffu}, {0x00ffffffu, 0x0000fffeu, 0x00000000u, 0x0007fffbu},
    {0x00000000u, 0x00ff8000u, 0x00f80000u, 0x00000000u}, {0x00ffff00u, 0x00ffffffu, 0x00ffdfffu, 0x00fffc00u}, {0x00ffffffu, 0x000003ffu, 0x000003ffu, 0x00ffffffu}, {0x00000fffu, 0x00000000u, 0x00000000u, 0x0000007fu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00fc0000u, 0x00ffffffu, 0x00fff800u, 0x00000000u}, {0x00fff7ffu, 0x0003ffffu, 0x000ffff7u, 0x00ffffffu}, {0x0000007fu, 0x00000000u, 0x00000000u, 0x00000fffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00fffc00u, 0x00ffffffu, 0x007fff00u, 0x00000000u}, {0x0007fffbu, 0x00000000u, 0x0000fffeu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
};

// HW_TRUMPET_PORTS: prefix=hw_trumpet_ i[-3,7] j[-3,4] cells=41
constexpr std::array<uint32_t, 4> HW_TRUMPET_PORTS[] = {
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00ffffe0u, 0x00ffffffu, 0x00f00000u}, {0x00ffffc0u, 0x0007fbfeu, 0x000000ffu, 0x00ffbff0u}, {0x000001ffu, 0x00ffff80u, 0x00ffff80u, 0x000ffffeu}, {0x00000000u, 0x00000000u, 0x00007fffu, 0x00fffe00u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00c00000u, 0x00ffffffu, 0x00ff0000u, 0x00000000u}, {0x00ffffffu, 0x0000000fu, 0x000003ffu, 0x00ffffffu}, {0x00000003u, 0x00000000u, 0x00000000u, 0x00000001u}, {0x00ffe000u, 0x000003ffu, 0x00000000u, 0x00000000u}, {0x0001ffffu, 0x00ffff00u, 0x00f83fe0u, 0x00007fffu}, {0x00000000u, 0x00000000u, 0x000003ffu, 0x00fff000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00ff0000u, 0x00ffffffu, 0x007f0000u, 0x00000000u}, {0x000003feu, 0x00000000u, 0x000000feu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00c00000u, 0x00c00000u, 0x00000000u}, {0x00c03fe0u, 0x00000007u, 0x000003ffu, 0x00fc0000u}, {0x00001fffu, 0x00fff800u, 0x00ffc000u, 0x0000007fu}, {0x00000000u, 0x00000000u, 0x00007fffu, 0x00ffc000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x007f0000u, 0x00ffffffu, 0x007f0000u, 0x00000000u}, {0x000000feu, 0x00000000u, 0x000000feu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x000001ffu, 0x007fff00u, 0x00ffffffu, 0x007fffffu}, {0x00ff0000u, 0x007fffffu, 0x00ffffffu, 0x007fff00u}, {0x001fffffu, 0x007ffff8u, 0x00ffffffu, 0x007fffffu}, {0x00000000u, 0x007fff00u, 0x00ffffffu, 0x007ffff0u},
    {0x00ffffffu, 0x000ffffeu, 0x00000000u, 0x0000fffeu}, {0x00ffffffu, 0x00fffffeu, 0x00fffffcu, 0x003ffffeu}, {0x00ffffffu, 0x0000fffeu, 0x0000007fu, 0x00fffffeu}, {0x007f0000u, 0x00ffffffu, 0x007f0000u, 0x00000000u}, {0x000000feu, 0x00000000u, 0x000000feu, 0x00ffffffu}, {0x00ffffffu, 0x00e0fffeu, 0x00fc0000u, 0x0000fffeu}, {0x00ffffffu, 0x00fffffeu, 0x00ffffffu, 0x00f0fffeu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fffc00u, 0x0000007fu, 0x00000000u, 0x00000000u}, {0x000003ffu, 0x00ffc000u, 0x00ff8000u, 0x000001ffu}, {0x007f0000u, 0x00ffffffu, 0x007f0007u, 0x00fc0000u}, {0x000000feu, 0x00fc0000u, 0x00e000feu, 0x00ffffffu}, {0x00ffc000u, 0x000001ffu, 0x000001ffu, 0x00ffc000u}, {0x00003fffu, 0x00000000u, 0x00000000u, 0x0000007fu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fe0000u, 0x00003fffu, 0x00000000u, 0x00000000u}, {0x007f001fu, 0x00ffffffu, 0x007ffffcu, 0x003fffffu}, {0x00f800feu, 0x003fffffu, 0x003ffffeu, 0x00ffffffu}, {0x0000007fu, 0x00000000u, 0x00000000u, 0x00003fffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x007ffff0u, 0x00ffffffu, 0x007fff00u, 0x00000000u}, {0x000ffffeu, 0x00000000u, 0x0000fffeu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
};

// HW_TRUMPET_BRIDGE_PORTS: prefix=hw_trumpet_bridge_ i[0,1] j[0,1] cells=4
constexpr std::array<uint32_t, 4> HW_TRUMPET_BRIDGE_PORTS[] = {
    {0x00fffff8u, 0x007fffffu, 0x00fffff8u, 0x00000000u}, {0x001fffffu, 0x00000000u, 0x001fffffu, 0x007fffffu},
    {0x00fffff8u, 0x0000fffeu, 0x00000000u, 0x00000000u}, {0x001fffffu, 0x00000000u, 0x00000000u, 0x0000fffeu},
};

// HW_CLOVER_LEAF_PORTS: prefix=hw_clover_leaf_ i[-5,6] j[-5,6] cells=84
constexpr std::array<uint32_t, 4> HW_CLOVER_LEAF_PORTS[] = {
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x007fff00u, 0x00ffffffu, 0x007fffffu, 0x00f80000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00fe0000u, 0x00fffe00u, 0x00000000u}, {0x00000000u, 0x00ffe000u, 0x00ffffffu, 0x00fe0000u}, {0x00f00000u, 0x00003fffu, 0x000001ffu, 0x00ffe000u}, {0x007fffffu, 0x00ffffffu, 0x007fff00u, 0x00000fffu}, {0x00fffffeu, 0x000007ffu, 0x0000fffeu, 0x00ffffffu}, {0x0000000fu, 0x00ffe000u, 0x00ff8000u, 0x00003fffu}, {0x00000000u, 0x00fe0000u, 0x00ffffffu, 0x00ffe000u}, {0x00000000u, 0x00000000u, 0x00007fffu, 0x00fe0000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00ffff00u, 0x00fe0000u, 0x00000000u}, {0x00fffff0u, 0x00fffeffu, 0x00ffff7fu, 0x00fffff0u}, {0x00ffffffu, 0x00001ffcu, 0x0000000fu, 0x007fffbfu}, {0x000001ffu, 0x00fff800u, 0x00fc0000u, 0x00001ffcu}, {0x007fff00u, 0x00ffffffu, 0x007fffffu, 0x00ffc000u}, {0x0000fffeu, 0x00ffc000u, 0x00fffffeu, 0x00ffffffu}, {0x00ff8000u, 0x00001ffcu, 0x0000003fu, 0x00fff800u}, {0x00ffffffu, 0x007fffbfu, 0x00f00000u, 0x00001ffcu}, {0x000fffffu, 0x00fffff0u, 0x00feffffu, 0x00fffeffu}, {0x00000000u, 0x00000000u, 0x0000007fu, 0x00ffff00u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fe0000u, 0x00ffffffu, 0x00ffe000u, 0x00000000u}, {0x007fffbfu, 0x00000007u, 0x00001ffcu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00f00000u, 0x000007ffu, 0x00000000u, 0x00000000u}, {0x007fffffu, 0x00ffffffu, 0x007fffffu, 0x00ffffffu}, {0x00fffffeu, 0x00ffffffu, 0x00fffffeu, 0x00ffffffu}, {0x0000000fu, 0x00000000u, 0x00000000u, 0x000007ffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fdfffeu, 0x00ffffffu, 0x003ff800u, 0x00000007u}, {0x0000007fu, 0x00000000u, 0x000007ffu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00ffe000u, 0x000001ffu, 0x00003fffu, 0x00f00000u}, {0x00001ffcu, 0x00fc0000u, 0x00fff800u, 0x000001ffu}, {0x00000000u, 0x00000000u, 0x000007ffu, 0x00f00000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00f00000u, 0x00ffe000u, 0x00000000u}, {0x003ff800u, 0x000001ffu, 0x00001fffu, 0x00fc0000u}, {0x000007ffu, 0x00f00000u, 0x00fffc00u, 0x000001ffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x000007ffu, 0x007fff00u, 0x00ffffffu, 0x007fffffu}, {0x00ffc000u, 0x007fffffu, 0x00ffffffu, 0x007fff00u}, {0x00ffffffu, 0x007fffffu, 0x00ffffffu, 0x007fffffu}, {0x0001ffffu, 0x00000000u, 0x0001ffffu, 0x007fffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00ffff80u, 0x007fffffu, 0x00ffff80u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x000003ffu, 0x007fff00u, 0x00ffffffu, 0x007fffffu}, {0x00fff000u, 0x007fffffu, 0x00ffffffu, 0x007fff00u}, {0x0000001fu, 0x007fff00u, 0x00ffffffu, 0x007fffffu},
    {0x00ffffffu, 0x00fffffeu, 0x00f80000u, 0x0000fffeu}, {0x00ffffffu, 0x0000fffeu, 0x00000fffu, 0x00fffffeu}, {0x00ffffffu, 0x00fffffeu, 0x00ffc000u, 0x0000fffeu}, {0x00ffffffu, 0x00fffffeu, 0x00ffffffu, 0x00fffffeu}, {0x0001ffffu, 0x00000000u, 0x0001ffffu, 0x00fffffeu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00ffff80u, 0x00fffffeu, 0x00ffff80u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00ffffffu, 0x0000fffeu, 0x000003ffu, 0x00fffffeu}, {0x00ffffffu, 0x00fffffeu, 0x00ffe000u, 0x0000fffeu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00003fffu, 0x00ff8000u, 0x00ffe000u, 0x0000000fu}, {0x00fff800u, 0x0000003fu, 0x00001ffcu, 0x00ff8000u}, {0x000007ffu, 0x00000000u, 0x00000000u, 0x0000000fu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00ffe000u, 0x0000000fu, 0x00000000u, 0x00000000u}, {0x00001fffu, 0x00ff8000u, 0x003ff800u, 0x0000003fu}, {0x00fffc00u, 0x0000000fu, 0x000007ffu, 0x00ff8000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00ffe000u, 0x00ffffffu, 0x00fe0000u, 0x00000000u}, {0x00001ffcu, 0x00e00000u, 0x007fffbfu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00ffe000u, 0x00f00000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x0000000fu, 0x00ffe000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x003ff800u, 0x00ffffffu, 0x00fdfffeu, 0x00e00000u}, {0x000007ffu, 0x00000000u, 0x0000007fu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fe0000u, 0x0000ffffu, 0x00000000u, 0x00000000u}, {0x00ffff7fu, 0x00ff7fffu, 0x00fffff0u, 0x000fffffu}, {0x0000000fu, 0x003ff800u, 0x00ffffffu, 0x00fdfffeu}, {0x00fc0000u, 0x00001fffu, 0x000001ffu, 0x003ff800u}, {0x007fffffu, 0x00ffffffu, 0x007fff00u, 0x000003ffu}, {0x00fffffeu, 0x000003ffu, 0x0000fffeu, 0x00ffffffu}, {0x0000003fu, 0x003ff800u, 0x00ff8000u, 0x00001fffu}, {0x00f00000u, 0x00fdfffeu, 0x00ffffffu, 0x003ff800u}, {0x00feffffu, 0x000fffffu, 0x000fffffu, 0x00ff7fffu}, {0x0000007fu, 0x00000000u, 0x00000000u, 0x0000ffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fffe00u, 0x0000007fu, 0x00000000u, 0x00000000u}, {0x00ffffffu, 0x000007ffu, 0x00000000u, 0x0000007fu}, {0x000001ffu, 0x00fffc00u, 0x00f00000u, 0x000007ffu}, {0x007fff00u, 0x00ffffffu, 0x007fffffu, 0x00ffe000u}, {0x0000fffeu, 0x00fff000u, 0x00fffffeu, 0x00ffffffu}, {0x00ff8000u, 0x000007ffu, 0x0000000fu, 0x00fffc00u}, {0x00ffffffu, 0x0000007fu, 0x00000000u, 0x000007ffu}, {0x00007fffu, 0x00000000u, 0x00000000u, 0x0000007fu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fffffeu, 0x0000001fu, 0x0000fffeu, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
};

// HW_CLOVER_LEAF_BRIDGE_PORTS: prefix=hw_clover_leaf_bridge_ i[-1,2] j[0,1] cells=6
constexpr std::array<uint32_t, 4> HW_CLOVER_LEAF_BRIDGE_PORTS[] = {
    {0x00f00000u, 0x007fffffu, 0x00f00000u, 0x00000000u}, {0x00ffffffu, 0x007fffffu, 0x00ffffffu, 0x007fffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x0000000fu, 0x00000000u, 0x0000000fu, 0x007fffffu},
    {0x00f00000u, 0x00fffffeu, 0x00f00000u, 0x00000000u}, {0x00ffffffu, 0x00fffffeu, 0x00ffffffu, 0x00fffffeu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x0000000fu, 0x00000000u, 0x0000000fu, 0x00fffffeu},
};

// HW_DIAMOND_INTERCHANGE_PORTS: prefix=hw_diamond_interchange_ i[-2,3] j[-2,0] cells=12
constexpr std::array<uint32_t, 4> HW_DIAMOND_INTERCHANGE_PORTS[] = {
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00e00000u, 0x003fffffu, 0x003ffe00u, 0x00000000u}, {0x007fffffu, 0x00ffffffu, 0x007fff00u, 0x00001fffu}, {0x00fffffeu, 0x00001fffu, 0x0000fffeu, 0x00ffffffu}, {0x00000007u, 0x00000000u, 0x00007ffcu, 0x003fffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00000000u, 0x00fff000u, 0x00ffff00u, 0x00000000u}, {0x001fff80u, 0x00000000u, 0x001fe01fu, 0x00fffe00u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x0001fff8u, 0x00fffe00u, 0x00f807f8u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x0000ffffu, 0x00fff000u},
    {0x00fffff8u, 0x00ffffffu, 0x00fffff8u, 0x001ffff8u}, {0x001fe003u, 0x000ffff0u, 0x001fe003u, 0x00ffffffu}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00c007f8u, 0x00ffffffu, 0x00c007f8u, 0x000ffff0u}, {0x001fffffu, 0x001ffff8u, 0x001fffffu, 0x00ffffffu},
};

// HW_REST_AREA_PARKING_PORTS: prefix=hw_rest_area_parking_ i[-2,-1] j[-2,3] cells=8
constexpr std::array<uint32_t, 4> HW_REST_AREA_PARKING_PORTS[] = {
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00e00000u, 0x00ffffffu, 0x00fffe00u, 0x00000000u},
    {0x00000000u, 0x00fff000u, 0x00fff800u, 0x00000000u}, {0x00ffff80u, 0x00ffffffu, 0x00fffe0fu, 0x00fffe00u},
    {0x00fffc00u, 0x00ffffffu, 0x00fffc00u, 0x00000000u}, {0x00fffe01u, 0x00ffffffu, 0x00fffe01u, 0x00ffffffu},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
    {0x00fff800u, 0x00000fffu, 0x00000000u, 0x00000000u}, {0x00fffe0fu, 0x00ffffffu, 0x00ffff80u, 0x00007fffu},
    {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, {0x00fffe00u, 0x00ffffffu, 0x00e00000u, 0x00000000u},
};


// Straight (non-special) highway segments: single-cell layouts decoded from
// data/json/mapgen/highway/highway.json rows and nested chunks.
constexpr edge_port_masks HW_ROAD_PORTS = { 0x007fff00u, 0x00ffffffu, 0x007fff00u, 0x00000000u };
constexpr edge_port_masks HW_THREE_LANE_PORTS = { 0x007fffffu, 0x00ffffffu, 0x007fffffu, 0x00ffffffu };
constexpr edge_port_masks HW_THREE_LANE_MERGE_W_PORTS = { 0x007fffe0u, 0x00ffffffu, 0x007fffffu, 0x00fffe00u };
constexpr edge_port_masks HW_THREE_LANE_MERGE_E_PORTS = { 0x0007fffeu, 0x00fffe00u, 0x00fffffeu, 0x00ffffffu };
constexpr edge_port_masks HW_RAMP_UP_0_PORTS = { 0x00000000u, 0x00ffe000u, 0x007fff00u, 0x00000000u };
constexpr edge_port_masks HW_RAMP_UP_1_PORTS = { 0x00000000u, 0x00000000u, 0x0000fffeu, 0x00ffe000u };
constexpr edge_port_masks HW_RAMP_DOWN_0_PORTS = { 0x007fff00u, 0x000003ffu, 0x00000000u, 0x00000000u };
constexpr edge_port_masks HW_RAMP_DOWN_1_PORTS = { 0x0000fffeu, 0x00000000u, 0x00000000u, 0x000003ffu };
constexpr edge_port_masks HW_FB_CROSSROAD_PORTS = { 0x00000000u, 0x00ffff00u, 0x00ffff00u, 0x00000000u };
constexpr edge_port_masks HW_MERGE_TO_ROAD_W_PORTS = { 0x000ffff0u, 0x00ffe000u, 0x007fff00u, 0x00000000u };
constexpr edge_port_masks HW_MERGE_TO_ROAD_E_PORTS = { 0x000ffff0u, 0x00000000u, 0x0000fffeu, 0x00ffe000u };

struct highway_special_port_table {
    std::string_view prefix;
    int i_min;
    int j_min;
    int width;
    int height;
    const edge_port_masks *ports;
};

constexpr highway_special_port_table HIGHWAY_SPECIAL_PORT_TABLES[] = {
    { "hw_bend_", 0, 0, 5, 5, HW_BEND_PORTS },
    { "hw_trumpet_bridge_", 0, 0, 2, 2, HW_TRUMPET_BRIDGE_PORTS },
    { "hw_trumpet_", -3, -3, 11, 8, HW_TRUMPET_PORTS },
    { "hw_clover_leaf_bridge_", -1, 0, 4, 2, HW_CLOVER_LEAF_BRIDGE_PORTS },
    { "hw_clover_leaf_", -5, -5, 12, 12, HW_CLOVER_LEAF_PORTS },
    { "hw_diamond_interchange_", -2, -2, 6, 3, HW_DIAMOND_INTERCHANGE_PORTS },
    { "hw_rest_area_parking_", -2, -2, 2, 6, HW_REST_AREA_PARKING_PORTS },
};

// Reverses the low 24 bits of a port mask (offset t -> 23 - t).
uint32_t reverse_port_positions( uint32_t m )
{
    m = ( ( m >> 1 ) & 0x55555555u ) | ( ( m & 0x55555555u ) << 1 );
    m = ( ( m >> 2 ) & 0x33333333u ) | ( ( m & 0x33333333u ) << 2 );
    m = ( ( m >> 4 ) & 0x0F0F0F0Fu ) | ( ( m & 0x0F0F0F0Fu ) << 4 );
    m = ( ( m >> 8 ) & 0x00FF00FFu ) | ( ( m & 0x00FF00FFu ) << 8 );
    m = ( m >> 16 ) | ( m << 16 );
    return m >> 8;
}

// Rotates port masks for oter.get_dir(), mirroring rotate_edge_mask: each
// clockwise step moves edge i to i+1 (N->E->S->W->N); masks leaving the
// vertical edges E and W additionally reverse their offset order.
edge_port_masks rotate_edge_ports( edge_port_masks p, int steps )
{
    steps = ( ( steps % 4 ) + 4 ) % 4;
    for( int s = 0; s < steps; s++ ) {
        edge_port_masks n{};
        n[1] = p[0];
        n[2] = reverse_port_positions( p[1] );
        n[3] = p[2];
        n[0] = reverse_port_positions( p[3] );
        p = n;
    }
    return p;
}

// Canonical (unrotated) port masks for a cell of a large highway special, or
// nullptr when the id is not a known special cell.
const edge_port_masks *special_cell_edge_ports( const std::string &id )
{
    for( const highway_special_port_table &table : HIGHWAY_SPECIAL_PORT_TABLES ) {
        if( id.compare( 0, table.prefix.size(), table.prefix ) != 0 ) {
            continue;
        }
        int i = 0;
        int j = 0;
        const std::string prefix( table.prefix );
        // "hw_slant_minor_" also prefixes "hw_slant_minor_cc_": the port
        // tables are indexed by the numeric suffix, so a cc id parses fine
        // but falls outside the cw table's i range and is skipped there.
        if( !parse_slant_cell( id, prefix, i, j ) ) {
            continue;
        }
        if( i < table.i_min || i >= table.i_min + table.width ||
            j < table.j_min || j >= table.j_min + table.height ) {
            return nullptr;
        }
        return &table.ports[( j - table.j_min ) * table.width + ( i - table.i_min )];
    }
    return nullptr;
}

// Canonical port masks for the straight (non-special) highway segments, or
// nullptr.  hw_road_bridge/hw_supports/hw_reserved are deliberately absent:
// their layouts involve z-level ramps and pillars the 2D model cannot express.
const edge_port_masks *straight_highway_edge_ports( const std::string &id )
{
    if( id == "hw_road" || id == "hw_road_empty" ) {
        return &HW_ROAD_PORTS;
    }
    if( id == "hw_three_lane" ) {
        return &HW_THREE_LANE_PORTS;
    }
    if( id == "hw_three_lane_merge_w" ) {
        return &HW_THREE_LANE_MERGE_W_PORTS;
    }
    if( id == "hw_three_lane_merge_e" ) {
        return &HW_THREE_LANE_MERGE_E_PORTS;
    }
    if( id == "highway_ramp_up_0" ) {
        return &HW_RAMP_UP_0_PORTS;
    }
    if( id == "highway_ramp_up_1" ) {
        return &HW_RAMP_UP_1_PORTS;
    }
    if( id == "highway_ramp_down_0" ) {
        return &HW_RAMP_DOWN_0_PORTS;
    }
    if( id == "highway_ramp_down_1" ) {
        return &HW_RAMP_DOWN_1_PORTS;
    }
    if( id == "hw_fb_crossroad" ) {
        return &HW_FB_CROSSROAD_PORTS;
    }
    if( id == "hw_merge_to_road_w" ) {
        return &HW_MERGE_TO_ROAD_W_PORTS;
    }
    if( id == "hw_merge_to_road_e" ) {
        return &HW_MERGE_TO_ROAD_E_PORTS;
    }
    return nullptr;
}

// Per-edge port masks (rotation applied) for the given overmap terrain, or
// false when the terrain has no known road layout.
bool road_edge_ports_for_oter( const oter_t &oter, edge_port_masks &out )
{
    const std::string id = oter.id_no_dir_or_connections;
    const edge_port_masks *canonical = nullptr;

    int i = 0;
    int j = 0;
    if( parse_slant_cell( id, "hw_slant_minor_cc_", i, j ) ) {
        if( i >= -1 && i <= 1 && j >= -2 && j <= 0 ) {
            canonical = &SLANT_CC_PORTS[( j + 2 ) * 3 + ( i + 1 )];
        }
    } else if( parse_slant_cell( id, "hw_slant_minor_", i, j ) ) {
        if( i >= 0 && i <= 2 && j >= -2 && j <= 0 ) {
            canonical = &SLANT_CW_PORTS[( j + 2 ) * 3 + i];
        }
    }
    if( canonical == nullptr ) {
        canonical = special_cell_edge_ports( id );
    }
    if( canonical == nullptr ) {
        canonical = straight_highway_edge_ports( id );
    }
    if( canonical == nullptr ) {
        return false;
    }
    const int rot = static_cast<int>( oter.get_dir() );
    out = rot == 0 ? *canonical : rotate_edge_ports( *canonical, rot );
    return true;
}

// Edge mask for a cell of a large highway special (bend, trumpet,
// cloverleaf, diamond interchange, rest area parking), or ROAD_MASK_UNKNOWN.
int highway_special_edge_mask( const std::string &id )
{
    for( const highway_special_mask_table &table : HIGHWAY_SPECIAL_MASK_TABLES ) {
        if( id.compare( 0, table.prefix.size(), table.prefix ) != 0 ) {
            continue;
        }
        int i = 0;
        int j = 0;
        const std::string prefix( table.prefix );
        if( !parse_slant_cell( id, prefix, i, j ) ) {
            continue;
        }
        if( i < table.i_min || i >= table.i_min + table.width ||
            j < table.j_min || j >= table.j_min + table.height ) {
            return ROAD_MASK_UNKNOWN;
        }
        return table.masks[( j - table.j_min ) * table.width + ( i - table.i_min )];
    }
    return ROAD_MASK_UNKNOWN;
}

int edge_mask_from_letter_set( const std::string &letters )
{
    int mask = 0;
    for( const char c : letters ) {
        switch( c ) {
            case 'n': mask |= ROAD_EDGE_N; break;
            case 'e': mask |= ROAD_EDGE_E; break;
            case 's': mask |= ROAD_EDGE_S; break;
            case 'w': mask |= ROAD_EDGE_W; break;
            default: return ROAD_MASK_UNKNOWN;
        }
    }
    return mask == 0 ? ROAD_MASK_UNKNOWN : mask;
}

// Parses "<i>_<j>" suffixes of slant overmap terrain ids.
bool parse_slant_cell( const std::string &id, const std::string &prefix,
                       int &i, int &j )
{
    if( id.compare( 0, prefix.size(), prefix ) != 0 ) {
        return false;
    }
    const std::string rest = id.substr( prefix.size() );
    const size_t us = rest.rfind( '_' );
    if( us == std::string::npos ) {
        return false;
    }
    try {
        i = std::stoi( rest.substr( 0, us ) );
        j = std::stoi( rest.substr( us + 1 ) );
    } catch( const std::exception & ) {
        return false;
    }
    return true;
}

// Returns the mask of OMT edges crossed by road for the given overmap
// terrain, or ROAD_MASK_UNKNOWN when the terrain does not define a usable
// road layout (fields, forests, complex interchange specials, ...).
int road_edge_mask_for_oter( const oter_t &oter )
{
    const std::string id = oter.id_no_dir_or_connections;
    int mask = ROAD_MASK_UNKNOWN;

    int i = 0;
    int j = 0;
    if( parse_slant_cell( id, "hw_slant_minor_cc_", i, j ) ) {
        // i in [-1,1], j in [-2,0]
        if( i >= -1 && i <= 1 && j >= -2 && j <= 0 ) {
            mask = SLANT_CC[i + 1][j + 2];
        }
    } else if( parse_slant_cell( id, "hw_slant_minor_", i, j ) ) {
        // i in [0,2], j in [-2,0]
        if( i >= 0 && i <= 2 && j >= -2 && j <= 0 ) {
            mask = SLANT_CW[i][j + 2];
        }
    } else if( id == "hw_road" || id == "hw_road_bridge" || id == "hw_road_empty" ) {
        // Straight dual-carriageway segment: the road band runs along the
        // OMT's N-S axis in its canonical orientation and reaches the N, S
        // and E borders (the paired opposite carriageway lies to the E).
        mask = ROAD_EDGE_N | ROAD_EDGE_E | ROAD_EDGE_S;
    } else if( id == "hw_three_lane" || id == "hw_three_lane_merge_w" ||
               id == "hw_three_lane_merge_e" ) {
        // Wide three-lane highway: pavement reaches all four OMT borders.
        mask = ROAD_EDGES_ALL;
    } else {
        // Regular road tiles encode their edges as letters after "road_"
        // (road_ew, road_nesw, road_wn, road_ne, ...). "road_end_*" are dead
        // ends with ambiguous connectivity -- leave them unconstrained.
        const size_t pos = id.find( "road_" );
        if( pos != std::string::npos ) {
            const std::string rest = id.substr( pos + 5 );
            // "road_end*" / "rural_road_end*" are dead-end stubs whose
            // connectivity is ambiguous -- leave them unconstrained.
            if( rest.compare( 0, 3, "end" ) != 0 ) {
                std::string letters;
                for( const char c : rest ) {
                    if( c == 'n' || c == 'e' || c == 's' || c == 'w' ) {
                        letters += c;
                    } else {
                        break;
                    }
                }
                mask = edge_mask_from_letter_set( letters );
            }
        }
        if( mask == ROAD_MASK_UNKNOWN ) {
            // Large interchange/bend specials carry per-cell edge masks
            // decoded from their mapgen rows (bend, trumpet, cloverleaf,
            // diamond interchange, rest area parking).
            mask = highway_special_edge_mask( id );
        }
    }

    if( mask == ROAD_MASK_UNKNOWN ) {
        return ROAD_MASK_UNKNOWN;
    }
    const int rot = static_cast<int>( oter.get_dir() );
    return rot == 0 ? mask : rotate_edge_mask( mask, rot );
}

int road_edge_mask_at( const tripoint_abs_omt &omt )
{
    const oter_id &id = overmap_buffer.ter_existing( omt );
    const oter_t &oter = id.obj();
    if( oter.id_no_dir_or_connections.empty() ) {
        return ROAD_MASK_UNKNOWN;
    }
    return road_edge_mask_for_oter( oter );
}

// Bit of the OMT edge between two 4-neighbouring OMTs, seen from `from`.
// Returns 0 for hops that are not simple 4-neighbour moves on the same Z
// (e.g. z-level transitions at ramps): those carry no edge information and
// must stay unconstrained.
int edge_bit_towards( const tripoint_abs_omt &from, const tripoint_abs_omt &to )
{
    if( from.z() != to.z() ) {
        return 0;
    }
    const int dx = to.x() - from.x();
    const int dy = to.y() - from.y();
    if( dx > 0 && dy == 0 ) {
        return ROAD_EDGE_E;
    }
    if( dx < 0 && dy == 0 ) {
        return ROAD_EDGE_W;
    }
    if( dy > 0 && dx == 0 ) {
        return ROAD_EDGE_S;
    }
    if( dy < 0 && dx == 0 ) {
        return ROAD_EDGE_N;
    }
    return 0;
}

// Cost of driving hop u -> v at OMT granularity. Heavy penalties mark hops
// where the overmap road layout says no road connects the two OMTs.
int road_hop_cost( const tripoint_abs_omt &u, const tripoint_abs_omt &v )
{
    constexpr int NO_EXIT_PENALTY = 100000;
    constexpr int NO_ROAD_OMT_PENALTY = 50000;
    constexpr int NO_ENTRY_PENALTY = 500;
    const int edge = edge_bit_towards( u, v );
    if( edge == 0 ) {
        // Not a plain 4-neighbour same-Z hop (z transition, teleport, ...):
        // no road-layout information applies.
        return 1;
    }
    int cost = 1;
    const int mu = road_edge_mask_at( u );
    if( mu >= 0 && !( mu & edge ) ) {
        // u's road never reaches the border toward v.
        cost += NO_EXIT_PENALTY;
    }
    const int mv = road_edge_mask_at( v );
    if( mv == 0 ) {
        // v is a highway-terrain OMT whose road layout is known to be empty
        // (e.g. the roadless corner cells of a slant special): entering it
        // means leaving the road entirely.
        cost += NO_ROAD_OMT_PENALTY;
    } else if( mv > 0 && !( mv & edge ) ) {
        // v's road never reaches the border from u. This is only a soft
        // penalty: edge masks derived from overmap terrain ids can miss
        // marginal crossings, so a missing entry edge alone must not force
        // a reroute -- it only makes detours prefer cleaner entries.
        cost += NO_ENTRY_PENALTY;
    }
    return cost;
}

bool road_hop_is_broken( const tripoint_abs_omt &u, const tripoint_abs_omt &v )
{
    const int edge = edge_bit_towards( u, v );
    if( edge == 0 ) {
        return false;
    }
    const int mu = road_edge_mask_at( u );
    if( mu >= 0 && !( mu & edge ) ) {
        return true;
    }
    return road_edge_mask_at( v ) == 0;
}

} // namespace

void overmapbuffer::repair_travel_path_for_roads( std::vector<tripoint_abs_omt> &path )
{
    if( path.size() < 3 ) {
        return;
    }
    // Work in driving order: path is destination-first (front() = final
    // destination, back() = next hop), so reverse it.
    std::vector<tripoint_abs_omt> d( path.rbegin(), path.rend() );

    // Fast path: nothing to repair when no hop is broken.
    bool any_broken = false;
    for( size_t i = 0; i + 1 < d.size() && !any_broken; i++ ) {
        any_broken = road_hop_is_broken( d[i], d[i + 1] );
    }
    if( !any_broken ) {
        return;
    }

    const auto rejoin_index = [&d]( const tripoint_abs_omt &p, size_t after ) {
        for( size_t j = after + 1; j < d.size(); j++ ) {
            if( d[j].xy() == p.xy() && d[j].z() == p.z() ) {
                return j;
            }
        }
        return std::numeric_limits<size_t>::max();
    };

    int expansion_budget = 60000;
    size_t repairs = 0;
    for( size_t i = 0; i + 1 < d.size() && repairs < d.size(); ) {
        if( !road_hop_is_broken( d[i], d[i + 1] ) ) {
            i++;
            continue;
        }

        // Bounded Dijkstra from d[i] over the OMT grid; the first path node
        // popped is the cheapest rejoin point ahead on the route.
        const tripoint_abs_omt start = d[i];
        struct queue_entry {
            int cost;
            tripoint_abs_omt pos;
            bool operator>( const queue_entry &o ) const {
                return cost > o.cost;
            }
        };
        std::priority_queue<queue_entry, std::vector<queue_entry>, std::greater<>> open;
        std::map<tripoint_abs_omt, int> cost_so_far;
        std::map<tripoint_abs_omt, tripoint_abs_omt> parent;
        open.push( { 0, start } );
        cost_so_far[start] = 0;
        tripoint_abs_omt goal = tripoint_abs_omt::invalid;
        size_t goal_j = std::numeric_limits<size_t>::max();
        int expansions = 0;
        while( !open.empty() && expansions < 4000 && expansion_budget > 0 ) {
            const queue_entry cur = open.top();
            open.pop();
            if( cost_so_far[cur.pos] < cur.cost ) {
                continue;
            }
            expansions++;
            expansion_budget--;
            const size_t j = rejoin_index( cur.pos, i );
            if( j != std::numeric_limits<size_t>::max() ) {
                goal = cur.pos;
                goal_j = j;
                break;
            }
            for( const tripoint &dir : { tripoint::east, tripoint::south,
                                         tripoint::west, tripoint::north } ) {
                const tripoint_abs_omt nxt = cur.pos + dir;
                if( nxt.z() != start.z() ) {
                    continue;
                }
                // Keep the search local: detours around a slant/bend special
                // span at most a few OMTs.
                if( std::abs( nxt.x() - start.x() ) + std::abs( nxt.y() - start.y() ) > 14 ) {
                    continue;
                }
                const int ncost = cur.cost + road_hop_cost( cur.pos, nxt );
                auto it = cost_so_far.find( nxt );
                if( it == cost_so_far.end() || ncost < it->second ) {
                    cost_so_far[nxt] = ncost;
                    parent[nxt] = cur.pos;
                    open.push( { ncost, nxt } );
                }
            }
        }

        if( goal.is_invalid() ) {
            // No road-connected detour found; keep the original hop.
            i++;
            continue;
        }

        // Reconstruct the detour start..goal and splice it in, replacing the
        // hops d[i]..d[goal_j].
        std::vector<tripoint_abs_omt> detour;
        for( tripoint_abs_omt p = goal;; p = parent[p] ) {
            detour.push_back( p );
            if( p == start ) {
                break;
            }
        }
        std::reverse( detour.begin(), detour.end() );
        std::vector<tripoint_abs_omt> nd;
        nd.reserve( d.size() + detour.size() );
        nd.insert( nd.end(), d.begin(), d.begin() + i + 1 );
        nd.insert( nd.end(), detour.begin() + 1, detour.end() );
        nd.insert( nd.end(), d.begin() + goal_j + 1, d.end() );
        d = std::move( nd );
        repairs++;
        // The detour's first hop was already the cheapest exit Dijkstra
        // found; re-checking it cannot improve anything and would loop
        // forever when the start cell itself is roadless.  Interior detour
        // hops are still examined as the scan advances through them.
        i++;
    }

    path.assign( d.rbegin(), d.rend() );
    if( repairs > 0 ) {
        DebugLog( D_INFO, D_GAME ) << "autodrive path repair: " << repairs
                                   << " broken hops rerouted, new_len=" << path.size();
    }
}

std::optional<uint32_t> overmapbuffer::road_edge_crossing_mask( const tripoint_abs_omt &u,
        const tripoint_abs_omt &v )
{
    const int edge = edge_bit_towards( u, v );
    if( edge == 0 ) {
        return std::nullopt;
    }
    const oter_id &id_u = ter_existing( u );
    const oter_id &id_v = ter_existing( v );
    if( !id_u.is_valid() || !id_v.is_valid() ) {
        return std::nullopt;
    }
    const oter_t &oter_u = id_u.obj();
    const oter_t &oter_v = id_v.obj();
    edge_port_masks pu{};
    edge_port_masks pv{};
    if( !road_edge_ports_for_oter( oter_u, pu ) ||
        !road_edge_ports_for_oter( oter_v, pv ) ) {
        return std::nullopt;
    }
    // Edge bit -> port index (N,E,S,W = 0,1,2,3); the shared edge is seen from
    // opposite sides, so v's mask sits two positions around the ring.
    const int ei = ( edge == ROAD_EDGE_N ) ? 0 : ( edge == ROAD_EDGE_E ) ? 1 :
                   ( edge == ROAD_EDGE_S ) ? 2 : 3;
    const auto dilate = []( uint32_t m ) {
        return ( ( m << 1 ) | ( m >> 1 ) | m ) & 0x00FFFFFFu;
    };
    return dilate( pu[ei] ) & dilate( pv[( ei + 2 ) % 4] );
}

bool overmapbuffer::reveal_route( const tripoint_abs_omt &source, const tripoint_abs_omt &dest,
                                  int radius, bool road_only )
{
    static const int RADIUS = 4;            // Maximal radius of search (in overmaps)
    static const point_rel_omt O( RADIUS * OMAPX,
                                  RADIUS * OMAPY );   // half-height of the area to search in

    if( source.is_invalid() || dest.is_invalid() ) {
        return false;
    }

    // Local source - center of the local area
    const point_rel_omt start( O );
    // To convert local coordinates to global ones
    const tripoint_abs_omt base = source - start;
    // Local destination - relative to base
    const point_rel_omt finish = ( dest - base ).xy();

    const auto get_ter_at = [&]( const point_rel_omt & p ) {
        return ter( base + p );
    };

    const oter_id oter = get_ter_at( start );
    const auto connection = overmap_connections::guess_for( oter );

    if( !connection ) {
        return false;
    }

    const pf::two_node_scoring_fn<point_rel_omt> estimate =
        [&]( pf::directed_node<point_rel_omt> cur,
    const std::optional<pf::directed_node<point_rel_omt>> & ) {
        int cost = 0;
        const oter_id oter = get_ter_at( cur.pos );
        if( !connection->has( oter ) ) {
            if( road_only ) {
                return pf::node_score::rejected;
            }
            if( is_river( oter ) ) {
                return pf::node_score::rejected; // Can't walk on water
            }
            // Allow going slightly off-road to overcome small obstacles (e.g. craters),
            // but heavily penalize that to make roads preferable
            cost = 250;
        }
        return pf::node_score( cost, manhattan_dist( finish, cur.pos ) );
    };

    // TODO: use overmapbuffer::get_travel_path() with appropriate params instead
    const auto path = pf::greedy_path( start, finish, 2 * O, estimate );

    for( const auto &node : path.nodes ) {
        reveal( base + node.pos, radius );
    }
    return !path.nodes.empty();
}

bool overmapbuffer::check_ot_existing( const std::string &type, ot_match_type match_type,
                                       const tripoint_abs_omt &loc )
{
    const overmap_with_local_coords om_loc = get_existing_om_global( loc );
    if( !om_loc ) {
        return false;
    }
    return om_loc.om->check_ot( type, match_type, om_loc.local );
}

bool overmapbuffer::check_overmap_special_type_existing(
    const overmap_special_id &id, const tripoint_abs_omt &loc )
{
    const overmap_with_local_coords om_loc = get_existing_om_global( loc );
    if( !om_loc ) {
        return false;
    }
    return om_loc.om->check_overmap_special_type( id, om_loc.local );
}

std::optional<overmap_special_id> overmapbuffer::overmap_special_at(
    const tripoint_abs_omt &loc )
{
    const overmap_with_local_coords om_loc = get_om_global( loc );
    return om_loc.om->overmap_special_at( om_loc.local );
}

std::optional<overmap_special_id> overmapbuffer::overmap_special_at_if_loaded(
    const tripoint_abs_omt &loc )
{
    point_abs_om om_pos;
    point_om_omt local;
    std::tie( om_pos, local ) = project_remain<coords::om>( loc.xy() );
    const auto it = overmaps.find( om_pos );
    if( it == overmaps.end() ) {
        return std::nullopt;
    }
    return it->second->overmap_special_at( tripoint_om_omt( local, loc.z() ) );
}

std::optional<mapgen_arguments> overmapbuffer::get_existing_omt_stack_arguments(
    const point_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    return om_loc.om->get_existing_omt_stack_arguments( p );
}

bool overmapbuffer::check_ot( const std::string &type, ot_match_type match_type,
                              const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    return om_loc.om->check_ot( type, match_type, om_loc.local );
}

bool overmapbuffer::check_overmap_special_type( const overmap_special_id &id,
        const tripoint_abs_omt &loc )
{
    const overmap_with_local_coords om_loc = get_om_global( loc );
    return om_loc.om->check_overmap_special_type( id, om_loc.local );
}

void overmapbuffer::add_unique_special( const overmap_special_id &id )
{
    if( contains_unique_special( id ) ) {
        debugmsg( "Globally unique overmap special placed more than once: %s", id.str() );
    }
    global_state.placed_unique_specials.emplace( id );
}

void overmapbuffer::log_unique_special( const overmap_special_id &id )
{
    global_state.unique_special_count[id]++;
}

bool overmapbuffer::contains_unique_special( const overmap_special_id &id ) const
{
    return global_state.placed_unique_specials.find( id ) != global_state.placed_unique_specials.end();
}

static omt_find_params assign_params(
    const std::string &type, int const radius, bool must_be_seen,
    ot_match_type match_type, bool existing_overmaps_only,
    const std::optional<overmap_special_id> &om_special )
{
    omt_find_params params;
    std::vector<std::pair<std::string, ot_match_type>> temp_types;
    std::pair<std::string, ot_match_type> temp_pair;
    temp_pair.first = type;
    temp_pair.second = match_type;
    temp_types.push_back( temp_pair );
    params.types = temp_types;
    params.search_range = radius;
    params.must_see = must_be_seen;
    params.existing_only = existing_overmaps_only;
    params.om_special = om_special;
    return params;
}

bool overmapbuffer::is_findable_location( const tripoint_abs_omt &location,
        const omt_find_params &params )
{
    bool type_matches = false;
    if( params.existing_only ) {
        for( const std::pair<std::string, ot_match_type> &elem : params.types ) {
            type_matches = check_ot_existing( elem.first, elem.second, location );
            if( type_matches ) {
                break;
            }
        }
    } else {
        for( const std::pair<std::string, ot_match_type> &elem : params.types ) {
            type_matches = check_ot( elem.first, elem.second, location );
            if( type_matches ) {
                break;
            }
        }
    }
    if( !type_matches ) {
        return false;
    }

    if( params.must_see && seen( location ) == om_vision_level::unseen ) {
        return false;
    }
    if( params.cant_see && seen( location ) != om_vision_level::unseen ) {
        return false;
    }

    if( params.om_special ) {
        bool meets_om_special = false;
        if( params.existing_only ) {
            meets_om_special = check_overmap_special_type_existing( *params.om_special, location );
        } else {
            meets_om_special = check_overmap_special_type( *params.om_special, location );
        }
        if( !meets_om_special ) {
            return false;
        }
    }

    return true;
}

namespace
{
// Whether an overmap terrain matches any of a search's wanted types, worked out once per
// terrain for the whole search instead of by string comparisons on every tile.
class omt_type_matcher
{
    public:
        explicit omt_type_matcher( const std::vector<std::pair<std::string, ot_match_type>> &types ) :
            types( types ) {}

        bool matches( const oter_id &oter ) {
            const size_t i = static_cast<size_t>( oter.to_i() );
            if( i >= known.size() ) {
                known.resize( std::max( i + 1, overmap_terrains::get_all().size() ), unknown );
            }
            if( known[i] == unknown ) {
                known[i] = std::any_of( types.begin(), types.end(),
                [&oter]( const std::pair<std::string, ot_match_type> &t ) {
                    return is_ot_match( t.first, oter, t.second );
                } ) ? yes : no;
            }
            return known[i] == yes;
        }

    private:
        static constexpr char unknown = 0;
        static constexpr char no = 1;
        static constexpr char yes = 2;
        const std::vector<std::pair<std::string, ot_match_type>> &types;
        std::vector<char> known;
};

// Tests the tiles of a terrain search (one without an overmap special) as
// overmapbuffer::is_findable_location does, but with the type test resolved once per terrain
// and the overmap looked up once per column of tiles. Like is_findable_location, it touches
// (loads, or generates unless existing_only) a column's overmap when it tests the first tile
// there, and only if there are types to test.
class omt_terrain_search
{
    public:
        omt_terrain_search( overmapbuffer &buffer, const omt_find_params &params ) :
            buffer( buffer ), params( params ), matcher( params.types ),
            overmaps_seen( buffer.get_overmap_count() ),
            levels_in_range( std::max( 0, std::min( params.max_z, OVERMAP_HEIGHT ) -
                                       std::max( params.min_z, -OVERMAP_DEPTH ) + 1 ) ) {}

        // The tiles tested next are in this column.
        void start_column( const point_abs_omt &p ) {
            column = p;
            looked_up = false;
        }

        bool findable( int z ) {
            if( params.types.empty() ) {
                return false;
            }
            if( !looked_up ) {
                look_up_overmap();
            }
            if( om == nullptr || z < -OVERMAP_DEPTH || z > OVERMAP_HEIGHT || !layer_may_match( z ) ) {
                return false;
            }
            const tripoint_om_omt p( local, z );
            if( !matcher.matches( om->ter_unsafe( p ) ) ) {
                return false;
            }
            if( params.must_see && om->seen( p ) == om_vision_level::unseen ) {
                return false;
            }
            if( params.cant_see && om->seen( p ) != om_vision_level::unseen ) {
                return false;
            }
            return true;
        }

        // No tile of the current column (in the search's z range) can be findable: there is
        // nothing to look for, no overmap there to look in, or no level of that overmap in the
        // range holds a wanted terrain.
        bool column_done() const {
            return params.types.empty() ||
                   ( looked_up && ( om == nullptr || state->dead_layers >= levels_in_range ) );
        }

    private:
        struct layer_state {
            int tests = 0;
            bool scanned = false;
            bool any_match = false;
        };
        struct overmap_state {
            std::array<layer_state, OVERMAP_LAYERS> layers;
            // levels checked whole and found to hold no wanted terrain
            int dead_layers = 0;
        };
        // After this many tests on one level of an overmap, the whole level is checked for a
        // wanted terrain once, so a search that would find nothing there skips the rest.
        static constexpr int scan_after_tests = 1024;

        bool layer_may_match( int z ) {
            layer_state &layer = state->layers[z + OVERMAP_DEPTH];
            if( layer.scanned ) {
                return layer.any_match;
            }
            if( ++layer.tests < scan_after_tests ) {
                return true;
            }
            layer.scanned = true;
            for( int y = 0; y < OMAPY && !layer.any_match; ++y ) {
                for( int x = 0; x < OMAPX; ++x ) {
                    if( matcher.matches( om->ter_unsafe( tripoint_om_omt( x, y, z ) ) ) ) {
                        layer.any_match = true;
                        break;
                    }
                }
            }
            if( !layer.any_match ) {
                ++state->dead_layers;
            }
            return layer.any_match;
        }

        void look_up_overmap() {
            point_abs_om om_pos;
            std::tie( om_pos, local ) = project_remain<coords::om>( column );
            // Ask again for another overmap, or once an overmap was added (generated, or loaded
            // from disk, which can create others): one that was missing may exist now.
            if( !om_cached || om_pos != om_pos_cached ||
                buffer.get_overmap_count() != overmaps_seen ) {
                om = params.existing_only ? buffer.get_existing( om_pos ) : &buffer.get( om_pos );
                om_pos_cached = om_pos;
                om_cached = true;
                if( buffer.get_overmap_count() != overmaps_seen ) {
                    // a new overmap may have changed its neighbors, so check every level again
                    overmaps_seen = buffer.get_overmap_count();
                    overmap_states.clear();
                }
                state = om == nullptr ? nullptr : &overmap_states[om];
            }
            looked_up = true;
        }

        overmapbuffer &buffer;
        const omt_find_params &params;
        omt_type_matcher matcher;
        int overmaps_seen;
        // levels of the search's z range that an overmap has
        int levels_in_range;
        point_abs_omt column;
        bool looked_up = false;
        bool om_cached = false;
        overmap *om = nullptr;
        point_abs_om om_pos_cached;
        point_om_omt local;
        std::unordered_map<const overmap *, overmap_state> overmap_states;
        overmap_state *state = nullptr;
};
} // namespace

// The overmaps not made yet within special_search_generated_rings of the origin's that have an
// OMT within max_dist of the origin, nearest first, each with the distance to its nearest OMT.
// Searches for an overmap special make these when no overmap made so far holds the special:
// generating overmaps is costly, so only the closest ones.
static std::vector<std::pair<int, point_abs_om>> missing_overmaps_near( overmapbuffer &buffer,
        const tripoint_abs_omt &origin, const int max_dist )
{
    const point_abs_om center = coords::project_to<coords::om>( origin.xy() );
    std::vector<std::pair<int, point_abs_om>> missing;
    for( const point_abs_om &om : closest_points_first( center, 0,
            special_search_generated_rings ) ) {
        const point_abs_omt corner = coords::project_to<coords::omt>( om );
        // how far the origin is outside the overmap's OMTs, on each axis
        const point gap( std::max( { 0, corner.x() - origin.x(),
                                     origin.x() - ( corner.x() + OMAPX - 1 )
                                   } ),
                         std::max( { 0, corner.y() - origin.y(),
                                     origin.y() - ( corner.y() + OMAPY - 1 )
                                   } ) );
        const int om_dist = std::max( gap.x, gap.y );
        if( om_dist <= max_dist && buffer.get_existing( om ) == nullptr ) {
            missing.emplace_back( om_dist, om );
        }
    }
    std::stable_sort( missing.begin(), missing.end(), []( const std::pair<int, point_abs_om> &a,
    const std::pair<int, point_abs_om> &b ) {
        return a.first < b.first;
    } );
    return missing;
}

tripoint_abs_omt overmapbuffer::find_closest(
    const tripoint_abs_omt &origin, const std::string &type, int const radius, bool must_be_seen,
    ot_match_type match_type, bool existing_overmaps_only,
    const std::optional<overmap_special_id> &om_special )
{
    const omt_find_params params = assign_params( type, radius, must_be_seen, match_type,
                                   existing_overmaps_only, om_special );
    return find_closest( origin, params );
}

tripoint_abs_omt overmapbuffer::find_closest( const tripoint_abs_omt &origin,
        const omt_find_params &params )
{
    // Check the origin before searching adjacent tiles!
    if( params.min_distance == 0 && is_findable_location( origin, params ) ) {
        return origin;
    }

    // By default search overmaps within a radius of 4,
    // i.e. C = current overmap, X = overmaps searched:
    // XXXXXXXXX
    // XXXXXXXXX
    // XXXXXXXXX
    // XXXXXXXXX
    // XXXXCXXXX
    // XXXXXXXXX
    // XXXXXXXXX
    // XXXXXXXXX
    // XXXXXXXXX
    //
    // See overmap::place_specials for how we attempt to insure specials are placed within this
    // range.  The actual number is 5 because 1 covers the current overmap,
    // and each additional one expends the search to the next concentric circle of overmaps.
    const int min_dist = params.min_distance;
    const int max_dist = params.search_range ? params.search_range : default_search_range;

    std::vector<tripoint_abs_omt> result;
    int found_dist = std::numeric_limits<int>::max();

    // If we're looking for an existing special we can make use of the OM's map of points with specials rather
    // than searching the whole OM.
    if( params.om_special.has_value() ) {
        const int om_range = max_dist / OMAPX + 1; // +1 because we may be close to OM borders.
        point_abs_om center;
        point_om_omt local;
        std::tie( center, local ) = project_remain<coords::om>( origin.xy() );
        // The closest any OMT of an overmap in ring i (i > 0) can be to origin: the gap from
        // origin to the nearest edge of its own overmap, plus i - 1 whole overmaps.
        const point edge_gap( std::min( local.x() + 1, OMAPX - local.x() ), std::min( local.y() + 1,
                              OMAPY - local.y() ) );
        const overmap_special_id special_id = params.om_special.value();
        tripoint_abs_omt result_pos = tripoint_abs_omt::invalid;

        const auto search_overmap = [&]( const point_abs_om & om, const overmap & om_data ) {
            const point_abs_omt om_base = coords::project_to<coords::omt>( om );
            for( const auto &element : om_data.overmap_special_placements ) {
                if( element.second != special_id || element.first.z() < params.min_z ||
                    element.first.z() > params.max_z ) {
                    continue;
                }
                const tripoint_abs_omt loc = om_base + element.first.raw();
                const int dist_xy = square_dist( origin.xy(), loc.xy() );
                // Ties keep the first match; the unsorted map supplies the randomness.
                if( dist_xy < min_dist || dist_xy > max_dist || dist_xy >= found_dist ) {
                    continue;
                }
                if( is_findable_location( loc, params ) ) {
                    result_pos = loc;
                    found_dist = dist_xy;
                }
            }
        };

        // Keep going outward until no closer match can exist, rather than returning the first
        // ring with a hit: a match just across the border can be far closer than one at the
        // other end of the origin's own overmap (OMAP-B02).
        for( int i = 0; i <= om_range; i++ ) {
            const int ring_min_dist = i == 0 ? 0 : std::min( ( i - 1 ) * OMAPX + edge_gap.x,
                                      ( i - 1 ) * OMAPY + edge_gap.y );
            if( ring_min_dist >= found_dist ) {
                break;
            }
            for( const point_abs_om &om : closest_points_first( center, i, i ) ) {
                if( const overmap *om_data = get_existing( om ) ) {
                    search_overmap( om, *om_data );
                }
            }
        }

        // No overmap made so far holds a match (OMAP-B02): a search allowed to make overmaps
        // makes the missing ones next to the origin's, nearest first, until one holds a match
        // that no other can beat.
        if( result_pos.is_invalid() && !params.existing_only ) {
            for( const std::pair<int, point_abs_om> &next :
                 missing_overmaps_near( *this, origin, max_dist ) ) {
                if( next.first >= found_dist ) {
                    break;
                }
                search_overmap( next.second, get( next.second ) );
            }
        }

        return result_pos;
    } else {
        // The spiral of columns, nearest first, walked without building it up front. Each column
        // is tested on every z-level in range, in the same order as always, so ties between
        // equally close matches come out in the same order too.
        omt_terrain_search search( *this, params );
        find_point_closest_first( origin.xy().raw(), min_dist, max_dist, [&]( const point & raw ) {
            const point_abs_omt loc_xy( raw );
            const int dist_xy = square_dist( origin.xy(), loc_xy );

            if( found_dist < dist_xy ) {
                return true;
            }

            search.start_column( loc_xy );
            for( int z = params.min_z; z <= params.max_z; z++ ) {
                const tripoint_abs_omt loc( loc_xy, z );
                const int dist = square_dist( origin, loc );

                if( found_dist < dist ) {
                    continue;
                }

                if( search.findable( z ) ) {
                    if( dist < found_dist ) {
                        // A strictly closer match replaces the farther ones found so far.
                        result.clear();
                    }
                    found_dist = dist;
                    result.push_back( loc );
                } else if( search.column_done() ) {
                    break;
                }
            }
            return false;
        } );

        return random_entry( result, tripoint_abs_omt::invalid );
    }
}

tripoint_abs_omt overmapbuffer::find_existing_globally_unique( const tripoint_abs_omt &origin,
        const omt_find_params &params )
{
    // Should only be called if the target is present in the set of placed globally unique specials.

    //TODO: Update the globally unique set to contain positions and add code here
    // to return that position and only fall through to the search code below if the position is
    // invalid (because the entry is converted from an earlier version where the position wasn't
    // recorded).
    const tripoint_abs_om center = coords::project_to<coords::om>( origin );

    // Very long range which will take forever if filled. Max is an arbitrary number.
    const overmap_special_id special_id = params.om_special.value();
    for( point_abs_om om : closest_points_first( center.xy(), 0, 100 ) ) {
        if( has( om ) ) {
            overmap &om_data = get( om );
            point_abs_omt om_base = coords::project_to<coords::omt>( om );

            for( auto &element : om_data.overmap_special_placements ) {
                if( element.second == special_id ) {
                    const tripoint_abs_omt loc = om_base + element.first.raw();
                    if( is_findable_location( loc, params ) ) {
                        return loc;
                    }
                }
            }
        }
    }

    return tripoint_abs_omt::invalid;
}

std::vector<tripoint_abs_omt> overmapbuffer::find_all( const tripoint_abs_omt &origin,
        const omt_find_params &params )
{
    std::vector<tripoint_abs_omt> result;
    // dist == 0 means search a whole overmap diameter.
    const int min_dist = params.min_distance;
    const int max_dist = params.search_range ? params.search_range : OMAPX;

    // If we're looking for an existing special we can make use of the OM's map of points with specials rather
    // than searching the whole OM.
    if( params.om_special.has_value() ) {
        const int om_min_range = min_dist / OMAPX;
        const int om_max_range = max_dist / OMAPX + 1; // +1 because we may be close to OM borders.
        const tripoint_abs_om center = coords::project_to<coords::om>( origin );
        const overmap_special_id special_id = params.om_special.value();

        const auto search_overmap = [&]( const point_abs_om & om, const overmap & om_data ) {
            const point_abs_omt om_base = coords::project_to<coords::omt>( om );
            for( const auto &element : om_data.overmap_special_placements ) {
                if( element.second == special_id ) {
                    const tripoint_abs_omt loc = om_base + element.first.raw();
                    if( is_findable_location( loc, params ) ) {
                        const int dist_xy = square_dist( origin.xy(), loc.xy() );

                        if( dist_xy >= min_dist && dist_xy < max_dist ) {
                            result.push_back( loc );
                        }
                    }
                }
            }
        };
        for( const point_abs_om &om : closest_points_first( center.xy(), om_min_range, om_max_range ) ) {
            if( const overmap *om_data = get_existing( om ) ) {
                search_overmap( om, *om_data );
            }
        }
        // As find_closest does: when no overmap made so far holds one (OMAP-B02)
        if( result.empty() && !params.existing_only ) {
            for( const std::pair<int, point_abs_om> &next :
                 missing_overmaps_near( *this, origin, max_dist ) ) {
                search_overmap( next.second, get( next.second ) );
            }
        }
    } else {
        // The spiral around the origin, on its z-level, walked without building it up front.
        omt_terrain_search search( *this, params );
        find_point_closest_first( origin.xy().raw(), min_dist, max_dist, [&]( const point & raw ) {
            const point_abs_omt loc_xy( raw );
            search.start_column( loc_xy );
            if( search.findable( origin.z() ) ) {
                result.emplace_back( loc_xy, origin.z() );
            }
            return false;
        } );
    }

    return result;
}

std::vector<tripoint_abs_omt> overmapbuffer::find_all(
    const tripoint_abs_omt &origin, const std::string &type, int dist, bool must_be_seen,
    ot_match_type match_type, bool existing_overmaps_only,
    const std::optional<overmap_special_id> &om_special )
{
    const omt_find_params params = assign_params( type, dist, must_be_seen, match_type,
                                   existing_overmaps_only, om_special );
    return find_all( origin, params );
}

tripoint_abs_omt overmapbuffer::find_random( const tripoint_abs_omt &origin,
        const omt_find_params &params )
{
    return random_entry( find_all( origin, params ), tripoint_abs_omt::invalid );
}

tripoint_abs_omt overmapbuffer::find_random(
    const tripoint_abs_omt &origin, const std::string &type, int dist, bool must_be_seen,
    ot_match_type match_type, bool existing_overmaps_only,
    const std::optional<overmap_special_id> &om_special )
{
    const omt_find_params params = assign_params( type, dist, must_be_seen, match_type,
                                   existing_overmaps_only, om_special );
    return find_random( origin, params );
}

shared_ptr_fast<npc> overmapbuffer::find_npc( character_id id )
{
    for( auto &it : overmaps ) {
        if( auto p = it.second->find_npc( id ) ) {
            return p;
        }
    }
    return nullptr;
}

void overmapbuffer::populate_followers_vec( std::vector<npc *> &followers,
        bool only_following, bool ignore_hallu ) const
{
    followers.clear();
    for( const character_id &elem : g->get_follower_list() ) {
        shared_ptr_fast<npc> npc_to_get = overmap_buffer.find_npc( elem );
        if( !npc_to_get ||
            ( only_following && !npc_to_get->is_following() ) ||
            ( ignore_hallu && npc_to_get->is_hallucination() ) ) {
            continue;
        }
        npc *npc_to_add = npc_to_get.get();
        followers.push_back( npc_to_add );
    }
}

void overmapbuffer::foreach_npc( const std::function<void( npc & )> &callback )
{
    for( auto &it : overmaps ) {
        for( auto &guy : it.second->npcs ) {
            callback( *guy );
        }
    }
}

shared_ptr_fast<npc> overmapbuffer::find_npc_by_unique_id( const std::string &unique_id )
{
    point_abs_om loc = g->get_unique_npc_location( unique_id );
    return get( loc ).find_npc_by_unique_id( unique_id );
}

std::optional<basecamp *> overmapbuffer::find_camp( const point_abs_omt &p )
{
    // The camp at p, or else the nearest camp at most search_radius OMTs away. This used to scan
    // an off-by-one [-3, +2] window and return the first camp it met, so with two camps close
    // together a lookup of one could return the other (OMAP-B03).
    constexpr int search_radius = 3;
    std::optional<basecamp *> best;
    point_abs_omt best_pos;
    int best_dist = 0;
    for( auto &om_entry : overmaps ) {
        for( std::pair<const point_abs_omt, basecamp> &camp_entry : om_entry.second->camps ) {
            const point_rel_omt offset = camp_entry.first - p;
            if( std::abs( offset.x() ) > search_radius || std::abs( offset.y() ) > search_radius ) {
                continue;
            }
            const int dist = offset.x() * offset.x() + offset.y() * offset.y();
            // Break ties on position so the result doesn't depend on hash map order.
            if( !best || dist < best_dist || ( dist == best_dist && camp_entry.first < best_pos ) ) {
                best = &camp_entry.second;
                best_pos = camp_entry.first;
                best_dist = dist;
            }
        }
    }
    return best;
}

void overmapbuffer::clear_camps( const point_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_existing_om_global( p );
    if( !!om_loc.om ) {
        om_loc.om->clear_camps();
    }
}

void overmapbuffer::insert_npc( const shared_ptr_fast<npc> &who )
{
    cata_assert( who );
    const tripoint_abs_omt npc_omt_pos = who->pos_abs_omt();
    const point_abs_om npc_om_pos = project_to<coords::om>( npc_omt_pos.xy() );
    get( npc_om_pos ).insert_npc( who );
}

shared_ptr_fast<npc> overmapbuffer::remove_npc( const character_id &id )
{
    for( auto &it : overmaps ) {
        if( auto p = it.second->erase_npc( id ) ) {
            return p;
        }
    }
    debugmsg( "overmapbuffer::remove_npc: NPC (%d) not found.", id.get_value() );
    return nullptr;
}

std::vector<shared_ptr_fast<npc>> overmapbuffer::get_npcs_near_player( int radius )
{
    return get_npcs_near( get_player_character().pos_abs_sm(), radius );
}

std::vector<overmap *> overmapbuffer::get_overmaps_near( const tripoint_abs_sm &location,
        const int radius )
{
    return get_overmaps_near( location.xy(), radius );
}

std::vector<overmap *> overmapbuffer::get_overmaps_near( const point_abs_sm &p,
        const int radius )
{
    // Grab the corners of a square around the target location at distance radius.
    // Convert to overmap coordinates and iterate from the minimum to the maximum.
    const point_abs_om start = project_to<coords::om>( p + point( -radius, -radius ) );
    const point_abs_om end = project_to<coords::om>( p + point( radius, radius ) );
    const point_rel_om offset = end - start;

    std::vector<overmap *> result;
    result.reserve( static_cast<size_t>( offset.x() + 1 ) * static_cast<size_t>( offset.y() + 1 ) );

    for( int x = start.x(); x <= end.x(); ++x ) {
        for( int y = start.y(); y <= end.y(); ++y ) {
            if( overmap *existing_om = get_existing( point_abs_om( x, y ) ) ) {
                result.emplace_back( existing_om );
            }
        }
    }

    // Sort the resulting overmaps so that the closest ones are first.
    const point_abs_om center = project_to<coords::om>( p );
    std::sort( result.begin(), result.end(), [&center]( const overmap * lhs,
    const overmap * rhs ) {
        return trig_dist( center, lhs->pos() ) < trig_dist( center, rhs->pos() );
    } );

    return result;
}

std::vector<shared_ptr_fast<npc>> overmapbuffer::get_companion_mission_npcs( int range )
{
    std::vector<shared_ptr_fast<npc>> available;
    // TODO: this is an arbitrary radius, replace with something sane.
    for( const auto &guy : get_npcs_near_player( range ) ) {
        if( guy->has_companion_mission() ) {
            available.push_back( guy );
        }
    }
    return available;
}

std::vector<shared_ptr_fast<npc>> overmapbuffer::get_npcs_near( const tripoint_abs_sm &p,
                               int radius )
{
    std::vector<shared_ptr_fast<npc>> result;
    for( overmap *&it : get_overmaps_near( p.xy(), radius ) ) {
        auto temp = it->get_npcs( [&]( const npc & guy ) {
            // Global position of NPC, in submap coordinates
            const tripoint_abs_sm pos = guy.pos_abs_sm();
            return square_dist( p.xy(), pos.xy() ) <= radius;
        } );
        result.insert( result.end(), temp.begin(), temp.end() );
    }
    return result;
}

std::vector<shared_ptr_fast<npc>> overmapbuffer::get_npcs_near_omt( const tripoint_abs_omt &p,
                               int radius )
{
    std::vector<shared_ptr_fast<npc>> result;
    for( overmap *&it : get_overmaps_near( project_to<coords::sm>( p.xy() ), radius ) ) {
        auto temp = it->get_npcs( [&]( const npc & guy ) {
            // Global position of NPC, in submap coordinates
            tripoint_abs_omt pos = guy.pos_abs_omt();
            return square_dist( p.xy(), pos.xy() ) <= radius;
        } );
        result.insert( result.end(), temp.begin(), temp.end() );
    }
    return result;
}

static radio_tower_reference create_radio_tower_reference( const overmap &om, radio_tower &t,
        const tripoint_abs_sm &center )
{
    // global submap coordinates, same as center is
    const point_abs_sm pos = project_combine( om.pos(), t.pos );
    const int strength = t.strength - rl_dist( tripoint_abs_sm( pos, 0 ), center );
    return radio_tower_reference{ &t, pos, strength };
}

radio_tower_reference overmapbuffer::find_radio_station( const int frequency )
{
    const tripoint_abs_sm center = get_player_character().pos_abs_sm();
    for( overmap *&om : get_overmaps_near( center, RADIO_MAX_STRENGTH ) ) {
        for( radio_tower &tower : om->radios ) {
            const radio_tower_reference rref = create_radio_tower_reference( *om, tower, center );
            if( rref.signal_strength > 0 && tower.frequency == frequency ) {
                return rref;
            }
        }
    }
    return radio_tower_reference{ nullptr, point_abs_sm(), 0 };
}

int overmapbuffer::add_radio_station( const tripoint_abs_omt &p, const int strength,
                                      const std::string &message, const bool weather )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    const point_om_sm pos_sm = project_to<coords::sm>( om_loc.local.xy() );
    if( weather ) {
        om_loc.om->radios.emplace_back( pos_sm, strength, "", radio_type::WEATHER_RADIO );
    } else {
        om_loc.om->radios.emplace_back( pos_sm, strength, message );
    }
    return om_loc.om->radios.back().frequency;
}

int overmapbuffer::remove_radio_stations( const tripoint_abs_omt &p )
{
    const overmap_with_local_coords om_loc = get_om_global( p );
    std::vector<radio_tower> &radios = om_loc.om->radios;
    const size_t before = radios.size();
    radios.erase( std::remove_if( radios.begin(), radios.end(), [&]( const radio_tower & tower ) {
        return project_to<coords::omt>( tower.pos ) == om_loc.local.xy();
    } ), radios.end() );
    return static_cast<int>( before - radios.size() );
}

std::vector<radio_tower_reference> overmapbuffer::find_all_radio_stations()
{
    std::vector<radio_tower_reference> result;
    const tripoint_abs_sm center = get_player_character().pos_abs_sm();
    // perceived signal strength is distance (in submaps) - signal strength, so towers
    // further than RADIO_MAX_STRENGTH submaps away can never be received at all.
    const int radius = RADIO_MAX_STRENGTH;
    for( overmap *&om : get_overmaps_near( center, radius ) ) {
        for( radio_tower &tower : om->radios ) {
            const radio_tower_reference rref = create_radio_tower_reference( *om, tower, center );
            if( rref.signal_strength > 0 ) {
                result.push_back( rref );
            }
        }
    }
    return result;
}

std::vector<camp_reference> overmapbuffer::get_camps_near( const tripoint_abs_sm &location,
        int radius )
{
    std::vector<camp_reference> result;
    for( overmap *om : get_overmaps_near( location, radius ) ) {
        for( const std::pair<const point_abs_omt, basecamp> &camp : om->get_camps() ) {
            const tripoint_abs_omt camp_pt = camp.second.camp_omt_pos();
            const tripoint_abs_sm camp_sm = project_to<coords::sm>( camp_pt );
            const int distance = rl_dist( camp_sm, location );
            if( distance <= radius ) {
                //This is very ugly but camp.second is const and camps should be private and the overmap can't pass back a camp_reference as it would be a circular include
                result.push_back( camp_reference{ om->find_camp( camp_pt.xy() ).value(), camp_sm, distance } );
            }
        }
    }
    std::sort( result.begin(), result.end(), []( const camp_reference & lhs,
    const camp_reference & rhs ) {
        return lhs.get_distance_from_bounds() < rhs.get_distance_from_bounds();
    } );
    return result;
}

std::vector<shared_ptr_fast<npc>> overmapbuffer::get_overmap_npcs()
{
    std::vector<shared_ptr_fast<npc>> result;
    for( auto &om : overmaps ) {
        const overmap &overmap = *om.second;
        for( const auto &guy : overmap.npcs ) {
            result.push_back( guy );
        }
    }
    return result;
}

std::vector<city_reference> overmapbuffer::get_cities_near( const tripoint_abs_sm &location,
        int radius )
{
    std::vector<city_reference> result;

    for( overmap *om : get_overmaps_near( location, radius ) ) {
        result.reserve( result.size() + om->cities.size() );
        std::transform( om->cities.begin(), om->cities.end(), std::back_inserter( result ),
        [&]( city & element ) {
            const auto rel_pos_city = project_to<coords::sm>( element.pos );
            const tripoint_abs_sm abs_pos_city =
                tripoint_abs_sm( project_combine( om->pos(), rel_pos_city ), 0 );
            const int distance = rl_dist( abs_pos_city, location );

            return city_reference{ &element, abs_pos_city, distance };
        } );
    }

    std::sort( result.begin(), result.end(), []( const city_reference & lhs,
    const city_reference & rhs ) {
        return lhs.get_distance_from_bounds() < rhs.get_distance_from_bounds();
    } );

    return result;
}

city_reference overmapbuffer::closest_city( const tripoint_abs_sm &center )
{
    const auto cities = get_cities_near( center, omt_to_sm_copy( OMAPX ) );

    if( !cities.empty() ) {
        return cities.front();
    }

    return city_reference::invalid;
}

city_reference overmapbuffer::closest_known_city( const tripoint_abs_sm &center )
{
    const auto cities = get_cities_near( center, omt_to_sm_copy( OMAPX ) );
    const auto it = std::find_if( cities.begin(), cities.end(),
    [this]( const city_reference & elem ) {
        const tripoint_abs_omt p = project_to<coords::omt>( elem.abs_sm_pos );
        return seen_more_than( p, om_vision_level::outlines );
    } );

    if( it != cities.end() ) {
        return *it;
    }

    return city_reference::invalid;
}

city_reference overmapbuffer::closest_city( const tripoint_abs_sm &center,
        const city_filter &filter )
{
    const tripoint_abs_omt center_omt = project_to<coords::omt>( center );
    const int radius = std::max( OMAPX, filter.max_distance );
    const std::vector<city_reference> cities = get_cities_near( center, omt_to_sm_copy( radius ) );
    const auto it = std::find_if( cities.begin(), cities.end(),
    [this, &filter, &center_omt]( const city_reference & elem ) {
        const tripoint_abs_omt p = project_to<coords::omt>( elem.abs_sm_pos );
        return elem.city->size >= filter.min_size &&
               ( filter.max_size < 0 || elem.city->size <= filter.max_size ) &&
               ( filter.name.empty() || elem.city->name == filter.name ) &&
               ( filter.max_distance < 0 ||
                 rl_dist( p.xy(), center_omt.xy() ) <= filter.max_distance ) &&
               ( !filter.known_only || seen_more_than( p, om_vision_level::outlines ) );
    } );
    return it != cities.end() ? *it : city_reference::invalid;
}

void overmap_feature_grid::clear()
{
    grid_origin = point_abs_om::invalid;
    feature_grid.clear();
}

void overmap_feature_grid::set_grid_origin( const point_abs_om &p )
{
    grid_origin = p;
}

point_abs_om overmap_feature_grid::get_grid_origin() const
{
    return grid_origin;
}

std::vector<overmap_feature_grid_node>
overmap_feature_grid::find_grid_adjacent_features( const point_abs_om &generated_om_pos )
{
    const int c_separation = column_separation;
    const int r_separation = row_separation;

    //generate adjacent intersection points
    std::vector<overmap_feature_grid_node> adjacent_features;
    for( const point &cardinal : four_adjacent_offsets ) {
        const point_abs_om p( generated_om_pos.x() + cardinal.x * c_separation,
                              generated_om_pos.y() + cardinal.y * r_separation );
        if( !feature_point_exists( p ) ) {
            generate_feature_point( p );
        }
        adjacent_features.emplace_back( get_feature_point( p ) );
    }

    //store adjacencies in calling intersection point
    overmap_feature_grid_node this_feature = get_feature_point( generated_om_pos );
    const int adjacencies = four_adjacent_offsets.size();
    for( int i = 0; i < adjacencies; i++ ) {
        if( this_feature.get_adjacent_pos( i ).is_invalid() ) {
            this_feature.set_adjacent_pos( adjacent_features[i].get_grid_pos(), i );
        }
    }
    set_feature_point( generated_om_pos, this_feature );

    return adjacent_features;
}

void overmap_feature_grid::serialize( JsonOut &out ) const
{
    out.start_object();
    out.member( "overmap_highway_offset", grid_origin );
    out.member( "overmap_highway_intersections", feature_grid );
    out.end_object();
}
void overmap_feature_grid::deserialize( const JsonObject &obj )
{
    obj.read( "overmap_highway_offset", grid_origin );
    obj.read( "overmap_highway_intersections", feature_grid );
}

int overmapbuffer::get_unique_special_count( const overmap_special_id &id )
{
    return global_state.unique_special_count[id];
}

int overmapbuffer::get_overmap_count() const
{
    return global_state.overmap_count;
}

int overmapbuffer::get_major_river_count() const
{
    return global_state.major_river_count;
}

void overmapbuffer::inc_major_river_count()
{
    global_state.major_river_count++;
}

unique_special_deck_state &overmapbuffer::get_deck_state(
    const overmap_special_id &id, int successes, int deck_size )
{
    auto [it, inserted] = global_state.unique_special_decks.try_emplace( id );
    unique_special_deck_state &deck = it->second;
    // Reset if: new entry, constraints changed (mod update), or saved
    // state has invalid invariants (corrupt save, manual edit, etc.).
    if( inserted || deck.successes != successes || deck.deck_size != deck_size ||
        deck.cards_remain <= 0 || deck.successes_remain > deck.cards_remain ||
        deck.successes_remain > successes || deck.to_place < 0 ) {
        deck.successes = successes;
        deck.deck_size = deck_size;
        deck.successes_remain = successes;
        deck.cards_remain = deck_size;
        if( inserted ) {
            deck.to_place = 0;
        }
        // On constraint change, keep to_place -- those draws already happened.
    }
    return deck;
}

void overmapbuffer::consume_deck_placement( const overmap_special_id &id )
{
    auto it = global_state.unique_special_decks.find( id );
    if( it != global_state.unique_special_decks.end() && it->second.to_place > 0 ) {
        it->second.to_place--;
    }
}

bool overmap_feature_grid::feature_point_exists( const point_abs_om &intersection_om ) const
{
    return feature_grid.find( intersection_om.to_string_writable() ) !=
           feature_grid.end();
}

void overmap_feature_grid::generate_feature_point( const point_abs_om &generated_om_pos )
{
    if( !feature_point_exists( generated_om_pos ) ) {
        overmap_feature_grid_node new_intersection( generated_om_pos );
        generate_offset( new_intersection );
        add_msg_debug( debugmode::DF_HIGHWAY, "Generated intersection at overmap %s.",
                       new_intersection.get_offset_pos().to_string_writable() );
        feature_grid.insert( { generated_om_pos.to_string_writable(), new_intersection } );
    }
}

std::vector<point_abs_om> overmap_feature_grid::find_feature_point_bounds( const point_abs_om
        & generated_om_pos )
{
    const int c_separation = column_separation;
    const int r_separation = row_separation;

    const point_abs_om center = grid_origin;
    const point_rel_om diff = generated_om_pos - center;

    const double col_diff = diff.x() / static_cast<double>( c_separation );
    const double row_diff = diff.y() / static_cast<double>( r_separation );
    const int colsign = std::copysign( 1.0, col_diff );
    const int rowsign = std::copysign( 1.0, row_diff );
    const bool col_aligned = diff.x() % c_separation == 0;
    const bool row_aligned = diff.y() % r_separation == 0;
    const int col = static_cast<int>( col_diff ) + ( colsign == -1 && !col_aligned ? -1 : 0 );
    const int row = static_cast<int>( row_diff ) + ( rowsign == -1 && !row_aligned ? -1 : 0 );

    point_abs_om top_left( center.x() + col * c_separation, center.y() + row * r_separation );
    std::vector<point_abs_om> bounds = { top_left + point_rel_om( c_separation, r_separation ),
                                         top_left + point_rel_om( 0, r_separation ),
                                         top_left + point_rel_om( c_separation, 0 ),
                                         top_left
                                       };
    for( const point_abs_om &p : bounds ) {
        if( !feature_point_exists( p ) ) {
            generate_feature_point( p );
        }
    }
    return bounds;
}


std::string overmapbuffer::get_description_at( const tripoint_abs_sm &where, bool draw_origin )
{
    const oter_id oter = ter( project_to<coords::omt>( where ) );
    om_vision_level vision = seen( project_to<coords::omt>( where ) );
    nc_color ter_color = oter->get_color( vision );
    std::string ter_name = colorize( oter->get_name( vision ), ter_color );
    if( oter->blends_adjacent( vision ) ) {
        oter_vision::blended_omt blended = oter_vision::get_blended_omt_info(
                                               project_to<coords::omt>( where ), vision );
        ter_color = blended.color;
        ter_name = colorize( blended.name, ter_color );
    }

    if( where.z() != 0 ) {
        return ter_name;
    }

    const city_reference closest_cref = closest_known_city( where );

    if( !closest_cref ) {
        if( draw_origin ) {
            return ter_name + "\n" + get_origin( oter->get_type_id()->src );
        } else {
            return ter_name;
        }
    }

    const struct city &closest_city = *closest_cref.city;
    const std::string closest_city_name = colorize( closest_city.name, c_yellow );
    const direction dir = direction_from( closest_cref.abs_sm_pos, where );
    const std::string dir_name = colorize( direction_name( dir ), c_light_gray );

    const int sm_size = omt_to_sm_copy( closest_cref.city->size );
    const int sm_dist = closest_cref.distance;

    //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
    std::string format_string = pgettext( "terrain description", "%1$s %2$s from %3$s" );
    if( sm_dist <= 3 * sm_size / 4 ) {
        if( sm_size >= 16 ) {
            // The city is big enough to be split in districts.
            if( sm_dist <= sm_size / 4 ) {
                //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
                format_string = pgettext( "terrain description", "%1$s in central %3$s" );
            } else {
                //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
                format_string = pgettext( "terrain description", "%1$s in %2$s %3$s" );
            }
        } else {
            //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
            format_string = pgettext( "terrain description", "%1$s in %3$s" );
        }
    } else if( sm_dist <= sm_size ) {
        if( sm_size >= 8 ) {
            // The city is big enough to have outskirts.
            //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
            format_string = pgettext( "terrain description", "%1$s on the %2$s outskirts of %3$s" );
        } else {
            //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
            format_string = pgettext( "terrain description", "%1$s in %3$s" );
        }
    }

    if( draw_origin ) {
        format_string += "\n" + get_origin( oter->get_type_id()->src );
    }
    return string_format( format_string, ter_name, dir_name, closest_city_name );
}

void overmapbuffer::display_description_at( const tripoint_abs_sm &where, bool draw_origin )
{
    const oter_id oter = ter( project_to<coords::omt>( where ) );
    om_vision_level vision = seen( project_to<coords::omt>( where ) );
    nc_color ter_color = oter->get_color( vision );
    std::string ter_name = colorize( oter->get_name( vision ), ter_color );

    auto draw_origin_line = [&draw_origin, &oter]() {
        if( draw_origin ) {
            ImGui::NewLine();
            cataimgui::TextColoredParagraph( c_light_gray, get_origin( oter->get_type_id()->src ) );
        }
    };

    if( oter->blends_adjacent( vision ) ) {
        oter_vision::blended_omt blended = oter_vision::get_blended_omt_info(
                                               project_to<coords::omt>( where ), vision );
        ter_color = blended.color;
        ter_name = colorize( blended.name, ter_color );
    }

    if( where.z() != 0 ) {
        cataimgui::TextColoredParagraph( ter_color, ter_name );
        return;
    }

    const city_reference closest_cref = closest_known_city( where );

    if( !closest_cref ) {
        cataimgui::TextColoredParagraph( ter_color, ter_name );
        draw_origin_line();
        return;
    }

    const struct city &closest_city = *closest_cref.city;
    const std::string closest_city_name = colorize( closest_city.name, c_yellow );
    const direction dir = direction_from( closest_cref.abs_sm_pos, where );
    const std::string dir_name = colorize( direction_name( dir ), c_light_gray );

    const int sm_size = omt_to_sm_copy( closest_cref.city->size );
    const int sm_dist = closest_cref.distance;

    //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
    std::string format_string = pgettext( "terrain description", "%1$s %2$s from %3$s" );
    if( sm_dist <= 3 * sm_size / 4 ) {
        if( sm_size >= 16 ) {
            // The city is big enough to be split in districts.
            if( sm_dist <= sm_size / 4 ) {
                //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
                format_string = pgettext( "terrain description", "%1$s in central %3$s" );
            } else {
                //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
                format_string = pgettext( "terrain description", "%1$s in %2$s %3$s" );
            }
        } else {
            //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
            format_string = pgettext( "terrain description", "%1$s in %3$s" );
        }
    } else if( sm_dist <= sm_size ) {
        if( sm_size >= 8 ) {
            // The city is big enough to have outskirts.
            //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
            format_string = pgettext( "terrain description", "%1$s on the %2$s outskirts of %3$s" );
        } else {
            //~ First parameter is a terrain name, second parameter is a direction, and third parameter is a city name.
            format_string = pgettext( "terrain description", "%1$s in %3$s" );
        }
    }

    cataimgui::TextColoredParagraph( ter_color, string_format( format_string, ter_name, dir_name,
                                     closest_city_name ) );
    draw_origin_line();
}

void overmapbuffer::spawn_monster( const tripoint_abs_sm &p, bool spawn_nonlocal )
{
    point_abs_om omp;
    tripoint_om_sm current_submap_loc;
    std::tie( omp, current_submap_loc ) = project_remain<coords::om>( p );
    overmap &om = get( omp );
    std::vector<std::unordered_map<tripoint_abs_ms, horde_entity>*> monster_bucket =
        om.hordes.entity_group_at( current_submap_loc );
    if( monster_bucket.empty() ) {
        return;
    }
    map &here = get_map();

    struct queued_node {
        tripoint_abs_ms pos;
        horde_map::node_type node;
    };
    std::vector<queued_node> to_spawn;
    for( std::unordered_map<tripoint_abs_ms, horde_entity> *monster_tree : monster_bucket ) {
        for( auto it = monster_tree->begin(); it != monster_tree->end(); ) {
            auto cur = it++;
            tripoint_abs_ms pos = cur->first;
            to_spawn.push_back( queued_node{ pos, monster_tree->extract( cur ) } );
        }
    }
    om.hordes.clear_chunk( current_submap_loc );

    // Deterministic order, preserving bucket sequence as tie-break.
    std::stable_sort( to_spawn.begin(), to_spawn.end(),
    []( const queued_node & a, const queued_node & b ) {
        return a.pos < b.pos;
    } );

    for( queued_node &entry : to_spawn ) {
        const tripoint_bub_ms local = here.get_bub( entry.pos );
        if( !spawn_nonlocal ) {
            cata_assert( here.inbounds( local ) );
        }
        monster *placed = nullptr;
        if( entry.node.mapped().monster_data ) {
            placed = g->place_critter_around( make_shared_fast<monster>(
                                                  *entry.node.mapped().monster_data ),
                                              local, 1, true );
            // TODO: make sure entity data such as destination is synched
        } else {
            placed = g->place_critter_around( entry.node.mapped().type_id->id, local, 1 );
        }
        if( placed ) {
            placed->on_load();
        } else {
            om.hordes.insert( std::move( entry.node ) );
        }
    }
}

void overmapbuffer::spawn_mongroup( const tripoint_abs_sm &p, const mongroup_id &type, int count )
{
    point_abs_om omp;
    tripoint_om_sm submap_loc;
    std::tie( omp, submap_loc ) = project_remain<coords::om>( p );
    overmap &om = get( omp );
    om.spawn_mongroup( submap_loc, type, count );
}

void overmapbuffer::despawn_monster( const monster &critter )
{
    tripoint_abs_om omp = project_to<coords::om>( critter.pos_abs() );
    overmap &om = get( omp.xy() );
    // Store the monster using coordinates local to the overmap

    if( critter.is_nemesis() ) {
        //if the monster is the 'hunted' trait's nemesis, it becomes an overmap horde
        om.place_nemesis( critter.pos_abs_omt() );
    } else {
        om.hordes.spawn_entity( critter.pos_abs(), critter );
    }
}

horde_entity *overmapbuffer::entity_at( const tripoint_abs_ms &p )
{
    point_abs_om omp;
    tripoint_om_ms oms;
    std::tie( omp, oms ) = project_remain<coords::om>( p );
    overmap &om = get( omp );
    return om.entity_at( oms );
}

std::vector<std::unordered_map<tripoint_abs_ms, horde_entity>*> overmapbuffer::hordes_at(
    const tripoint_abs_omt &p, int filter )
{
    point_abs_om omp;
    tripoint_om_omt omt;
    std::tie( omp, omt ) = project_remain<coords::om>( p );
    overmap &om = get( omp );
    return om.hordes_at( omt, filter );
}

horde_entity &overmapbuffer::spawn_monster( const tripoint_abs_ms &p, mtype_id id )
{
    // Get the overmap coordinates and get the overmap, sm is now local to that overmap
    point_abs_om omp;
    tripoint_om_sm sm;
    std::tie( omp, sm ) = project_remain<coords::om>( project_to<coords::sm>( p ) );
    overmap &om = get( omp );
    return om.spawn_monster( p, id );
}

overmapbuffer::t_notes_vector overmapbuffer::get_notes( int z, std::string_view pattern )
{
    t_notes_vector result;
    for( auto &it : overmaps ) {
        const overmap &om = *it.second;
        for( int i = 0; i < OMAPX; i++ ) {
            for( int j = 0; j < OMAPY; j++ ) {
                tripoint_om_omt p( i, j, z );
                const std::string &note = om.note( p );
                if( note.empty() ) {
                    continue;
                }
                if( !lcmatch( note, pattern ) ) {
                    // pattern not found in note text
                    continue;
                }
                result.emplace_back(
                    project_combine( om.pos(), p.xy() ),
                    om.note( p )
                );
            }
        }
    }
    return result;
}

overmapbuffer::t_extras_vector overmapbuffer::get_extras( int z, std::string_view pattern )
{
    overmapbuffer::t_extras_vector result;
    for( auto &it : overmaps ) {
        const overmap &om = *it.second;
        for( int i = 0; i < OMAPX; i++ ) {
            for( int j = 0; j < OMAPY; j++ ) {
                tripoint_om_omt p( i, j, z );
                const map_extra_id &extra = om.extra( p );
                if( extra.is_null() ) {
                    continue;
                }
                const std::string &extra_text = extra.c_str();
                if( !lcmatch( extra_text, pattern ) ) {
                    // pattern not found in note text
                    continue;
                }
                result.emplace_back(
                    project_combine( om.pos(), p.xy() ),
                    om.extra( p )
                );
            }
        }
    }
    return result;
}

bool overmapbuffer::is_safe( const tripoint_abs_omt &p )
{
    for( mongroup *&mongrp : monsters_at( p ) ) {
        if( !mongrp->is_safe() ) {
            return false;
        }
    }
    return true;
}

bool overmapbuffer::is_in_city( const tripoint_abs_omt &p )
{
    point_abs_om overmap_pos;
    tripoint_om_omt potential_city_tile;
    std::tie( overmap_pos, potential_city_tile ) = project_remain<coords::om>( p );
    overmap &target_overmap = get( overmap_pos );
    return target_overmap.is_in_city( potential_city_tile );
}

std::optional<std::vector<tripoint_abs_omt>> overmapbuffer::place_special(
            const overmap_special &special, const tripoint_abs_omt &origin, om_direction::type dir,
            const bool must_be_unexplored, const bool force )
{
    const overmap_with_local_coords om_loc = get_om_global( origin );

    // Only place this special if we can actually place it per its criteria, or we're forcing
    // the placement, which is mostly a debug behavior, since a forced placement may not function
    // correctly (e.g. won't check correct underlying terrain).

    if( om_loc.om->can_place_special(
            special, om_loc.local, dir, must_be_unexplored ) || force ) {
        // Get the closest city that is within the overmap because
        // all of the overmap generation functions only function within
        // the single overmap. If future generation is hoisted up to the
        // buffer to spawn overmaps, then this can also be changed accordingly.
        const city c = om_loc.om->get_nearest_city( om_loc.local );
        std::vector<tripoint_abs_omt> result;
        for( const tripoint_om_omt &p : om_loc.om->place_special(
                 special, om_loc.local, dir, c, must_be_unexplored, force ) ) {
            result.push_back( project_combine( om_loc.om->pos(), p ) );
        }
        return result;
    }
    return std::nullopt;
}

bool overmapbuffer::place_special( const overmap_special_id &special_id,
                                   const tripoint_abs_omt &center, int radius )
{
    const int rad = radius ? radius : default_search_range;

    // First find the requested special. If it doesn't exist, we're done here.
    bool found = false;
    overmap_special special;
    for( const overmap_special &elem : overmap_specials::get_all() ) {
        if( elem.id == special_id ) {
            special = elem;
            found = true;
            break;
        }
    }
    if( !found ) {
        return false;
    }

    // Force our special to occur just once when we're spawning it here.
    special.force_one_occurrence();

    // If our longest side is greater than the OMSPEC_FREQ, just use that instead.
    const int longest_side = std::min( special.longest_side(), OMSPEC_FREQ );

    // Predefine our sectors to search in.
    om_special_sectors sectors = get_sectors( longest_side );

    // Get all of the overmaps within the defined radius of the center.
    for( overmap * const &om : get_overmaps_near(
             project_to<coords::sm>( center ), omt_to_sm_copy( rad ) ) ) {

        // The special's EOC condition, once per overmap: the placement below doesn't test it
        // (OMAP-J07).
        if( !special.eoc_condition_allows( *om ) ) {
            continue;
        }

        // Build an overmap_special_batch for the special on this overmap.
        std::vector<const overmap_special *> specials;
        specials.push_back( &special );
        overmap_special_batch batch( om->pos(), specials );

        // Filter the sectors to those which are in range of our center point, so
        // that we don't end up creating specials in areas that are outside of our radius,
        // since the whole point is to create a special that is within the parameters.
        std::vector<point_om_omt> sector_points_in_range;
        std::copy_if( sectors.sectors.begin(), sectors.sectors.end(),
        std::back_inserter( sector_points_in_range ), [&]( point_om_omt & p ) {
            const point_abs_omt global_sector_point = project_combine( om->pos(), p );
            // We'll include this sector if it's within our radius. We reduce the radius by
            // the length of the longest side of our special so that we don't end up in a
            // scenario where one overmap terrain of the special is within the radius but the
            // rest of it is outside the radius (due to size, rotation, etc), which would
            // then result in us placing the special but then not finding it later if we
            // search using the same radius value we used in placing it.
            return square_dist( global_sector_point, center.xy() ) <= rad - longest_side;
        } );
        om_special_sectors sectors_in_range {sector_points_in_range, sectors.sector_width};

        // Attempt to place the specials using our batch and sectors. We
        // require they be placed in unexplored terrain right now.
        om->place_specials_pass( batch, sectors_in_range, true, true );

        // The place special pass will erase specials that have reached their
        // maximum number of instances so first check if its been erased.
        if( batch.empty() ) {
            return true;
        }

        // Hasn't been erased, so lets check placement counts.
        for( const overmap_special_placement &special_placement : batch ) {
            if( special_placement.instances_placed > 0 ) {
                // It was placed, lets get outta here.
                return true;
            }
        }
    }

    // If we got this far, we've failed to make the placement.
    return false;
}
