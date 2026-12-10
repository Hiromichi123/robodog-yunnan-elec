// v2.4-R12 regression test for the R11 `phase: rejected` bug.
//
// R11 failed a goto_pose mission with a prompt starting with "map". A mission
// submitted while SLAM was restarting has no map yet, so map_error() returns
// "map_invalid". The old predicate short-circuited on `map_ &&` and reported
// "not transient", turning a two-second wait into a permanent rejection.
#include "ros2_tools/map_error_policy.hpp"
#include <cstdio>
#include <cstdlib>
using namespace ros2_tools;

static int checks = 0;
static void check(bool okay, const char* name) {
    ++checks;
    std::printf("%s %s\n", okay ? "PASS" : "FAIL", name);
    if (!okay) std::exit(1);
}

// A healthy, fresh, correctly configured map.
static MapReadiness healthy() {
    MapReadiness r;
    r.map_timeout_s = 0.8;
    r.have_pose = true; r.pose_age_s = 0.05;
    r.have_map = true; r.map_valid = true; r.session_empty = false;
    r.frame_id = MapReadiness::kFrameId;
    r.config_revision = MapReadiness::kConfigRevision;
    r.map_reason = "";
    r.map_age_s = 0.05; r.age_finite = true;
    return r;
}

int main() {
    // --- healthy map -------------------------------------------------------
    check(map_error(healthy()) == nullptr, "fresh configured map reports no error");
    check(!map_error_transient(healthy()), "no error is not transient");

    // --- THE R11 REGRESSION: no map yet, during SLAM restart --------------
    {
        MapReadiness r = healthy();
        r.have_map = false;          // /local_safety/map has not arrived yet
        r.map_valid = false;
        r.session_empty = true;
        r.frame_id.clear();
        r.config_revision.clear();
        check(map_error(r) == std::string("map_invalid"), "absent map reports map_invalid");
        check(map_error_transient(r), "R11: absent map is transient and must wait, not reject");
    }

    // --- map arrived but not populated yet --------------------------------
    {
        MapReadiness r = healthy();
        r.map_valid = false; r.map_reason = "";
        check(map_error(r) == std::string("map_invalid"), "unpopulated map reports map_invalid");
        check(map_error_transient(r), "unpopulated map with no reason is transient");
    }

    // --- a good map that went stale keeps its old reason ------------------
    {
        MapReadiness r = healthy();
        r.map_valid = false; r.map_reason = "lidar_stale";
        check(map_error_transient(r), "invalid map whose reason says stale is transient");
    }
    {
        MapReadiness r = healthy();
        r.map_valid = false; r.map_reason = "no_bounded_pose_interpolation";
        check(map_error_transient(r), "interpolation gap is transient");
    }

    // --- structural errors must still reject immediately ------------------
    {
        MapReadiness r = healthy();
        r.frame_id = "map";   // a different world frame
        check(map_error(r) == std::string("map_invalid"), "foreign frame_id reports map_invalid");
        check(!map_error_transient(r), "foreign frame_id rejects immediately");
    }
    {
        MapReadiness r = healthy();
        r.config_revision = "jt16-preview-v1";
        check(!map_error_transient(r), "foreign config revision rejects immediately");
    }
    {
        MapReadiness r = healthy();
        r.session_empty = true;   // session mismatch would silently shift coordinates
        check(!map_error_transient(r), "empty session id rejects immediately");
    }
    {
        MapReadiness r = healthy();
        r.map_valid = false; r.map_reason = "planner_exception";
        check(!map_error_transient(r), "unknown invalid reason rejects immediately");
    }
    // --- R18: a jumped-away pose frame must ask for a fresh mission --------
    {
        MapReadiness r = healthy();
        r.map_valid = false;
        r.map_reason = "odometry_frame_shift_reissue_mission";
        check(map_error(r) == std::string("localization_frame_shift"),
              "frame shift reports its own code");
        check(!map_error_transient(r), "frame shift never waits");
    }
    // --- R19: self-heal in progress must be waitable ----------------------
    {
        MapReadiness r = healthy();
        r.map_valid = false;
        r.map_reason = "odometry_jump_recovering_wait";
        check(map_error(r) == std::string("localization_recovering"),
              "recovering jump reports its own code");
        check(map_error_transient(r), "recovering jump is transient: wait, do not fail");
    }
    {
        // The latch reason is still published when self-heal is disabled, and
        // must stay terminal then -- nothing else would ever clear it.
        MapReadiness r = healthy();
        r.map_valid = false;
        r.map_reason = "odometry_reset_or_jump_restart_navigation_required";
        check(map_error(r) == std::string("map_invalid"), "disabled-heal latch is map_invalid");
        check(!map_error_transient(r), "disabled-heal latch stays terminal");
    }
    // --- R19: startup stability gate is a wait, not a reject --------------
    {
        MapReadiness r = healthy();
        r.map_valid = false;
        r.map_reason = "odometry_initializing_wait_stable";
        check(map_error_transient(r),
              "startup stability gate is waitable (was wrongly terminal before R19)");
    }
    {
        // The plain jump latch (before self-heal decides) stays structural.
        MapReadiness r = healthy();
        r.map_valid = false;
        r.map_reason = "odometry_reset_or_jump_restart_navigation_required";
        check(map_error(r) == std::string("map_invalid"), "plain jump latch is map_invalid");
        check(!map_error_transient(r), "plain jump latch rejects immediately");
    }

    // --- freshness codes --------------------------------------------------
    {
        MapReadiness r = healthy();
        r.map_age_s = 1.5;
        check(map_error(r) == std::string("map_stale"), "old map reports map_stale");
        check(map_error_transient(r), "map_stale waits for a fresh map");
    }
    {
        MapReadiness r = healthy();
        r.map_age_s = -0.5;   // clock jumped backwards
        check(map_error(r) == std::string("map_stale"), "future-dated map reports map_stale");
    }
    {
        MapReadiness r = healthy();
        r.age_finite = false;
        check(map_error(r) == std::string("map_stale"), "non-finite map age reports map_stale");
    }
    {
        MapReadiness r = healthy();
        r.pose_age_s = 1.2;
        check(map_error(r) == std::string("pose_stale"), "old pose reports pose_stale");
        check(map_error_transient(r), "pose_stale waits for pose");
    }
    {
        MapReadiness r = healthy();
        r.have_pose = false;
        check(map_error(r) == std::string("pose_stale"), "missing pose reports pose_stale");
        check(map_error_transient(r), "missing pose is transient");
    }
    // pose is checked before map: absence of both is a pose problem
    {
        MapReadiness r = healthy();
        r.have_pose = false; r.have_map = false;
        check(map_error(r) == std::string("pose_stale"), "missing pose wins over missing map");
    }

    std::printf("%d checks passed\n", checks);
    return 0;
}
