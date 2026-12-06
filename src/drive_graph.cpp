#include "drive_graph.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <queue>
#include <set>

#include "calendar.h"
#include "flag.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "mapdata.h"
#include "overmapbuffer.h"
#include "submap.h"
#include "type_id.h"

namespace {
static const ter_str_id ter_t_open_air( "t_open_air" );
} // namespace

namespace drive_graph {

namespace {

// Number of tiles per submap edge (submaps are SEEX x SEEY tiles).
constexpr int SUBMAP_TILE = SEEX;

// All submaps covering one OMT (2x2).
std::array<point_abs_sm, 4> omt_submaps_xy( const tripoint_abs_omt &omt )
{
    const point_abs_sm base = project_to<coords::sm>( omt.xy() );
    return { { base, point_abs_sm( base.x() + 1, base.y() ),
               point_abs_sm( base.x(), base.y() + 1 ),
               point_abs_sm( base.x() + 1, base.y() + 1 ) } };
}

} // namespace

void ensure_generated( const tripoint_abs_omt &min_omt, const tripoint_abs_omt &max_omt )
{
    for( int x = min_omt.x(); x <= max_omt.x(); x++ ) {
        for( int y = min_omt.y(); y <= max_omt.y(); y++ ) {
            const tripoint_abs_omt omt( x, y, 0 );
            // Same completeness check as map::loadn: every z-level of all
            // four submaps must exist, otherwise the OMT is (re)generated.
            bool complete = true;
            for( const point_abs_sm &sm_xy : omt_submaps_xy( omt ) ) {
                for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT && complete; z++ ) {
                    if( !MAPBUFFER.submap_exists( tripoint_abs_sm( sm_xy, z ) ) ) {
                        complete = false;
                    }
                }
                if( !complete ) {
                    break;
                }
            }
            if( !complete ) {
                smallmap tmpmap;
                tmpmap.generate( omt, calendar::turn, true );
            }
        }
    }
}

bool is_drivable_terrain( const ter_id &terrain, const furn_id &furniture,
                          const nav_params &params )
{
    if( furniture != furn_str_id::NULL_ID() && furniture.obj().movecost != 0 ) {
        return false;
    }
    if( terrain == ter_str_id::NULL_ID() ) {
        return false;
    }
    if( terrain == ter_t_open_air ) {
        return params.air_ok;
    }
    const ter_t &terrain_type = terrain.obj();
    if( params.water_ok && terrain_type.has_flag( ter_furn_flag::TFLAG_SWIMMABLE ) ) {
        return true;
    }
    if( !params.land_ok ) {
        return false;
    }
    if( terrain_type.movecost <= 0 ) {
        return false;
    } else if( terrain_type.movecost == 2 ||
               terrain_type.has_flag( ter_furn_flag::TFLAG_NOCOLLIDE ) ) {
        return true;
    } else if( terrain_type.is_smashable() ) {
        return false;
    } else if( terrain_type.has_flag( ter_furn_flag::TFLAG_LIQUID ) ) {
        return false;
    }
    return true;
}

graph graph::build( const tripoint_abs_omt &min_omt, const tripoint_abs_omt &max_omt,
                    int z_min, int z_max, const nav_params &params )
{
    graph g;

    // First pass: collect drivable nodes and remember which tiles have ramp flags.
    struct ramp_link {
        tripoint_abs_ms from;
        int dz;
    };
    std::vector<ramp_link> ramp_links;

    for( int omt_x = min_omt.x(); omt_x <= max_omt.x(); omt_x++ ) {
        for( int omt_y = min_omt.y(); omt_y <= max_omt.y(); omt_y++ ) {
            for( const point_abs_sm &sm_xy : omt_submaps_xy( tripoint_abs_omt( omt_x, omt_y, 0 ) ) ) {
                for( int z = z_min; z <= z_max; z++ ) {
                    const submap *sm = MAPBUFFER.lookup_submap( tripoint_abs_sm( sm_xy, z ) );
                    if( sm == nullptr ) {
                        continue;
                    }
                    const int tile_x0 = sm_xy.x() * SUBMAP_TILE;
                    const int tile_y0 = sm_xy.y() * SUBMAP_TILE;
                    for( int ly = 0; ly < SUBMAP_TILE; ly++ ) {
                        for( int lx = 0; lx < SUBMAP_TILE; lx++ ) {
                            const point_sm_ms local( lx, ly );
                            const ter_id ter = sm->get_ter( local );
                            const furn_id furn = sm->get_furn( local );
                            if( !is_drivable_terrain( ter, furn, params ) ) {
                                continue;
                            }
                            const tripoint_abs_ms node( tile_x0 + lx, tile_y0 + ly, z );
                            g.nodes_.insert( node );
                            const ter_t &tter = ter.obj();
                            if( params.land_ok ) {
                                if( tter.has_flag( ter_furn_flag::TFLAG_RAMP_UP ) &&
                                    z < OVERMAP_HEIGHT ) {
                                    ramp_links.push_back( { node, +1 } );
                                }
                                if( tter.has_flag( ter_furn_flag::TFLAG_RAMP_DOWN ) &&
                                    z > -OVERMAP_DEPTH ) {
                                    ramp_links.push_back( { node, -1 } );
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Second pass: 4-adjacency edges between drivable nodes.
    static const std::array<point, 4> dirs = { { point( 1, 0 ), point( -1, 0 ),
                                                point( 0, 1 ), point( 0, -1 ) } };
    for( const tripoint_abs_ms &node : g.nodes_ ) {
        std::vector<tripoint_abs_ms> &nbs = g.adj_[node];
        nbs.reserve( 6 );
        for( const point &d : dirs ) {
            const tripoint_abs_ms nb( node.x() + d.x, node.y() + d.y, node.z() );
            if( g.nodes_.count( nb ) ) {
                nbs.push_back( nb );
            }
        }
    }

    // Ramp links: connect a ramp tile to the drivable tile directly above
    // or below it on the adjacent z-level, like enqueue_if_ramp does.
    for( const ramp_link &link : ramp_links ) {
        const tripoint_abs_ms dst( link.from.x(), link.from.y(), link.from.z() + link.dz );
        if( g.nodes_.count( dst ) ) {
            g.adj_[link.from].push_back( dst );
            g.adj_[dst].push_back( link.from );
        }
    }

    return g;
}

bool graph::contains( const tripoint_abs_ms &p ) const
{
    return nodes_.count( p ) != 0;
}

const std::vector<tripoint_abs_ms> &graph::neighbors( const tripoint_abs_ms &p ) const
{
    static const std::vector<tripoint_abs_ms> none;
    const auto it = adj_.find( p );
    return it == adj_.end() ? none : it->second;
}

std::vector<tripoint_abs_ms> graph::shortest_path( const tripoint_abs_ms &from,
        const tripoint_abs_ms &to ) const
{
    std::vector<tripoint_abs_ms> result;
    if( !contains( from ) || !contains( to ) ) {
        return result;
    }
    if( from == to ) {
        result.push_back( from );
        return result;
    }

    std::unordered_map<tripoint_abs_ms, tripoint_abs_ms> prev;
    std::queue<tripoint_abs_ms> q;
    std::unordered_set<tripoint_abs_ms> seen;
    q.push( from );
    seen.insert( from );
    while( !q.empty() ) {
        const tripoint_abs_ms cur = q.front();
        q.pop();
        if( cur == to ) {
            break;
        }
        for( const tripoint_abs_ms &nb : neighbors( cur ) ) {
            if( seen.insert( nb ).second ) {
                prev[nb] = cur;
                q.push( nb );
            }
        }
    }
    if( !prev.count( to ) && to != from ) {
        return result;
    }

    for( tripoint_abs_ms cur = to;; cur = prev.at( cur ) ) {
        result.push_back( cur );
        if( cur == from ) {
            break;
        }
    }
    std::reverse( result.begin(), result.end() );
    return result;
}

bool graph::nearest_node( const tripoint_abs_ms &p, int max_ring,
                          tripoint_abs_ms &out ) const
{
    if( contains( p ) ) {
        out = p;
        return true;
    }
    for( int r = 1; r <= max_ring; r++ ) {
        for( int dy = -r; dy <= r; dy++ ) {
            for( int dx = -r; dx <= r; dx++ ) {
                if( std::max( std::abs( dx ), std::abs( dy ) ) != r ) {
                    continue;
                }
                const tripoint_abs_ms cand( p.x() + dx, p.y() + dy, p.z() );
                if( contains( cand ) ) {
                    out = cand;
                    return true;
                }
            }
        }
    }
    return false;
}

region_report audit_region( const tripoint_abs_omt &min_omt, const tripoint_abs_omt &max_omt,
                            const nav_params &params )
{
    region_report rep;

    // Collect highway-special cells in the requested rectangle.
    std::set<std::pair<int, int>> special;
    for( int x = min_omt.x(); x <= max_omt.x(); x++ ) {
        for( int y = min_omt.y(); y <= max_omt.y(); y++ ) {
            const tripoint_abs_omt omt( x, y, 0 );
            if( overmap_buffer.ter_existing( omt )->is_highway_special() ) {
                special.emplace( x, y );
                rep.special_cells++;
            }
        }
    }

    // Group into 4-connected clusters via flood fill.
    static const std::array<std::pair<int, int>, 4> dirs = { {
        { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }
    } };
    while( !special.empty() ) {
        std::vector<std::pair<int, int>> cluster;
        std::queue<std::pair<int, int>> q;
        const auto seed = *special.begin();
        special.erase( seed );
        q.push( seed );
        while( !q.empty() ) {
            const auto cur = q.front();
            q.pop();
            cluster.push_back( cur );
            for( const auto &d : dirs ) {
                const std::pair<int, int> nb{ cur.first + d.first, cur.second + d.second };
                if( special.erase( nb ) > 0 ) {
                    q.push( nb );
                }
            }
        }

        special_cluster_report cr;
        cr.cells_min = tripoint_abs_omt( cluster.front().first, cluster.front().second, 0 );
        cr.cells_max = cr.cells_min;
        for( const auto &c : cluster ) {
            cr.cells_min.x() = std::min( cr.cells_min.x(), c.first );
            cr.cells_min.y() = std::min( cr.cells_min.y(), c.second );
            cr.cells_max.x() = std::max( cr.cells_max.x(), c.first );
            cr.cells_max.y() = std::max( cr.cells_max.y(), c.second );
        }
        // One-OMT margin so entry/exit edges are inside the graph region.
        cr.graph_min = tripoint_abs_omt( cr.cells_min.x() - 1, cr.cells_min.y() - 1, 0 );
        cr.graph_max = tripoint_abs_omt( cr.cells_max.x() + 1, cr.cells_max.y() + 1, 0 );

        ensure_generated( cr.graph_min, cr.graph_max );
        const graph g = graph::build( cr.graph_min, cr.graph_max,
                               -OVERMAP_DEPTH, OVERMAP_HEIGHT, params );
        cr.node_count = g.size();
        for( const tripoint_abs_ms &n : g.nodes() ) {
            cr.edge_count += g.neighbors( n ).size();
        }
        cr.edge_count /= 2;

        // Connected components via BFS over the node set.
        std::unordered_set<tripoint_abs_ms> seen;
        for( const tripoint_abs_ms &start : g.nodes() ) {
            if( !seen.insert( start ).second ) {
                continue;
            }
            cr.component_count++;
            size_t comp_size = 0;
            std::queue<tripoint_abs_ms> comp_q;
            comp_q.push( start );
            while( !comp_q.empty() ) {
                const tripoint_abs_ms cur = comp_q.front();
                comp_q.pop();
                comp_size++;
                for( const tripoint_abs_ms &nb : g.neighbors( cur ) ) {
                    if( seen.insert( nb ).second ) {
                        comp_q.push( nb );
                    }
                }
            }
            cr.largest_component = std::max( cr.largest_component, comp_size );
        }

        rep.clusters.push_back( cr );
    }

    return rep;
}

} // namespace drive_graph
