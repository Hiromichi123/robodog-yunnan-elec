#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <geometry_msgs/msg/pose_stamped.hpp>
#include <geometry_msgs/msg/twist.hpp>
#include <nlohmann/json.hpp>
#include <rclcpp/rclcpp.hpp>
#include <std_msgs/msg/empty.hpp>
#include <std_msgs/msg/string.hpp>

#include "layer2_control/local_navigation.hpp"
#include "layer2_control/local_recovery.hpp"
#include "layer2_control/heading_tolerance.hpp"
#include "ros2_tools/map_error_policy.hpp"
#include "ros2_tools/msg/lidar_pose.hpp"
#include "ros2_tools/msg/local_safety_map.hpp"

class NavigationPreview final : public rclcpp::Node {
    using Clock = std::chrono::steady_clock;
    using Pose = local_nav::Pose;
    using Goal = geometry_msgs::msg::PoseStamped;
    using Json = nlohmann::json;
    using Map = ros2_tools::msg::LocalSafetyMap;

public:
    NavigationPreview() : Node("jt16_navigation_preview") {
        mission_mode_ = declare_parameter("mission_mode", false);
        // v2.3 §5.2.3：navigation_session 必须与当前导航原点一致，否则整单拒收。
        // 现场若需要兼容旧网页任务，可 -p require_navigation_session:=false。
        require_navigation_session_ = declare_parameter("require_navigation_session", true);
        unknown_is_free_ = declare_parameter("unknown_is_free", false);
        hardware_output_ = declare_parameter("hardware_output", false);
        if (hardware_output_ && !mission_mode_) throw std::invalid_argument("hardware requires mission mode");
        map_timeout_s_ = declare_parameter("map_timeout_s", 0.8);
        if (!std::isfinite(map_timeout_s_) || map_timeout_s_<0.1 || map_timeout_s_>3.0)
            throw std::invalid_argument("invalid map timeout");
        config_.footprint_front = declare_parameter("footprint_front", 0.50);
        config_.footprint_rear = declare_parameter("footprint_rear", 0.50);
        config_.half_width = declare_parameter("half_width", 0.35);
        config_.max_vx = declare_parameter("max_vx", 0.5);
        config_.max_wz = declare_parameter("max_wz", 0.4);
        config_.margin = declare_parameter("margin", config_.margin);
        config_.soft_buffer_enabled = declare_parameter("soft_buffer_enabled", config_.soft_buffer_enabled);
        config_.hard_margin = declare_parameter("hard_margin", config_.hard_margin);
        config_.buffer_max_vx = declare_parameter("buffer_max_vx", config_.buffer_max_vx);
        config_.buffer_max_wz = declare_parameter("buffer_max_wz", config_.buffer_max_wz);
        config_.reaction_s = declare_parameter("reaction_s", config_.reaction_s);
        config_.decel = declare_parameter("decel", config_.decel);
        config_.angular_decel = declare_parameter("angular_decel", config_.angular_decel);
        config_.rollout_s = declare_parameter("rollout_s", config_.rollout_s);
        config_.max_lateral_shift = declare_parameter("max_lateral_shift", config_.max_lateral_shift);
        config_.max_longitudinal_loss = declare_parameter("max_longitudinal_loss", config_.max_longitudinal_loss);
        turn_angle_deg_=declare_parameter("turn_in_place_angle_deg",90.0);
        heading_.start_deg=declare_parameter("heading_start_deg",40.0);
        heading_.stop_deg=declare_parameter("heading_stop_deg",20.0);
        heading_.gain=declare_parameter("heading_gain",0.4);
        heading_.angular_accel=declare_parameter("heading_angular_accel",0.3);
        heading_.validate();
        recovery_options_.position_tolerance_m=declare_parameter("recovery_position_tolerance_m",.10);
        recovery_options_.yaw_tolerance_rad=declare_parameter("recovery_yaw_tolerance_deg",8.0)*std::acos(-1.)/180.;
        recovery_options_.rejoin_clear_s=declare_parameter("recovery_rejoin_clear_s",.5);
        recovery_options_.episode_timeout_s=declare_parameter("recovery_episode_timeout_s",75.0);
        // Oscillation guard tuning (v2.4-R13). Previously hard-coded in the
        // header, so a field engineer could not try a different window without
        // editing code and rebuilding ros2_tools.
        recovery_options_.net_window_s=declare_parameter("recovery_net_window_s",6.0);
        recovery_options_.net_gain_m=declare_parameter("recovery_net_gain_m",.10);
        recovery_options_.stall_limit=declare_parameter("recovery_stall_limit",10);
        recovery_=local_nav::LocalRecovery{recovery_options_};
        goal_position_tolerance_m_=declare_parameter("goal_position_tolerance_m",0.2);
        goal_yaw_tolerance_deg_=declare_parameter("goal_yaw_tolerance_deg",7.0);
        if (!std::isfinite(goal_position_tolerance_m_) || goal_position_tolerance_m_<.02 || goal_position_tolerance_m_>1.0 ||
            !std::isfinite(goal_yaw_tolerance_deg_) || goal_yaw_tolerance_deg_<.5 || goal_yaw_tolerance_deg_>90)
            throw std::invalid_argument("invalid goal tolerance");
        if (heading_.start_deg>turn_angle_deg_) throw std::invalid_argument("heading tolerance exceeds in-place threshold");
        map_wait_s_=declare_parameter("map_wait_s",2.0);
        // R19: 跳变自愈等待预算。producer 侧 recover_hold_s+recover_stable_s
        // 默认 6+4=10s，再加上 SLAM 收敛与网格重建，10s 远远不够。这个参数
        // 专门给「producer 正在自愈」这个可等待原因用，与通用的 map_wait_s
        // 分开：地图抖动仍然只等 map_wait_s，不允许它悄悄吃掉 30 秒。
        jump_recover_wait_s_=declare_parameter("jump_recover_wait_s",30.0);
        clearance_wait_s_=declare_parameter("clearance_wait_s",5.0);
        if (!std::isfinite(turn_angle_deg_) || turn_angle_deg_<1 || turn_angle_deg_>90 ||
            !std::isfinite(map_wait_s_) || map_wait_s_<.2 || map_wait_s_>35 ||
            !std::isfinite(jump_recover_wait_s_) || jump_recover_wait_s_<.2 || jump_recover_wait_s_>120 ||
            !std::isfinite(clearance_wait_s_) || clearance_wait_s_<.2 || clearance_wait_s_>30)
            throw std::invalid_argument("invalid navigation tuning");
        if (!local_nav::valid_config(config_)) throw std::invalid_argument("invalid preview footprint");
        cmd_ = create_publisher<geometry_msgs::msg::Twist>("/jt16/navigation/preview_cmd_vel", 1);
        status_ = create_publisher<std_msgs::msg::String>("/jt16/navigation/status", 1);
        pose_sub_ = create_subscription<ros2_tools::msg::LidarPose>("/lidar_data", 5,
            [this](const ros2_tools::msg::LidarPose& msg) {
                const Pose value{msg.x, msg.y, msg.yaw};
                if (!local_nav::valid_pose(value)) { pose_.reset(); return; }
                pose_ = value;
                pose_at_ = Clock::now();
            });
        map_sub_ = create_subscription<Map>("/local_safety/map", 1, [this](Map::ConstSharedPtr msg) {
            if (map_ && map_->session_id != msg->session_id) {
                if (active()) finish("failed", "避障地图会话已切换");
                goal_.reset();
            }
            map_ = std::move(msg);
        });
        if (mission_mode_) {
            setup_mission();
            timer_ = create_wall_timer(std::chrono::milliseconds(100), [this]() { mission_tick(); });
            return;
        }
        goal_sub_ = create_subscription<Goal>("/jt16/navigation/preview_goal", 1, [this](const Goal& msg) {
            const Pose candidate{msg.pose.position.x, msg.pose.position.y, 0.0};
            if (msg.header.frame_id != "startup_navigation" || !local_nav::valid_pose(candidate) ||
                !pose_) {
                goal_.reset();
                return;
            }
            heading_.reset();heading_at_={};
            goal_ = candidate;
        });
        cancel_sub_ = create_subscription<std_msgs::msg::Empty>("/jt16/navigation/preview_cancel", 1,
            [this](const std_msgs::msg::Empty&) { goal_.reset(); });
        timer_ = create_wall_timer(std::chrono::milliseconds(200), [this]() { tick(); });
    }

private:
    static constexpr const char* kMission = "/tracked_base/mission";
    struct Step {
        std::string type;
        Pose target{};
        double seconds{};
        double vx{0.}, wz{0.};          // move：定速运动
        std::string topic, msg_type, payload;  // ros_pub：操作点位
        bool done{false};
    };

    // 四足专用步骤：履带车没有对应动作，按 v2.3 接受但跳过，不能整单拒收。
    static bool skip_type(const std::string &type) {
        return type == "check_stand" || type == "getup" ||
               type == "locomotion" || type == "getdown" || type == "skip";
    }
    static bool motion_type(const std::string &type) {
        return type == "goto" || type == "goto_pose" || type == "move";
    }
    static bool valid_topic(const std::string &topic) {
        if (topic.size() < 2 || topic.size() > 65 || topic[0] != '/') return false;
        for (char c : topic)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '/' || c == '_')) return false;
        return true;
    }
    // v2.3 §5.2.4：两段式自动补全为 pkg/msg/Msg，非法返回空串。
    static std::string normalize_msg_type(const std::string &type) {
        if (type.empty() || type.size() > 128) return {};
        int slashes = 0;
        for (char c : type) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '/' || c == '_')) return {};
            if (c == '/') ++slashes;
        }
        if (slashes == 1) {
            const size_t pos = type.find('/');
            return type.substr(0, pos) + "/msg/" + type.substr(pos + 1);
        }
        if (slashes == 2) {
            const size_t a = type.find('/');
            const size_t b = type.find('/', a + 1);
            if (type.substr(a + 1, b - a - 1) != "msg") return {};
            return type;
        }
        return {};
    }
    static std::string shell_quote(const std::string &text) {
        std::string out = "'";
        for (char c : text) {
            if (c == '\'') out += "'\\''";
            else out += c;
        }
        out += "'";
        return out;
    }
    bool run_ros_pub(const Step &step) {
        // 与大脑的 ros_pub 实现一致：先 -w 1 等订阅者，超时再用 -w 0 补发一次。
        const std::string base = "ros2 topic pub --once ";
        std::string cmd = "timeout -k 1s 8s bash -c "
            + shell_quote(base + "-w 1 " + step.topic + " " + step.msg_type + " "
                          + shell_quote(step.payload) + " >/dev/null 2>&1");
        if (std::system(cmd.c_str()) == 0) return true;
        cmd = "timeout -k 1s 8s bash -c "
            + shell_quote(base + "-w 0 " + step.topic + " " + step.msg_type + " "
                          + shell_quote(step.payload) + " >/dev/null 2>&1");
        return std::system(cmd.c_str()) == 0;
    }

    bool active() const { return phase_ == "running" || phase_ == "waiting_confirm"; }

    // Everything map_error()/map_error_transient() needs, captured so the
    // policy itself stays a pure function in ros2_tools/map_error_policy.hpp.
    ros2_tools::MapReadiness readiness() const {
        ros2_tools::MapReadiness r;
        r.map_timeout_s = map_timeout_s_;
        r.have_pose = static_cast<bool>(pose_);
        if (pose_) r.pose_age_s = std::chrono::duration<double>(Clock::now()-pose_at_).count();
        r.have_map = static_cast<bool>(map_);
        if (map_) {
            r.map_valid = map_->valid;
            r.session_empty = map_->session_id.empty();
            r.frame_id = map_->header.frame_id;
            r.config_revision = map_->config_revision;
            r.map_reason = map_->reason;
            r.map_age_s = (now()-rclcpp::Time(map_->header.stamp)).seconds();
            r.age_finite = std::isfinite(r.map_age_s);
        }
        return r;
    }

    const char* map_error() const { return ros2_tools::map_error(readiness()); }

    // 判断 map_error() 的结果是否是「可等待恢复」的瞬时错误。
    // pose_stale / map_stale 与 map_invalid 中的过期类原因都属于瞬时：
    // SLAM 重启或雷达断流时位姿/地图会短暂缺失，此时应停车等待，
    // 而不是把整个任务立刻标记为 rejected 终态。
    bool map_error_transient() const { return ros2_tools::map_error_transient(readiness()); }

    local_nav::Grid grid(bool permissive = true) const {
        // R19: 地图还没到时 map_ 为空。之前这里直接解引用，只在「无地图时
        // 提交任务」这条路径上崩。返回一个 valid=false 的网格，由调用方
        // 的 valid_grid() 判为无效 —— 语义与原来一致，但不会段错误。
        if (!map_) return {0., 0., 0., 0, 0, {}, false};
        const auto& info = map_->grid.info;
        auto cells = map_->grid.data;
        // Explicit permissive policy applies only to the planner's copy.
        // Observed obstacles and the published observation grid stay intact.
        if (unknown_is_free_ && permissive) std::replace(cells.begin(), cells.end(), int8_t{-1}, int8_t{0});
        return {info.resolution, info.origin.position.x, info.origin.position.y,
                static_cast<int>(info.width), static_cast<int>(info.height), std::move(cells), true};
    }

    local_nav::Command plan(bool final_yaw = false) {
        if (!goal_) return {false, 0., 0., "waiting_for_goal"};
        if (auto error = map_error()) {heading_.reset();return {false, 0., 0., error};}
        const double dx=goal_->x-pose_->x, dy=goal_->y-pose_->y;
        const double distance=std::hypot(dx,dy);
        if (distance<=goal_position_tolerance_m_) {
            const double error = std::remainder(goal_->yaw-pose_->yaw, 2.*std::acos(-1.));
            if (!final_yaw || std::abs(error)<=goal_yaw_tolerance_deg_*std::acos(-1.)/180.) return {true, 0., 0., "goal_reached"};
            return local_nav::select_command(grid(), *pose_, *goal_, 0.,
                std::clamp(.75*error,-config_.max_wz,config_.max_wz),config_);
        }
        const double angle=std::remainder(std::atan2(dy,dx)-pose_->yaw, 2.*std::acos(-1.));
        const double vx=std::abs(angle)>turn_angle_deg_*std::acos(-1.)/180. ? 0. : std::min(config_.max_vx,.55*distance);
        const auto current_time=Clock::now();
        const double dt=heading_at_==Clock::time_point{}?.1:std::chrono::duration<double>(current_time-heading_at_).count();
        heading_at_=current_time;
        const double wz=heading_.update(angle,dt,config_.max_wz);
        const auto current_grid=grid();
        // Keep the requested course when its complete stopping trajectory is safe.
        // Scoring maximum-yaw alternatives in clear space amplifies tiny pose noise.
        if (local_nav::swept_safe(current_grid,*pose_,vx,wz,config_))
            return {true,vx,wz,heading_.correcting()?"bounded heading correction":"heading tolerance straight"};
        return local_nav::select_command(current_grid,*pose_,*goal_,vx,wz,config_);
    }

    void setup_mission() {
        const std::string topic(kMission);
        status_ = create_publisher<std_msgs::msg::String>(topic+"_status", 1);
        cmd_ = create_publisher<geometry_msgs::msg::Twist>(topic+"/preview_cmd_vel", 1);
        mission_sub_ = create_subscription<std_msgs::msg::String>(topic, 1,
            [this](const std_msgs::msg::String& msg) { receive_mission(msg.data); });
        mission_command_sub_ = create_subscription<std_msgs::msg::String>(topic+"_cmd", 1,
            [this](const std_msgs::msg::String& msg) {
                if (!active()) return;
                if (msg.data == "abort" || msg.data == "reject") finish("aborted", "任务已停止");
                if (msg.data == "confirm" && phase_ == "waiting_confirm") begin_step();
            });
        origin_sub_ = create_subscription<std_msgs::msg::String>(
            "/navigation_origin", rclcpp::QoS(1).transient_local(),
            [this](const std_msgs::msg::String& msg) {
                const auto value = Json::parse(msg.data, nullptr, false);
                if (!value.is_object() || !value.contains("frame") || !value["frame"].is_string() ||
                    value["frame"] != "startup_navigation" || !value.contains("session_id") ||
                    !value["session_id"].is_string()) return;
                const auto session = value["session_id"].get<std::string>();
                if (active() && session != origin_session_) finish("failed", "导航坐标原点已切换");
                origin_session_ = session;
            });
        if (!hardware_output_) return;
        drive_ = create_publisher<geometry_msgs::msg::Twist>("/tracked_base/autonomy_cmd_vel", 1);
        drive_cmd_ = create_publisher<std_msgs::msg::String>("/tracked_base/autonomy_command", 1);
        drive_ack_ = create_subscription<std_msgs::msg::String>("/tracked_base/cmd_state", 10,
            [this](const std_msgs::msg::String& msg) {
                if (!active()) return;
                try {
                    const auto event = Json::parse(msg.data);
                    const auto cmd = event.at("cmd").get<std::string>();
                    const int code = event.at("code").get<int>();
                    if (cmd == "disable") finish("aborted", "履带驱动已停用");
                    if (cmd == "enable" && event.at("seq") == arm_seq_ && code != 0) {
                        if (code == 2 && event.at("state") == "ENABLED") armed_ = true;
                        else finish("failed", "履带驱动拒绝使能");
                    }
                } catch (const Json::exception&) {}
            });
    }

    void receive_mission(const std::string& raw) {
        if (active()) return;
        name_.clear();
        steps_.clear();
        index_ = 0;
        try {
            // 100 步 × 4KB payload 的上限约 400KB，留余量给 1MB。
            if (raw.size() > 1024 * 1024) throw std::invalid_argument("任务过长");
            const auto data = Json::parse(raw);
            name_ = data.value("name", std::string("任务"));
            if (name_.empty() || name_.size() > 128 || data.value("version", 1) != 1)
                throw std::invalid_argument("任务格式无效");
            // v2.3 §5.2.3：导航原点会话必须匹配，否则坐标会整体错位。
            if (require_navigation_session_) {
                const auto it = data.find("navigation_session");
                if (it == data.end() || !it->is_string())
                    throw std::invalid_argument("任务格式或导航原点不匹配: 缺少 navigation_session");
                if (origin_session_.empty() || it->get<std::string>() != origin_session_)
                    throw std::invalid_argument("任务格式或导航原点不匹配");
            }
            const auto& entries = data.at("steps");
            if (!entries.is_array() || entries.empty() || entries.size() > 100)
                throw std::invalid_argument("任务须包含 1 至 100 步");
            std::vector<Step> validated;
            for (const auto& e : entries) {
                Step step{e.at("type").get<std::string>()};
                if (step.type == "goto" || step.type == "goto_pose") {
                    step.target = {e.at("x").get<double>(), e.at("y").get<double>(),
                                   step.type == "goto_pose" ? e.at("yaw").get<double>() : 0.};
                    step.seconds = e.value("goto_timeout_s", 120.0);
                    if (!local_nav::valid_pose(step.target) || step.seconds <= 0 || step.seconds > 300)
                        throw std::invalid_argument("航点坐标或超时时间无效");
                } else if (step.type == "wait") {
                    step.seconds = e.value("duration_s", 5.0);
                    if (step.seconds < 0 || step.seconds > 300)
                        throw std::invalid_argument("等待时间无效");
                } else if (step.type == "move") {
                    step.vx = e.value("vx", 0.1);
                    step.wz = e.value("wz", 0.0);
                    step.seconds = e.value("duration_s", 3.0);
                    // 履带车没有横移轴，vy 按 v2.3 §10.3 忽略。
                    if (!std::isfinite(step.vx) || !std::isfinite(step.wz) ||
                        !std::isfinite(step.seconds) || std::abs(step.vx) > 0.5 ||
                        std::abs(step.wz) > 1.0 || step.seconds <= 0 || step.seconds > 300)
                        throw std::invalid_argument("定速运动参数无效");
                    step.vx = std::clamp(step.vx, -config_.max_vx, config_.max_vx);
                    step.wz = std::clamp(step.wz, -config_.max_wz, config_.max_wz);
                } else if (step.type == "ros_pub") {
                    step.topic = e.at("topic").get<std::string>();
                    const std::string raw_type = e.at("msg_type").get<std::string>();
                    step.msg_type = normalize_msg_type(raw_type);
                    step.payload = e.value("payload", std::string("{}"));
                    if (!valid_topic(step.topic) || step.msg_type.empty())
                        throw std::invalid_argument("ros_pub 话题或类型不合法");
                    if (step.payload.size() > 4096 ||
                        Json::parse(step.payload, nullptr, false).is_discarded())
                        throw std::invalid_argument("ros_pub payload 不合法或超过 4KB");
                } else if (!skip_type(step.type)) {
                    throw std::invalid_argument("不支持的步骤类型: " + step.type);
                }
                if (!std::isfinite(step.seconds)) throw std::invalid_argument("时间无效");
                validated.push_back(step);
            }
            // SLAM 重启/断流期间的 pose_stale、map_stale 属于瞬时故障：
            // 不在这里整单拒收，落到 mission_tick() 的 map_wait_s 等待窗口。
            // 只有真正的地图/会话不匹配才拒绝任务。
            bool transient_now = false;
            if (auto error = map_error()) {
                if (!map_error_transient()) throw std::invalid_argument(error);
                transient_now = true;
            }
            // R19: 可等待时**不能**校验网格。此时图可能还没到（map_ 为空）
            // 或正被 producer 清空重建，校验必然失败并把任务判成
            // 「避障地图网格无效」——这是 R11 那个 bug 的第三种藏身处：
            // 本该等待两秒，结果变成永久拒绝。校验推迟到 mission_tick
            // 里地图恢复之后。
            if (!transient_now && !local_nav::valid_grid(grid()))
                throw std::invalid_argument("避障地图网格无效");
            const auto confirm = data.value("confirm", std::string("each"));
            if (confirm != "none" && confirm != "each") throw std::invalid_argument("确认模式无效");
            confirm_each_ = confirm == "each";
            steps_ = std::move(validated);
            next_step();
        } catch (const std::exception& e) {
            phase_ = "rejected";
            detail_ = e.what();
            emit_status();
        }
    }

    void next_step() {
        if (index_ >= steps_.size()) { finish("done", "任务完成"); return; }
        if (confirm_each_ && motion_type(steps_[index_].type)) {
            phase_ = "waiting_confirm";
            detail_ = "确认执行下一动作";
            emit_status();
        } else begin_step();
    }

    void begin_step() {
        recovery_ = local_nav::LocalRecovery{recovery_options_};
        navigation_state_ = "driving";
        phase_ = "running";
        step_at_ = Clock::now();
        detail_.clear();
        auto& step = steps_[index_];
        if (step.type == "wait" || skip_type(step.type)) {
            // 四足专用步骤（自检/起立/进 RL/趴下）对履带车无动作，直接跳过。
            goal_.reset();
            if (skip_type(step.type)) detail_ = "该步骤不适用于履带车，已跳过";
            emit_status();
            return;
        }
        if (step.type == "ros_pub") {
            goal_.reset();
            step.done = run_ros_pub(step);
            if (!step.done) { finish("failed", "ROS 发布失败: " + step.topic); return; }
            detail_ = "已发布 " + step.topic;
            emit_status();
            return;
        }
        if (step.type == "move") {
            goal_.reset();
            heading_.reset();heading_at_={};recovery_detail_.clear();
            emit_status();
            return;
        }
        if (auto error = map_error()) {
            if (!map_error_transient()) { finish("failed", error); return; }
            heading_.reset();heading_at_={};recovery_detail_.clear();
            goal_ = step.target;
            emit_status();
            return;  // 等 mission_tick 的 map_wait 窗口，位姿恢复后继续
        }
        heading_.reset();heading_at_={};recovery_detail_.clear();
        goal_ = step.target;
        emit_status();
    }

    void emit_status() {
        std_msgs::msg::String message;
        const auto elapsed = std::chrono::duration<double>(Clock::now()-step_at_).count();
        const std::size_t step_no = std::min(index_+1, steps_.size());
        // v2.3 §5.2.7：平台按 state/step/total 归一化进度；phase/index 保留给旧网页。
        message.data = Json{{"phase",phase_},{"state",phase_},{"name",name_},
            {"index",step_no},{"step",step_no},
            {"total",steps_.size()},{"type",index_<steps_.size()?steps_[index_].type:""},
            {"elapsed_s",phase_=="running"?elapsed:0.},{"msg",detail_},{"prompt",detail_},
            {"navigation_session",origin_session_},
            {"mode",hardware_output_?"hardware":"simulation"},{"safety_mode","enforce"},{"unknown_is_free",unknown_is_free_},{"navigation_state",navigation_state_},{"recovery_diagnostics",recovery_detail_}}.dump();
        status_->publish(message);
    }

    void velocity(double vx = 0., double wz = 0.) {
        geometry_msgs::msg::Twist command;
        command.linear.x = vx;
        command.angular.z = wz;
        cmd_->publish(command);
        if (drive_ && armed_) drive_->publish(command);
    }

    void finish(const char* phase, const std::string& reason) {
        const bool disable = drive_cmd_ && arm_sent_;
        map_waiting_ = false;
        map_recovering_ = false;
        clearance_waiting_ = false;
        phase_ = phase;
        detail_ = reason;
        goal_.reset();
        recovery_ = local_nav::LocalRecovery{recovery_options_};
        navigation_state_ = phase;
        velocity();
        armed_ = arm_sent_ = false;
        if (disable) {
            std_msgs::msg::String msg;
            msg.data = "disable";
            drive_cmd_->publish(msg);
        }
        emit_status();
    }

    void mission_tick() {
        if (!active()) { emit_status(); return; }
        if (auto error = map_error()) {
            const std::string why(error);
            // Must use the shared policy: a duplicated inline copy of this test
            // is exactly how the `map_ &&` short circuit survived R11 here.
            const bool transient = map_error_transient();
            velocity();  // Never drive on stale observations, including while waiting.
            if (!transient) { finish("failed", error); return; }
            // R19: 自愈窗口比地图抖动窗口长得多（6s hold + 4s stable + 收敛），
            // 用同一份 map_wait_s 会让执行器在 producer 还没判完就先认输。
            const bool recovering =
                why == "localization_recovering" ||
                (map_ && map_->reason == ros2_tools::MapReadiness::kReasonJumpRecovering);
            const double budget = recovering ? jump_recover_wait_s_ : map_wait_s_;
            if (!map_waiting_) {
                map_waiting_ = true; map_wait_at_ = Clock::now(); map_recovering_ = recovering;
            } else if (map_recovering_ != recovering) {
                // 等待原因变了（抖动 → 自愈），从此刻重新计时，避免两个不同
                // 性质的窗口互相借时间。
                map_wait_at_ = Clock::now(); map_recovering_ = recovering;
            }
            if (Clock::now()-map_wait_at_ >= std::chrono::duration<double>(budget)) {
                if (recovering)
                    finish("failed", "定位跳变自愈超时（" + detail_ + "），需重新下发任务");
                else
                    finish("failed", "地图或定位持续过期: " + why);
                return;
            }
            navigation_state_ = recovering ? "waiting_localization_recovery"
                                           : "waiting_fresh_map";
            detail_ = recovering
                ? "定位跳变，局部感知正在自愈，已停车等待"
                : "地图或定位暂时延迟，已停车等待更新";
            emit_status();
            return;
        }
        // R19: 恢复时把等待时长从航点计时里扣掉。等待期间车是停着的，
        // 让 30 秒自愈直接吃掉航点超时预算，会把「自愈成功」变成「航点超时」。
        if (map_waiting_) {
            step_at_ += Clock::now()-map_wait_at_;
            if (map_recovering_) {
                // 自愈成功 ⇒ 网格是重建过的，绕行状态与纠偏积分都基于旧观测，
                // 必须复位，否则会带着过期路径点继续走。
                recovery_ = local_nav::LocalRecovery{recovery_options_};
                recovery_detail_.clear();
                heading_.reset();
                navigation_state_ = "driving";
            }
            // R19: 提交时因可等待而跳过网格校验，恢复后在这里补上。
            // 注意 producer 刚清完图重建时 grid 可能是空的，那就再等一轮，
            // 不要在这一帧就判死。
            if (!local_nav::valid_grid(grid())) {
                map_waiting_ = true; map_wait_at_ = Clock::now(); map_recovering_ = false;
                navigation_state_ = "waiting_fresh_map";
                detail_ = "避障地图正在重建，已停车等待";
                velocity();
                emit_status();
                return;
            }
        }
        map_waiting_ = false;
        map_recovering_ = false;
        if (phase_ == "waiting_confirm") { velocity(); emit_status(); return; }
        const auto& step = steps_[index_];
        const double elapsed = std::chrono::duration<double>(Clock::now()-step_at_).count();
        // v2.3 新增 move：定速运动一段时间，不走导航规划，但仍受地图新鲜度门禁。
        if (step.type == "move") {
            if (drive_cmd_ && !armed_) {
                if (arm_sent_) {
                    if (Clock::now()-arm_at_>std::chrono::milliseconds(400))
                        finish("failed", "履带驱动使能未确认");
                    emit_status();
                    return;
                }
                if (drive_cmd_->get_subscription_count() == 0) {
                    finish("failed", "履带导航输入未上线");
                    return;
                }
                arm_seq_ = static_cast<uint64_t>(now().nanoseconds()/1000000);
                std_msgs::msg::String msg;
                msg.data = Json{{"cmd","enable"},{"seq",arm_seq_}}.dump();
                arm_sent_ = true;
                arm_at_ = Clock::now();
                drive_cmd_->publish(msg);
                emit_status();
                return;
            }
            if (elapsed >= step.seconds) {
                velocity();
                ++index_;
                next_step();
                emit_status();
                return;
            }
            velocity(step.vx, step.wz);
            detail_ = hardware_output_ ? "履带定速运动" : "仿真定速运动";
            emit_status();
            return;
        }
        if (!motion_type(step.type) || !goal_) {
            velocity();
            if (elapsed>=step.seconds) { ++index_; next_step(); }
        } else {
            if (elapsed>=step.seconds) { finish("failed", "航点超时"); return; }
            auto command = plan(step.type == "goto_pose");
            navigation_state_ = "driving";
            if (std::hypot(goal_->x-pose_->x, goal_->y-pose_->y) > goal_position_tolerance_m_) {
                const auto current_grid = grid();
                const auto observed_grid = grid(false);
                const auto decision = recovery_.update(current_grid, observed_grid, *pose_, *goal_,
                    config_, command, std::chrono::duration<double>(Clock::now().time_since_epoch()).count());
                recovery_detail_=decision.detail;
                if (decision.failed) { finish("failed", decision.state); return; }
                if (decision.active) {
                    command = decision.command;
                    navigation_state_ = decision.state;
                }
            }
            if (!command.safe) {
                velocity();
                if (!clearance_waiting_) {clearance_waiting_=true;clearance_wait_at_=Clock::now();}
                if (Clock::now()-clearance_wait_at_>=std::chrono::duration<double>(clearance_wait_s_)) {
                    finish("failed", "障碍持续阻挡: "+command.reason);return;
                }
                navigation_state_="waiting_clearance";
                detail_="已停车，等待近场障碍更新: "+command.reason;
                emit_status();return;
            }
            clearance_waiting_=false;
            if (command.reason == "goal_reached") {
                velocity();
                goal_.reset();
                ++index_;
                next_step();
            } else if (drive_cmd_ && !armed_) {
                if (command.vx == 0. && command.wz == 0.) {
                    velocity();
                    detail_ = "等待安全通路";
                    emit_status();
                    return;
                }
                if (arm_sent_) {
                    if (Clock::now()-arm_at_>std::chrono::milliseconds(400))
                        finish("failed", "履带驱动使能未确认");
                    return;
                }
                if (drive_cmd_->get_subscription_count() == 0) {
                    finish("failed", "履带导航输入未上线");
                    return;
                }
                arm_seq_ = static_cast<uint64_t>(now().nanoseconds()/1000000);
                std_msgs::msg::String msg;
                msg.data = Json{{"cmd","enable"},{"seq",arm_seq_}}.dump();
                arm_sent_ = true;
                arm_at_ = Clock::now();
                drive_cmd_->publish(msg);
            } else {
                velocity(command.vx, command.wz);
                detail_ = hardware_output_ ? "履带导航中" : "仿真规划中，PWM 关闭";
            }
        }
        emit_status();
    }

    void tick() {
        const auto result=plan();
        geometry_msgs::msg::Twist command;
        command.linear.x=result.vx;
        command.angular.z=result.wz;
        cmd_->publish(command);
        const auto encode=[](const std::optional<Pose>& p) -> nlohmann::json {
            if (!p) return nullptr;
            return {{"x",p->x},{"y",p->y},{"yaw",p->yaw}};
        };
        std_msgs::msg::String status;
        status.data=nlohmann::json{
            {"mode","preview"},{"max_vx",config_.max_vx},{"max_wz",config_.max_wz},{"map_timeout_s",map_timeout_s_},{"turn_in_place_angle_deg",turn_angle_deg_},{"unknown_is_free",unknown_is_free_},{"safe",result.safe},{"reason",result.reason},
            {"pose",encode(pose_)},{"goal",encode(goal_)},{"vx",result.vx},{"wz",result.wz},
            {"session_id",map_ ? map_->session_id : ""},
            {"revision",map_ ? map_->config_revision : ""},
            {"footprint",{{"footprint_front",config_.footprint_front},
                          {"footprint_rear",config_.footprint_rear},
                          {"half_width",config_.half_width},{"margin",config_.margin},
                          {"hard_margin",config_.hard_margin},
                          {"soft_buffer_enabled",config_.soft_buffer_enabled}}}
        }.dump();
        status_->publish(status);
    }

    bool mission_mode_{false}, hardware_output_{false}, confirm_each_{true};
    bool require_navigation_session_{true};
    double goal_position_tolerance_m_{.2}, goal_yaw_tolerance_deg_{7};
    double map_timeout_s_{0.8}, turn_angle_deg_{90}, map_wait_s_{2}, clearance_wait_s_{5};
    double jump_recover_wait_s_{30};
    bool clearance_waiting_{false};
    Clock::time_point clearance_wait_at_{};
    bool map_waiting_{false};
    bool map_recovering_{false};
    Clock::time_point map_wait_at_{};
    bool unknown_is_free_{false};
    bool arm_sent_{false}, armed_{false};
    uint64_t arm_seq_{0};
    std::size_t index_{0};
    std::string phase_{"idle"}, name_, detail_, origin_session_;
    std::vector<Step> steps_;
    Clock::time_point step_at_{}, arm_at_{};
    rclcpp::Publisher<geometry_msgs::msg::Twist>::SharedPtr drive_;
    rclcpp::Publisher<std_msgs::msg::String>::SharedPtr drive_cmd_;
    rclcpp::Subscription<std_msgs::msg::String>::SharedPtr mission_sub_, mission_command_sub_, origin_sub_, drive_ack_;
    local_nav::RecoveryConfig recovery_options_;
    local_nav::LocalRecovery recovery_;
    std::string recovery_detail_;
    std::string navigation_state_{"idle"};
    local_nav::Config config_;
    local_nav::HeadingTolerance heading_;
    Clock::time_point heading_at_{};
    std::optional<Pose> pose_,goal_;
    Clock::time_point pose_at_{};
    Map::ConstSharedPtr map_;
    rclcpp::Publisher<geometry_msgs::msg::Twist>::SharedPtr cmd_;
    rclcpp::Publisher<std_msgs::msg::String>::SharedPtr status_;
    rclcpp::Subscription<ros2_tools::msg::LidarPose>::SharedPtr pose_sub_;
    rclcpp::Subscription<Map>::SharedPtr map_sub_;
    rclcpp::Subscription<Goal>::SharedPtr goal_sub_;
    rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr cancel_sub_;
    rclcpp::TimerBase::SharedPtr timer_;
};

int main(int argc,char** argv) {
    rclcpp::init(argc,argv);
    rclcpp::spin(std::make_shared<NavigationPreview>());
    rclcpp::shutdown();
}
