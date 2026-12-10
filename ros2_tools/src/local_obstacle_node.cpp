#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <iterator>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>
#include <nav_msgs/msg/odometry.hpp>
#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/point_cloud2.hpp>
#include <std_msgs/msg/string.hpp>
#include <tf2/LinearMath/Transform.h>
#include <tf2_geometry_msgs/tf2_geometry_msgs.hpp>
#include <tf2_ros/buffer.h>
#include <tf2_ros/transform_listener.h>

#include "ros2_tools/local_safety_evidence.hpp"
#include "ros2_tools/local_safety_filter.hpp"
#include "ros2_tools/bounded_pose_buffer.hpp"
#include "ros2_tools/msg/local_safety_map.hpp"
#include "ros2_tools/navigation_frame.hpp"
#include "ros2_tools/pose_recovery_policy.hpp"
// R19: reason 字符串是与执行器之间的契约，只在 map_error_policy.hpp 里定义
// 一处；producer 必须用同一份常量，否则两边字面量会悄悄漂移。
#include "ros2_tools/map_error_policy.hpp"

namespace {
using Steady = std::chrono::steady_clock;
double steady_s() { return std::chrono::duration<double>(Steady::now().time_since_epoch()).count(); }
double stamp_s(const builtin_interfaces::msg::Time& s) {
    return static_cast<double>(s.sec)+1e-9*s.nanosec;
}
bool finite(const tf2::Vector3& p) {
    return std::isfinite(p.x()) && std::isfinite(p.y()) && std::isfinite(p.z());
}
bool transform(const geometry_msgs::msg::Pose& p, tf2::Transform& out) {
    tf2::Vector3 v(p.position.x,p.position.y,p.position.z);
    tf2::Quaternion q(p.orientation.x,p.orientation.y,p.orientation.z,p.orientation.w);
    if (!finite(v) || std::abs(v.x())>100000 || std::abs(v.y())>100000 || std::abs(v.z())>100000 ||
        !std::isfinite(q.length2()) || q.length2()<1e-12) return false;
    q.normalize(); out=tf2::Transform(q,v); return true;
}
using Pose = local_safety::TimedPose;
}

class LocalObstacleNode : public rclcpp::Node {
public:
    LocalObstacleNode() : Node("local_obstacle_node"), tf_(get_clock()), listener_(tf_) {
        rcl_interfaces::msg::ParameterDescriptor fixed;
        fixed.read_only=true;
        cloud_frame_=declare_parameter<std::string>("cloud_frame","body",fixed);
        base_frame_=declare_parameter<std::string>("base_frame","base_link",fixed);
        config_revision_=declare_parameter<std::string>("config_revision","lidar-only-explicit-v2",fixed);
        if (config_revision_.empty() || config_revision_.size()>128)
            throw std::invalid_argument("invalid config_revision");
        // Deprecated compatibility parameter, not a readiness gate.
        declare_parameter<bool>("calibration_validated",false,fixed);
        local_safety::EvidenceGrid::Config c;
        c.resolution=declare_parameter<double>("resolution",0.10,fixed);
        c.width=declare_parameter<int>("width",120,fixed);
        c.ground_z=declare_parameter<double>("ground_z",-0.35,fixed);
        c.obstacle_min_height=declare_parameter<double>("obstacle_min_height",0.06,fixed);
        c.obstacle_max_height=declare_parameter<double>("obstacle_max_height",0.72,fixed);
        c.free_ttl=declare_parameter<double>("free_ttl_s",0.8,fixed);
        c.floor_ttl=declare_parameter<double>("floor_ttl_s",1.5,fixed);
        c.obstacle_ttl=declare_parameter<double>("obstacle_ttl_s",1.5,fixed);
        c.floor_tolerance=declare_parameter<double>("floor_tolerance",0.035,fixed);
        c.clear_frames=declare_parameter<int>("clear_frames",3,fixed);
        grid_=std::make_unique<local_safety::EvidenceGrid>(c);
        jump_distance_=declare_parameter<double>("jump_distance_02s_m",1.0,fixed);
        jump_angle_=declare_parameter<double>("jump_angle_02s_deg",90.0,fixed)*std::acos(-1.)/180.;
        // R17: 横向位移判据（取代 R16 已证伪的「位移速度」判据）。
        //
        // 为什么速度判据无效：R15 的双稳态跳变在 5 Hz 上是逐帧分摊的
        // （0.85 m / 2 s → 每帧 0.087 m → 等效 0.44 m/s），与正常行驶
        // max_vx=0.35 同量级，纯速度阈值无法区分。实测已证伪，不要再加回来。
        //
        // 为什么横向判据有效：本车是差速/履带底盘，车体坐标系下横向速度
        // 在物理上恒为 0。把位移投影到「上一帧 yaw」定义的体坐标系后：
        //   正常行驶  |lat| 由转向角速度产生，且 Δyaw 同步在变
        //   位姿跳变  |lat| 巨大而 Δyaw 几乎冻结（R15 实测 1.14 m / 1.1°）
        // 静止 60 s 实测噪声：单帧 |lat| p99=0.0165 m、max=0.0165 m（5 Hz）。
        // R15 实测分离度：正常段 49 帧 max=0.176 m（且均伴随 Δyaw），
        // 跳变段 20 帧 > 0.3 m、最大 1.143 m。阈值取 0.35 m 有 20 倍噪声裕度。
        //
        // 另配 lateral_yaw_freeze_deg：只有 Δyaw 小于该值时才判「不可解释的
        // 横移」。正常转弯（Δyaw 可达 20°+）允许相应横移，避免误杀。
        // 置 0 关闭该判据，保留旧行为便于现场回滚对照。
        max_lateral_step_=declare_parameter<double>("max_lateral_step_m",0.35,fixed);
        lateral_yaw_freeze_=declare_parameter<double>("lateral_yaw_freeze_deg",5.0,fixed)*std::acos(-1.)/180.;
        // 累积窗口：跳变在 5 Hz 上会被分摊到多帧，单帧判据会漏判，
        // 因此按时间窗口累积横移。1.0 s ≈ 5 帧 @5 Hz。
        lateral_window_=declare_parameter<double>("lateral_window_s",1.0,fixed);
        if (!std::isfinite(max_lateral_step_) || max_lateral_step_<0 || max_lateral_step_>2.0 ||
            !std::isfinite(lateral_yaw_freeze_) || lateral_yaw_freeze_<0 || lateral_yaw_freeze_>std::acos(-1.)/2. ||
            !std::isfinite(lateral_window_) || lateral_window_<=0 || lateral_window_>3.0)
            throw std::invalid_argument("invalid lateral guard tuning");
        startup_stable_s_=declare_parameter<double>("startup_stable_s",3.0,fixed);
        // R18: 位姿跳变 fault 的自愈参数。
        // 只允许「回到跳变前位置附近」才就地重建（瞬时抖动），
        // 漂到别处则判为坐标系真的换了（frame_shift），保持锁存并要求重新下发。
        // 0 表示关闭自愈，完全回到 R17 的「必须重启」行为。
        recover_hold_s_=declare_parameter<double>("recover_hold_s",6.0,fixed);
        recover_stable_s_=declare_parameter<double>("recover_stable_s",4.0,fixed);
        recover_return_radius_=declare_parameter<double>("recover_return_radius_m",1.0,fixed);
        if (!std::isfinite(recover_hold_s_) || recover_hold_s_<0 || recover_hold_s_>60 ||
            !std::isfinite(recover_stable_s_) || recover_stable_s_<0 || recover_stable_s_>60 ||
            !std::isfinite(recover_return_radius_) || recover_return_radius_<0 || recover_return_radius_>10)
            throw std::invalid_argument("invalid pose recovery tuning");
        if (!std::isfinite(jump_distance_) || jump_distance_<.2 || jump_distance_>5 ||
            !std::isfinite(jump_angle_) || jump_angle_<10.*std::acos(-1.)/180. || jump_angle_>std::acos(-1.) ||
            !std::isfinite(startup_stable_s_) || startup_stable_s_<.5 || startup_stable_s_>10)
            throw std::invalid_argument("invalid pose guard tuning");
        max_age_=declare_parameter<double>("max_observation_age_s",0.40,fixed);
        max_gap_=declare_parameter<double>("max_pose_gap_s",0.20,fixed);
        max_range_=declare_parameter<double>("max_range_m",5.0,fixed);
        max_return_range_=declare_parameter<double>("max_return_range_m",10.0,fixed);
        min_range_=declare_parameter<double>("min_range_m",0.60,fixed);
        max_clear_rays_=declare_parameter<int>("max_clear_rays_per_cloud",12000,fixed);
        // The box is a self-return exclusion, NOT a declared safe/free footprint.
        self_half_length_=declare_parameter<double>("self_half_length",0.55,fixed);
        self_half_width_=declare_parameter<double>("self_half_width",0.35,fixed);
        self_min_z_=declare_parameter<double>("self_min_z",-0.30,fixed);
        self_max_z_=declare_parameter<double>("self_max_z",0.15,fixed);
        if (!std::isfinite(max_age_) || max_age_<=0 || max_age_>1 ||
            !std::isfinite(max_gap_) || max_gap_<=0 || max_gap_>0.3 ||
            !std::isfinite(max_range_) || max_range_<0.5 || max_range_>5.0 || max_range_>c.width*c.resolution*.5-c.resolution ||
            !std::isfinite(min_range_) || min_range_<0 || min_range_>=max_range_ ||
            !std::isfinite(max_return_range_) || max_return_range_<max_range_ || max_return_range_>10.0 ||
            max_clear_rays_<100 || max_clear_rays_>50000 ||
            !std::isfinite(self_half_length_) || self_half_length_<=0 || self_half_length_>0.8 ||
            !std::isfinite(self_half_width_) || self_half_width_<=0 || self_half_width_>0.5 ||
            !std::isfinite(self_min_z_) || !std::isfinite(self_max_z_) ||
            self_min_z_>=self_max_z_ || self_min_z_< -1.0 || self_max_z_>1.0)
            throw std::invalid_argument("invalid local safety sensor limits");
        pub_=create_publisher<ros2_tools::msg::LocalSafetyMap>("/local_safety/map",rclcpp::QoS(1).reliable());
        status_pub_=create_publisher<std_msgs::msg::String>("/local_safety/status",rclcpp::QoS(1).reliable());
        origin_sub_=create_subscription<std_msgs::msg::String>("/navigation_origin",
            rclcpp::QoS(1).reliable().transient_local(),[this](std_msgs::msg::String::ConstSharedPtr m){ origin(*m); });
        odom_sub_=create_subscription<nav_msgs::msg::Odometry>(
            declare_parameter<std::string>("odom_topic","/aft_mapped_to_init",fixed),rclcpp::SensorDataQoS(),
            [this](nav_msgs::msg::Odometry::ConstSharedPtr m){ odom(*m); });
        cloud_sub_=create_subscription<sensor_msgs::msg::PointCloud2>(
            declare_parameter<std::string>("lidar_topic","/cloud_registered_body",fixed),rclcpp::SensorDataQoS(),
            [this](sensor_msgs::msg::PointCloud2::ConstSharedPtr m){
                if (pending_.size()>=3) pending_.pop_front();
                pending_.push_back({m,steady_s()});
            });
        timer_=create_wall_timer(std::chrono::milliseconds(100),[this](){tick();});
        RCLCPP_WARN(get_logger(),"局部感知 source=lidar；无人工标定门禁，仍检查观测、位姿、时间及坐标有效性");
    }
private:
    // R16: 故障一旦锁存，/local_safety/map 的 valid 就永久为 false，执行器只能
    // 靠 reason 字符串反推原因。之前这些分支静默置 fault_，现场只能看到
    // 「地图或定位持续过期」，无法区分是原点变更、位姿跳变还是时钟倒退。
    void set_fault(const char* why) {
        fault_ = why;
        grid_->clear();
        RCLCPP_ERROR(get_logger(), "局部感知进入故障态，必须重启导航: %s", why);
    }
    void reset_map() {
        grid_->clear(); poses_.clear();
        odom_ready_=false; odom_stable_since_=0;
        pending_.clear();
        sensor_=Sensor{};accepted_returns_=obstacle_height_returns_=0;
        odom_rx_=0; odom_stamp_=0; world_frame_.clear(); fault_.clear();
        // R18: 换 session / 重采原点后，旧的跳变锚点不再有意义。
        recover_anchor_valid_=false; recover_prev_valid_=false;
        recover_steady_since_=0; fault_at_=0; frame_shift_reported_=false;
    }
    void origin(const std_msgs::msg::String& m) {
        try {
            const auto j=nlohmann::json::parse(m.data);
            const auto session=j.at("session_id").get<std::string>();
            const auto frame=j.at("frame").get<std::string>();
            const std::array<double,4> value{{j.at("x").get<double>(),j.at("y").get<double>(),
                                            j.at("z").get<double>(),j.at("yaw").get<double>()}};
            if (session.empty() || session.size()>128 || frame!="startup_navigation" ||
                !std::all_of(value.begin(),value.end(),[](double v){return std::isfinite(v) && std::abs(v)<100000;}))
                throw std::invalid_argument("invalid origin");
            if (!origin_ready_ || session!=session_) {
                reset_map(); session_=session; origin_=value; origin_ready_=true;
            } else if (value!=origin_) {
                set_fault("navigation_origin_changed_without_new_session");
            }
            origin_rx_=steady_s();
        } catch (const std::exception&) {
            set_fault("invalid_navigation_origin");
        }
    }
    // R18: 跳变锁存后的降级观测器。fault_ 非空时 odom() 照常被丢弃（不喂地图），
    // 但仍然观测「跳变是否已停止」，据此决定就地重建还是判为坐标系位移。
    void observe_recovery(const tf2::Transform& pose, double stamp) {
        if (recover_hold_s_<=0 && recover_stable_s_<=0) return;  // 自愈已关闭
        // R19: 只有跳变类故障才有锚点。原点变更、时间倒退、时钟倒退这些
        // set_fault 路径不会写锚点，之前它们被硬塞 1e9 m 的距离，10 秒后
        // 被判成 frame_shift 并打印「偏离 1000000000.00 m」——错误归因。
        // 现在直接不观测：非跳变故障保持原 reason，由执行器立刻终态处理。
        if (!recover_anchor_valid_ ||
            !ros2_tools::MapReadiness::is_jump_reason(fault_)) return;
        const double t=steady_s();
        // 稳定性判据：相邻帧位移 / 转角都在跳变阈值内（按 dt 线性缩放），
        // 且与「跳变锚点」的位移不再扩大 —— 后者避免把「缓慢持续漂移」当稳定。
        bool stable=(recover_steady_since_>0);
        if (recover_prev_valid_) {
            const double dt=std::max(1e-3,stamp-recover_prev_stamp_);
            const double moved=(pose.getOrigin()-recover_prev_.getOrigin()).length();
            const double dyaw=pose.getRotation().angleShortestPath(recover_prev_.getRotation());
            stable = moved<=0.15+(jump_distance_-.15)*dt/.2 &&
                     dyaw<=0.15+(jump_angle_-.15)*dt/.2;
        }
        recover_prev_=pose; recover_prev_valid_=true; recover_prev_stamp_=stamp;
        if (!stable) { recover_steady_since_=0; return; }
        if (recover_steady_since_<=0) recover_steady_since_=t;

        ros2_tools::PoseRecoveryInput in;
        in.since_fault_s=t-fault_at_;
        in.stable_s=t-recover_steady_since_;
        in.hold_s=recover_hold_s_;
        in.stable_need_s=recover_stable_s_;
        in.return_radius_m=recover_return_radius_;
        in.distance_from_anchor_m = recover_anchor_valid_
            ? (pose.getOrigin()-recover_anchor_.getOrigin()).length() : 1e9;

        switch (ros2_tools::pose_recovery(in)) {
        case ros2_tools::RecoveryAction::hold:
            return;
        case ros2_tools::RecoveryAction::rebuild_in_place:
            // 位姿回到跳变前位置附近 ⇒ 跳变是瞬时抖动，坐标系没变。
            // 清 fault、重建网格、重置锚点。odom_ready_ 保持 true：
            // 位置从未变化，无需再走 3 s 启动稳定门禁，地图可在几百毫秒内恢复，
            // 从而能落在执行器 map_wait_s(默认2s) 窗口内。
            fault_.clear();
            grid_->clear(); poses_.clear(); pending_.clear();
            sensor_=Sensor{}; accepted_returns_=obstacle_height_returns_=0;
            odom_rx_=t; odom_stamp_=stamp;
            recover_anchor_valid_=false; recover_steady_since_=0;
            frame_shift_reported_=false;
            RCLCPP_WARN(get_logger(),
                "位姿跳变已自愈：%.1fs 后回到锚点 %.3f m 内，就地重建网格并继续任务",
                in.since_fault_s, in.distance_from_anchor_m);
            return;
        case ros2_tools::RecoveryAction::frame_shift:
            // 稳定地停在别处 = Point-LIO 换到另一个吸引子，坐标系真的变了。
            // 绝不自愈（否则会按旧坐标系把车开错地方），保持锁存并换一个
            // 明确的 reason，让上层重新下发任务。
            if (!frame_shift_reported_) {
                frame_shift_reported_=true;
                RCLCPP_ERROR(get_logger(),
                    "位姿跳变未回到锚点（偏离 %.2f m > %.2f m），判定坐标系已位移；"
                    "保持锁存，请在当前坐标系重新下发任务",
                    in.distance_from_anchor_m, recover_return_radius_);
            }
            fault_="odometry_frame_shift_reissue_mission";
            return;
        }
    }
    void odom(const nav_msgs::msg::Odometry& m) {
        if (!origin_ready_) return;

        const double s=stamp_s(m.header.stamp), t=now().seconds();
        tf2::Transform pose;
        if (m.child_frame_id!="body" || m.header.frame_id.empty() ||
            !transform(m.pose.pose,pose) || s<=0 || t-s< -0.05 || t-s>max_age_) {
            odom_rx_=0; return;
        }
        // R18: 已锁存时不再喂地图，但仍观测跳变是否停止，以便自愈或判坐标系位移。
        if (!fault_.empty()) { observe_recovery(pose,s); return; }
        if (!poses_.empty()) {
            const auto& last=poses_.back();
            const double dt=s-last.stamp;
            if (dt==0) return;  // duplicates cannot refresh the watchdog
            const tf2::Vector3 delta=pose.getOrigin()-last.value.getOrigin();
            const double moved=delta.length();
            const double dyaw=pose.getRotation().angleShortestPath(last.value.getRotation());
            // R17: 横向位移判据。差速/履带底盘在体坐标系下横向速度恒为 0，
            // 所以「yaw 冻结却横向走了一大段」在物理上不可能 = SLAM 退化跳变。
            //
            // 为什么必须是「滑窗累积」而不是「单帧」：
            //   R15 的双稳态跳变在 1 Hz 遥测上表现为单帧 0.85~1.4 m，
            //   但在车上真实的 5 Hz odom 上会被分摊成 5 帧 ×0.17~0.28 m，
            //   单帧判据（阈值 0.35）会漏判。因此按时间窗口累积横移。
            //
            // 窗口内用「各帧位移投影到该帧起点的车体系」再求和——姿态在变
            // 时这个和仍是同一段位移的横向分量，物理意义与单帧一致。
            // 参考 yaw 取窗口起点，Δyaw 取窗口首尾差（不是逐帧累加，避免
            // 原地转圈被误算成大横移）。
            bool lateral_impossible=false;
            double lat_sum=0, lat_win_dyaw=0;
            if (max_lateral_step_>0) {
                // 从最新一帧往回累积到窗口起点；poses_ 是时间升序 deque。
                const double t_from=s-lateral_window_;
                tf2::Transform prev_pose=pose;
                for (auto it=poses_.rbegin(); it!=poses_.rend(); ++it) {
                    if (it->stamp<t_from) break;
                    const tf2::Vector3 d=prev_pose.getOrigin()-it->value.getOrigin();
                    const tf2::Quaternion& pq=it->value.getRotation();
                    const double pyaw=std::atan2(2.0*(pq.w()*pq.z()+pq.x()*pq.y()),
                                                 1.0-2.0*(pq.y()*pq.y()+pq.z()*pq.z()));
                    lat_sum += -std::sin(pyaw)*d.x()+std::cos(pyaw)*d.y();
                    lat_win_dyaw += prev_pose.getRotation().angleShortestPath(it->value.getRotation());
                    prev_pose=it->value;
                }
                lateral_impossible = std::abs(lat_sum)>max_lateral_step_ &&
                                     lat_win_dyaw<lateral_yaw_freeze_;
            }
            if (dt<0 || dt>1.0 || m.header.frame_id!=world_frame_ ||
                // Preserve the existing time-scaled allowance: at dt=0.2 s,
                // permit 1 metre and 90 degrees before declaring a jump.
                moved>0.15+(jump_distance_-.15)*dt/.2 || lateral_impossible ||
                dyaw>0.15+(jump_angle_-.15)*dt/.2) {
                if (odom_ready_) {
                    if (lateral_impossible)
                        RCLCPP_ERROR(get_logger(),
                            "位姿横移判据触发: 窗口 %.1fs 累积 |lat|=%.3f m > %.3f m, 窗口 Δyaw=%.1f deg < %.1f deg（本帧 %.2f m, %.0f m/s）",
                            lateral_window_, std::abs(lat_sum), max_lateral_step_,
                            lat_win_dyaw*180./std::acos(-1.), lateral_yaw_freeze_*180./std::acos(-1.),
                            moved, moved/dt);
                    // R18: 记下跳变前的位姿作为自愈锚点，然后进入锁存。
                    recover_anchor_=last.value; recover_anchor_valid_=true;
                    recover_prev_=pose; recover_prev_valid_=true; recover_prev_stamp_=s;
                    fault_at_=steady_s(); recover_steady_since_=0; frame_shift_reported_=false;
                    set_fault("odometry_reset_or_jump_restart_navigation_required"); return;
                }
                // SLAM initialization may adjust its pose. Do not declare any
                // traversable map until three seconds of continuous stable poses.
                grid_->clear(); poses_.clear(); pending_.clear(); sensor_=Sensor{};
                odom_stable_since_=steady_s();
            }
        }
        if (odom_stable_since_<=0) odom_stable_since_=steady_s();
        if (steady_s()-odom_stable_since_>=startup_stable_s_) odom_ready_=true;
        world_frame_=m.header.frame_id; poses_.push_back({s,pose});
        while (poses_.size()>80) poses_.pop_front();
        odom_rx_=steady_s(); odom_stamp_=s;
    }
    bool pose_at(double s, tf2::Transform& out) const {
        return local_safety::interpolate_pose(poses_,s,max_gap_,out);
    }
    tf2::Transform navigation_from_world() const {
        tf2::Quaternion q; q.setRPY(0,0,-origin_[3]);
        const auto p=world_to_navigation(0,0,0,origin_[0],origin_[1],origin_[2],origin_[3]);
        return tf2::Transform(q,tf2::Vector3(p[0],p[1],p[2]));
    }
    bool cloud(const sensor_msgs::msg::PointCloud2& m,double rx) {
        const double s=stamp_s(m.header.stamp), current=now().seconds();
        const double acquired_steady=steady_s()-std::max(0.0,current-s);
        if (!origin_ready_ || !odom_ready_ || !fault_.empty()) return false;
        if (sensor_.stamp>0 && s<sensor_.stamp-0.01) {
            set_fault("sensor_time_reversed_restart_navigation_required"); return false;
        }
        if (current-s< -0.05 || current-s>max_age_ || s<=0) {
            sensor_.error="cloud_clock_domain_or_age_invalid"; return false;
        }
        if (s<=sensor_.stamp) return false;  // duplicates never refresh evidence
        if (m.header.frame_id!=cloud_frame_) { sensor_.error="unexpected_cloud_frame"; return false; }
        tf2::Transform world_body;
        if (!pose_at(s,world_body)) { sensor_.error="no_bounded_pose_interpolation"; return false; }
        tf2::Transform body_sensor,base_body;
        try {
            body_sensor.setIdentity();
            if (cloud_frame_!="body")
                tf2::fromMsg(tf_.lookupTransform("body",cloud_frame_,tf2::TimePointZero).transform,body_sensor);
            tf2::fromMsg(tf_.lookupTransform(base_frame_,"body",tf2::TimePointZero).transform,base_body);
        } catch (const tf2::TransformException&) {
            sensor_.error="missing_verified_static_tf"; return false;
        }
        if (!finite(body_sensor.getOrigin()) || !finite(base_body.getOrigin()) ||
            body_sensor.getOrigin().length()>2.0 || base_body.getOrigin().length()>2.0 ||
            !std::isfinite(body_sensor.getRotation().length2()) ||
            !std::isfinite(base_body.getRotation().length2()) ||
            std::abs(body_sensor.getRotation().length2()-1.0)>1e-3 ||
            std::abs(base_body.getRotation().length2()-1.0)>1e-3) {
            sensor_.error="invalid_static_tf"; return false;
        }
        const auto nav_body=navigation_from_world()*world_body;
        const auto base_sensor=base_body*body_sensor;
        const auto nav_base=nav_body*base_body.inverse();
        grid_->recenter(nav_base.getOrigin().x(),nav_base.getOrigin().y());
        // A malformed cloud must not be parsed through unchecked field offsets.
        int offsets[3]={-1,-1,-1};
        for (const auto& f:m.fields) for (int k=0;k<3;++k)
            if (f.name==std::array<const char*,3>{{"x","y","z"}}[k] &&
                f.datatype==sensor_msgs::msg::PointField::FLOAT32 && f.count==1 &&
                f.offset+sizeof(float)<=m.point_step) offsets[k]=static_cast<int>(f.offset);
        if (m.is_bigendian || m.point_step<12 || m.width==0 || m.height==0 ||
            m.width>1000000 || m.height>1000000 ||
            static_cast<std::uint64_t>(m.width)*m.height>2000000 ||
            static_cast<std::uint64_t>(m.row_step)<static_cast<std::uint64_t>(m.width)*m.point_step ||
            static_cast<std::uint64_t>(m.row_step)*m.height>m.data.size() ||
            offsets[0]<0 || offsets[1]<0 || offsets[2]<0) {
            sensor_.error="malformed_or_empty_cloud"; return false;
        }
        grid_->begin_frame();
        // Do not classify using startup-world height: vertical SLAM drift can
        // otherwise move all nearby obstacles below the fixed ground band.
        double roll,pitch,nav_yaw;
        tf2::Matrix3x3(nav_base.getRotation()).getRPY(roll,pitch,nav_yaw);
        const auto sensor_base=base_sensor.getOrigin();
        const auto ray_origin=local_safety::planar_obstacle_point(
            sensor_base.x(),sensor_base.y(),sensor_base.z(),
            nav_base.getOrigin().x(),nav_base.getOrigin().y(),nav_yaw);
        const std::size_t count=static_cast<std::size_t>(m.width)*m.height;
        const std::size_t stride=std::max<std::size_t>(1,(count+max_clear_rays_-1)/max_clear_rays_);
        std::size_t accepted=0,obstacle_returns=0;
        for (std::uint32_t y=0;y<m.height;++y) for (std::uint32_t x=0;x<m.width;++x) {
            const auto* p=m.data.data()+static_cast<std::size_t>(y)*m.row_step+static_cast<std::size_t>(x)*m.point_step;
            float xyz[3]; for (int k=0;k<3;++k) std::memcpy(&xyz[k],p+offsets[k],sizeof(float));
            tf2::Vector3 sensor(xyz[0],xyz[1],xyz[2]);
            if (!local_safety::sensor_return_in_range(sensor.x(),sensor.y(),sensor.z(),min_range_,max_return_range_)) continue;
            const auto bp=base_sensor*sensor;
            if (local_safety::inside_self_box(bp.x(),bp.y(),bp.z(),self_half_length_,self_half_width_,
                                              self_min_z_,self_max_z_)) continue;
            const auto np=local_safety::planar_obstacle_point(bp.x(),bp.y(),bp.z(),
                nav_base.getOrigin().x(),nav_base.getOrigin().y(),nav_yaw);
            grid_->ray(ray_origin,np,
                       (static_cast<std::size_t>(y)*m.width+x)%stride==0,max_range_);
            const double height=bp.z()-grid_->config().ground_z;
            if (local_safety::sensor_return_in_range(sensor.x(),sensor.y(),sensor.z(),min_range_,max_range_) &&
                height>=grid_->config().obstacle_min_height && height<=grid_->config().obstacle_max_height)
                ++obstacle_returns;
            ++accepted;
        }
        if (accepted<20) { sensor_.error="insufficient_valid_returns"; return false; }
        // Evidence ages are acquisition ages mapped onto steady time. Processing
        // a queued old cloud must not make old space fresh again.
        grid_->end_frame(acquired_steady);
        accepted_returns_=accepted;obstacle_height_returns_=obstacle_returns;
        sensor_={s,rx,""}; return true;
    }
    void tick() {
        const double t=steady_s(), ros=now().seconds();
        if (last_ros_>0 && ros<last_ros_-0.01) set_fault("ros_clock_reversed");
        last_ros_=ros;
        while (!pending_.empty()) {
            const auto& next=pending_.front();
            const double stamp=stamp_s(next.msg->header.stamp);
            if (!poses_.empty() && stamp>poses_.back().stamp && t-next.received<max_gap_) break;
            cloud(*next.msg,next.received); pending_.pop_front();
        }
        ros2_tools::msg::LocalSafetyMap out;
        out.session_id=session_; out.sequence=++sequence_; out.config_revision=config_revision_;
        const double oldest=std::min(sensor_.stamp,odom_stamp_);
        const double publish_ros=now().seconds(), publish_steady=steady_s();
        const double age=oldest>0 ? std::max(0.0,publish_ros-oldest) : 1e6;
        out.header.frame_id="startup_navigation";
        out.header.stamp=rclcpp::Time(static_cast<std::int64_t>(std::max(0.0,oldest)*1e9));
        out.observation_age_s=static_cast<float>(age);
        if (!origin_ready_ || publish_steady-origin_rx_>2.5) out.reason="navigation_origin_missing_or_stale";
        else if (!fault_.empty()) {
            // R19: 跳变锁存期间如果自愈观测已启用，就把 reason 改写成
            // 「正在自愈」，让执行器进入等待而不是立刻终态。锚点一旦被
            // 判为 frame_shift，fault_ 会变成 frame_shift reason，这里
            // 自然回落到原样发布（那是真正的终态，等待无意义）。
            if (ros2_tools::MapReadiness::is_jump_reason(fault_) &&
                fault_ != ros2_tools::MapReadiness::kReasonFrameShift &&
                recover_anchor_valid_ && (recover_hold_s_>0 || recover_stable_s_>0))
                out.reason = ros2_tools::MapReadiness::kReasonJumpRecovering;
            else
                out.reason = fault_;
        }
        else if (!odom_ready_) out.reason="odometry_initializing_wait_stable";
        else if (odom_rx_<=0 || publish_steady-odom_rx_>max_age_) out.reason="odometry_missing_or_stale";
        else if (age>max_age_) out.reason="sensor_acquisition_stale_or_missing";
        else if (!sensor_.error.empty()) out.reason="invalid_sensor_frame";
        else if (publish_steady-sensor_.received>max_age_)
            out.reason="lidar_reception_stale";
        else out.valid=true;
        if (!out.valid && !sensor_.error.empty()) out.reason+=";"+sensor_.error;
        out.grid.header=out.header;
        out.grid.info.resolution=grid_->config().resolution;
        out.grid.info.width=grid_->config().width; out.grid.info.height=grid_->config().width;
        out.grid.info.origin.position.x=grid_->origin_x(); out.grid.info.origin.position.y=grid_->origin_y();
        out.grid.info.origin.orientation.w=1.0;
        out.grid.data=grid_->snapshot(steady_s());
        pub_->publish(out);
        if (publish_steady-last_status_>=1.0) {
            const auto& c=grid_->config();
            const nlohmann::json perception={
                {"ground_z",c.ground_z}, {"obstacle_min_height",c.obstacle_min_height},
                {"obstacle_max_height",c.obstacle_max_height}, {"free_ttl_s",c.free_ttl},
                {"floor_ttl_s",c.floor_ttl}, {"obstacle_ttl_s",c.obstacle_ttl}, {"max_observation_age_s",max_age_},
                {"max_pose_gap_s",max_gap_}, {"max_range_m",max_range_},
                {"max_lateral_step_m",max_lateral_step_},
                {"lateral_yaw_freeze_deg",lateral_yaw_freeze_*180./std::acos(-1.)},
                {"lateral_window_s",lateral_window_}
            };
            std_msgs::msg::String status;
            status.data=nlohmann::json({
                {"protocol_version",2}, {"sensor_source","lidar"}, {"calibration_required",false}, {"revision",config_revision_},
                {"config",{{"perception",perception}}}, {"calibration_validated",false},
                {"max_return_range_m",max_return_range_},
                {"height_reference","chassis_planar"},
                {"accepted_returns",accepted_returns_},{"obstacle_height_returns",obstacle_height_returns_},
                {"occupied_cells",std::count_if(out.grid.data.begin(),out.grid.data.end(),[](auto v){return v>0;})},
                {"free_cells",std::count(out.grid.data.begin(),out.grid.data.end(),0)},
                {"unknown_cells",std::count(out.grid.data.begin(),out.grid.data.end(),-1)},
                {"self_filter",{{"half_length",self_half_length_},{"half_width",self_half_width_},
                                {"min_z",self_min_z_},{"max_z",self_max_z_},{"min_range_m",min_range_}}},
                {"valid",out.valid}, {"reason",out.reason}, {"session_id",session_},
                {"sequence",out.sequence}, {"observation_age_s",age}
            }).dump();
            status_pub_->publish(status);
            last_status_=publish_steady;
        }
    }
    struct Sensor { double stamp{0},received{0}; std::string error; };
    struct Pending { sensor_msgs::msg::PointCloud2::ConstSharedPtr msg; double received; };
    bool origin_ready_{false};
    std::string session_,fault_,world_frame_,config_revision_,cloud_frame_,base_frame_;
    std::array<double,4> origin_{};
    bool odom_ready_{false};
    double odom_stable_since_{0};
    double origin_rx_{0},odom_rx_{0},odom_stamp_{0},last_ros_{0},last_status_{0};
    double max_age_,max_gap_,max_range_,max_return_range_,min_range_,self_half_length_,self_half_width_,self_min_z_,self_max_z_;
    double jump_distance_,jump_angle_,startup_stable_s_,max_lateral_step_,lateral_yaw_freeze_,lateral_window_;
    // R18 自愈状态：跳变锁存时刻的位姿锚点 + 连续稳定计时。
    double recover_hold_s_,recover_stable_s_,recover_return_radius_;
    tf2::Transform recover_anchor_;
    bool recover_anchor_valid_{false};
    tf2::Transform recover_prev_;
    bool recover_prev_valid_{false};
    double recover_prev_stamp_{0};
    double fault_at_{0},recover_steady_since_{0};
    bool frame_shift_reported_{false};
    int max_clear_rays_;
    std::uint64_t sequence_{0};
    std::size_t accepted_returns_{0},obstacle_height_returns_{0};
    Sensor sensor_;
    std::deque<Pending> pending_;
    std::deque<Pose> poses_;
    std::unique_ptr<local_safety::EvidenceGrid> grid_;
    tf2_ros::Buffer tf_;
    tf2_ros::TransformListener listener_;
    rclcpp::Publisher<ros2_tools::msg::LocalSafetyMap>::SharedPtr pub_;
    rclcpp::Publisher<std_msgs::msg::String>::SharedPtr status_pub_;
    rclcpp::Subscription<std_msgs::msg::String>::SharedPtr origin_sub_;
    rclcpp::Subscription<nav_msgs::msg::Odometry>::SharedPtr odom_sub_;
    rclcpp::Subscription<sensor_msgs::msg::PointCloud2>::SharedPtr cloud_sub_;
    rclcpp::TimerBase::SharedPtr timer_;
};

int main(int argc,char** argv) {
    rclcpp::init(argc,argv);
    rclcpp::spin(std::make_shared<LocalObstacleNode>());
    rclcpp::shutdown();
    return 0;
}
