#include "vehicle.h" // IWYU pragma: associated

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "avatar.h"
#include "character.h"
#include "coordinates.h"
#include "creature_tracker.h"
#include "cuboid_rectangle.h"
#include "cursesdef.h"
#include "debug.h"
#include "drive_graph.h"
#include "enums.h"
#include "flood_fill.h"
#include "hash_utils.h"
#include "map.h"
#include "map_iterator.h"
#include "map_memory.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "mdarray.h"
#include "messages.h"
#include "overmapbuffer.h"
#include "point.h"
#include "tileray.h"
#include "translations.h"
#include "type_id.h"
#include "veh_type.h"
#include "vpart_position.h"

/*
 * This file contains code that allows a vehicle to be driven by an in-game character (most
 * likely the player character) to some remote destination, following a path of adjacent overmap
 * tile (OMT) coordinates, while avoiding any obstacles along the way.
 *
 * The main entry point is do_autodrive(), which is intended to be called from the do_turn() of
 * a long-running activity. This will cause the driver character to perform one or more driving
 * actions (as long as they have enough moves), which could be steering and/or changing the
 * desired speed. The driver may also do nothing if the vehicle is going in the right
 * direction.
 *
 * Most of the logic is inside the private implementation class autodrive_controller, which is
 * instantiated at the beginning of an autodrive activity and cleaned up at the end. This class
 * caches information about the vehicle, driver and the local terrain in order to minimize the
 * amount of computation required on each invocation of do_autodrive().
 *
 * Upon reaching a new overmap tile, as well as once initially, the autodrive algorithm will
 * try to find a path that takes the vehicle from its current position through the current
 * and next OMT in order to reach the 2nd next OMT in the overall path to destination (which
 * is obtained from driver.omt_path). Thus we always plan ahead 2 OMTs worth of navigation,
 * but we only follow the first half of the route, then recompute a new route for the next
 * 2 OMTs. This ensures that we don't drive up to the edge of an OMT only to get stuck due
 * to a large obstacle that can't be driven around from that position (a dead end) and instead
 * we always choose to cross OMT boundaries in a position from which we are guaranteed to be
 * able to continue onward.
 *
 * The pathfinding algorithm being employed is A*. The graph being searched is made up of nodes
 * denoted by x and y coordinates as well as a direction of travel. Since steering changes the
 * vehicle's direction in increments of 15 degrees there are 360/15 possible orientations. By
 * limiting navigation to 2 OMTs at a time we have a maximum search space of 2*24*24*24 nodes.
 * In practice, A* finds a good path after visiting fewer than 50 nodes due to the heuristic
 * function that estimates which nodes are most likely to lead to the destination (which is
 * based on proximity to the "exit zone" leading to the next OMT and whether the vehicle is
 * pointing towards the middle of that zone). Although there can be many paths that we could
 * take to get through to the next OMT, we just take the first one we find since it tends to
 * be the most direct and is usually near-optimal. When the way is blocked we'll either give
 * up after exhausting the search space or after we hit a limit on the search length.
 *
 * In order to build the search graph for A*, we consider every possible map tile and orientation
 * in the search zone and we figure out whether the vehicle's pivot point could be placed there
 * without the vehicle overlapping some obstacle (a collision-free placement). The pivot point
 * is the part of the vehicle that moves the least while steering and is usually between the
 * wheels of the vehicle, closer to the non-steerable ones. The pathfinding problem reduces to
 * finding a path for the pivot point to follow through the set of possible positions and
 * orientations (nodes). In order to figure out the possible connections between nodes (the
 * edges of the graph) we consider a limited set of actions that the driver can perform at
 * each location: nothing, steer left or steer right (possibly more than once). Given a current
 * node, current speed and amount of steering we can predict where the vehicle's pivot point
 * will end up in 1 turn and connect the 2 nodes.
 *
 * In order to keep the search space small we only consider paths traveled at constant speed
 * (otherwise we'd have to add speed as an extra attribute in every node). When we need to
 * compute a new path we first try to use the maximum safe autodrive speed (which is typically
 * much less than the vehicle's max speed). If we can't find a path we cut the speed in half and
 * try again, repeating until we succeed or reach the minimum speed. When the target speed is
 * different from the current speed of the vehicle we try to estimate how long it will take to
 * reach that speed and take that into account when simulating the first few edges (they'll be
 * shorter or longer than the rest).
 *
 * Once we have generated a sequence of nodes to follow, we do not invoke A* again until we reach
 * the next OMT. We simply cache the path and on every subsequent call to do_autodrive() we
 * check where we are on that path, what node we're supposed to reach next and what action we
 * should use to get there. However, sometimes the simplified simulation used to compute the
 * search graph fails to accurately predict where the vehicle will end up. This could be because
 * there was too much error in an approximation (such as time to accelerate) or the driving
 * conditions changed (ran over a mound of dirt that interfered with steering). When such a
 * discrepancy is detected, autodrive will fall back to "safe mode", cutting the speed to the
 * minimum (1 tile per second) and recomputing the path.
 *
 * Since the navigation graph is cached and not updated in response to dynamic obstacles (such
 * as animals) autodrive will also perform collision detection at every turn, before taking
 * any action that may end the turn. If a possible collision is detected autodrive will enter
 * "safe mode", reducing speed and recomputing. If the speed is already at minimum it will
 * abort instead with a warning message.
 *
 * In most cases when autodrive aborts it will not automatically stop the vehicle. Stopping
 * may be undesirable since nearby enemies could get into the vehicle. It is up to the player
 * to either stop or continue driving manually for a while. However, when aborting due to a
 * collision (which happened despite collision detection, i.e. there was a simulation discrepancy
 * near an obstacle) the brakes will be engaged.
 *
 * In order to prevent exploiting the system to navigate in the dark, autodrive will also
 * perform visibility checks. Not being able to see anything in front of the vehicle will
 * immediately cancel (or fail to start) autodrive. If the driver has only partial visibility
 * of the front of the vehicle, safe mode will engage limiting the speed. Furthermore, the
 * driver needs to either see or have map memory for the map tiles in the current OMT; all
 * unseen tiles will be treated as obstacles during pathfinding. In practice, this means
 * that driving at night should only be possible through familiar terrain with limited
 * lights / night vision or through unfamiliar terrain but with good headlights / excellent
 * night vision.
 *
 * In order to keep the memory footprint small and constant, this implementation uses a different
 * coordinate system for the navigation caches than on the game map. The "nav map" is always
 * allocated to the size of two OMTs wide and two OMTs tall. Picture it like having one OMT `a` on
 * the left and one OMT `b` on the right. The coordinates of the nav map are translated and
 * rotated so that `a` is always the current OMT and `b` is the next OMT we are trying to reach.
 * So even if, for example, we are planning a route south, the nav map is still allocated as two
 * OMTs wide, but its coordinates are instead rotated when we want to deal with actual game map
 * coordinates.
 *
 * Additional greedy optimization has been added to the main A* algorithm to increase autodrive
 * maximum speed whenever possible. If the path calculated by A* does not contain any turns,
 * we can increase the vehicle speed for this segment. This is mostly applicable when the car
 * is traversing via roads across long distances.
 */

static const ter_str_id ter_t_open_air( "t_open_air" );

static constexpr int OMT_SIZE = coords::map_squares_per( coords::omt );
// Highway-special routing (try_special_route_goal): how far ahead along the
// drive_graph path the carrot goal is placed, how far to search for the
// nearest graph node around the vehicle, and the z-level margin around the
// vehicle's level covered by the graph.
static constexpr int SPECIAL_CARROT_DIST = 14;
static constexpr int SPECIAL_NEAR_RING = 30;
static constexpr int SPECIAL_Z_MARGIN = 3;
static constexpr int NAV_MAP_NUM_OMT = 2;
static constexpr int NAV_MAP_SIZE_X = NAV_MAP_NUM_OMT * OMT_SIZE;
// The nav window is two OMTs tall (one either side of the overmap path's
// OMT row): roads that weave or curve laterally would otherwise leave the
// search space and the planner would either fail outright or hug the walls.
static constexpr int NAV_MAP_SIZE_Y = 2 * OMT_SIZE;
// Offset applied to edge-local y coordinates (0..OMT_SIZE) so they land on
// the OMT row band inside the taller nav window.
static constexpr int EDGE_Y_OFFSET = NAV_MAP_SIZE_Y / 2 - OMT_SIZE / 2;
static constexpr int NAV_VIEW_PADDING = OMT_SIZE;
static constexpr int NAV_VIEW_SIZE_X = NAV_MAP_SIZE_X + 2 * NAV_VIEW_PADDING;
static constexpr int NAV_VIEW_SIZE_Y = NAV_MAP_SIZE_Y + 2 * NAV_VIEW_PADDING;
static constexpr int TURNING_INCREMENT = 15;
static constexpr int NUM_ORIENTATIONS = 360 / TURNING_INCREMENT;
// min and max speed in tiles/s
static constexpr int MIN_SPEED_TPS = 1;
static constexpr int MAX_CAUTIOUS_SPEED_TPS = 3;
static constexpr int MAX_GREEDY_SPEED_TPS = 10;
// 16 tiles/s is roughly 55 knots, helicopter efficiency is greatest around 50-70 knots.
static constexpr int MAX_AIR_SPEED_TPS = 16;
static constexpr int VMIPH_PER_TPS = static_cast<int>( vehicles::vmiph_per_tile );

namespace
{
/**
 * Data type representing a vehicle orientation, which corresponds to an angle that is
 * a multiple of TURNING_INCREMENT degrees, measured from the x axis.
 * Range: [0, NUM_ORIENTATIONS)
 */
enum class orientation : int8_t {
    d0 = 0,
};

/*
 * Rotation amount which is a multiple of 90 degrees.
 */
enum class quad_rotation : int {
    d0 = 0, d90, d180, d270,
};

/**
 * Data type representing the convex hull of a vehicle under a particular rotation.
 */
struct vehicle_profile {
    tileray tdir;
    // Points occupied by the convex hull of the vehicle. Coordinates relative to pivot.
    std::vector<point_rel_ms> occupied_zone;
    // Points to check for collision when moving one step in this direction.
    // Coordinates relative to pivot.
    std::vector<point_rel_ms> collision_points;
};

/**
 * Data type describing how what driving actions to perform at a given location
 * in order to follow the current path to destination.
 */
struct navigation_step {
    tripoint_abs_ms pos;
    orientation steering_dir;
    int target_speed_tps;
};
} // namespace

/**
 * The address of a navigation node, i.e. a position and orientation on the nav map.
 */
namespace
{
// NOLINTNEXTLINE(cata-xy)
struct node_address {
    int16_t x;
    int16_t y;
    orientation facing_dir;
    bool operator== ( const node_address &other ) const {
        return x == other.x && y == other.y && facing_dir == other.facing_dir;
    }
    point get_point() const {
        return {x, y};
    }
};
} // namespace

namespace
{
struct node_address_hasher {
    std::size_t operator()( const node_address &addr ) const {
        std::uint64_t val = addr.x;
        val = ( val << 16 ) + addr.y;
        val = ( val << 16 ) + static_cast<int>( addr.facing_dir );
        return cata::hash64( val );
    }
};

/*
 * A node address annotated with its heuristic score, an approximation of how
 * much it would cost to reach the goal from this node.
 */
struct scored_address {
    struct node_address addr;
    int16_t score;
    bool operator> ( const scored_address &other ) const {
        return score > other.score;
    }
};
} // namespace

namespace
{
/*
 * Data structure representing a navigation node that is known to be reachable. Contains
 * information about the path to get there and enough information about the state of
 * the vehicle and driver to predict which nodes can be reached on the next turn.
 */
struct navigation_node {
    node_address prev;
    int16_t cost;
    int16_t tileray_steps;
    int16_t speed;
    int8_t target_speed_tps;
    // number of consecutive nodes reached by steering; used to cap speed
    // through sustained turns
    int8_t turn_streak;
    bool is_goal;
};

// All nodes discovered by the A* search, keyed by address.
using known_node_map = std::unordered_map<node_address, navigation_node, node_address_hasher>;

/*
 * Data type describing a point transformation via translation and rotation.
 */
struct coord_transformation {
    point pre_offset;
    quad_rotation rotation;
    point post_offset;

    point transform( const point &p ) const;
    tripoint transform( const point &p, int z ) const;
    orientation transform( orientation dir ) const;
    node_address transform( const point &p, orientation dir ) const;
    coord_transformation inverse() const;
};

/*
 * Collection of points for which there is still some check left to do, and a list of points
 * that have already been visited. Used for remembering which points are up/down ramps when
 * evaluating obstacles. Ramps will lead to obstacle-detection on another z-level
 */
struct point_queue {
    std::queue<tripoint_bub_ms> to_check;
    std::unordered_set<tripoint_bub_ms> visited;
    void enqueue( const tripoint_bub_ms &p ) {
        if( visited.find( p ) == visited.end() ) {
            to_check.push( p );
        }
    }
};
} // namespace

namespace
{
/**
 * Data structure that caches all the data needed in order to navigate from one
 * OMT to the next OMT along the path to destination. Main components:
 * - the view map (precomputed obstacle positions)
 * - the nav map (valid positions and orientations where the vehicle pivot may be placed)
 * - the navigation path found by A* search
 */
struct auto_navigation_data {
    tripoint_abs_omt current_omt;
    tripoint_abs_omt next_omt;
    tripoint_abs_omt next_next_omt;

    // boundaries of the view map
    half_open_rectangle<point> view_bounds;
    // boundaries of the nav map
    half_open_rectangle<point> nav_bounds;
    // boundaries of the next omt in nav map coords
    half_open_rectangle<point> next_omt_bounds;
    // transformation from nav map to game map coords
    coord_transformation nav_to_map;
    // transformation from view map to game map coords
    coord_transformation view_to_map;
    // transformation from nav map to view map coords
    coord_transformation nav_to_view;

    bool land_ok;
    bool water_ok;
    bool air_ok;
    bool is_flying;
    // the maximum speed to consider driving at when using A*, in tiles/s
    int max_cautious_speed_tps;
    // the maximum speed to consider driving at when using greedy approach, in tiles/s
    int max_greedy_speed_tps;
    // max acceleration
    std::vector<int> acceleration;
    // max amount of steering actions per turn
    int max_steer;

    std::array<vehicle_profile, NUM_ORIENTATIONS> profiles;
    // known obstacles on the view map
    cata::mdarray<bool, point, NAV_VIEW_SIZE_X, NAV_VIEW_SIZE_Y> is_obstacle;
    // surface quality penalty per point on the view map: 0 on flat paved surfaces,
    // higher on unpaved or rough terrain (mirrors veh_drag_cost in pathfinding.cpp)
    cata::mdarray<int, point, NAV_VIEW_SIZE_X, NAV_VIEW_SIZE_Y> drag_cost;
    // z-level of where the ground is per point on the view map
    // Almost always same as the OMT's z, but might differ per mapsquare if we are driving up or down ramps
    cata::mdarray<int, point, NAV_VIEW_SIZE_X, NAV_VIEW_SIZE_Y> ground_z;
    // where on the nav map the vehicle pivot may be placed
    std::array<cata::mdarray<bool, point, NAV_VIEW_SIZE_X, NAV_VIEW_SIZE_Y>, NUM_ORIENTATIONS>
    valid_positions;
    // BFS distance (tiles, capped) from each view tile to the nearest obstacle;
    // used to prefer paths that keep lateral clearance from walls and guardrails
    cata::mdarray<uint8_t, point, NAV_VIEW_SIZE_X, NAV_VIEW_SIZE_Y> obstacle_dist;
    // per (facing, nav position): minimum obstacle_dist under the occupied zone
    std::array<cata::mdarray<uint8_t, point, NAV_VIEW_SIZE_X, NAV_VIEW_SIZE_Y>, NUM_ORIENTATIONS>
    pos_clearance;
    // node addresses that are valid end positions
    std::unordered_set<node_address, node_address_hasher> goal_zone;
    // the middle of the goal zone, in nav map coords
    std::array<point, NAV_MAP_NUM_OMT> goal_points;
    // diagnostics describing the goal edge chosen by compute_goal_zone
    point goal_edge_dir = point::zero;
    bool goal_edge_preferred = false;
    bool goal_edge_crossing = false;
    int goal_edge_hops_ahead = -1;

    // computed path to next OMT
    std::vector<navigation_step> path;

    void clear() {
        current_omt = { 0, 0, -100 };
        path.clear();
    }
    vehicle_profile &profile( orientation dir ) {
        return profiles.at( static_cast<int>( dir ) );
    }
    const vehicle_profile &profile( orientation dir ) const {
        return profiles.at( static_cast<int>( dir ) );
    }
    bool &valid_position( orientation dir, point p ) {
        return valid_positions[static_cast<int>( dir )][p.x][p.y];
    }
    bool valid_position( orientation dir, point p ) const {
        return valid_positions[static_cast<int>( dir )][p.x][p.y];
    }
    bool valid_position( const node_address &addr ) const {
        return valid_position( addr.facing_dir, point( addr.x, addr.y ) );
    }
    // transforms a point from map coords into view map coords
    point to_view( const tripoint_abs_ms &p ) const {
        return view_to_map.inverse().transform( p.raw().xy() );
    }
    // transforms a point from map bub coords into view map coords
    point to_view( const map &here, const tripoint_bub_ms &p ) const {
        return to_view( here.get_abs( p ) );
    }
    // returns `p` adjusted so that the z-level is placed on the ground
    tripoint_bub_ms adjust_z( map &here, const tripoint_bub_ms &p ) const;
    tripoint_abs_ms adjust_z( const tripoint_abs_ms &p ) const;
};

enum class collision_check_result : int {
    ok,
    no_visibility,
    close_obstacle,
    slow_down
};
} // namespace

class vehicle::autodrive_controller
{
    public:
        explicit autodrive_controller( const vehicle &driven_veh, const Character &driver );
        const vehicle &get_driven_vehicle() const {
            return driven_veh;
        }
        const Character &get_driver() {
            return driver;
        }
        const auto_navigation_data &get_data() {
            return data;
        }
        // When the single preferred goal edge proves unreachable, retry
        // pathfinding once with every viable exit edge of next_omt as a
        // goal so A* can route around via an off-path exit.
        bool relaxed_goal_zone = false;
        // Closest-to-goal distance (in nav tiles) achieved by a best-effort
        // creep path in the current corridor; the creep fallback only fires
        // while it keeps finding strictly closer frontiers, so a vehicle
        // pinned at a dead end falls back to braking/replanning instead of
        // creeping in place forever. Reset together with relaxed_goal_zone.
        mutable int progress_fallback_best = std::numeric_limits<int>::max();
        // Once ordinary goal edges prove unreachable inside a highway
        // special, keep routing through the drive_graph for the rest of the
        // traversal instead of retrying the OMT-level plan every turn.
        bool prefer_special_goal = false;
        // Arms the best-effort creep fallback in compute_path. do_autodrive
        // sets this only after replan_overmap_path() reports the route
        // cannot be improved, so ordinary local A* failures keep the normal
        // brake-and-replan recovery untouched.
        bool allow_progress_fallback = false;
        void check_safe_speed( map &here );
        std::optional<navigation_step> compute_next_step( map &here );
        collision_check_result check_collision_zone( map &here, orientation turn_dir,
                int &hazard_steps );
        int rotation_clearance( map &here, orientation target ) const;
        void reduce_speed();
        // Turns since the overmap route was last rebuilt; drives the periodic
        // replan in do_autodrive so the global route keeps tracking where the
        // vehicle really is instead of staying frozen at planning time.
        int turns_since_replan = 0;
        // Consecutive turns with no local path; bounds the stop-and-replan
        // recovery so a vehicle trapped in a tile-level dead end still aborts.
        int consecutive_path_failures = 0;
        // Route-level stall watchdog state; see check_route_progress().
        int stall_turns = 0;
        int best_hops_left = std::numeric_limits<int>::max();
        int best_goal_dist = std::numeric_limits<int>::max();
        // Feeds the stall watchdog with the vehicle's current OMT and the
        // remaining overmap route; returns true once neither remaining hops
        // nor OMT distance to the destination has improved for a long
        // window, i.e. the route is undrivable and the caller should abort.
        bool check_route_progress( const tripoint_abs_omt &veh_omt,
                                   const std::vector<tripoint_abs_omt> &omt_path );

    private:
        const vehicle &driven_veh;
        const Character &driver;
        auto_navigation_data data;
        bool in_greedy_mode;

        void compute_coordinates();
        bool check_drivable( map &here, const tripoint_bub_ms &pt ) const;
        bool check_drivable_physical( map &here, const tripoint_bub_ms &pt ) const;
        void compute_obstacles( map &here );
        void enqueue_if_ramp( point_queue &ramp_points, const map &here, const tripoint_bub_ms &p ) const;
        void compute_obstacles_from_enqueued_ramp_points( point_queue &ramp_points, map &here );
        vehicle_profile compute_profile( map &here, orientation facing ) const;
        void compute_valid_positions();
        void compute_goal_zone( map &here );
        // Highway-special (interchange) routing: when the overmap route
        // traverses oter_flags::highway_special cells, the OMT-level plan
        // cannot express which ramp sequence connects entry to exit. Route
        // through a tile-level drive_graph instead and aim the nav goal at
        // a carrot along the graph path. Returns true when goal_zone was
        // filled by the special route.
        bool try_special_route_goal();
        void rebuild_special_route();
        // Cached drive_graph + BFS-to-exit tree for the current special
        // traversal; rebuilt whenever the region/exit/params change.
        struct special_route_cache {
            bool valid = false;
            tripoint_abs_omt region_min;
            tripoint_abs_omt region_max;
            int z_min = 0;
            int z_max = 0;
            tripoint_abs_omt gate_omt;
            tripoint_abs_omt exit_omt;
            uint32_t crossing_mask = 0;
            drive_graph::nav_params params;
            drive_graph::graph graph;
            // BFS tree rooted at the exit crossings: pred[node] is the next
            // hop toward the exit.
            std::unordered_map<tripoint_abs_ms, tripoint_abs_ms> pred;
        };
        special_route_cache special_rt;
        void precompute_data( map &here );
        bool check_greedy_mode();
        scored_address compute_node_score( const node_address &addr, const navigation_node &node ) const;
        void compute_next_nodes( const node_address &addr, const navigation_node &node,
                                 int target_speed_tps, const point &path_origin,
                                 const point &path_goal,
                                 std::vector<std::pair<node_address, navigation_node>> &next_nodes ) const;
        std::optional<std::vector<navigation_step>> compute_path( int speed_tps ) const;
        // Rebuilds the navigation_step list for a node found by the A* search.
        std::vector<navigation_step> reconstruct_path( const known_node_map &known_nodes,
                             const node_address &start, node_address addr ) const;
        // Last-resort path to the explored node closest to the goal, used when
        // the overmap route cannot be improved but the vehicle is trapped at
        // lane level. See the implementation for the gating conditions.
        std::optional<std::vector<navigation_step>> compute_progress_fallback_path(
            const node_address &start, const known_node_map &known_nodes,
            int speed_tps ) const;
        // Plans a path at the current max cautious speed, halving the speed
        // and retrying until one succeeds or the minimum speed is reached.
        std::optional<std::vector<navigation_step>> plan_path();
};

static const std::array<orientation, NUM_ORIENTATIONS> &all_orientations()
{
    static const auto orientations_array = [] {
        std::array<orientation, NUM_ORIENTATIONS> ret;
        for( int i = 0; i < NUM_ORIENTATIONS; i++ )
        {
            ret[i] = static_cast<orientation>( i );
        }
        return ret;
    }();
    return orientations_array;
}

/*
 * Normalize an orientation value to the range [0, NUM_ORIENTATIONS-1] using modular arithmetic.
 */
static orientation normalize_orientation( int steering_turns )
{
    steering_turns %= NUM_ORIENTATIONS;
    // beware that x % N < 0 when x < 0
    if( steering_turns < 0 ) {
        steering_turns += NUM_ORIENTATIONS;
    }
    return static_cast<orientation>( steering_turns );
}

static orientation to_orientation( units::angle angle )
{
    return normalize_orientation( std::lround( units::to_degrees(
                                      angle ) / TURNING_INCREMENT ) );
}

static std::string to_string( orientation dir )
{
    return std::to_string( static_cast<int>( dir ) );
}

static orientation operator- ( const orientation &dir )
{
    return static_cast<orientation>( ( NUM_ORIENTATIONS - static_cast<int>
                                       ( dir ) ) % NUM_ORIENTATIONS );
}

static orientation operator+ ( const orientation &dir1, const orientation &dir2 )
{
    return static_cast<orientation>( ( static_cast<int>( dir1 ) + static_cast<int>
                                       ( dir2 ) ) % NUM_ORIENTATIONS );
}

static orientation operator- ( const orientation &dir1, const orientation &dir2 )
{
    return dir1 + -dir2;
}

static orientation operator+ ( const orientation &dir, int steering_turns )
{
    return dir + normalize_orientation( steering_turns );
}

static quad_rotation operator- ( const quad_rotation &rot )
{
    return static_cast<quad_rotation>( ( 4 - static_cast<int>( rot ) ) % 4 );
}

static quad_rotation operator+ ( const quad_rotation &rot1, const quad_rotation &rot2 )
{
    return static_cast<quad_rotation>( ( static_cast<int>( rot1 ) + static_cast<int>( rot2 ) ) % 4 );
}

static quad_rotation operator- ( const quad_rotation &rot1, const quad_rotation &rot2 )
{
    return rot1 + -rot2;
}

static orientation operator+ ( const orientation &dir, const quad_rotation &rot )
{
    return dir + static_cast<orientation>( static_cast<int>( rot ) *  NUM_ORIENTATIONS / 4 );
}

static orientation &operator+= ( orientation &dir, const quad_rotation &rot )
{
    return dir = dir + rot;
}

static units::angle to_angle( const orientation &dir )
{
    return units::from_degrees( static_cast<int>( dir ) * TURNING_INCREMENT );
}

/*
 * Returns the difference between two orientation values, normalized to the range
 * [-NUM_ORIENTATIONS/2, NUM_ORIENTATIONS/2) via modular arithmetic.
 */
static int orientation_diff( const orientation &dir1, const orientation &dir2 )
{
    return static_cast<int>( dir1 - dir2 + quad_rotation::d180 ) - NUM_ORIENTATIONS / 2;
}

/*
 * Returns the angle of the given point, which must lie on either axis
 */
static quad_rotation to_quad_rotation( const point &pt )
{
    if( pt.x > 0 ) {
        return quad_rotation::d0;
    } else if( pt.x < 0 ) {
        return quad_rotation::d180;
    } else if( pt.y > 0 ) {
        return quad_rotation::d90;
    } else {
        return quad_rotation::d270;
    }
}

static node_address make_node_address( point pos, orientation dir )
{
    return { static_cast<int16_t>( pos.x ), static_cast<int16_t>( pos.y ), dir };
}

/*
 * Computes atan2(dy, dx) in "orientation" units. Optimized to use only integer
 * arithmetic and table lookups since it's used in the inner loop of A*.
 */
// NOLINTNEXTLINE(cata-xy)
static orientation approx_orientation( int dx, int dy )
{
    orientation ret = orientation::d0;
    if( dy < 0 ) {
        dx *= -1;
        dy *= -1;
        ret += quad_rotation::d180;
    }
    if( dx < 0 ) {
        std::swap( dx, dy );
        dy *= -1;
        ret += quad_rotation::d90;
    }
    if( dy > dx ) {
        ret = ret + quad_rotation::d90 - approx_orientation( dy, dx );
    } else if( dy > 0 ) {
        static const auto atan_table = [] {
            constexpr int table_size = 101;
            std::array<orientation, table_size> table;
            for( int i = 0; i <  table_size; i++ )
            {
                table[i] = to_orientation( units::from_radians( std::atan( 1.0 * i /
                                           ( table_size - 1 ) ) ) );
            }
            return table;
        }();
        ret = ret + atan_table[ dy * 100 / dx ];
    }
    return ret;
}

static point rotate( point p, quad_rotation rotation )
{
    switch( rotation ) {
        case quad_rotation::d0:
            return p;
        case quad_rotation::d90:
            return { -p.y - 1, p.x };
        case quad_rotation::d180:
            return { -p.x - 1, -p.y - 1 };  // NOLINT(cata-use-point-arithmetic)
        case quad_rotation::d270:
            return { p.y, -p.x - 1 };
    }
    return p;
}

point coord_transformation::transform( const point &p ) const
{
    return rotate( p - pre_offset, rotation ) + post_offset;
}

tripoint coord_transformation::transform( const point &p, int z ) const
{
    return tripoint( transform( p ), z );
}

orientation coord_transformation::transform( orientation dir ) const
{
    return dir + rotation;
}

node_address coord_transformation::transform( const point &p, orientation dir ) const
{
    return make_node_address( transform( p ), transform( dir ) );
}

coord_transformation coord_transformation::inverse() const
{
    return { post_offset, -rotation, pre_offset };
}

static int signum( int val )
{
    return ( 0 < val ) - ( val < 0 );
}

// Cardinal letter for an OMT-direction vector, used in goal-zone diagnostics.
static const char *cardinal_dir( const point &d )
{
    return d.x > 0 ? "E" : d.x < 0 ? "W" : d.y > 0 ? "S" : "N";
}

tripoint_bub_ms auto_navigation_data::adjust_z( map &here, const tripoint_bub_ms &p ) const
{
    if( !land_ok ) {
        return p;
    }
    const point pt_view = to_view( here, p );
    if( !view_bounds.contains( pt_view ) ) {
        debugmsg( "Autodrive tried to adjust zlevel on out-of-bounds point p=%s", p.to_string() );
        return p; // shouldn't happen, but who knows.
    }
    return { p.xy(), ground_z[pt_view] };
}

tripoint_abs_ms auto_navigation_data::adjust_z( const tripoint_abs_ms &p ) const
{
    if( !land_ok ) {
        return p;
    }
    const point pt_view = to_view( p );
    if( !view_bounds.contains( pt_view ) ) {
        debugmsg( "Autodrive tried to adjust zlevel on out-of-bounds point p=%s", p.to_string() );
        return p; // shouldn't happen, but who knows.
    }
    return { p.xy(), ground_z[pt_view] };
}

void vehicle::autodrive_controller::compute_coordinates()
{
    data.view_bounds = { point::zero, {NAV_VIEW_SIZE_X, NAV_VIEW_SIZE_Y} };
    data.nav_bounds = { point::zero, {NAV_MAP_SIZE_X, NAV_MAP_SIZE_Y} };
    data.next_omt_bounds = { {OMT_SIZE, OMT_SIZE / 2},
                             {OMT_SIZE * 2, NAV_MAP_SIZE_Y - OMT_SIZE / 2} };

    const tripoint_rel_omt omt_diff = data.next_omt - data.current_omt;
    quad_rotation next_dir = to_quad_rotation( omt_diff.raw().xy() );
    const point omt_center( OMT_SIZE / 2, OMT_SIZE / 2 );
    const tripoint_abs_ms abs_mid_omt = project_to<coords::ms>( data.current_omt ) + omt_center;
    // nav pivot: the nav-space point that maps onto the current OMT's center.
    // With the taller nav window the OMT row sits in the middle band, not at
    // the top edge.
    const point nav_pivot( OMT_SIZE / 2, NAV_MAP_SIZE_Y / 2 );

    data.nav_to_view = { point::zero, quad_rotation::d0, {NAV_VIEW_PADDING, NAV_VIEW_PADDING} } ;
    data.nav_to_map = { nav_pivot, next_dir, abs_mid_omt.raw().xy() };
    data.view_to_map = data.nav_to_map;
    data.view_to_map.pre_offset += data.nav_to_view.post_offset;
}

vehicle_profile vehicle::autodrive_controller::compute_profile( map &here,
        orientation facing ) const
{
    vehicle_profile ret;
    tileray tdir( to_angle( facing ) );
    ret.tdir = tdir;
    std::map<int, std::pair<int, int>> extent_map;
    const point_rel_ms pivot = driven_veh.pivot_point( here );
    for( const vehicle_part &part : driven_veh.parts ) {
        if( part.removed ) {
            continue;
        }
        tripoint_rel_ms pos;
        driven_veh.coord_translate( tdir, pivot, part.mount, pos );
        if( extent_map.find( pos.y() ) == extent_map.end() ) {
            extent_map[pos.y()] = {pos.x(), pos.x()};
        } else {
            auto &extent = extent_map[pos.y()];
            extent.first = std::min( extent.first, pos.x() );
            extent.second = std::max( extent.second, pos.x() );
        }
    }
    for( const auto &extent : extent_map ) {
        const int y = extent.first;
        const int x_min = extent.second.first;
        const int x_max = extent.second.second;
        for( int x = x_min; x <= x_max; x++ ) {
            ret.occupied_zone.emplace_back( x, y );
        }
    }
    for( int part_num : driven_veh.rotors ) {
        const vehicle_part &part = driven_veh.part( part_num );
        const int diameter = part.info().rotor_info->rotor_diameter;
        const int radius = ( diameter + 1 ) / 2;
        if( radius > 0 ) {
            tripoint_rel_ms pos;
            driven_veh.coord_translate( tdir, pivot, part.mount, pos );
            for( tripoint_rel_ms pt : points_in_radius( pos, radius ) ) {
                ret.occupied_zone.emplace_back( pt.xy().raw() );
            }
        }
    }
    // figure out the maximum amount of displacement that can happen from advancing the
    // tileray a single step by advancing it a bunch of times and reducing the x and y
    // components of the displacement to at most 1
    constexpr int far_advance = 100;
    tdir.advance( far_advance );
    const point increment( signum( tdir.dx() ), signum( tdir.dy() ) );
    // compute the subset of vehicle points that would move to previously unoccupied spots
    // (a.k.a. "moving first") when the vehicle moves one step; these are the only points
    // we need to check for collision when the vehicle is moving in this direction
    const std::unordered_set<point_rel_ms> occupied_set( ret.occupied_zone.begin(),
            ret.occupied_zone.end() );
    for( const point_rel_ms &pt : ret.occupied_zone ) {
        if( occupied_set.find( pt + increment ) == occupied_set.end() ) {
            ret.collision_points.emplace_back( pt );
        }
    }
    return ret;
}

// Return true if the map tile at the given position (in map coordinates)
// can be driven on (not an obstacle).
// The logic should match what is in vehicle::part_collision().
bool vehicle::autodrive_controller::check_drivable( map &here, const tripoint_bub_ms &pt ) const
{
    // check if another vehicle is there; tiles occupied by the current
    // vehicle are evidently drivable
    const optional_vpart_position ovp = here.veh_at( pt );
    if( ovp ) {
        // Known corner case: some furniture can be driven over, but will collide with
        // wheel parts; if the vehicle starts over such a furniture we'll mark that tile
        // as safe and may collide with it by turning; however if we mark it unsafe
        // we'll have no viable paths away from the starting point.
        return &ovp->vehicle() == &driven_veh;
    }

    const tripoint_abs_ms pt_abs = here.get_abs( pt );
    const tripoint_abs_omt pt_omt = project_to<coords::omt>( pt_abs );
    // only check visibility for the current OMT, we'll check other OMTs when
    // we reach them
    if( pt_omt == data.current_omt ) {
        // driver must see the tile or have seen it before in order to plan a route over it
        if( !driver.sees( here, pt ) ) {
            if( !driver.is_avatar() ) {
                return false;
            }
            const avatar &avatar = *driver.as_avatar();
            if( !avatar.is_map_memory_valid() ) {
                debugmsg( "autodrive querying uninitialized map memory at %s", pt_abs.to_string() );
                return false;
            }
            if( avatar.get_memorized_tile( pt_abs ) == mm_submap::default_tile ) {
                // apparently open air doesn't get memorized, so pretend it is or else
                // we can't fly helicopters due to the many unseen tiles behind the driver
                if( !( data.air_ok && here.ter( pt ) == ter_t_open_air ) ) {
                    return false;
                }
            }
        }
    }

    return check_drivable_physical( here, pt );
}

// Like check_drivable() but without the visibility requirement: used for
// checking the swept area while rotating in place, where the driver may
// legitimately lack line of sight to tiles beside/behind the vehicle (e.g.
// NPC drivers at night).
bool vehicle::autodrive_controller::check_drivable_physical( map &here,
        const tripoint_bub_ms &pt ) const
{
    // check if another vehicle is there; tiles occupied by the current
    // vehicle are evidently drivable
    const optional_vpart_position ovp = here.veh_at( pt );
    if( ovp ) {
        return &ovp->vehicle() == &driven_veh;
    }

    // check for creatures
    // TODO: padding around monsters
    Creature *critter = get_creature_tracker().creature_at( pt, true );
    if( critter && driver.sees( here, *critter ) ) {
        return false;
    }

    // don't drive over visible traps
    if( here.can_see_trap_at( pt, driver ) ) {
        return false;
    }

    // don't drive over junk which could damage our wheels, the player must always manually do that.
    if( here.has_items( pt ) ) {
        for( const item &it : here.i_at( pt ) ) {
            if( !it.made_of( phase_id::LIQUID ) ) {
                return false;
            }
        }
    }

    // check for furniture that hinders movement; furniture with 0 move cost
    // can be driven on
    const furn_id &furniture = here.furn( pt );
    if( furniture != furn_str_id::NULL_ID() && furniture.obj().movecost != 0 ) {
        return false;
    }

    const ter_id &terrain = here.ter( pt );
    if( terrain == ter_str_id::NULL_ID() ) {
        return false;
    }
    // open air is an obstacle to non-flying vehicles; it is drivable
    // for flying vehicles
    if( terrain == ter_t_open_air ) {
        return data.air_ok;
    }
    const ter_t &terrain_type = terrain.obj();
    // watercraft can drive on water
    if( data.water_ok && terrain_type.has_flag( ter_furn_flag::TFLAG_SWIMMABLE ) ) {
        return true;
    }
    // remaining checks are for land-based navigation
    if( !data.land_ok ) {
        return false;
    }
    // NOLINTNEXTLINE(bugprone-branch-clone)
    if( terrain_type.movecost <= 0 ) {
        // walls and other impassable terrain
        return false;
    } else if( terrain_type.movecost == 2 || terrain_type.has_flag( ter_furn_flag::TFLAG_NOCOLLIDE ) ) {
        // terrain with neutral move cost or tagged with NOCOLLIDE will never cause
        // collisions
        return true;
    } else if( terrain_type.is_smashable() ) {
        // bashable terrain (but not bashable floors) will cause collisions
        return false;
    } else if( terrain_type.has_flag( ter_furn_flag::TFLAG_LIQUID ) ) {
        // water and lava
        return false;
    }
    return true;
}

void vehicle::autodrive_controller::compute_obstacles( map &here )
{
    const int z = data.current_omt.z();
    point_queue ramp_points;
    for( int dx = 0; dx < NAV_VIEW_SIZE_X; dx++ ) {
        for( int dy = 0; dy < NAV_VIEW_SIZE_Y; dy++ ) {
            const tripoint_abs_ms abs_map_pt( data.view_to_map.transform( point( dx, dy ), z ) );
            const tripoint_bub_ms p = here.get_bub( abs_map_pt );
            data.is_obstacle[dx][dy] = !check_drivable( here, p );
            // Same surface penalty as veh_drag_cost in pathfinding.cpp: prefer
            // staying on flat paved surfaces instead of cutting corners onto
            // shoulders or fields, which would cost the vehicle speed.
            int penalty = 0;
            if( !data.is_flying && !data.is_obstacle[dx][dy] ) {
                if( !here.has_flag_ter_or_furn( ter_furn_flag::TFLAG_FLAT, p ) ) {
                    penalty = 4;
                } else if( !here.has_flag_ter_or_furn( ter_furn_flag::TFLAG_ROAD, p ) ) {
                    penalty = 3;
                }
            }
            data.drag_cost[dx][dy] = penalty;
            data.ground_z[dx][dy] = z;
            enqueue_if_ramp( ramp_points, here, p );
        }
    }
    compute_obstacles_from_enqueued_ramp_points( ramp_points, here );

    // multi-source BFS: distance from every view tile to the nearest obstacle,
    // capped; tiles outside the view bounds count as obstacles (walls)
    constexpr uint8_t DIST_CAP = 15;
    std::queue<point> bfs;
    for( int dx = 0; dx < NAV_VIEW_SIZE_X; dx++ ) {
        for( int dy = 0; dy < NAV_VIEW_SIZE_Y; dy++ ) {
            const bool obstacle = !data.view_bounds.contains( point( dx, dy ) ) ||
                                  data.is_obstacle[dx][dy];
            data.obstacle_dist[dx][dy] = obstacle ? 0 : DIST_CAP;
            if( obstacle ) {
                bfs.emplace( dx, dy );
            }
        }
    }
    while( !bfs.empty() ) {
        const point p = bfs.front();
        bfs.pop();
        const uint8_t d = data.obstacle_dist[p.x][p.y];
        if( d >= DIST_CAP ) {
            continue;
        }
        for( const point &dir : { point( 1, 0 ), point( -1, 0 ),
                                  point( 0, 1 ), point( 0, -1 ) } ) {
            const point np = p + dir;
            if( np.x < 0 || np.y < 0 || np.x >= NAV_VIEW_SIZE_X ||
                np.y >= NAV_VIEW_SIZE_Y ) {
                continue;
            }
            if( data.obstacle_dist[np.x][np.y] > d + 1 ) {
                data.obstacle_dist[np.x][np.y] = d + 1;
                bfs.emplace( np );
            }
        }
    }
}

// Checks whether `p` is a drivable ramp up or down,
// and if so adds the ramp's destination tripoint to `ramp_points`
void vehicle::autodrive_controller::enqueue_if_ramp( point_queue &ramp_points,
        const map &here, const tripoint_bub_ms &p ) const
{
    if( !data.land_ok ) {
        return;
    }
    ramp_points.visited.emplace( p );
    if( p.z() < OVERMAP_HEIGHT && here.has_flag( ter_furn_flag::TFLAG_RAMP_UP, p ) ) {
        ramp_points.enqueue( p + tripoint::above );
    }
    if( p.z() > -OVERMAP_DEPTH && here.has_flag( ter_furn_flag::TFLAG_RAMP_DOWN, p ) ) {
        ramp_points.enqueue( p + tripoint::below );
    }
}

// Flood-fills from all enqueued points of up or down ramps. For each connected point, we
// set `is_obstacle` and `ground_z` again, based on whether they are an obstacle or not on
// this zlevel.
void vehicle::autodrive_controller::compute_obstacles_from_enqueued_ramp_points(
    point_queue &ramp_points, map &here )
{
    auto is_drivable = [this, &here]( const tripoint_bub_ms & p ) {
        return here.inbounds( p ) && check_drivable( here, p );
    };
    while( !ramp_points.to_check.empty() ) {
        const tripoint_bub_ms ramp_point = ramp_points.to_check.front();
        ramp_points.to_check.pop();
        for( const tripoint_bub_ms &p : ff::point_flood_fill_4_connected<std::vector>( ramp_point,
                ramp_points.visited, is_drivable ) ) {
            const point pt_view = data.to_view( here, p );
            if( !data.view_bounds.contains( pt_view ) ) {
                continue;
            }
            // We now know that point p is drivable (and not an obstacle) on this zlevel, since
            // it passed the is_drivable check.
            if( data.is_obstacle[pt_view] ) {
                // We have examined this point previously on a different zlevel but conluded
                // that it was an obstacle at that zlevel. But on this zlevel it is apparently
                // not an obstacle, so this must be our groundlevel.
                data.ground_z[pt_view] = p.z();
            } else {
                data.ground_z[pt_view] = std::min( data.ground_z[pt_view], p.z() );
            }
            data.is_obstacle[pt_view] = false;
            enqueue_if_ramp( ramp_points, here, p );
        }
    };
}

void vehicle::autodrive_controller::compute_valid_positions()
{
    const coord_transformation veh_rot = { point::zero, -data.nav_to_map.rotation, point::zero };
    for( orientation facing : all_orientations() ) {
        const vehicle_profile &profile = data.profile( data.nav_to_map.transform( facing ) );
        for( int mx = 0; mx < NAV_MAP_SIZE_X; mx++ ) {
            for( int my = 0; my < NAV_MAP_SIZE_Y; my++ ) {
                const point nav_pt( mx, my );
                bool valid = true;
                uint8_t clearance = 255;
                for( const point_rel_ms &veh_pt : profile.occupied_zone ) {
                    const point view_pt = data.nav_to_view.transform( nav_pt ) + veh_rot.transform(
                                              veh_pt.raw() ) - veh_rot.transform( point::zero );
                    if( !data.view_bounds.contains( view_pt ) || data.is_obstacle[view_pt.x][view_pt.y] ) {
                        valid = false;
                        break;
                    }
                    clearance = std::min<uint8_t>( clearance, data.obstacle_dist[view_pt.x][view_pt.y] );
                }
                data.valid_position( facing, nav_pt ) = valid;
                data.pos_clearance[static_cast<int>( facing )][mx][my] = valid ? clearance : 0;
            }
        }
    }
}

void vehicle::autodrive_controller::rebuild_special_route()
{
    const auto &path = driver.omt_path;
    // Recompute the exit the same way try_special_route_goal does; the
    // caller guarantees it exists.
    int exit_idx = -1;
    for( int i = static_cast<int>( path.size() ) - 1; i >= 0; i-- ) {
        if( !overmap_buffer.ter( path[i] )->is_highway_special() ) {
            exit_idx = i;
            break;
        }
    }
    cata_assert( exit_idx >= 0 );
    const tripoint_abs_omt exit_omt = path[exit_idx];
    const tripoint_abs_omt gate_omt =
        exit_idx == static_cast<int>( path.size() ) - 1 ? data.current_omt : path[exit_idx + 1];

    // Region: every special cell still ahead on the path, plus the gate and
    // exit OMTs, plus a one-OMT margin so entry/exit edges are inside.
    int rmin_x = std::numeric_limits<int>::max();
    int rmin_y = std::numeric_limits<int>::max();
    int rmax_x = std::numeric_limits<int>::min();
    int rmax_y = std::numeric_limits<int>::min();
    const auto extend = [&]( const tripoint_abs_omt &o ) {
        rmin_x = std::min( rmin_x, o.x() );
        rmin_y = std::min( rmin_y, o.y() );
        rmax_x = std::max( rmax_x, o.x() );
        rmax_y = std::max( rmax_y, o.y() );
    };
    for( int i = exit_idx + 1; i < static_cast<int>( path.size() ); i++ ) {
        extend( path[i] );
    }
    extend( gate_omt );
    extend( exit_omt );
    extend( data.current_omt );

    const int veh_z = driven_veh.pos_abs().z();
    const int z_min = std::max( veh_z - SPECIAL_Z_MARGIN, -OVERMAP_DEPTH );
    const int z_max = std::min( veh_z + SPECIAL_Z_MARGIN, OVERMAP_HEIGHT );

    special_rt.region_min = tripoint_abs_omt( rmin_x - 1, rmin_y - 1, 0 );
    special_rt.region_max = tripoint_abs_omt( rmax_x + 1, rmax_y + 1, 0 );
    special_rt.z_min = z_min;
    special_rt.z_max = z_max;
    special_rt.gate_omt = gate_omt;
    special_rt.exit_omt = exit_omt;
    special_rt.params = { data.land_ok, data.water_ok, data.air_ok };

    drive_graph::ensure_generated( special_rt.region_min, special_rt.region_max );
    special_rt.graph = drive_graph::graph::build( special_rt.region_min,
                           special_rt.region_max, z_min, z_max, special_rt.params );

    // Seed the BFS at every drivable node on the exit edge described by the
    // road crossing mask: bit t is the offset along the edge (west->east on
    // N/S edges, north->south on E/W edges); both sides of the boundary are
    // seeded so the tree reaches whichever carriageway the road uses.
    const std::optional<uint32_t> crossing =
        overmap_buffer.road_edge_crossing_mask( gate_omt, exit_omt );
    const uint32_t crossing_mask = crossing ? *crossing : 0;
    special_rt.crossing_mask = crossing_mask;
    const point_abs_ms gate_origin = project_to<coords::ms>( gate_omt ).xy();
    const point_abs_ms exit_origin = project_to<coords::ms>( exit_omt ).xy();
    const point d = ( exit_omt - gate_omt ).raw().xy();
    std::vector<tripoint_abs_ms> sources;
    std::unordered_set<tripoint_abs_ms> seen_sources;
    for( int t = 0; t < OMT_SIZE; t++ ) {
        if( ( crossing_mask & ( 1u << t ) ) == 0 ) {
            continue;
        }
        // (x, y) tile coords on the gate side and on the exit side of the
        // shared edge.
        int gate_x = 0;
        int gate_y = 0;
        int exit_x = 0;
        int exit_y = 0;
        if( d.y == 1 ) {          // exit is south of gate: edge runs E-W
            gate_x = gate_origin.x() + t;
            gate_y = gate_origin.y() + OMT_SIZE - 1;
            exit_x = exit_origin.x() + t;
            exit_y = exit_origin.y();
        } else if( d.y == -1 ) {  // exit is north of gate
            gate_x = gate_origin.x() + t;
            gate_y = gate_origin.y();
            exit_x = exit_origin.x() + t;
            exit_y = exit_origin.y() + OMT_SIZE - 1;
        } else if( d.x == 1 ) {   // exit is east of gate: edge runs N-S
            gate_x = gate_origin.x() + OMT_SIZE - 1;
            gate_y = gate_origin.y() + t;
            exit_x = exit_origin.x();
            exit_y = exit_origin.y() + t;
        } else {                  // exit is west of gate
            gate_x = gate_origin.x();
            gate_y = gate_origin.y() + t;
            exit_x = exit_origin.x() + OMT_SIZE - 1;
            exit_y = exit_origin.y() + t;
        }
        const std::array<point, 2> edge_pts = {
            point( gate_x, gate_y ), point( exit_x, exit_y )
        };
        for( const point &xy : edge_pts ) {
            for( int z = z_min; z <= z_max; z++ ) {
                const tripoint_abs_ms node( xy.x, xy.y, z );
                if( special_rt.graph.contains( node ) &&
                    seen_sources.insert( node ).second ) {
                    sources.push_back( node );
                }
            }
        }
    }
    special_rt.pred.clear();
    std::queue<tripoint_abs_ms> bfs;
    for( const tripoint_abs_ms &src : sources ) {
        special_rt.pred[src] = src;
        bfs.push( src );
    }
    while( !bfs.empty() ) {
        const tripoint_abs_ms cur = bfs.front();
        bfs.pop();
        for( const tripoint_abs_ms &nb : special_rt.graph.neighbors( cur ) ) {
            if( special_rt.pred.find( nb ) == special_rt.pred.end() ) {
                special_rt.pred[nb] = cur;
                bfs.push( nb );
            }
        }
    }
    special_rt.valid = true;
}

bool vehicle::autodrive_controller::try_special_route_goal()
{
    if( !data.land_ok ) {
        return false;
    }
    const auto &path = driver.omt_path;
    const bool cur_special = overmap_buffer.ter( data.current_omt )->is_highway_special();
    const bool next_special = overmap_buffer.ter( data.next_omt )->is_highway_special();
    if( !cur_special && !next_special ) {
        if( special_rt.valid ) {
            special_rt = special_route_cache();
        }
        return false;
    }

    // The route leaves the special at the first non-special cell scanning
    // the remaining path from the next hop toward the destination.
    int exit_idx = -1;
    for( int i = static_cast<int>( path.size() ) - 1; i >= 0; i-- ) {
        if( !overmap_buffer.ter( path[i] )->is_highway_special() ) {
            exit_idx = i;
            break;
        }
    }
    if( exit_idx < 0 ) {
        return false; // the destination itself is inside the special
    }
    const tripoint_abs_omt exit_omt = path[exit_idx];
    const tripoint_abs_omt gate_omt =
        exit_idx == static_cast<int>( path.size() ) - 1 ? data.current_omt : path[exit_idx + 1];
    const point gate_to_exit = ( exit_omt - gate_omt ).raw().xy();
    if( std::abs( gate_to_exit.x ) + std::abs( gate_to_exit.y ) != 1 ) {
        return false;
    }
    const std::optional<uint32_t> crossing =
        overmap_buffer.road_edge_crossing_mask( gate_omt, exit_omt );
    if( !crossing || *crossing == 0 ) {
        return false;
    }

    // Rebuild the cached graph/tree when the traversal changed. Only the
    // gate/exit/z/params key the cache: the region always covers the whole
    // special block ahead of the vehicle, so it can only shrink as the
    // vehicle advances -- never needs a rebuild for that alone.
    const int veh_z = driven_veh.pos_abs().z();
    const int z_min = std::max( veh_z - SPECIAL_Z_MARGIN, -OVERMAP_DEPTH );
    const int z_max = std::min( veh_z + SPECIAL_Z_MARGIN, OVERMAP_HEIGHT );
    const drive_graph::nav_params params{ data.land_ok, data.water_ok, data.air_ok };
    const bool same = special_rt.valid &&
                      special_rt.gate_omt == gate_omt && special_rt.exit_omt == exit_omt &&
                      special_rt.crossing_mask == *crossing &&
                      special_rt.z_min == z_min && special_rt.z_max == z_max &&
                      special_rt.params.land_ok == params.land_ok &&
                      special_rt.params.water_ok == params.water_ok &&
                      special_rt.params.air_ok == params.air_ok;
    if( !same ) {
        rebuild_special_route();
        if( !special_rt.valid ) {
            return false;
        }
    }
    if( special_rt.graph.empty() ) {
        return false;
    }

    // Snap the vehicle onto the graph, then walk the BFS tree toward the
    // exit; the carrot ~SPECIAL_CARROT_DIST hops ahead becomes the goal.
    const tripoint_abs_ms veh_pos = driven_veh.pos_abs();
    tripoint_abs_ms start;
    bool found = special_rt.graph.nearest_node( veh_pos, SPECIAL_NEAR_RING, start );
    for( int dz = -1; !found && dz <= 1; dz += 2 ) {
        const tripoint_abs_ms shifted( veh_pos.x(), veh_pos.y(), veh_pos.z() + dz );
        found = special_rt.graph.nearest_node( shifted, SPECIAL_NEAR_RING, start );
    }
    if( !found ) {
        return false;
    }
    std::vector<tripoint_abs_ms> chain;
    for( tripoint_abs_ms cur = start;; ) {
        chain.push_back( cur );
        const auto it = special_rt.pred.find( cur );
        if( it == special_rt.pred.end() || it->second == cur ||
            chain.size() > SPECIAL_CARROT_DIST + 8 ) {
            break;
        }
        cur = it->second;
    }
    // Pick the furthest chain node still inside the nav view window.
    tripoint_abs_ms carrot;
    int carrot_idx = -1;
    for( int i = static_cast<int>( chain.size() ) - 1; i >= 0; i-- ) {
        const point view_pt = data.to_view( chain[i] );
        if( data.view_bounds.contains( view_pt ) ) {
            carrot = chain[i];
            carrot_idx = i;
            break;
        }
    }
    if( carrot_idx < 0 ) {
        return false;
    }
    const point view_pt = data.to_view( carrot );
    const point nav_pt = data.nav_to_view.inverse().transform( view_pt );
    if( !data.nav_bounds.contains( nav_pt ) ) {
        return false;
    }
    // Require the arrival heading to match the graph path direction: in a
    // narrow corridor a carrot reached while facing across the road leaves
    // the vehicle beached, unable to steer into any valid position.
    orientation goal_dir = orientation::d0;
    if( carrot_idx >= 1 ) {
        const tripoint_abs_ms &prev = chain[carrot_idx - 1];
        // facing_dir is expressed in nav space, which is rotated by
        // -nav_to_map.rotation relative to map space.
        const orientation map_dir =
            approx_orientation( carrot.x() - prev.x(), carrot.y() - prev.y() );
        const orientation nav_rot = static_cast<orientation>(
                                        static_cast<int>( data.nav_to_map.rotation ) *
                                        NUM_ORIENTATIONS / 4 );
        goal_dir = map_dir - nav_rot;
    }
    for( int delta = -1; delta <= 1; delta++ ) {
        const orientation dir = goal_dir + delta;
        const node_address addr = make_node_address( nav_pt, dir );
        if( data.valid_position( addr ) ) {
            data.goal_zone.insert( addr );
        }
    }
    if( data.goal_zone.empty() ) {
        return false;
    }
    // Point the soft heuristic at the carrot as well; goal_points[0] keeps
    // the straight-ahead aim for nodes in the current OMT column.
    data.goal_points[1] = nav_pt;
    DebugLog( D_INFO, D_GAME ) << "autodrive special route: carrot="
                               << carrot.to_string() << " gate("
                               << special_rt.gate_omt.xy().x() << ","
                               << special_rt.gate_omt.xy().y() << ") exit("
                               << special_rt.exit_omt.xy().x() << ","
                               << special_rt.exit_omt.xy().y() << ")";
    return true;
}

void vehicle::autodrive_controller::compute_goal_zone( map &here )
{
    data.goal_zone.clear();
    // Inside a highway special whose edge goals already failed once, route
    // through the drive_graph instead: goal_zone becomes a carrot along the
    // graph path to the special's exit. The preference lapses as soon as the
    // route leaves the special cells so ordinary road driving is untouched.
    const bool in_special =
        overmap_buffer.ter( data.current_omt )->is_highway_special() ||
        overmap_buffer.ter( data.next_omt )->is_highway_special();
    if( !in_special ) {
        prefer_special_goal = false;
    }
    if( prefer_special_goal && try_special_route_goal() ) {
        return;
    }
    DebugLog( D_INFO, D_GAME ) << "autodrive goal zone recompute: cur("
                               << data.current_omt.xy().x() << "," << data.current_omt.xy().y()
                               << ") next(" << data.next_omt.xy().x() << "," << data.next_omt.xy().y()
                               << ") nn(" << data.next_next_omt.xy().x() << ","
                               << data.next_next_omt.xy().y() << ")"
                               << ( data.next_next_omt.xy() == data.next_omt.xy() ? " [end-in-next]" : "" );
    constexpr int x = 2 * OMT_SIZE - 1;
    const point next_omt_middle( OMT_SIZE + OMT_SIZE / 2, NAV_MAP_SIZE_Y / 2 );
    const int z = driven_veh.pos_bub( here ).z();

    struct edge_scan {
        std::array<bool, OMT_SIZE> crossing;
        bool any_crossing;
        // number of edge positions with a road crossing before dilation;
        // a corner-sliver crossing (the road about to turn onto another
        // edge) scores far lower than a real through-crossing
        int raw_count;
    };

    // Scans the OMT_SIZE positions along the canonical far column of the nav
    // map for a road crossing. `edge_transform` maps that column onto the
    // physical edge being examined; `edge_step` is the outward unit normal of
    // that edge in absolute map coordinates; `neighbor` is the OMT beyond the
    // edge. Returns per-position flags, dilated by one tile once any crossing
    // is found.
    auto scan_edge = [&]( const coord_transformation &edge_transform,
                          const point &edge_step,
                          const tripoint_abs_omt &neighbor ) {
        std::array<bool, OMT_SIZE> crossing{};
        std::array<tripoint, OMT_SIZE> edge_pts{};
        bool any_crossing = false;
        for( int y = 0; y < OMT_SIZE; y++ ) {
            const tripoint abs_pt = data.nav_to_map.transform(
                                        edge_transform.transform( point( x, y + EDGE_Y_OFFSET ) ), z );
            edge_pts[y] = abs_pt;
            int road_count = 0;
            for( int k = -2; k <= 2; k++ ) {
                const tripoint_abs_ms abs_sample( abs_pt + point( edge_step.x * k,
                                               edge_step.y * k ) );
                const tripoint_bub_ms sample = here.get_bub( abs_sample );
                // Guardrails and other thin obstacles carry the ROAD terrain
                // flag, so the flag alone would count the guardrail line as a
                // drivable crossing and aim the goal zone at the wall. Require
                // the tile to be a real obstacle-free road surface instead.
                const point view_pt = data.to_view( abs_sample );
                const bool drivable = data.view_bounds.contains( view_pt ) &&
                                      !data.is_obstacle[view_pt.x][view_pt.y];
                if( here.inbounds( sample ) && drivable &&
                    here.has_flag_ter_or_furn( ter_furn_flag::TFLAG_ROAD, sample ) ) {
                    road_count++;
                }
            }
            crossing[y] = road_count >= 3;
            any_crossing |= crossing[y];
        }
        // Union in the exact crossing positions predicted by the static
        // road-port graph: when both OMTs sharing this edge have known road
        // layouts, the port masks say precisely which offsets along the edge
        // are drivable -- including crossings the tile scan misses (unloaded
        // tiles, guardrail-adjacent lanes) and excluding none of the scan's
        // hits, so dynamically added connections are still found.
        if( const std::optional<uint32_t> port_cross =
                overmap_buffer.road_edge_crossing_mask( data.next_omt, neighbor ) ) {
            const auto omt_origin = project_to<coords::ms>( data.next_omt ).xy();
            for( int y = 0; y < OMT_SIZE; y++ ) {
                if( crossing[y] ) {
                    continue;
                }
                const int t = edge_step.x != 0 ? edge_pts[y].y - omt_origin.y() :
                            edge_pts[y].x - omt_origin.x();
                if( t >= 0 && t < OMT_SIZE && ( ( *port_cross >> t ) & 1 ) != 0 ) {
                    crossing[y] = true;
                    any_crossing = true;
                }
            }
        }
        int raw_count = 0;
        for( const bool c : crossing ) {
            raw_count += c ? 1 : 0;
        }
        if( any_crossing ) {
            const std::array<bool, OMT_SIZE> raw = crossing;
            for( int y = 0; y < OMT_SIZE; y++ ) {
                crossing[y] = raw[y] || ( y > 0 && raw[y - 1] ) ||
                              ( y + 1 < OMT_SIZE && raw[y + 1] );
            }
        }
        return edge_scan{ crossing, any_crossing, raw_count };
    };

    // A candidate exit edge of next_omt: `dir` is the outward OMT direction
    // across the edge in absolute coordinates, `transform`/`edge_step` describe
    // the edge in nav/map space, `neighbor` is the OMT beyond the edge.
    struct goal_edge_candidate {
        point dir;
        coord_transformation transform;
        point edge_step;
        tripoint_abs_omt neighbor;
        bool preferred;
    };

    auto make_candidate = [&]( const point &dir, bool preferred ) {
        const quad_rotation rotation = to_quad_rotation( dir ) - data.nav_to_map.rotation;
        return goal_edge_candidate{
            dir,
            { next_omt_middle, rotation, next_omt_middle },
            point( signum( dir.x ), signum( dir.y ) ),
            data.next_omt + tripoint_rel_omt( dir.x, dir.y, 0 ),
            preferred
        };
    };

    // Emits goal_zone positions (and goal_points[1]) for the given edge.
    // When `any_crossing` is false the whole edge is used as the goal.
    auto emit_goal_edge = [&]( const coord_transformation &edge_transform,
                               const std::array<bool, OMT_SIZE> &crossing,
                               bool any_crossing ) {
        constexpr int max_turns = NUM_ORIENTATIONS / 8 + 1;
        for( int turns = -max_turns; turns <= max_turns; turns++ ) {
            const orientation dir = orientation::d0 + turns;
            for( int y = 0; y < OMT_SIZE; y++ ) {
                if( any_crossing && !crossing[y] ) {
                    continue;
                }
                const point pt( x, y + EDGE_Y_OFFSET );
                const node_address addr = edge_transform.transform( pt, dir );
                if( data.valid_position( addr ) ) {
                    data.goal_zone.insert( addr );
                }
            }
        }
        int goal_y = OMT_SIZE / 2 - 1;
        if( any_crossing ) {
            int first = -1;
            int last = -1;
            for( int y = 0; y < OMT_SIZE; y++ ) {
                if( crossing[y] ) {
                    if( first < 0 ) {
                        first = y;
                    }
                    last = y;
                }
            }
            goal_y = ( first + last ) / 2;
        }
        data.goal_points[1] = edge_transform.transform( point( x, goal_y + EDGE_Y_OFFSET ) );
    };

    // Fallback goal when no single edge works: aim anywhere inside next_omt
    // and let A* find the real drivable entry (water, guardrails and other
    // obstacles keep it on the road).
    auto emit_next_omt_interior = [&]() {
        data.goal_zone.clear();
        for( int x = OMT_SIZE; x < 2 * OMT_SIZE; x++ ) {
            for( int y = EDGE_Y_OFFSET; y < EDGE_Y_OFFSET + OMT_SIZE; y++ ) {
                for( orientation dir : all_orientations() ) {
                    const node_address addr = make_node_address( point( x, y ), dir );
                    if( data.valid_position( addr ) ) {
                        data.goal_zone.insert( addr );
                    }
                }
            }
        }
    };

    if( data.next_next_omt.xy() == data.next_omt.xy() ) {
        // Path end inside next_omt: set the goal at the edge of cur_omt and
        // next_omt (in next_omt space, pointing away from cur_omt)
        const tripoint_rel_omt omt_diff = data.next_omt - data.current_omt;
        const point d = omt_diff.raw().xy();
        goal_edge_candidate candidate = {
            d,
            { point( OMT_SIZE - 1, 0 ), quad_rotation::d0, point::zero },
            point( signum( d.x ), signum( d.y ) ),
            data.current_omt,
            true
        };
        const auto crossing = scan_edge( candidate.transform, candidate.edge_step,
                                         candidate.neighbor );
        emit_goal_edge( candidate.transform, crossing.crossing, crossing.any_crossing );
        if( crossing.any_crossing && data.goal_zone.size() < 8 ) {
            // Corner-sliver crossing: the road turns onto another edge of
            // next_omt just past the corner. Aim anywhere inside next_omt
            // and let A* find the real drivable entry.
            emit_next_omt_interior();
        }
        data.goal_edge_dir = d;
        data.goal_edge_preferred = true;
        data.goal_edge_crossing = crossing.any_crossing;
        data.goal_edge_hops_ahead = -1;
    } else {
        // The edge of next_omt facing next_next_omt is the preferred goal, but
        // on diagonal ("slant") highway sections the road often leaves next_omt
        // through a different edge: the 4-connected overmap path only
        // approximates the diagonal with orthogonal hops. Evaluate every exit
        // edge of next_omt for a road crossing and prefer the preferred edge,
        // then whichever crossing leads to the OMT nearest on the overmap path.
        const point hop = ( data.next_omt - data.current_omt ).raw().xy();
        const point preferred_dir = ( data.next_next_omt - data.next_omt ).raw().xy();
        const point back_dir( -hop.x, -hop.y );
        std::vector<goal_edge_candidate> candidates;
        candidates.push_back( make_candidate( preferred_dir, true ) );
        for( const point &dir : { hop, point( -hop.y, hop.x ), point( hop.y, -hop.x ) } ) {
            if( dir == preferred_dir || dir == back_dir ) {
                continue;
            }
            candidates.push_back( make_candidate( dir, false ) );
        }

        struct edge_eval {
            const goal_edge_candidate *candidate;
            std::array<bool, OMT_SIZE> crossing;
            bool any_crossing;
            int crossing_count;
            int valid_count;
            int hops_ahead;
        };
        std::vector<edge_eval> evals;
        evals.reserve( candidates.size() );
        for( const goal_edge_candidate &candidate : candidates ) {
            const auto crossing = scan_edge( candidate.transform, candidate.edge_step,
                                             candidate.neighbor );
            // Emit once to learn how many goal positions survive
            // valid_position(): a crossing that only clips the OMT corner
            // collapses to a couple of nodes at the nav-window edge that
            // A* cannot reach, while a real through-crossing yields a
            // usable stretch of the edge.
            int valid_count = 0;
            if( crossing.any_crossing ) {
                data.goal_zone.clear();
                emit_goal_edge( candidate.transform, crossing.crossing, true );
                valid_count = static_cast<int>( data.goal_zone.size() );
            }
            // Number of overmap hops until the OMT beyond this edge shows up on
            // the path; smaller means the exit is needed sooner. Off-path exits
            // rank last but are still allowed: the re-anchor logic in
            // do_autodrive() copes with the vehicle slipping into an adjacent
            // OMT that the 4-connected path did not choose.
            int hops_ahead = std::numeric_limits<int>::max();
            for( std::vector<tripoint_abs_omt>::size_type i = driver.omt_path.size();
                    i-- > 0; ) {
                if( driver.omt_path[i].xy() == candidate.neighbor.xy() ) {
                    hops_ahead = static_cast<int>( driver.omt_path.size() - 1 - i );
                    break;
                }
            }
            evals.push_back( edge_eval{ &candidate, crossing.crossing,
                                        crossing.any_crossing, crossing.raw_count,
                                        valid_count, hops_ahead } );
        }
        data.goal_zone.clear();

        // Order the edges to try. A crossing that spans only a tile or two
        // along the edge is usually the road clipping the OMT corner right
        // before it turns onto a different edge; aiming the goal there
        // strands the vehicle against whatever lies past the corner. Edges
        // with a substantial crossing -- where the road actually runs
        // through -- are tried first, the path's preferred edge winning
        // ties; corner-sliver crossings are a last resort, then the full
        // preferred edge as a fallback.
        int max_count = 0;
        for( const edge_eval &eval : evals ) {
            max_count = std::max( max_count, eval.valid_count );
        }
        const int substantial = std::max( 4, max_count / 4 );
        const auto is_substantial = [substantial]( const edge_eval *e ) {
            return e->valid_count >= substantial;
        };

        std::vector<const edge_eval *> attempts;
        for( const edge_eval &eval : evals ) {
            if( eval.candidate->preferred && eval.any_crossing &&
                is_substantial( &eval ) ) {
                attempts.push_back( &eval );
                break;
            }
        }
        std::vector<const edge_eval *> crossings;
        for( const edge_eval &eval : evals ) {
            if( eval.any_crossing &&
                std::find( attempts.begin(), attempts.end(), &eval ) == attempts.end() ) {
                crossings.push_back( &eval );
            }
        }
        std::stable_sort( crossings.begin(), crossings.end(),
        [&]( const edge_eval *a, const edge_eval *b ) {
            const bool aw = is_substantial( a );
            const bool bw = is_substantial( b );
            if( aw != bw ) {
                return aw;
            }
            if( a->hops_ahead != b->hops_ahead ) {
                return a->hops_ahead < b->hops_ahead;
            }
            return !a->candidate->preferred && b->candidate->preferred;
        } );
        attempts.insert( attempts.end(), crossings.begin(), crossings.end() );

        const edge_eval *fallback = nullptr;
        for( const edge_eval &eval : evals ) {
            if( eval.candidate->preferred ) {
                fallback = &eval;
                break;
            }
        }
        const edge_eval *emitted = nullptr;
        if( relaxed_goal_zone ) {
            // Fallback mode: union every viable exit edge so A* can reach
            // whichever crossing is actually drivable from the vehicle's
            // position. The strict mode above commits to a single edge, which
            // strands the vehicle when it sits on the wrong carriageway of a
            // divided highway: the overmap path expects a crossing that only
            // exists on the far side of a median the local planner cannot
            // cross, while an off-path exit around the median end is right
            // there. goal_points[1] keeps the last emitted edge's aim point;
            // it only feeds the soft lateral-cost heuristic.
            for( const edge_eval *eval : attempts ) {
                if( eval->any_crossing ) {
                    emit_goal_edge( eval->candidate->transform, eval->crossing, true );
                }
            }
            if( data.goal_zone.empty() && fallback != nullptr ) {
                emit_goal_edge( fallback->candidate->transform, fallback->crossing,
                                false );
            }
            for( const edge_eval *eval : attempts ) {
                if( eval->any_crossing ) {
                    emitted = eval;
                    break;
                }
            }
            if( emitted == nullptr ) {
                emitted = fallback;
            }
        } else {
            for( const edge_eval *eval : attempts ) {
                data.goal_zone.clear();
                emit_goal_edge( eval->candidate->transform, eval->crossing, true );
                if( !data.goal_zone.empty() ) {
                    emitted = eval;
                    break;
                }
            }
            if( data.goal_zone.empty() && fallback != nullptr ) {
                // No road found on any exit edge (e.g. cross-country driving),
                // or every crossing sits against an obstacle: keep the full
                // preferred edge as before.
                data.goal_zone.clear();
                emit_goal_edge( fallback->candidate->transform, fallback->crossing,
                                false );
                emitted = fallback;
            }
        }
        if( emitted != nullptr && emitted->any_crossing &&
            data.goal_zone.size() < 8 ) {
            // The chosen crossing collapsed to a corner sliver: the road
            // does not really run through the picked edge, it turns onto
            // another one just past the corner. Aim anywhere inside
            // next_omt instead; A* will find the actual drivable entry
            // (water, guardrails and other obstacles keep it on the road).
            emit_next_omt_interior();
        }
        if( emitted != nullptr ) {
            data.goal_edge_dir = emitted->candidate->dir;
            data.goal_edge_preferred = emitted->candidate->preferred;
            data.goal_edge_crossing = emitted->any_crossing;
            data.goal_edge_hops_ahead = emitted->hops_ahead;
        }

        // One line per OMT transition describing every candidate edge; enables
        // diagnosing which highway directions the autopilot refuses and why.
        std::string edges;
        for( const edge_eval &eval : evals ) {
            const point d = eval.candidate->dir;
            edges += string_format( " %s%s(cross=%d,hops=%d,raw=%d,val=%d)",
                                    cardinal_dir( d ),
                                    eval.candidate->preferred ? "*" : "",
                                    eval.any_crossing ? 1 : 0, eval.hops_ahead,
                                    eval.crossing_count, eval.valid_count );
        }
        const std::string msg = string_format(
                                    "autodrive goal zone: cur(%d,%d) next(%d,%d) nn(%d,%d) "
                                    "chose %s%s cross=%d hops=%d | edges:%s",
                                    data.current_omt.xy().x(), data.current_omt.xy().y(),
                                    data.next_omt.xy().x(), data.next_omt.xy().y(),
                                    data.next_next_omt.xy().x(), data.next_next_omt.xy().y(),
                                    emitted != nullptr ? cardinal_dir( emitted->candidate->dir ) : "?",
                                    emitted != nullptr && emitted->candidate->preferred ? "*" : "",
                                    data.goal_edge_crossing ? 1 : 0, data.goal_edge_hops_ahead,
                                    edges );
        add_msg_debug( debugmode::DF_VEHICLE, "%s", msg );
        DebugLog( D_INFO, D_GAME ) << msg;
    }

    data.goal_points[0] = point( OMT_SIZE, NAV_MAP_SIZE_Y / 2 - 1 );
}

void vehicle::autodrive_controller::precompute_data( map &here )
{
    const tripoint_abs_omt current_omt = driven_veh.pos_abs_omt();
    const tripoint_abs_omt next_omt = driver.omt_path.back();
    const tripoint_abs_omt next_next_omt = driver.omt_path.size() >= 2 ?
                                           driver.omt_path[driver.omt_path.size() - 2] : next_omt;
    if( current_omt != data.current_omt || next_omt != data.next_omt ||
        next_next_omt != data.next_next_omt ) {
        data.current_omt = current_omt;
        data.next_omt = next_omt;
        data.next_next_omt = next_next_omt;
        // new corridor context: try the strict single-edge goal first again
        relaxed_goal_zone = false;
        progress_fallback_best = std::numeric_limits<int>::max();

        // initialize car and driver properties
        data.land_ok = driven_veh.valid_wheel_config( here );
        data.water_ok = driven_veh.can_float( here );
        data.air_ok = driven_veh.has_sufficient_rotorlift( here );
        data.is_flying = driven_veh.is_rotorcraft( here ) && driven_veh.is_flying_in_air();
        data.max_cautious_speed_tps = std::min(
                                          data.is_flying ? MAX_AIR_SPEED_TPS : MAX_CAUTIOUS_SPEED_TPS,
                                          driven_veh.safe_velocity( here ) / VMIPH_PER_TPS
                                      );
        data.max_greedy_speed_tps = std::min(
                                        MAX_GREEDY_SPEED_TPS,
                                        driven_veh.safe_velocity( here ) / VMIPH_PER_TPS
                                    );
        data.acceleration.resize( data.max_cautious_speed_tps );
        for( int speed_tps = 0; speed_tps < data.max_cautious_speed_tps; speed_tps++ ) {
            data.acceleration[speed_tps] = driven_veh.acceleration( here, true, speed_tps * VMIPH_PER_TPS );
        }
        // TODO: compute from driver's skill and speed stat
        // TODO: change it during simulation based on vehicle speed and terrain
        // or maybe just keep track of player moves?
        data.max_steer = 1;
        for( orientation dir : all_orientations() ) {
            data.profile( dir ) = compute_profile( here, dir );
        }

        // initialize navigation data
        compute_coordinates();
        compute_obstacles( here );
        compute_valid_positions();
        compute_goal_zone( here );
        data.path.clear();
    }
}

static navigation_node make_start_node( const node_address &start, const vehicle &driven_veh )
{
    navigation_node ret;
    ret.prev = start;
    ret.cost = 0;
    ret.tileray_steps = driven_veh.face.get_steps();
    ret.speed = driven_veh.velocity;
    ret.target_speed_tps = 0;
    ret.turn_streak = 0;
    ret.is_goal = false;
    return ret;
}

scored_address vehicle::autodrive_controller::compute_node_score( const node_address &addr,
        const navigation_node &node ) const
{
    // TODO: tweak this
    constexpr int cost_mult = 1;
    constexpr int forward_dist_mult = 10;
    constexpr int side_dist_mult = 8;
    constexpr int angle_mult = 2;
    constexpr int nearness_penalty = 15;
    scored_address ret{ addr, 0 };
    ret.score += cost_mult * node.cost;
    if( node.is_goal ) {
        return ret;
    }
    static constexpr std::array<point, 4> neighbor_deltas = {
        point::east, point::south, point::west, point::north
    };
    for( const point &neighbor_delta : neighbor_deltas ) {
        const point p = addr.get_point() + neighbor_delta;
        if( !data.nav_bounds.contains( p ) || !data.valid_position( addr.facing_dir, p ) ) {
            ret.score += nearness_penalty;
        }
    }
    const int omt_index = std::min( std::max( addr.x / OMT_SIZE, 0 ),
                                    static_cast<int>( data.goal_points.size() ) - 1 );
    const point waypoint_delta = data.goal_points[omt_index] - addr.get_point();
    const point goal_delta = data.goal_points.back() - addr.get_point();
    const orientation waypoint_dir = approx_orientation( waypoint_delta.x, waypoint_delta.y );
    ret.score += forward_dist_mult * std::abs( goal_delta.x );
    ret.score += side_dist_mult * std::abs( goal_delta.y );
    if( waypoint_delta.x > OMT_SIZE / 4 ) {
        ret.score += angle_mult * std::abs( orientation_diff( addr.facing_dir, waypoint_dir ) );
    }
    return ret;
}

void vehicle::autodrive_controller::compute_next_nodes( const node_address &addr,
        const navigation_node &node, int target_speed_tps,
        const point &path_origin, const point &path_goal,
        std::vector<std::pair<node_address, navigation_node>> &next_nodes )
const
{
    constexpr int move_cost = 10;
    constexpr int steering_cost = 1;
    constexpr int surface_cost_factor = 10;
    constexpr int lateral_cost_factor = 4;
    // Each node can change heading by at most max_steer orientations, so the
    // tightest arc the planner can express is proportional to the number of
    // tiles covered per node. At cruise speed that arc is wider than what the
    // vehicle can actually track: it drifts wide of the planned line, the
    // reactive collision check slams the brakes at the last moment, and the
    // car ends up crawling toward the wall. Capping speed once the turn
    // streak shows a sustained curve commits the plan to a tighter, slower
    // arc up front; the capped speed is stored per node and becomes the
    // cruise speed for that step of the executed path.
    int eff_target_tps = target_speed_tps;
    if( node.turn_streak >= 2 ) {
        const int dir = eff_target_tps > 0 ? 1 : -1;
        eff_target_tps = dir * std::max<int8_t>( MIN_SPEED_TPS,
                                                 std::abs( eff_target_tps ) / 2 );
        if( node.turn_streak >= 6 ) {
            eff_target_tps = dir * MIN_SPEED_TPS;
        }
    }
    const int sign = eff_target_tps > 0 ? 1 : -1;
    const int target_speed = eff_target_tps * VMIPH_PER_TPS;
    const int cur_omt = addr.x / OMT_SIZE;
    int next_speed = target_speed;
    int num_tiles_to_move = std::abs( eff_target_tps );
    if( eff_target_tps > 1 && node.speed < target_speed ) {
        const int cur_tps = std::min( std::max( node.speed / VMIPH_PER_TPS, 0 ),
                                      data.max_cautious_speed_tps - 1 );
        next_speed = std::min( std::max<int>( node.speed, 0 ) + data.acceleration[cur_tps], target_speed );
        num_tiles_to_move = next_speed / VMIPH_PER_TPS;
    }
    for( int steer = -data.max_steer; steer <= data.max_steer; steer++ ) {
        node_address next_addr = addr;
        next_addr.facing_dir = addr.facing_dir + steer;
        tileray tdir = data.profile( next_addr.facing_dir ).tdir;
        if( steer == 0 ) {
            tdir.advance( node.tileray_steps );
        }
        bool ok = true;
        bool goal_found = false;
        int surface_penalty = 0;
        for( int i = 0; i < num_tiles_to_move && ok; i++ ) {
            tdir.advance( sign );
            next_addr.x += tdir.dx();
            next_addr.y += tdir.dy();
            if( !data.nav_bounds.contains( next_addr.get_point() ) ) {
                // it's ok to go out of bounds only from the "next" omt and only
                // after crossing the goal zone
                if( cur_omt == 0 || !goal_found ) {
                    ok = false;
                }
            } else if( !data.valid_position( next_addr ) ) {
                ok = false;
            } else if( !goal_found && data.goal_zone.find( next_addr ) != data.goal_zone.end() ) {
                goal_found = true;
            }
            const point view_pt = data.nav_to_view.transform( next_addr.get_point() );
            if( data.view_bounds.contains( view_pt ) ) {
                surface_penalty += data.drag_cost[view_pt.x][view_pt.y];
            }
        }
        if( !ok ) {
            continue;
        }
        const int next_omt = next_addr.x / OMT_SIZE;
        if( next_omt < cur_omt ) {
            // no going back to a previous omt
            continue;
        }
        navigation_node next_node;
        next_node.prev = addr;
        next_node.tileray_steps = num_tiles_to_move + ( !steer ? node.tileray_steps : 0 );
        // TODO: improve this
        // surface_penalty is scaled up so that leaving the pavement for a few
        // tiles costs more than the tiles saved by cutting the corner
        next_node.cost = node.cost + move_cost * num_tiles_to_move +
                         surface_cost_factor * surface_penalty + ( steer ? steering_cost : 0 );
        // Prefer positions that keep the vehicle body away from obstacles:
        // without this the A* happily plans paths that scrape guardrails and
        // walls, since any technically-valid position costs the same.
        {
            constexpr int clearance_target = 4;
            constexpr int clearance_cost_factor = 6;
            const uint8_t cl = data.pos_clearance[static_cast<int>( next_addr.facing_dir )]
                               [next_addr.x][next_addr.y];
            next_node.cost += clearance_cost_factor *
                              std::max( 0, clearance_target - static_cast<int>( cl ) );
        }
        // Penalize lateral deviation from the straight line between the start
        // and the goal. Without this the A* happily plans wide S-curves that
        // wander into the oncoming lane on divided highways.
        {
            const point rel = next_addr.get_point() - path_origin;
            const point dir = path_goal - path_origin;
            const int dir_len = std::max( 1, std::abs( dir.x ) + std::abs( dir.y ) );
            const int lateral = std::abs( dir.x * rel.y - dir.y * rel.x ) / dir_len;
            next_node.cost += lateral_cost_factor * lateral;
        }
        next_node.speed = next_speed;
        next_node.target_speed_tps = eff_target_tps;
        next_node.turn_streak = steer ? std::min<int>( node.turn_streak + 1, 120 ) : 0;
        next_node.is_goal = goal_found;
        next_nodes.emplace_back( next_addr, next_node );
    }
}

std::vector<navigation_step> vehicle::autodrive_controller::reconstruct_path(
            const known_node_map &known_nodes, const node_address &start,
            node_address addr ) const
{
    std::vector<navigation_step> path;
    while( !( addr == start ) ) {
        const navigation_node &node = known_nodes.at( addr );
        const node_address &prev = node.prev;
        const tripoint_abs_ms prev_loc( data.nav_to_map.transform( prev.get_point(),
                                                data.current_omt.z() ) );
        path.emplace_back( navigation_step{
            data.adjust_z( prev_loc ),
            data.nav_to_map.transform( addr.facing_dir ),
            node.target_speed_tps
        } );
        addr = prev;
    }
    return path;
}

std::optional<std::vector<navigation_step>> vehicle::autodrive_controller::compute_path(
            int speed_tps ) const
{
    if( speed_tps == 0 || speed_tps < -1 ) {
        return std::nullopt;
    }
    // TODO: tweak this
    constexpr int max_search_count = 40000;
    // TODO: check simple reachability first and bail out or set upper bound on node score
    known_node_map known_nodes;
    std::priority_queue<scored_address, std::vector<scored_address>, std::greater<>>
            open_set;
    const tripoint_abs_ms veh_pos = driven_veh.pos_abs();
    const node_address start = data.nav_to_map.inverse().transform(
                                   veh_pos.raw().xy(), to_orientation( driven_veh.face.dir() ) );
    known_nodes.emplace( start, make_start_node( start, driven_veh ) );
    open_set.push( scored_address{ start, 0 } );
    std::vector<std::pair<node_address, navigation_node>> next_nodes;
    const auto build_path = [&]( node_address addr ) {
        return reconstruct_path( known_nodes, start, addr );
    };
    while( !open_set.empty() ) {
        const node_address cur_addr = open_set.top().addr;
        open_set.pop();
        const navigation_node &cur_node = known_nodes[cur_addr];
        if( cur_node.is_goal ) {
            return build_path( cur_addr );
        }
        next_nodes.clear();
        compute_next_nodes( cur_addr, cur_node, speed_tps, start.get_point(),
                            data.goal_points.back(), next_nodes );
        for( const auto &next : next_nodes ) {
            const node_address &next_addr = next.first;
            const navigation_node &next_node = next.second;
            auto iter = known_nodes.find( next_addr );
            if( iter != known_nodes.end() ) {
                const navigation_node &other_node = iter->second;
                if( next_node.cost < other_node.cost ) {
                    const bool same_dir = cur_addr.facing_dir == next_addr.facing_dir;
                    const bool dir_multiple_45 = static_cast<int>( next_addr.facing_dir ) % 3 == 0;
                    if( ( !same_dir && next_node.tileray_steps == 1 ) || dir_multiple_45 ) {
                        iter->second = next_node;
                    }
                }
            } else if( known_nodes.size() < max_search_count ) {
                known_nodes[next_addr] = next_node;
                open_set.push( compute_node_score( next_addr, next_node ) );
            }
        }
    }
    return compute_progress_fallback_path( start, known_nodes, speed_tps );
}

std::optional<std::vector<navigation_step>> vehicle::autodrive_controller::compute_progress_fallback_path(
            const node_address &start, const known_node_map &known_nodes,
            int speed_tps ) const
{
    // A* exhausted without reaching the goal zone. Before giving up, fall
    // back to the explored node closest to the goal point: driving there
    // keeps the vehicle making progress along whatever road is reachable
    // (e.g. along a divided highway's median toward a crossover the current
    // nav window cannot see yet). Each replan recenters the window, so the
    // vehicle creeps forward until it either reaches the goal or runs out of
    // reachable road, at which point the distance stops improving and we
    // return nullopt so the caller can brake/abort as usual.
    // Only do this when the caller explicitly armed the fallback (the
    // overmap replan could not improve the route, so the vehicle is likely
    // trapped at lane level, e.g. on the wrong carriageway of a divided
    // highway) and only at minimum speed: a creep path must be taken
    // carefully, not at whatever speed the failed attempts were planned for.
    if( !allow_progress_fallback || speed_tps > MIN_SPEED_TPS ) {
        return std::nullopt;
    }
    const point goal_pt = data.goal_points.back();
    const int start_dist = std::abs( goal_pt.x - start.x ) + std::abs( goal_pt.y - start.y );
    // Prefer frontiers on the road: an offroad node only wins if it is
    // meaningfully closer to the goal, so the creep does not cut across
    // fields into pockets the road never visits.
    auto frontier_score = [&]( const node_address &a ) {
        const point p = a.get_point();
        const int d = std::abs( goal_pt.x - p.x ) + std::abs( goal_pt.y - p.y );
        const point vp = data.nav_to_view.transform( p );
        const int drag = data.view_bounds.contains( vp ) ?
                         data.drag_cost[vp.x][vp.y] : 4;
        return d + ( drag == 0 ? 0 : 6 );
    };
    node_address best_addr = start;
    int best_score = frontier_score( start );
    int best_dist = start_dist;
    for( const auto &kv : known_nodes ) {
        if( kv.first == start ) {
            continue;
        }
        const int score = frontier_score( kv.first );
        if( score < best_score ) {
            best_score = score;
            best_addr = kv.first;
            const point p = kv.first.get_point();
            best_dist = std::abs( goal_pt.x - p.x ) + std::abs( goal_pt.y - p.y );
        }
    }
    // Require meaningful progress from the current position AND a new
    // all-time frontier for this corridor; otherwise the vehicle is already
    // at the closest reachable point and further creeping cannot help.
    if( best_addr == start || best_dist + 4 >= start_dist ||
        best_dist + 4 >= progress_fallback_best ) {
        return std::nullopt;
    }
    progress_fallback_best = best_dist;
    return reconstruct_path( known_nodes, start, best_addr );
}

bool vehicle::autodrive_controller::check_route_progress(
            const tripoint_abs_omt &veh_omt,
            const std::vector<tripoint_abs_omt> &omt_path )
{
    // An overmap route can be impossible at tile level (e.g. a divided-
    // highway median with no crossing anywhere near) while the local
    // planner keeps finding *some* path -- creep frontiers, re-anchored
    // hops, repaired routes -- so the per-failure counters keep resetting
    // and the vehicle orbits forever. Track real progress instead:
    // remaining overmap hops and OMT distance to the destination.
    const int hops_left = static_cast<int>( omt_path.size() );
    const int goal_dist = rl_dist( veh_omt.xy(), omt_path.front().xy() );
    if( hops_left < best_hops_left || goal_dist < best_goal_dist ) {
        best_hops_left = std::min( best_hops_left, hops_left );
        best_goal_dist = std::min( best_goal_dist, goal_dist );
        stall_turns = 0;
        return false;
    }
    return ++stall_turns > 500;
}

std::optional<std::vector<navigation_step>> vehicle::autodrive_controller::plan_path()
{
    auto path = compute_path( data.max_cautious_speed_tps );
    while( !path && data.max_cautious_speed_tps > MIN_SPEED_TPS ) {
        // high speed didn't work, try a lower speed
        data.max_cautious_speed_tps /= 2;
        path = compute_path( data.max_cautious_speed_tps );
    }
    return path;
}

vehicle::autodrive_controller::autodrive_controller( const vehicle &driven_veh,
        const Character &driver ) : driven_veh( driven_veh ), driver( driver )
{
    data.clear();
}

void vehicle::autodrive_controller::check_safe_speed( map &here )
{
    // We normally drive at or below the vehicle's "safe speed" (beyond which the engine starts
    // taking damage). We normally determine this at the beginning of path planning and cache it.
    // However, sometimes the vehicle's safe speed may drop (e.g. amphibious vehicle entering
    // water), so this extra check is needed to adjust our max speed.
    int safe_speed_tps = driven_veh.safe_velocity( here ) / VMIPH_PER_TPS;
    if( data.max_cautious_speed_tps > safe_speed_tps ) {
        data.max_cautious_speed_tps = safe_speed_tps;
    }
}

collision_check_result vehicle::autodrive_controller::check_collision_zone( map &here,
        orientation turn_dir, int &hazard_steps )
{
    hazard_steps = 0;
    const tripoint_bub_ms veh_pos = driven_veh.pos_bub( here );

    // first check if we have any visibility in front, to prevent blind driving
    tileray face_dir = driven_veh.face;
    face_dir.advance();
    const point forward_offset( face_dir.dx(), face_dir.dy() );
    bool changed_zlevel = false;
    bool blind = true;
    for( const point_rel_ms &p : data.profile( to_orientation( face_dir.dir() ) ).collision_points ) {
        const tripoint_bub_ms next = data.adjust_z( here, veh_pos + forward_offset + p );
        if( driver.sees( here, next ) ) {
            blind = false;
        }
        // Known quirk: the player does not always see points above or below when driving
        // up or down ramps, which makes this check think that we should stop pathfinding.
        // So here we allow having no visibility in case the path changes zlevel.
        // Checks further down below in this method will make sure that we instead slow down.
        changed_zlevel |= ( next.z() != veh_pos.z() );
    }
    if( blind && !changed_zlevel ) {
        return collision_check_result::no_visibility;
    }

    // now check the area we're about to move into in 1 step, anything there
    // should force us to stop
    const vehicle_profile &profile = data.profile( turn_dir );
    tileray tdir = driven_veh.face;
    if( turn_dir != to_orientation( tdir.dir() ) ) {
        tdir = profile.tdir;
    }
    const int speed = std::min( driven_veh.velocity + driven_veh.current_acceleration( here ),
                                driven_veh.cruise_velocity );
    const int speed_tps = speed / VMIPH_PER_TPS;
    std::unordered_set<point_rel_ms> collision_zone;
    tdir.advance();
    point_rel_ms offset( tdir.dx(), tdir.dy() );
    for( const point_rel_ms &p : profile.occupied_zone ) {
        collision_zone.insert( p + offset );
    }
    for( const point_rel_ms &p : collision_zone ) {
        if( !check_drivable( here, data.adjust_z( here, veh_pos + p ) ) ) {
            return collision_check_result::close_obstacle;
        }
    }

    // finally check the area further ahead; we can still avoid those collisions by reducing speed.
    // Check every step separately so we know how far away the hazard is: the
    // caller needs that distance to limit speed enough to stop in time, since
    // the vehicle keeps its current velocity for the rest of this turn.
    for( int i = 1; i < speed_tps; i++ ) {
        tdir.advance();
        offset += point_rel_ms( tdir.dx(), tdir.dy() );
        collision_zone.clear();
        for( const point_rel_ms &p : profile.occupied_zone ) {
            collision_zone.insert( p + offset );
        }
        for( const point_rel_ms &p : collision_zone ) {
            const tripoint_bub_ms next = data.adjust_z( here, veh_pos + p );
            // offset has been advanced i+1 times at this point (once for the
            // close-range check, then once per loop iteration), so the hazard
            // is i+1 steps ahead
            const int hazard_distance = i + 1;
            if( !data.is_flying && !driver.sees( here, next ) ) {
                hazard_steps = hazard_distance;
                return collision_check_result::slow_down;
            }
            if( !check_drivable( here, next ) ) {
                hazard_steps = hazard_distance;
                return collision_check_result::slow_down;
            }
        }
    }
    return collision_check_result::ok;
}

int vehicle::autodrive_controller::rotation_clearance( map &here, orientation target ) const
{
    const orientation current = to_orientation( driven_veh.turn_dir );
    const int total = orientation_diff( target, current );
    if( total == 0 ) {
        return 0;
    }
    const int dir_sign = signum( total );
    const tripoint_bub_ms veh_pos = driven_veh.pos_bub( here );
    int safe = 0;
    for( int i = 1; i <= std::abs( total ); i++ ) {
        const orientation mid = current + dir_sign * i;
        const vehicle_profile &prof = data.profile( mid );
        bool clear = true;
        for( const point_rel_ms &p : prof.occupied_zone ) {
            const tripoint_bub_ms pt = data.adjust_z( here, veh_pos + p );
            if( !here.inbounds( pt ) || !check_drivable_physical( here, pt ) ) {
                clear = false;
                break;
            }
        }
        if( !clear ) {
            break;
        }
        safe = i;
    }
    return safe * dir_sign;
}

void vehicle::autodrive_controller::reduce_speed()
{
    // Halve the planning speed rather than dropping to a crawl: the hazard
    // distance check in do_autodrive already caps this turn's velocity, and a
    // full stop makes every tight corner cost minutes of recovery time.
    data.max_cautious_speed_tps = std::max( MIN_SPEED_TPS,
                                            data.max_cautious_speed_tps / 2 );
}

// Returns true, if greedy traveling mode should be enabled.
bool vehicle::autodrive_controller::check_greedy_mode()
{
    // If vehicle is flying, we don't need greedy optimization, TPS speed is
    // already good enough.
    if( data.is_flying ) {
        return false;
    }
    // If vehicle is close to the destination slow down to avoid missing the
    // finish point
    if( driver.omt_path.size() <= 2 ) {
        return false;
    }
    // If vehicle is slow enough, A* is already traveling at max speed,
    // so we don't need to use greedy solutions.
    if( data.max_greedy_speed_tps <= data.max_cautious_speed_tps ) {
        return false;
    }
    // If the whole computed path does not bend away from a straight line, we
    // can speed up until the next OMT. Judge straightness geometrically: the
    // A* wiggles between equivalent orientations even on open ground, so
    // comparing per-step headings rejects nearly every path. What matters is
    // that the path stays inside a corridor the size of the vehicle.
    if( data.path.size() < 2 ) {
        return true;
    }
    const point near = data.path.back().pos.xy().raw();
    const point far = data.path.front().pos.xy().raw();
    const point dir = far - near;
    const int dir_len = std::abs( dir.x ) + std::abs( dir.y );
    if( dir_len == 0 ) {
        return false;
    }
    for( const navigation_step &step : data.path ) {
        const point rel = step.pos.xy().raw() - near;
        const int lateral = std::abs( dir.x * rel.y - dir.y * rel.x ) / dir_len;
        if( lateral > 3 ) {
            return false;
        }
    }
    // Greedy mode holds a fixed steering direction, so it is only safe when
    // the path direction matches the current heading exactly: a slant road
    // angled a few degrees off the nose still counts as "straight" but would
    // make the vehicle drift off the corridor at speed.
    const orientation path_dir = approx_orientation( dir.x, dir.y );
    if( orientation_diff( path_dir, to_orientation( driven_veh.turn_dir ) ) != 0 ) {
        return false;
    }
    // ...and there must be room to wander: greedy steering is imperfect, so
    // require a clear margin around the whole path. Without this a narrow
    // corridor (e.g. an 8 tile slant band) qualifies as "straight" and the
    // vehicle drifts into the water at 10 tps.
    constexpr int clearance = 4;
    for( const navigation_step &step : data.path ) {
        const point vpt = data.to_view( step.pos );
        for( int dx = -clearance; dx <= clearance; dx++ ) {
            for( int dy = -clearance; dy <= clearance; dy++ ) {
                const point p = vpt + point( dx, dy );
                if( !data.view_bounds.contains( p ) || data.is_obstacle[p.x][p.y] ) {
                    return false;
                }
            }
        }
    }
    return true;
}

std::optional<navigation_step> vehicle::autodrive_controller::compute_next_step( map &here )
{
    precompute_data( here );
    const tripoint_abs_ms veh_pos = driven_veh.pos_abs();
    const bool had_cached_path = !data.path.empty();
    const bool two_steps = data.path.size() > 2;
    const navigation_step first_step = two_steps ? data.path.back() : navigation_step();
    const navigation_step second_step = two_steps ? data.path.at( data.path.size() - 2 ) :
                                        navigation_step();
    bool maintain_speed = false;
    // If vehicle did not move as far as planned and direction is the same
    // then it is still accelerating. If the vehicle moved more than expected
    // then we likely underestimated the acceleration when planning the path.
    // If either of these happen, we should maintain speed but compute a new path.
    if( !in_greedy_mode ) {
        if( two_steps &&
            square_dist( first_step.pos.xy().raw(), second_step.pos.xy().raw() ) !=
            square_dist( first_step.pos.xy().raw(), veh_pos.xy().raw() ) &&
            first_step.steering_dir == second_step.steering_dir ) {
            maintain_speed = true;
            data.path.clear();
        } else {
            while( !data.path.empty() && data.path.back().pos != veh_pos ) {
                data.path.pop_back();
            }
        }
        if( !data.path.empty() &&
            data.path.back().target_speed_tps > data.max_cautious_speed_tps ) {
            data.path.clear();
            maintain_speed = false;
        }
    }
    if( data.path.empty() ) {
        // if we're just starting out or we've gone off-course use the lowest speed
        if( ( had_cached_path && !maintain_speed ) || driven_veh.velocity == 0 ) {
            data.max_cautious_speed_tps = MIN_SPEED_TPS;
        }
        auto new_path = plan_path();
        if( !new_path && !relaxed_goal_zone ) {
            // The committed goal edge is unreachable from the vehicle's
            // position. This happens on divided highways when the vehicle is
            // on the wrong carriageway: the crossing the overmap path expects
            // only exists on the far side of a median the local planner
            // cannot cross. Retry once with every viable exit edge of
            // next_omt as a goal so A* can route around via an off-path
            // exit; the overmap replan re-anchors the route from wherever
            // the vehicle ends up.
            relaxed_goal_zone = true;
            compute_goal_zone( here );
            new_path = plan_path();
        }
        if( !new_path ) {
            return std::nullopt;
        }
        data.path.swap( *new_path );
        in_greedy_mode = check_greedy_mode();
    }
    if( in_greedy_mode ) {
        // If we are in greedy mode, we simply want to go forward at max speed
        // without any worry, so creating a fake navigation step with this goal.
        // Steer along the planned path heading, not the current heading: on a
        // straight-but-angled road (e.g. a slant highway) holding the current
        // heading would drive straight off the corridor.
        navigation_step greedy_step;
        greedy_step.pos = driven_veh.pos_abs();
        greedy_step.steering_dir = data.path.back().steering_dir;
        greedy_step.target_speed_tps = data.max_greedy_speed_tps;
        return greedy_step;
    }
    return data.path.back();
}

std::vector<std::tuple<point_rel_ms, int, std::string>> vehicle::get_debug_overlay_data() const
{
    static const std::vector<std::string> debug_what = {
        "goal_zone", "goal_points", "path", "omt"
    };
    std::vector<std::tuple<point_rel_ms, int, std::string>> ret;
    ret.reserve( collision_check_points.size() );

    const tripoint_abs_ms veh_pos = pos_abs();
    if( autodrive_local_target != tripoint_abs_ms::zero ) {
        ret.emplace_back( ( autodrive_local_target - veh_pos ).xy(), catacurses::red, "T" );
    }
    for( const point_abs_ms &pt_elem : collision_check_points ) {
        ret.emplace_back( pt_elem - veh_pos.xy(), catacurses::yellow, "C" );
    }

    if( !active_autodrive_controller ) {
        return ret;
    }
    const auto_navigation_data &data = active_autodrive_controller->get_data();

    const orientation dir = to_orientation( face.dir() );
    for( const std::string &debug_str : debug_what ) {
        if( debug_str == "goal_zone" ) {
            std::unordered_map<point, bool> goal_map;
            for( const node_address &addr : data.goal_zone ) {
                goal_map[addr.get_point()] |= data.nav_to_map.transform( addr.facing_dir ) == dir;
            }
            for( const auto &entry : goal_map ) {
                const point_rel_ms pt{ data.nav_to_map.transform( entry.first ) - veh_pos.raw().xy() };
                const int color = entry.second ? catacurses::green : catacurses::yellow + 8;
                ret.emplace_back( pt, color, "g" );
            }
        } else if( debug_str == "goal_points" ) {
            for( point p : data.goal_points ) {
                const point_rel_ms pt{ data.nav_to_map.transform( p ) - veh_pos.raw().xy() };
                ret.emplace_back( pt, catacurses::white, "G" );
            }
        } else if( debug_str == "path" ) {
            for( const navigation_step &step : data.path ) {
                ret.emplace_back( ( step.pos - veh_pos ).xy(), 8 + catacurses::yellow,
                                  to_string( step.steering_dir ) );
            }
        } else if( debug_str == "omt" ) {
            const point_rel_ms offset = ( project_to<coords::ms>( data.current_omt ) - veh_pos ).xy();
            static const std::vector<point> corners = { point::zero, {0, OMT_SIZE - 1}, {OMT_SIZE - 1, 0}, {OMT_SIZE - 1, OMT_SIZE - 1} };
            for( point corner : corners ) {
                ret.emplace_back( corner + offset, catacurses::cyan, "+" );
            }
        }
    }
    return ret;
}

std::optional<overmap_path_params> vehicle::autodrive_overmap_params( map &here,
        const Character &driver ) const
{
    // mirror the parameter selection in get_overmap_path_to() for driving
    const bool flies = is_rotorcraft( here ) && is_flying_in_air();
    const bool floats = can_float( here );
    const bool drives = valid_wheel_config( here );
    overmap_path_params params;
    if( flies ) {
        params = overmap_path_params::for_aircraft();
    } else if( floats && !drives ) {
        params = overmap_path_params::for_watercraft();
    } else if( drives ) {
        const float offroad_coeff = k_traction( here, wheel_area() *
                                    average_offroad_rating() );
        const bool tiny = get_points().size() <= 3;
        params = overmap_path_params::for_land_vehicle( offroad_coeff, tiny, floats );
    } else {
        return std::nullopt;
    }
    // Keep the route mode the path was originally built with: a "direct"
    // overmap route must not silently become a road-preferring one (and
    // vice versa) just because the periodic replan rebuilt the params.
    if( driver.omt_path_is_direct ) {
        params = overmap_path_params::flatten_pathfinding_costs( params );
    }
    return params;
}

// Recompute the driver's overmap path from the vehicle's current OMT to the
// final destination (front of the existing path). The overmap route only
// knows terrain connectivity, not whether a road actually follows it, so the
// vehicle can end up in a dead end or off the path entirely; replanning from
// the current position gives the corridor logic a route that reflects where
// the vehicle really is. Returns true if driver.omt_path was replaced.
static bool replan_overmap_path( vehicle &veh, map &here, Character &driver )
{
    std::vector<tripoint_abs_omt> &omt_path = driver.omt_path;
    if( omt_path.empty() ) {
        return false;
    }
    const tripoint_abs_omt dest = omt_path.front();
    const tripoint_abs_omt veh_omt = veh.pos_abs_omt();
    if( dest == veh_omt ) {
        return false;
    }
    const std::optional<overmap_path_params> params =
        veh.autodrive_overmap_params( here, driver );
    if( !params ) {
        return false;
    }
    std::vector<tripoint_abs_omt> new_path =
        overmap_buffer.get_travel_path( veh_omt, dest, *params ).points;
    // Repair while the path still includes the vehicle's current OMT as
    // back(): the first hop (current -> next) is the one most likely to be
    // broken (roadless OMT, median-blocked crossing), and the repair needs to
    // see it to reroute. Repairing after dropping it would hide that hop.
    overmap_buffer.repair_travel_path_for_roads( new_path );
    // get_travel_path keeps the source OMT as back(), but the driver's
    // omt_path drops the OMT the vehicle is standing in (do_autodrive erases
    // it each turn). Normalize here or every replan looks "different" and the
    // route never converges. Repair before comparing for the same reason:
    // the stored path was repaired when it was assigned.
    while( !new_path.empty() && new_path.back() == veh_omt ) {
        new_path.pop_back();
    }
    if( new_path.empty() ) {
        return false;
    }
    if( new_path == omt_path ) {
        return false;
    }
    omt_path = std::move( new_path );
    DebugLog( D_INFO, D_GAME ) << "autodrive replan: veh omt("
                               << veh_omt.xy().x() << "," << veh_omt.xy().y()
                               << ") new path_len=" << omt_path.size();
    return true;
}

autodrive_result vehicle::do_autodrive( map &here, Character &driver )
{
    // Bleed off speed like the handbrake does without disengaging the
    // autopilot; used both when aborting (via stop_with_brake) and when a
    // fresh overmap route was found while the vehicle has no local path.
    const auto bleed_speed = [this, &here]() {
        cruise_velocity = 0;
        const int braking_power = std::abs( velocity ) / 2 + 10 * 100;
        if( std::abs( velocity ) < braking_power ) {
            stop( here );
        } else {
            velocity = ( velocity > 0 ? 1 : -1 ) * ( std::abs( velocity ) - braking_power );
        }
    };
    // On abort the vehicle must not keep driving unmanned into whatever made
    // us stop: cut speed like the handbrake does. Just clearing the autopilot
    // flags would leave the vehicle coasting at cruise_velocity into obstacles.
    const auto stop_with_brake = [&]() {
        stop_autodriving( false );
        bleed_speed();
    };
    if( !is_autodriving ) {
        return autodrive_result::abort;
    }
    if( !player_in_control( here, driver ) || skidding ) {
        driver.add_msg_if_player( m_warning, _( "You lose control as the vehicle starts skidding." ) );
        stop_with_brake();
        return autodrive_result::abort;
    }
    const tripoint_abs_ms veh_pos = pos_abs();
    const tripoint_abs_omt veh_omt = project_to<coords::omt>( veh_pos );
    std::vector<tripoint_abs_omt> &omt_path = driver.omt_path;
    // following code finds the last overmap path tile matched to the vehicle coordinates
    // usually it's just the last in the path vector, but we may skip it is we drive fast and cross the tile in a corner
    const auto veh_on_path = std::find_if( omt_path.rbegin(),
    omt_path.rend(), [xy = veh_omt.xy()]( const auto & path ) {
        return path.xy() == xy;
    } );
    if( veh_on_path != omt_path.rend() ) {
        omt_path.erase( ( veh_on_path + 1 ).base(), omt_path.end() );
        // it removes XY duplicates spanned across mupltiple Z levels
        while( !omt_path.empty() && veh_omt.xy() == omt_path.back().xy() ) {
            omt_path.pop_back();
        }
    } else {
        // The vehicle ended up on an OMT that is not on the overmap path. This
        // happens on diagonal ("slant") highway sections: the road crosses OMT
        // corners, so the vehicle can slip into the orthogonal neighbor that
        // the 4-connected overmap path did not choose. Without re-anchoring,
        // the nav corridor (built around the stale path nodes) does not contain
        // the vehicle and pathfinding fails. Re-anchor the path to the entry
        // that is edge-adjacent to the vehicle and closest to the front of the
        // path, so the least amount of progress is assumed lost. The adjacency
        // requirement is needed because the nav corridor can only be oriented
        // along a single axis.
        bool reanchored = false;
        for( std::vector<tripoint_abs_omt>::size_type i = omt_path.size(); i-- > 0; ) {
            const point diff = ( omt_path[i] - veh_omt ).raw().xy();
            if( std::abs( diff.x ) + std::abs( diff.y ) != 1 ) {
                continue;
            }
            omt_path.resize( i + 1 );
            reanchored = true;
            break;
        }
        if( !reanchored && replan_overmap_path( *this, here, driver ) ) {
            // the vehicle is off the route entirely (e.g. the overmap path
            // crossed terrain the road does not follow): take a fresh route
            // from the current position on the next turn
            return autodrive_result::ok;
        }
    }
    if( omt_path.empty() ) {
        // arrived: kill the cruise so the vehicle slows to a stop instead of
        // coasting past the destination
        stop_autodriving( true );
        return autodrive_result::finished;
    }
    if( !active_autodrive_controller ) {
        active_autodrive_controller = std::make_shared<autodrive_controller>( *this, driver );
        DebugLog( D_INFO, D_GAME ) << "autodrive start: veh omt("
                                   << veh_omt.xy().x() << "," << veh_omt.xy().y()
                                   << ") path_len=" << omt_path.size()
                                   << " front=(" << omt_path.back().xy().x() << ","
                                   << omt_path.back().xy().y() << ")";
    }
    if( &active_autodrive_controller->get_driver() != &driver ) {
        debugmsg( "Driver changed while auto-driving" );
        stop_with_brake();
        return autodrive_result::abort;
    }
    if( &active_autodrive_controller->get_driven_vehicle() != this ) {
        // The controller holds a reference to the vehicle it was created for.
        // If it is bound to a different (possibly destroyed) vehicle, using it
        // would dereference freed memory; rebuild it for this vehicle instead.
        debugmsg( "Autodrive controller bound to a different vehicle" );
        active_autodrive_controller =
            std::make_shared<autodrive_controller>( *this, driver );
    }
    // Route-level stall watchdog: count every turn the route is still
    // active; abort once neither remaining hops nor the OMT distance to
    // the destination improves for a long window.
    if( active_autodrive_controller->check_route_progress( veh_omt, omt_path ) ) {
        driver.add_msg_if_player( m_warning, _( "Can't make progress toward the destination." ) );
        stop_with_brake();
        return autodrive_result::abort;
    }
    // Periodic global replan: the overmap route is a coarse 4-connected
    // approximation that never learns where the vehicle actually ended up
    // (re-anchors onto adjacent OMTs, road detours). Rebuilding it from the
    // current position -- with road-aware repair -- keeps the corridor
    // pointed at the real destination instead of a stale staircase.
    if( ++active_autodrive_controller->turns_since_replan >= 120 ) {
        active_autodrive_controller->turns_since_replan = 0;
        replan_overmap_path( *this, here, driver );
    }
    active_autodrive_controller->check_safe_speed( here );
    std::optional<navigation_step> next_step = active_autodrive_controller->compute_next_step( here );
    if( !next_step ) {
        // pathfinding failed: the route may lead somewhere the vehicle cannot
        // actually go; try replanning from the current position once before
        // giving up
        const bool replanned = replan_overmap_path( *this, here, driver );
        if( replanned ) {
            // A rebuilt overmap route does not tell us where to steer right
            // now: with no local path the vehicle would keep coasting at
            // speed straight into whatever made pathfinding fail. Bleed speed
            // instead and retry next turn with the fresh route; abort if the
            // failures persist (e.g. a tile-level dead end the overmap
            // cannot see).
            bleed_speed();
            if( ++active_autodrive_controller->consecutive_path_failures < 20 ) {
                return autodrive_result::ok;
            }
        } else {
            // The overmap route cannot be improved, yet the vehicle may be
            // trapped at lane level -- e.g. on the wrong carriageway of a
            // divided highway, where the crossing the route expects only
            // exists across a median the planner cannot see. Try one
            // best-effort creep toward the goal before giving up; it only
            // fires while it keeps reaching new frontiers, so a real dead
            // end still aborts.
            active_autodrive_controller->allow_progress_fallback = true;
            next_step = active_autodrive_controller->compute_next_step( here );
            active_autodrive_controller->allow_progress_fallback = false;
        }
        if( !next_step ) {
            // Inside highway interchange cells the OMT-level edge goals
            // cannot express which ramp sequence connects entry to exit;
            // as a last resort route through the drive_graph to the
            // special's exit.
            active_autodrive_controller->prefer_special_goal = true;
            next_step = active_autodrive_controller->compute_next_step( here );
        }
        if( !next_step ) {
            // message handles pathfinding failure either due to obstacles or inability to see
            driver.add_msg_if_player( m_warning, _( "Can't see a path forward." ) );
            const auto_navigation_data &dbg_data = active_autodrive_controller->get_data();
            const std::string msg = string_format(
                                        "autodrive abort: veh omt(%d,%d) goal edge dir(%d,%d) "
                                        "preferred=%d crossing=%d hops=%d speed=%d",
                                        veh_omt.xy().x(), veh_omt.xy().y(),
                                        dbg_data.goal_edge_dir.x, dbg_data.goal_edge_dir.y,
                                        dbg_data.goal_edge_preferred ? 1 : 0,
                                        dbg_data.goal_edge_crossing ? 1 : 0,
                                        dbg_data.goal_edge_hops_ahead,
                                        velocity );
            add_msg_debug( debugmode::DF_VEHICLE, "%s", msg );
            DebugLog( D_INFO, D_GAME ) << msg;
            stop_with_brake();
            return autodrive_result::abort;
        }
    }
    active_autodrive_controller->consecutive_path_failures = 0;
    if( next_step->pos.xy() != veh_pos.xy() ) {
        debugmsg( "compute_next_step returned an invalid result" );
        stop_with_brake();
        return autodrive_result::abort;
    }
    if( next_step->target_speed_tps == 0 && velocity == 0 ) {
        stop_autodriving( false );
        return autodrive_result::finished;
    }
    cruise_velocity = next_step->target_speed_tps * VMIPH_PER_TPS;
    // The path was planned assuming the vehicle covers target_speed_tps tiles
    // per turn; carrying more speed makes the actual arc wider than the
    // checked corridor and the vehicle overshoots path nodes, which
    // invalidates the plan and can leave it stopped off-route. Don't let the
    // velocity exceed the planned speed for this step.
    {
        const int planned_velocity = next_step->target_speed_tps * VMIPH_PER_TPS;
        if( std::abs( velocity ) > planned_velocity ) {
            velocity = signum( velocity ) * planned_velocity;
        }
    }

    int turn_delta = orientation_diff( next_step->steering_dir, to_orientation( turn_dir ) );
    // Rotating sweeps the vehicle's occupied zone through intermediate
    // orientations that the collision check below does not cover; near walls
    // (e.g. guardrails) a multi-step turn would bash them sideways. Limit the
    // turn to the prefix whose swept zone stays on drivable tiles and verify
    // the collision zone for the orientation we will actually end up at.
    const int rot_clearance = active_autodrive_controller->rotation_clearance(
                                  here, next_step->steering_dir );
    if( std::abs( rot_clearance ) < std::abs( turn_delta ) ) {
        turn_delta = rot_clearance;
    }
    const orientation effective_dir = to_orientation( turn_dir ) + turn_delta;

    // check for collisions before we steer, since steering may end our turn
    // which would cause the vehicle to move and maybe crash
    int hazard_steps = 0;
    switch( active_autodrive_controller->check_collision_zone( here,
                effective_dir, hazard_steps ) ) {
        case collision_check_result::no_visibility:
            driver.add_msg_if_player( m_warning, _( "You can't see anything in front of your vehicle!" ) );
            stop_with_brake();
            return autodrive_result::abort;
        case collision_check_result::close_obstacle:
            driver.add_msg_if_player( m_warning, _( "You're about to crash into something!" ) );
            stop_with_brake();
            return autodrive_result::abort;
        case collision_check_result::slow_down:
            active_autodrive_controller->reduce_speed();
            // The vehicle keeps its current velocity for the rest of this
            // turn, so merely lowering the planning speed is not enough: it
            // would still cover the hazard distance and collide. Cap the speed
            // so the vehicle stops at least one step short of the hazard.
            {
                const int safe_tps = std::max( hazard_steps - 1, 0 );
                const int safe_velocity = safe_tps * VMIPH_PER_TPS;
                if( velocity > safe_velocity ) {
                    velocity = safe_velocity;
                } else if( velocity < -safe_velocity ) {
                    velocity = -safe_velocity;
                }
                if( cruise_velocity > safe_velocity ) {
                    cruise_velocity = safe_velocity;
                } else if( cruise_velocity < -safe_velocity ) {
                    cruise_velocity = -safe_velocity;
                }
            }
            break;
        case collision_check_result::ok:
            break;
    }

    // pldrive() does not handle steering multiple times in one call correctly
    // call it multiple times, matching how a player controls the vehicle
    for( int i = 0; i < std::abs( turn_delta ); i++ ) {
        if( driver.get_moves() <= 0 ) {
            // we couldn't steer as many times as we wanted to but there's
            // nothing we can do about it now, hope we don't crash!
            break;
        }
        pldrive( here, driver, signum( turn_delta ), 0 );
    }
    // Don't do anything else below; the driver's turn may be over (moves <= 0) so
    // any extra actions would be "cheating".

    return autodrive_result::ok;
}

void vehicle::stop_autodriving( bool apply_brakes )
{
    if( !is_autodriving && !is_patrolling && !is_following ) {
        return;
    }
    if( apply_brakes ) {
        cruise_velocity = 0;
    }
    is_autodriving = false;
    is_patrolling = false;
    is_following = false;
    autopilot_on = false;
    autodrive_local_target = tripoint_abs_ms::zero;
    collision_check_points.clear();
    active_autodrive_controller.reset();
}
