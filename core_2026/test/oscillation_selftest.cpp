// 振荡判定回归（v2.4-R13）。
//
// 背景：R12 引入的 no_net_progress 判据原本是「跟上一个 net_window_s 窗口的
// 起点比」，这个相对判据会被周期接近窗口长度的振荡骗过——0.5rad/s 绕圈时
// 周期 12.57s，每两个 6s 窗口里就有一个真的更近了，于是只有一半窗口记
// stall，十轮预算要 121s，永远追不上 episode_timeout_s=75s（实测 t=75.1s
// 报 recovery_episode_timeout）。
//
// R13 改为「跟本 episode 的历史最优 best_gap_ 比」后，任何不刷新最优距离的
// 窗口都记一次 stall，十轮预算稳定在约 60s 触发。本测试锁死这个行为，同时
// 用「真绕障」和「直线推进」两条正向用例防误杀回归。
//
// 只依赖纯头文件，不需要 ROS、不需要硬件：
//   ~/ros2_ws/build/core_2026/oscillation_selftest
#include "layer2_control/local_recovery.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
using namespace local_nav;

static int checks = 0;
static void check(bool okay, const char* name) {
    ++checks;
    std::printf("%s %s\n", okay ? "PASS" : "FAIL", name);
    if (!okay) std::exit(1);
}

// 全 unknown 的格子：与车上「新鲜未观测」等价，足以驱动 recovery 的振荡计数，
// 又不会让 search_local_route 误判成可通行路径（我们只关心计数器，不关心走位）。
static Grid unknown_grid() {
    const int n = 400; const double res = 0.05;
    Grid g; g.valid = true; g.resolution = res; g.width = n; g.height = n;
    g.origin_x = -n * res / 2.; g.origin_y = -n * res / 2.;
    g.cells.assign(std::size_t(n) * n, -1);
    return g;
}

struct Outcome { bool failed{false}; std::string state; double t{0}; };

template <typename Fn>
static Outcome drive(Fn pose_at, double limit_s, double dt = 0.1) {
    Grid g = unknown_grid();
    const Pose goal{4., 0., 0.};
    const Config cfg;
    LocalRecovery recovery{RecoveryConfig{}};
    const Command normal{true, 0.15, 0., "corridor"};
    Outcome out;
    for (int i = 0; i < int(limit_s / dt); ++i) {
        const double now = i * dt;
        const auto decision = recovery.update(g, g, pose_at(now), goal, cfg, normal, now);
        if (decision.failed) {
            out.failed = true; out.state = decision.state; out.t = now;
            std::printf("  failed t=%.1fs %s | %s\n", now, decision.state.c_str(),
                        decision.detail.c_str());
            return out;
        }
    }
    return out;
}

int main() {
    // 1) 原地往复：有位移但净进展为零。旧判据下 75s 超时，新判据应约 60s 报
    //    stall_rounds_exhausted。
    {
        auto out = drive([](double t) { return Pose{0.08 * std::sin(2 * M_PI * 0.25 * t), 0., 0.}; }, 80.);
        check(out.failed && out.state == "recovery_stall_rounds_exhausted",
              "in-place wiggle reports stall_rounds_exhausted");
        check(out.t < 70., "in-place wiggle fails before the 75s episode timeout");
    }

    // 2) 匀速绕圈：周期 12.57s≈2×net_window_s，正是把旧判据打穿的那种几何巧合。
    {
        auto out = drive([](double t) {
            const double a = 0.5 * t;
            return Pose{0.3 * std::cos(a), 0.3 * std::sin(a), a};
        }, 80.);
        check(out.failed && out.state == "recovery_stall_rounds_exhausted",
              "circling reports stall_rounds_exhausted");
        check(out.t < 70., "circling fails before the 75s episode timeout");
    }

    // 3) 真绕障：先远离目标绕出 0.8m，再回到 y=0 并继续接近。合法 detour 的
    //    净距离在一段时间内是变差的，但在回到走廊后会刷新 best_gap_，所以
    //    绝不能被判失败。这是防误杀回归用例。
    {
        auto out = drive([](double t) {
            if (t < 8.0)  return Pose{0., -0.10 * t, -M_PI / 2};
            if (t < 20.0) return Pose{(t - 8.0) * 0.25, -0.8, 0.};
            const double back = std::min(0.8, (t - 20.0) * 0.10);
            return Pose{3.0 + (t - 20.0) * 0.10, -0.8 + back, 0.};
        }, 40.);
        check(!out.failed, "legitimate detour is never failed by the oscillation guard");
    }

    // 4) 直线推进：一直在刷新 best_gap_，一次 stall 都不该记。
    {
        auto out = drive([](double t) { return Pose{std::min(3.9, 0.15 * t), 0., 0.}; }, 40.);
        check(!out.failed, "straight approach is never failed by the oscillation guard");
    }

    // 5) 参数可达性：stall_limit 现在属于配置而不是字面量，改小必须真的提前失败，
    //    改大必须延后——这保证现场 tune 是有意义的，而不是写死 10。
    {
        Grid g = unknown_grid();
        const Pose goal{4., 0., 0.};
        const Config cfg;
        RecoveryConfig tighter;
        tighter.stall_limit = 4;
        LocalRecovery recovery{tighter};
        const Command normal{true, 0.15, 0., "corridor"};
        Outcome out;
        for (int i = 0; i < 800; ++i) {
            const double now = i * 0.1;
            const auto d = recovery.update(g, g, Pose{0.08 * std::sin(2 * M_PI * 0.25 * now), 0., 0.},
                                           goal, cfg, normal, now);
            if (d.failed) { out.failed = true; out.state = d.state; out.t = now; break; }
        }
        check(out.failed && out.state == "recovery_stall_rounds_exhausted",
              "reduced stall_limit still fails with stall_rounds_exhausted");
        check(out.t < 35., "reduced stall_limit of 4 fires around 24s, not the 60s default");
    }

    std::printf("oscillation_selftest: %d checks passed\n", checks);
    return 0;
}
