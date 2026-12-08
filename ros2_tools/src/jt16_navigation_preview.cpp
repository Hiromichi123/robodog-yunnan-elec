#include <chrono>
#include <memory>
#include <optional>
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
        unknown_is_free_ = declare_parameter("unknown_is_free", false);
        hardware_output_ = declare_parameter("hardware_output", false);
        if (hardware_output_ && !mission_mode_) throw std::invalid_argument("hardware requires mission mode");
        map_timeout_s_ = declare_parameter("map_timeout_s", 0.8);
        if (!std::isfinite(map_timeout_s_) || map_timeout_s_<0.1 || map_timeout_s_>1.0)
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
        turn_angle_deg_=declare_parameter("turn_in_place_angle_deg",30.0);
        map_wait_s_=declare_parameter("map_wait_s",2.0);
        clearance_wait_s_=declare_parameter("clearance_wait_s",5.0);
        if (!std::isfinite(turn_angle_deg_) || turn_angle_deg_<1 || turn_angle_deg_>90 ||
            !std::isfinite(map_wait_s_) || map_wait_s_<.2 || map_wait_s_>10 ||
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
                !pose_ || std::hypot(candidate.x-pose_->x, candidate.y-pose_->y)>5.0) {
                goal_.reset();
                return;
            }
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
    };

    bool active() const { return phase_ == "running" || phase_ == "waiting_confirm"; }

    const char* map_error() const {
        if (!pose_ || Clock::now()-pose_at_>std::chrono::duration<double>(map_timeout_s_)) return "pose_stale";
        if (!map_ || !map_->valid || map_->session_id.empty() ||
            map_->header.frame_id != "startup_navigation" ||
            map_->config_revision != "jt16-preview-v2") return "map_invalid";
        const auto age = (now()-rclcpp::Time(map_->header.stamp)).seconds();
        if (!std::isfinite(age) || age<-.05 || age>map_timeout_s_) return "map_stale";
        return nullptr;
    }

    local_nav::Grid grid() const {
        const auto& info = map_->grid.info;
        auto cells = map_->grid.data;
        // Explicit permissive policy applies only to the planner's copy.
        // Observed obstacles and the published observation grid stay intact.
        if (unknown_is_free_) std::replace(cells.begin(), cells.end(), int8_t{-1}, int8_t{0});
        return {info.resolution, info.origin.position.x, info.origin.position.y,
                static_cast<int>(info.width), static_cast<int>(info.height), std::move(cells), true};
    }

    local_nav::Command plan(bool final_yaw = false) const {
        if (!goal_) return {false, 0., 0., "waiting_for_goal"};
        if (auto error = map_error()) return {false, 0., 0., error};
        const double dx=goal_->x-pose_->x, dy=goal_->y-pose_->y;
        const double distance=std::hypot(dx,dy);
        if (distance<.20) {
            const double error = std::remainder(goal_->yaw-pose_->yaw, 2.*std::acos(-1.));
            if (!final_yaw || std::abs(error)<.12) return {true, 0., 0., "goal_reached"};
            return local_nav::select_command(grid(), *pose_, *goal_, 0.,
                std::clamp(.75*error,-config_.max_wz,config_.max_wz),config_);
        }
        const double angle=std::remainder(std::atan2(dy,dx)-pose_->yaw, 2.*std::acos(-1.));
        const double vx=std::abs(angle)>turn_angle_deg_*std::acos(-1.)/180. ? 0. : std::min(config_.max_vx,.55*distance);
        const double wz=std::clamp(.75*angle,-config_.max_wz,config_.max_wz);
        return local_nav::select_command(grid(),*pose_,*goal_,vx,wz,config_);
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
            if (raw.size() > 65536) throw std::invalid_argument("任务过长");
            const auto data = Json::parse(raw);
            name_ = data.at("name").get<std::string>();
            // Reuse saved waypoint coordinates directly in the current navigation frame.
            // A previous/missing navigation_session is not an execution gate.
            if (name_.empty() || name_.size() > 128 || data.at("version") != 1)
                throw std::invalid_argument("任务格式无效");
            const auto& entries = data.at("steps");
            if (!entries.is_array() || entries.empty() || entries.size() > 64)
                throw std::invalid_argument("任务须包含 1 至 64 步");
            std::vector<Step> validated;
            for (const auto& e : entries) {
                Step step{e.at("type").get<std::string>()};
                if (step.type == "goto" || step.type == "goto_pose") {
                    step.target = {e.at("x").get<double>(), e.at("y").get<double>(),
                                   step.type == "goto_pose" ? e.at("yaw").get<double>() : 0.};
                    step.seconds = e.at("goto_timeout_s").get<double>();
                    if (!local_nav::valid_pose(step.target) || step.seconds < 1 || step.seconds > 600)
                        throw std::invalid_argument("航点坐标或超时时间无效");
                } else if (step.type == "wait") {
                    step.seconds = e.at("duration_s").get<double>();
                    if (step.seconds < 0 || step.seconds > 600)
                        throw std::invalid_argument("等待时间无效");
                } else {
                    throw std::invalid_argument("仅支持到点、带航向到点和等待");
                }
                if (!std::isfinite(step.seconds)) throw std::invalid_argument("时间无效");
                validated.push_back(step);
            }
            if (auto error = map_error()) throw std::invalid_argument(error);
            if (!local_nav::valid_grid(grid())) throw std::invalid_argument("避障地图网格无效");
            const auto confirm = data.at("confirm").get<std::string>();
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
        if (confirm_each_ && steps_[index_].type != "wait") {
            phase_ = "waiting_confirm";
            detail_ = "确认驶向下一航点";
            emit_status();
        } else begin_step();
    }

    void begin_step() {
        recovery_ = local_nav::LocalRecovery{};
        navigation_state_ = "driving";
        phase_ = "running";
        step_at_ = Clock::now();
        detail_.clear();
        const auto& step = steps_[index_];
        if (step.type == "wait") return;
        if (auto error = map_error()) { finish("failed", error); return; }
        if (std::hypot(step.target.x-pose_->x, step.target.y-pose_->y)>5.) {
            finish("failed", "单段航点距离超过 5 米");
            return;
        }
        goal_ = step.target;
        emit_status();
    }

    void emit_status() {
        std_msgs::msg::String message;
        const auto elapsed = std::chrono::duration<double>(Clock::now()-step_at_).count();
        message.data = Json{{"phase",phase_},{"name",name_},{"index",std::min(index_+1,steps_.size())},
            {"total",steps_.size()},{"type",index_<steps_.size()?steps_[index_].type:""},
            {"elapsed_s",phase_=="running"?elapsed:0.},{"msg",detail_},{"prompt",detail_},
            {"mode",hardware_output_?"hardware":"simulation"},{"safety_mode","enforce"},{"unknown_is_free",unknown_is_free_},{"navigation_state",navigation_state_}}.dump();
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
        clearance_waiting_ = false;
        phase_ = phase;
        detail_ = reason;
        goal_.reset();
        recovery_ = local_nav::LocalRecovery{};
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
            const bool transient = why == "map_stale" || why == "pose_stale" ||
                (why == "map_invalid" && map_ &&
                 (map_->reason.find("stale") != std::string::npos ||
                  map_->reason.find("no_bounded_pose_interpolation") != std::string::npos));
            velocity();  // Never drive on stale observations, including while waiting.
            if (!transient) { finish("failed", error); return; }
            if (!map_waiting_) { map_waiting_ = true; map_wait_at_ = Clock::now(); }
            if (Clock::now()-map_wait_at_ >= std::chrono::duration<double>(map_wait_s_)) {
                finish("failed", "地图或定位持续过期: " + why); return;
            }
            navigation_state_ = "waiting_fresh_map";
            detail_ = "地图或定位暂时延迟，已停车等待更新";
            emit_status();
            return;
        }
        map_waiting_ = false;
        if (phase_ == "waiting_confirm") { velocity(); emit_status(); return; }
        const auto& step = steps_[index_];
        const double elapsed = std::chrono::duration<double>(Clock::now()-step_at_).count();
        if (step.type == "wait" || !goal_) {
            velocity();
            if (elapsed>=step.seconds) { ++index_; next_step(); }
        } else {
            if (elapsed>=step.seconds) { finish("failed", "航点超时"); return; }
            auto command = plan(step.type == "goto_pose");
            navigation_state_ = "driving";
            if (std::hypot(goal_->x-pose_->x, goal_->y-pose_->y) >= .20) {
                const auto current_grid = grid();
                const auto decision = recovery_.update(current_grid, current_grid, *pose_, *goal_,
                    config_, command, std::chrono::duration<double>(Clock::now().time_since_epoch()).count());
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
    double map_timeout_s_{0.8}, turn_angle_deg_{30}, map_wait_s_{2}, clearance_wait_s_{5};
    bool clearance_waiting_{false};
    Clock::time_point clearance_wait_at_{};
    bool map_waiting_{false};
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
    local_nav::LocalRecovery recovery_;
    std::string navigation_state_{"idle"};
    local_nav::Config config_;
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
