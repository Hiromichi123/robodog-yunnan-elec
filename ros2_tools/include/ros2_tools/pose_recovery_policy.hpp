// R18: pose-jump fault self-healing policy.
//
// Problem this solves
// -------------------
// local_obstacle_node latches fault_ on a pose-jump (lateral) guard hit and
// only reset_map() can clear it, which in turn only happens on a new session
// (i.e. a process restart). A single SLAM hiccup therefore parks the robot
// until a human restarts the navigation group.
//
// Blind self-healing is NOT safe here: Point-LIO in this venue has two pose
// attractors (R15), so after a jump the pose stream can look perfectly stable
// at a point ~9 m away. Clearing the fault there would resume an absolute
// goal in a frame that no longer matches, and the robot would drive somewhere
// wrong. So recovery has exactly two outcomes:
//
//   rebuild_in_place : the pose came back near where it was before the jump
//                      -> the jump was transient, rebuild the grid and resume
//                         the same mission in the same frame (safe).
//   frame_shift      : the pose settled far from the anchor
//                      -> the coordinate frame really moved. Do NOT resume;
//                         report a distinct reason so the operator / upper
//                         layer re-issues the mission in the new frame.
//
// This header is dependency-free so the decision can be unit tested with
// plain g++ (see test/pose_recovery_policy_selftest.cpp).
#ifndef ROS2_TOOLS_POSE_RECOVERY_POLICY_HPP
#define ROS2_TOOLS_POSE_RECOVERY_POLICY_HPP

#include <cmath>

namespace ros2_tools {

struct PoseRecoveryInput {
    double since_fault_s{0.};          // steady seconds elapsed since the latch
    double stable_s{0.};               // continuous jump-free observation
    double distance_from_anchor_m{0.}; // current pose vs pose at latch time

    double hold_s{6.0};          // minimum settle time before any decision
    double stable_need_s{4.0};   // continuous stability required
    double return_radius_m{1.0}; // "same place" tolerance for in-place rebuild
};

enum class RecoveryAction {
    hold,              // keep the fault, keep watching
    rebuild_in_place,  // clear the fault, rebuild grid, resume this mission
    frame_shift,       // frame moved: keep faulted, ask for a fresh mission
};

inline RecoveryAction pose_recovery(const PoseRecoveryInput& in) {
    // A non-finite input means we cannot reason about the pose at all; never
    // un-latch on garbage.
    if (!std::isfinite(in.since_fault_s) || !std::isfinite(in.stable_s) ||
        !std::isfinite(in.distance_from_anchor_m))
        return RecoveryAction::hold;
    if (in.since_fault_s < in.hold_s) return RecoveryAction::hold;
    if (in.stable_s < in.stable_need_s) return RecoveryAction::hold;
    if (in.distance_from_anchor_m <= in.return_radius_m)
        return RecoveryAction::rebuild_in_place;
    return RecoveryAction::frame_shift;
}

}  // namespace ros2_tools

#endif
