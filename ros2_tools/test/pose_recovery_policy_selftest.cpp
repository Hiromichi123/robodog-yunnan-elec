// Self-test for ros2_tools/pose_recovery_policy.hpp.
// Build: g++ -std=c++17 -I../include pose_recovery_policy_selftest.cpp -o /tmp/t
#include "ros2_tools/pose_recovery_policy.hpp"

#include <cstdio>
#include <limits>

using ros2_tools::RecoveryAction;
using ros2_tools::PoseRecoveryInput;

static int failures = 0;

static void check(const char* name, RecoveryAction got, RecoveryAction want) {
    if (got != want) {
        const char* G = got == RecoveryAction::hold ? "hold"
                      : got == RecoveryAction::rebuild_in_place ? "rebuild_in_place"
                      : "frame_shift";
        const char* W = want == RecoveryAction::hold ? "hold"
                      : want == RecoveryAction::rebuild_in_place ? "rebuild_in_place"
                      : "frame_shift";
        std::printf("FAIL %s: got %s want %s\n", name, G, W);
        ++failures;
    } else {
        std::printf("ok   %s\n", name);
    }
}

int main() {
    PoseRecoveryInput in;

    // Defaults: hold_s=6, stable_need_s=4, return_radius_m=1.0
    // 1. Immediately after the latch nothing is decided yet.
    in = {};
    in.since_fault_s = 0.5; in.stable_s = 0.5; in.distance_from_anchor_m = 0.1;
    check("just latched", pose_recovery(in), RecoveryAction::hold);

    // 2. Settled long enough but not stable for long enough yet.
    in = {}; in.since_fault_s = 10.0; in.stable_s = 1.0; in.distance_from_anchor_m = 0.1;
    check("not stable yet", pose_recovery(in), RecoveryAction::hold);

    // 3. Held threshold not reached, even if perfectly stable.
    in = {}; in.since_fault_s = 5.9; in.stable_s = 99.0; in.distance_from_anchor_m = 0.1;
    check("hold_s gate", pose_recovery(in), RecoveryAction::hold);

    // 4. Stable + near the anchor -> safe in-place rebuild (transient jump).
    in = {}; in.since_fault_s = 6.0; in.stable_s = 4.0; in.distance_from_anchor_m = 0.2;
    check("transient -> rebuild", pose_recovery(in), RecoveryAction::rebuild_in_place);

    // 5. Exactly on the return radius is still "same place".
    in = {}; in.since_fault_s = 8.0; in.stable_s = 5.0; in.distance_from_anchor_m = 1.0;
    check("radius boundary", pose_recovery(in), RecoveryAction::rebuild_in_place);

    // 6. Stable but ~9 m away = the R15 second attractor. Never resume.
    in = {}; in.since_fault_s = 60.0; in.stable_s = 50.0; in.distance_from_anchor_m = 8.9;
    check("R15 attractor -> frame_shift", pose_recovery(in), RecoveryAction::frame_shift);

    // 7. Just past the radius -> frame_shift, not rebuild.
    in = {}; in.since_fault_s = 10.0; in.stable_s = 10.0; in.distance_from_anchor_m = 1.01;
    check("just past radius", pose_recovery(in), RecoveryAction::frame_shift);

    // 8. NaN distance must never un-latch (SLAM garbage).
    in = {}; in.since_fault_s = 10.0; in.stable_s = 10.0;
    in.distance_from_anchor_m = std::numeric_limits<double>::quiet_NaN();
    check("nan distance -> hold", pose_recovery(in), RecoveryAction::hold);

    // 9. Infinite stable time with inf since_fault -> hold.
    in = {}; in.since_fault_s = std::numeric_limits<double>::infinity();
    in.stable_s = 10.0; in.distance_from_anchor_m = 0.1;
    check("inf since_fault -> hold", pose_recovery(in), RecoveryAction::hold);

    // 10. Custom tighter tuning is respected.
    in = {}; in.hold_s = 2.0; in.stable_need_s = 1.0; in.return_radius_m = 0.5;
    in.since_fault_s = 2.5; in.stable_s = 1.2; in.distance_from_anchor_m = 0.4;
    check("custom tuning rebuild", pose_recovery(in), RecoveryAction::rebuild_in_place);
    in.distance_from_anchor_m = 0.6;
    check("custom tuning shift", pose_recovery(in), RecoveryAction::frame_shift);

    if (failures) { std::printf("\n%d FAILURE(S)\n", failures); return 1; }
    std::printf("\nall pose recovery policy cases passed\n");
    return 0;
}
