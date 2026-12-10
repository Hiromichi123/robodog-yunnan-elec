// v2.4-R12: map/pose readiness policy for the navigation executor.
//
// Rationale
// --------
// The executor distinguishes "the world is momentarily unknown" from "the world
// is wrong". The first must park and wait (a SLAM restart or a lidar dropout
// clears -safety/map for a few hundred ms); the second must reject the mission
// immediately, because waiting cannot fix a bad config revision or a foreign
// frame_id.
//
// The pre-R12 predicate was
//     why=="map_invalid" && map_ && (reason has "stale" | "no_bounded_pose...")
// The `map_ &&` guard made the whole conjunction false when no map had arrived
// yet, so a mission submitted during the SLAM restart window was rejected as a
// permanent terminal state instead of waiting for map_wait_s. That is the R11
// `phase: rejected` with a `map...` prompt.
//
// This header is dependency-free so the policy can be unit tested with plain
// g++ (see test/map_error_policy_selftest.cpp).
#ifndef ROS2_TOOLS_MAP_ERROR_POLICY_HPP
#define ROS2_TOOLS_MAP_ERROR_POLICY_HPP

#include <cmath>
#include <string>

namespace ros2_tools {

// Snapshot of everything map_error() looks at. Keeping it a plain struct makes
// the predicate testable without ROS, clocks or a live map.
struct MapReadiness {
    bool have_pose{false};
    double pose_age_s{0.};       // now - last pose stamp, seconds
    double map_timeout_s{0.8};   // freshness threshold for pose and map

    bool have_map{false};        // map_ != nullptr
    bool map_valid{false};       // map_->valid
    bool session_empty{true};    // map_->session_id.empty()
    std::string frame_id;        // map_->header.frame_id
    std::string config_revision; // map_->config_revision
    std::string map_reason;      // map_->reason
    double map_age_s{0.};        // now - map header stamp, seconds
    bool age_finite{true};       // std::isfinite(map_age_s)

    static constexpr const char* kFrameId{"startup_navigation"};
    static constexpr const char* kConfigRevision{"jt16-preview-v2"};

    // R19: reason 字符串是跨节点唯一契约（local_obstacle_node → 执行器）。
    // 集中定义，避免两边各写一遍字面量后悄悄漂移。
    static constexpr const char* kReasonJumpLatch{
        "odometry_reset_or_jump_restart_navigation_required"};
    static constexpr const char* kReasonFrameShift{
        "odometry_frame_shift_reissue_mission"};
    // R19: 跳变锁存期间 producer 正在自愈。对执行器是「可等待」而非终态。
    static constexpr const char* kReasonJumpRecovering{
        "odometry_jump_recovering_wait"};

    // R19: 判断 reason 是否属于「跳变类」。只有这一类才有自愈锚点，
    // 原点变更 / 时钟倒退等其他故障绝不能走自愈归因路径。
    static inline bool is_jump_reason(const std::string& why) {
        return why == kReasonJumpLatch || why == kReasonFrameShift ||
               why == kReasonJumpRecovering;
    }
};

// Returns the same codes the executor publishes: nullptr / "pose_stale" /
// "map_invalid" / "map_stale".
inline const char* map_error(const MapReadiness& r) {
    // R18: pose-jump 之后稳定地漂到别处 = 坐标系真的位移了。这不是「等一等
    // 就好」的瞬时错误，也不是配置错误，而是一个必须由上层重新下发任务的
    // 终态。单独给一个错误码，现场一眼就能看出该做什么，而不是只看到
    // 含糊的 map_invalid。
    if (!r.map_reason.empty() &&
        r.map_reason.find("frame_shift_reissue") != std::string::npos)
        return "localization_frame_shift";
    // R19: producer 正在自愈跳变。必须在 pose_stale / map_stale 之前返回，
    // 因为锁存期间 local_obstacle_node 的头时间戳会冻结（取最旧传感器时刻），
    // 否则这里会被 map_stale 抢先，自愈信号根本传不出去。
    if (r.map_reason == MapReadiness::kReasonJumpRecovering)
        return "localization_recovering";
    if (!r.have_pose || r.pose_age_s > r.map_timeout_s) return "pose_stale";
    if (!r.have_map || !r.map_valid || r.session_empty ||
        r.frame_id != MapReadiness::kFrameId ||
        r.config_revision != MapReadiness::kConfigRevision) return "map_invalid";
    if (!r.age_finite || r.map_age_s < -0.05 || r.map_age_s > r.map_timeout_s) return "map_stale";
    return nullptr;
}

// True when the current error is expected to clear by itself within
// map_wait_s. Always false for "no error"; always false for structural errors
// such as a wrong frame_id, a foreign config revision or an empty session id,
// because those need an operator, not patience.
inline bool map_error_transient(const MapReadiness& r) {
    const char* error = map_error(r);
    if (!error) return false;
    const std::string why(error);
    // R19: producer 正在自愈跳变，等待是**正确**行为。必须在 map_invalid
    // 分支之前拦下，否则会被当成结构错误立刻终态（这正是 R19 的核心缺陷）。
    if (r.map_reason == MapReadiness::kReasonJumpRecovering) return true;
    if (why == "localization_recovering") return true;
    if (why == "map_stale" || why == "pose_stale") return true;
    // R18: 坐标系真的位移了，等待无意义 —— 必须重新下发任务。
    if (why == "localization_frame_shift") return false;
    if (why != "map_invalid") return false;

    // R19: 自愈已关闭时，跳变锁存仍是终态（没有别的东西会清除它）。
    // 自愈开启时 producer 会立刻把 reason 改写成 kReasonJumpRecovering，
    // 走上面的可等待分支，所以这里保留终态语义是安全的兜底。
    if (r.map_reason == MapReadiness::kReasonJumpLatch) return false;
    // Startup / restart races. Both of these mean "the producer has not
    // published a usable map yet", never "the map is configured wrong":
    //   * no map at all           -> SLAM is (re)starting
    //   * invalid with no reason  -> map arrived but is not populated yet
    // The R11 rejection was this branch: `map_ &&` short-circuited to false.
    if (!r.have_map) return true;
    if (!r.map_valid && r.map_reason.empty()) return true;

    // R19: 启动稳定门禁（odometry_initializing_wait_stable）是**等待**语义，
    // 不是「必须重启导航」。这个 reason 由 producer 在 SLAM 刚起来、位姿
    // 尚未连续稳定 startup_stable_s 时发出，几秒内必然自愈。之前它落到
    // 下面的 final return 被判成终态，与设计文档「启动竞态应等待」相反。
    if (r.map_reason.find("initializing_wait_stable") != std::string::npos)
        return true;

    // A previously good map that went stale keeps the old reason string.
    return r.map_reason.find("stale") != std::string::npos ||
           r.map_reason.find("no_bounded_pose_interpolation") != std::string::npos;
}

}  // namespace ros2_tools
#endif
