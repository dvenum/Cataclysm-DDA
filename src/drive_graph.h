#pragma once

#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "coordinates.h"
#include "point.h"
#include "type_id.h"

namespace drive_graph {

// What kind of vehicle the graph is built for. Mirrors the land_ok /
// water_ok / air_ok flags of vehicle::autodrive_controller::data.
struct nav_params {
    bool land_ok = true;
    bool water_ok = false;
    bool air_ok = false;
};

// Ensures all submaps of the OMTs in the inclusive rectangle
// [min_omt, max_omt] are present in MAPBUFFER, generating missing ones
// with the same mechanism map::loadn() uses. Generates all z-levels.
void ensure_generated( const tripoint_abs_omt &min_omt, const tripoint_abs_omt &max_omt );

// Static drivability of a single tile from its terrain and furniture.
// Mirrors vehicle::autodrive_controller::check_drivable_physical()
// minus dynamic obstacles (vehicles, creatures, items, traps, visibility),
// so the graph describes where a vehicle *can* go, not what currently blocks it.
bool is_drivable_terrain( const ter_id &terrain, const furn_id &furniture,
                          const nav_params &params );

// Tile-level drivable graph over a rectangle of overmap terrain.
//
// Nodes are tripoint_abs_ms (absolute tile coordinates incl. z-level).
// Edges join 4-adjacent drivable tiles on the same z-level, plus ramp
// links: a tile with TFLAG_RAMP_UP connects to the drivable tile directly
// above it, TFLAG_RAMP_DOWN to the one below (same rule as
// vehicle::autodrive_controller::enqueue_if_ramp).
//
// Built from submaps in MAPBUFFER only; missing submaps are skipped, so
// call ensure_generated() first for unexplored regions.
class graph {
    public:
        // Builds over OMTs [min_omt, max_omt] inclusive and z-levels
        // [z_min, z_max] inclusive.
        static graph build( const tripoint_abs_omt &min_omt, const tripoint_abs_omt &max_omt,
                            int z_min, int z_max, const nav_params &params = {} );

        bool empty() const {
            return nodes_.empty();
        }
        size_t size() const {
            return nodes_.size();
        }
        const std::unordered_set<tripoint_abs_ms> &nodes() const {
            return nodes_;
        }
        bool contains( const tripoint_abs_ms &p ) const;
        const std::vector<tripoint_abs_ms> &neighbors( const tripoint_abs_ms &p ) const;

        // BFS shortest path with uniform per-tile cost. The result includes
        // `from` and `to`; empty if either is not in the graph or they are
        // in different connected components.
        std::vector<tripoint_abs_ms> shortest_path( const tripoint_abs_ms &from,
                                                    const tripoint_abs_ms &to ) const;

        // Finds the graph node nearest to `p` by expanding a square ring
        // search up to `max_ring` tiles in x/y (z must match). Returns false
        // if no node is found.
        bool nearest_node( const tripoint_abs_ms &p, int max_ring,
                           tripoint_abs_ms &out ) const;

    private:
        std::unordered_set<tripoint_abs_ms> nodes_;
        std::unordered_map<tripoint_abs_ms, std::vector<tripoint_abs_ms>> adj_;
};

// Summary of one 4-connected cluster of highway-special OMTs found by
// audit_region(). cells_* is the bounding box of the special cells
// themselves; graph_* is the region the drive_graph was built over
// (cells bbox plus a one-OMT margin).
struct special_cluster_report {
    tripoint_abs_omt cells_min;
    tripoint_abs_omt cells_max;
    tripoint_abs_omt graph_min;
    tripoint_abs_omt graph_max;
    size_t node_count = 0;
    size_t edge_count = 0;
    size_t component_count = 0;
    size_t largest_component = 0;
};

struct region_report {
    int special_cells = 0;
    std::vector<special_cluster_report> clusters;
};

// Scans the inclusive OMT rectangle [min_omt, max_omt] for highway-special
// cells (overmap_buffer.ter_existing, so unloaded overmaps are skipped),
// groups them into 4-connected clusters and, for each cluster, generates
// any missing submaps (ensure_generated) and builds the drive_graph over
// the cluster bbox plus a one-OMT margin at all z-levels. Lets existing
// saves be processed retroactively; primarily a debug aid.
region_report audit_region( const tripoint_abs_omt &min_omt, const tripoint_abs_omt &max_omt,
                            const nav_params &params = {} );

} // namespace drive_graph
