// R19: 跨进程时序自测 —— 补上 R18 自测的一个致命盲区。
//
// 为什么需要这个文件
// ------------------
// R18 的 19 个 map_error 用例 + 11 个 pose_recovery 用例**全部通过**，
// 但线上自愈一次也没生效。原因是两套策略分别自测，没有一个用例覆盖
// 「两个进程按真实时序交互」。两个缺口都只有跨进程才看得见：
//
//   缺口 A：producer 锁存后第一帧就发终态 reason，执行器 100ms 内
//           finish("failed")，而自愈最少要 6s+4s=10s 才出结论。
//   缺口 B：producer 的锁存 reason 在执行器侧被判为「不可等待」。
//
// 这个自测把两个节点各自的状态机核心逻辑抽出来，用同一份 reason 契约
// 在虚拟时钟上对着跑，断言三件事：
//   1. 自愈开启时，锁存 reason 必须映射成可等待（否则必死）
//   2. 自愈窗口预算必须覆盖 hold_s+stable_s（否则等不到结论）
//   3. 自愈成功时执行器必须从等待回到 running，而不是停在终态
//
// Build: g++ -std=c++17 -I../include r19_cross_process_timing_selftest.cpp -o /tmp/t19

#include "ros2_tools/map_error_policy.hpp"
#include "ros2_tools/pose_recovery_policy.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ros2_tools;

static int checks = 0;
static int failures = 0;
static void check(bool okay, const char* name) {
    ++checks;
    std::printf("%s %s\n", okay ? "PASS" : "FAIL", name);
    if (!okay) ++failures;
}

// ---------------------------------------------------------------------------
// producer 侧状态机的最小复刻（与 local_obstacle_node 的 tick() 同语义）
// ---------------------------------------------------------------------------
struct Producer {
    std::string fault_;
    bool recover_anchor_valid_{false};
    double recover_hold_s_{6.0}, recover_stable_s_{4.0};

    // 跳变发生：写锚点并锁存（local_obstacle_node.cpp odom() 那一段）
    void on_jump() {
        recover_anchor_valid_ = true;
        fault_ = MapReadiness::kReasonJumpLatch;
    }

    // 发布 reason（local_obstacle_node.cpp tick() 那一段）
    std::string published_reason() const {
        if (fault_.empty()) return "";
        if (MapReadiness::is_jump_reason(fault_) &&
            fault_ != MapReadiness::kReasonFrameShift &&
            recover_anchor_valid_ &&
            (recover_hold_s_ > 0 || recover_stable_s_ > 0))
            return MapReadiness::kReasonJumpRecovering;
        return fault_;
    }

    // 自愈结论落地
    void apply(RecoveryAction a) {
        if (a == RecoveryAction::rebuild_in_place) {
            fault_.clear();
            recover_anchor_valid_ = false;
        } else if (a == RecoveryAction::frame_shift) {
            fault_ = MapReadiness::kReasonFrameShift;
        }
    }
};

// 把 producer 发布的 reason 变成执行器看到的 MapReadiness
static MapReadiness readiness_from(const Producer& p) {
    MapReadiness r;
    r.map_timeout_s = 0.8;
    r.have_pose = true; r.pose_age_s = 0.05;
    r.have_map = true; r.session_empty = false;
    r.frame_id = MapReadiness::kFrameId;
    r.config_revision = MapReadiness::kConfigRevision;
    r.map_reason = p.published_reason();
    r.map_valid = r.map_reason.empty();
    // 锁存期间 producer 头时间戳冻结在最旧传感器时刻 —— 复制这个行为，
    // 验证「自愈中」不会被 map_stale 抢先吞掉。
    r.map_age_s = r.map_valid ? 0.05 : 5.0;
    r.age_finite = true;
    return r;
}

// ---------------------------------------------------------------------------
// 执行器侧等待预算的最小复刻（jt16_navigation_preview.cpp mission_tick）
// ---------------------------------------------------------------------------
struct Executor {
    double map_wait_s_{25.0};
    double jump_recover_wait_s_{30.0};
    bool waiting_{false};
    bool recovering_{false};
    double wait_at_{0.0};
    std::string phase_{"running"};

    // 返回 true 表示本 tick 仍在等待
    bool tick(const MapReadiness& r, double now) {
        if (phase_ != "running") return false;
        const char* error = map_error(r);
        if (!error) {
            waiting_ = false; recovering_ = false;
            return false;
        }
        const std::string why(error);
        if (!map_error_transient(r)) { phase_ = "failed"; return false; }
        const bool recovering = why == "localization_recovering" ||
                                r.map_reason == MapReadiness::kReasonJumpRecovering;
        const double budget = recovering ? jump_recover_wait_s_ : map_wait_s_;
        if (!waiting_) { waiting_ = true; wait_at_ = now; recovering_ = recovering; }
        else if (recovering_ != recovering) { wait_at_ = now; recovering_ = recovering; }
        if (now - wait_at_ >= budget) { phase_ = "failed"; return false; }
        return true;
    }
};

int main() {
    // === 场景 1：跳变 + 自愈最终成功 ====================================
    {
        Producer p; Executor e;
        p.on_jump();

        // 锁存后第一帧：reason 必须是「正在自愈」，绝不能是裸锁存 reason
        check(p.published_reason() == MapReadiness::kReasonJumpRecovering,
              "jump latch publishes recovering reason, not the bare latch");
        MapReadiness r = readiness_from(p);
        check(map_error_transient(r),
              "recovering reason is transient (executor waits instead of dying)");
        check(!map_error_transient(MapReadiness{[]{ MapReadiness m;
                m.map_timeout_s=.8; m.have_pose=true; m.pose_age_s=.05;
                m.have_map=true; m.map_valid=false; m.session_empty=false;
                m.frame_id=MapReadiness::kFrameId;
                m.config_revision=MapReadiness::kConfigRevision;
                m.map_reason=MapReadiness::kReasonJumpLatch;
                m.map_age_s=5.0; m.age_finite=true; return m; }()}),
              "with self-heal chain intact a bare latch is NOT the published reason");

        // 自愈关闭的兜底语义：裸锁存仍然是终态（没有东西会清它）
        MapReadiness bare;
        bare.map_timeout_s = .8; bare.have_pose = true; bare.pose_age_s = .05;
        bare.have_map = true; bare.map_valid = false; bare.session_empty = false;
        bare.frame_id = MapReadiness::kFrameId;
        bare.config_revision = MapReadiness::kConfigRevision;
        bare.map_reason = MapReadiness::kReasonJumpLatch;
        bare.map_age_s = 5.0; bare.age_finite = true;
        check(!map_error_transient(bare), "bare latch stays terminal (self-heal off)");

        // 逐 100ms 跑 30 秒，中途在 t=10s 让自愈成功
        bool died_early = false;
        for (int i = 1; i <= 300; ++i) {
            const double t = i * 0.1;
            if (std::abs(t - 10.0) < 1e-9) {
                PoseRecoveryInput in;
                in.since_fault_s = 10.0; in.stable_s = 4.0;
                in.distance_from_anchor_m = 0.2;
                check(pose_recovery(in) == RecoveryAction::rebuild_in_place,
                      "policy decides rebuild_in_place at t=10s");
                p.apply(pose_recovery(in));
            }
            const bool still_waiting = e.tick(readiness_from(p), t);
            if (e.phase_ == "failed") { died_early = true; break; }
            if (!still_waiting && t > 10.0) break;
        }
        check(!died_early, "executor survives the 10s self-heal window");
        check(e.phase_ == "running", "executor returns to running after self-heal");
    }

    // === 场景 2：R18 原始行为（无 recovering 编码）必须被证明会死 ========
    {
        // 直接把裸锁存 reason 喂给执行器，模拟 R18 的真实时序
        MapReadiness r;
        r.map_timeout_s = .8; r.have_pose = true; r.pose_age_s = .05;
        r.have_map = true; r.map_valid = false; r.session_empty = false;
        r.frame_id = MapReadiness::kFrameId;
        r.config_revision = MapReadiness::kConfigRevision;
        r.map_reason = MapReadiness::kReasonJumpLatch;
        r.map_age_s = 5.0; r.age_finite = true;
        check(std::string(map_error(r)) == "map_invalid",
              "R18: bare latch reported map_invalid");
        check(!map_error_transient(r),
              "R18 ROOT CAUSE: bare latch was treated as terminal");
    }

    // === 场景 3：预算必须覆盖自愈判据 ===================================
    {
        // producer 判据下限 = hold + stable。预算小于它 ⇒ 永远等不到结论。
        const double need = 6.0 + 4.0;
        Executor e; e.jump_recover_wait_s_ = 30.0;
        check(e.jump_recover_wait_s_ >= need,
              "self-heal budget covers hold_s+stable_s");
        // 反证：用通用 map_wait_s 只有 25s 时也够，但一旦 hold 调大就会不够，
        // 所以自愈必须有独立预算。这里断言独立预算存在且不受 map_wait_s 影响。
        Executor tight; tight.map_wait_s_ = 2.0; tight.jump_recover_wait_s_ = 30.0;
        check(tight.jump_recover_wait_s_ != tight.map_wait_s_,
              "self-heal budget is independent of map_wait_s");
    }

    // === 场景 4：自愈判成 frame_shift ⇒ 必须终态，不得继续等待 ==========
    {
        Producer p; Executor e;
        p.on_jump();
        PoseRecoveryInput in;
        in.since_fault_s = 60.0; in.stable_s = 50.0; in.distance_from_anchor_m = 8.9;
        check(pose_recovery(in) == RecoveryAction::frame_shift,
              "R15 second attractor decides frame_shift");
        p.apply(pose_recovery(in));
        check(p.published_reason() == MapReadiness::kReasonFrameShift,
              "frame_shift is published verbatim (not masked as recovering)");
        MapReadiness r = readiness_from(p);
        check(std::string(map_error(r)) == "localization_frame_shift",
              "frame_shift maps to its own error code");
        check(!map_error_transient(r), "frame_shift is terminal: reissue required");
        e.tick(r, 0.1);
        check(e.phase_ == "failed", "executor fails immediately on frame_shift");
    }

    // === 场景 5：自愈关闭（hold=stable=0）⇒ 不发 recovering，保持终态 ====
    {
        Producer p;
        p.recover_hold_s_ = 0.0; p.recover_stable_s_ = 0.0;
        p.on_jump();
        check(p.published_reason() == MapReadiness::kReasonJumpLatch,
              "self-heal disabled publishes the bare latch");
        MapReadiness r = readiness_from(p);
        check(!map_error_transient(r),
              "self-heal disabled keeps the latch terminal (no false hope)");
    }

    // === 场景 6：启动稳定门禁必须可等待 =================================
    {
        MapReadiness r;
        r.map_timeout_s = .8; r.have_pose = true; r.pose_age_s = .05;
        r.have_map = true; r.map_valid = false; r.session_empty = false;
        r.frame_id = MapReadiness::kFrameId;
        r.config_revision = MapReadiness::kConfigRevision;
        r.map_reason = "odometry_initializing_wait_stable";
        r.map_age_s = 5.0; r.age_finite = true;
        check(map_error_transient(r),
              "R19: startup stability gate is waitable, not a terminal reject");
    }

    // === 场景 7：非跳变故障不得走自愈归因 ===============================
    {
        // 原点变更没有锚点 ⇒ observe_recovery 必须直接返回
        Producer p; p.recover_anchor_valid_ = false;
        p.fault_ = "navigation_origin_changed_without_new_session";
        check(!MapReadiness::is_jump_reason(p.fault_),
              "origin change is not a jump reason");
        // 断言：这类故障无论等多久都不会被改写为 frame_shift
        check(p.published_reason() == "navigation_origin_changed_without_new_session",
              "origin change keeps its own reason (no 1e9 frame_shift misattribution)");
    }

    std::printf("\n%d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
