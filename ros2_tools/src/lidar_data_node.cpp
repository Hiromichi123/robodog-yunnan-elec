/*
 * 功能:
 * 订阅里程计数据（实机或仿真），处理后发布雷达位姿信息
 * 兼容PointLIO里程计消息格式
 * 发布消息类型: ros2_tools::msg::LidarPose
 * 订阅消息类型: nav_msgs::msg::Odometry
 *              std_msgs::msg::Empty  /lidar_data/reset_origin（网页「SLAM 清 0」：
 *              把当前位置设为新的导航原点；下一帧里程计生效）
 * 配置参数:
 * - use_simulation (bool): 是否使用仿真里程计，默认true
 * - simulation_odom_topic (string): 仿真里程计话题，默认"/absolute_pose"
 * - real_robot_odom_topic (string): 实机里程计话题，默认"/aft_mapped_to_init"
 */
#include <cmath>
#include "ros2_tools/navigation_frame.hpp"
#include <chrono>
#include <sstream>
#include <iomanip>
#include <random>
#include <std_msgs/msg/empty.hpp>
#include <std_msgs/msg/string.hpp>
#include <geometry_msgs/msg/pose_stamped.hpp>
#include <nav_msgs/msg/odometry.hpp>
#include <rclcpp/rclcpp.hpp>
#include <tf2/LinearMath/Quaternion.h>
#include <tf2_geometry_msgs/tf2_geometry_msgs.hpp>

#include "ros2_tools/msg/lidar_pose.hpp"

class LidarDataNode : public rclcpp::Node {
public:
    LidarDataNode() : Node("lidar_data_node") {
        // Even identical numerical startup origins must identify a new process.
        std::random_device random;
        std::ostringstream session;
        session << std::hex << std::chrono::system_clock::now().time_since_epoch().count()
                << '-' << random() << random();
        session_id_ = session.str();
        // 参数声明
        this->declare_parameter<bool>("use_simulation", false);
        this->declare_parameter<std::string>("simulation_odom_topic", "/absolute_pose");
        this->declare_parameter<std::string>("real_robot_odom_topic", "/aft_mapped_to_init");
        // ── 雷达安装变换（车体系 -> 雷达系）──────────────────────────
        // 实机：雷达朝前下方 45°、位于 base_link 正前 0.286m（实测 286mm）。
        // Point-LIO 输出的位姿是雷达(body)系的，这里换算到车体系，
        // 否则静止时 pitch 会读到 45°，且 yaw 是关于倾斜轴的、不等于车体朝向。
        this->declare_parameter<bool>("apply_mount_transform", true);
        this->declare_parameter<double>("mount_x", 0.286);
        this->declare_parameter<double>("mount_y", 0.0);
        this->declare_parameter<double>("mount_z", 0.0);
        this->declare_parameter<double>("mount_roll", 0.0);
        // 实机是**前向倒装 45°** —— 绕 y 轴 −135°（= 180° + 45°）。
        // 不是"朝前下方45°"（那是 +45°，实测对不上：原始姿态反推为 −139.3°，
        // 与 −135° 逐项吻合）。
        this->declare_parameter<double>("mount_pitch", -3.0 * M_PI / 4.0);
        // **2026-10-05 实测修正：mount_yaw 由 0 改成 π。**
        // 症状：goto 时狗沿车头走、上报位姿却反着跑（位移方向与上报 yaw 差
        // ≈180°），即上报的车头方向是物理车头的背面。也就是当初定的这个
        // 安装变换少了一个绕 base_link z 的 180°。
        // 这个 yaw **静态测不出来**：Point-LIO 的 camera_init 世界系 yaw 由
        // 启动时雷达姿态定，而雷达自己看不见绕 z 的安装角 —— 当年"静止姿态
        // 反推"那步把 yaw 假设成 0，是循环论证，这一项从来没被验过。
        // 注意：改的是**旋转整体**（位置会跟着转到真实的 base 原点），
        // 不是只给发布的 yaw 加 180 —— 那样位置和朝向会各说各话。
        this->declare_parameter<double>("mount_yaw", M_PI);
        this->declare_parameter<bool>("normalize_start_pose", true);
        // ── 方案1 v6：延迟锁原点（等 EKF 收敛；窗口均值 + 连续安静窗 + 米级跳变门）──
        this->declare_parameter<double>("origin_stable_s", 3.0);
        this->declare_parameter<double>("origin_pos_tol", 0.05);
        this->declare_parameter<double>("origin_yaw_tol_deg", 2.0);
        this->declare_parameter<double>("origin_jump_gate", 0.5);
        this->declare_parameter<double>("origin_yaw_jump_deg", 10.0);
        this->declare_parameter<int>("origin_need_quiet", 2);
        this->declare_parameter<double>("origin_max_wait_s", 20.0);

        normalize_start_ = this->get_parameter("normalize_start_pose").as_bool();
        origin_stable_s_   = this->get_parameter("origin_stable_s").as_double();
        origin_pos_tol_    = this->get_parameter("origin_pos_tol").as_double();
        origin_yaw_tol_    = this->get_parameter("origin_yaw_tol_deg").as_double()
                             * std::acos(-1.0) / 180.0;
        origin_jump_gate_  = this->get_parameter("origin_jump_gate").as_double();
        origin_yaw_jump_tol_ = this->get_parameter("origin_yaw_jump_deg").as_double()
                             * std::acos(-1.0) / 180.0;
        origin_need_quiet_ = this->get_parameter("origin_need_quiet").as_int();
        origin_max_wait_s_ = this->get_parameter("origin_max_wait_s").as_double();
        if (!std::isfinite(origin_stable_s_) || origin_stable_s_ < 0.5 ||
            origin_stable_s_ > 30.0) origin_stable_s_ = 3.0;
        if (!std::isfinite(origin_jump_gate_) || origin_jump_gate_ < 0.05 ||
            origin_jump_gate_ > 5.0) origin_jump_gate_ = 0.5;
        if (!std::isfinite(origin_yaw_jump_tol_) || origin_yaw_jump_tol_ < 0.01 ||
            origin_yaw_jump_tol_ > 1.0) origin_yaw_jump_tol_ = 10.0 * std::acos(-1.0) / 180.0;
        if (origin_need_quiet_ < 1 || origin_need_quiet_ > 10) origin_need_quiet_ = 2;
        if (!std::isfinite(origin_pos_tol_) || origin_pos_tol_ < 0.005 ||
            origin_pos_tol_ > 1.0) origin_pos_tol_ = 0.05;
        if (!std::isfinite(origin_yaw_tol_) || origin_yaw_tol_ < 0.001 ||
            origin_yaw_tol_ > 1.0) origin_yaw_tol_ = 2.0 * std::acos(-1.0) / 180.0;
        if (!std::isfinite(origin_max_wait_s_) || origin_max_wait_s_ < 1.0 ||
            origin_max_wait_s_ > 600.0) origin_max_wait_s_ = 20.0;

        // 获取参数值
        using_gazebo_ = this->get_parameter("use_simulation").as_bool();
        std::string sim_topic = this->get_parameter("simulation_odom_topic").as_string();
        std::string real_topic = this->get_parameter("real_robot_odom_topic").as_string();
        apply_mount_ = this->get_parameter("apply_mount_transform").as_bool();
        mount_x_ = this->get_parameter("mount_x").as_double();
        mount_y_ = this->get_parameter("mount_y").as_double();
        mount_z_ = this->get_parameter("mount_z").as_double();
        mount_roll_  = this->get_parameter("mount_roll").as_double();
        mount_pitch_ = this->get_parameter("mount_pitch").as_double();
        mount_yaw_   = this->get_parameter("mount_yaw").as_double();
        if (apply_mount_) {
            RCLCPP_INFO(this->get_logger(),
                "安装变换已启用: 平移(%.3f, %.3f, %.3f) rpy(%.1f°, %.1f°, %.1f°)",
                mount_x_, mount_y_, mount_z_,
                mount_roll_ * 180.0 / M_PI, mount_pitch_ * 180.0 / M_PI,
                mount_yaw_ * 180.0 / M_PI);
        }
        
        // 设置QoS，某些情况下
        //rclcpp::QoS qos_profile = rclcpp::QoS(rclcpp::KeepLast(10)).best_effort();

        // 雷达数据发布
        lidar_pub = this->create_publisher<ros2_tools::msg::LidarPose>("lidar_data", 10);
        RCLCPP_INFO(this->get_logger(), "创建发布 lidar_data");
        world_pub_ = this->create_publisher<ros2_tools::msg::LidarPose>("lidar_data_world", 10);
        origin_pub_ = this->create_publisher<std_msgs::msg::String>(
            "navigation_origin", rclcpp::QoS(1).reliable().transient_local());
        origin_timer_ = this->create_wall_timer(std::chrono::seconds(1), [this]() {
            if (origin_ready_) publishOrigin();
        });

        const auto topic = using_gazebo_ ? sim_topic : real_topic;
        odom_sub = this->create_subscription<nav_msgs::msg::Odometry>(
            topic, 10, [this](const nav_msgs::msg::Odometry::SharedPtr msg) { odomCallback(msg); });
        RCLCPP_INFO(this->get_logger(), "里程计订阅: %s", topic.c_str());

        // 网页「SLAM 清 0」：不重启 SLAM，只把**下一帧**的当前位姿设为新原点。
        // 与启动时 normalize_start_pose 同一套逻辑，/navigation_origin 会随后重发。
        // ⚠️ dog_node 用的是同一条 /lidar_data：位姿会瞬间跳变，只应在狗静止、
        // 没有任务执行时触发（网页端已加确认）。
        reset_sub_ = this->create_subscription<std_msgs::msg::Empty>(
            "lidar_data/reset_origin", 10,
            [this](const std_msgs::msg::Empty::SharedPtr) {
                normalize_start_ = true;
                origin_ready_ = false;
                origin_waiting_ = false;
                origin_prev_mean_valid_ = false;   // 修订：清 0 时一并复位窗口参照
                origin_win_n_ = 0;
                origin_sum_x_ = origin_sum_y_ = origin_sum_yaw_ = 0.0;
                origin_quiet_wins_ = 0;
                // ★ 清 0 是**显式人工指令**（map_invalid 自愈依赖它），必须
                //   立刻生效：不能走「等 EKF 收敛 9s + 冻结发布」那条路，
                //   否则清 0 变成「清完 9 秒内车不能动、还看不到位姿」。
                //   此时栈已跑很久、EKF 早已收敛且车静止，直接锁是安全的。
                origin_force_immediate_ = true;
                RCLCPP_WARN(this->get_logger(),
                    "收到清 0 请求: 下一帧位姿将立即设为新的导航原点");
            });
    }

    // 兼容版odom回调
    void odomCallback(const nav_msgs::msg::Odometry::SharedPtr msg) {
        msgDispose(msg->pose.pose);
    }

    // 处理并发布LidarPose消息
    void msgDispose(const geometry_msgs::msg::Pose &pose) {
        // 提取位置和姿态
        double x = pose.position.x;
        double y = pose.position.y;
        double z = pose.position.z;
        tf2::Quaternion q(pose.orientation.x, pose.orientation.y,
                        pose.orientation.z, pose.orientation.w);
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
            !std::isfinite(q.x()) || !std::isfinite(q.y()) || !std::isfinite(q.z()) ||
            !std::isfinite(q.w()) || !std::isfinite(q.length2()) || q.length2() < 1e-12) return;
        q.normalize();
        tf2::Matrix3x3 m(q);
        double roll, pitch, yaw;
        m.getRPY(roll, pitch, yaw);

        if (apply_mount_) {
            // Point-LIO 给的是 T_world_lidar（body 系）。要车体系：
            //     T_world_base = T_world_lidar * T_base_lidar^-1
            // 其中 T_base_lidar 就是安装变换。
            tf2::Transform T_world_lidar;
            T_world_lidar.setOrigin(tf2::Vector3(x, y, z));
            T_world_lidar.setRotation(q);

            tf2::Transform T_base_lidar;
            T_base_lidar.setOrigin(tf2::Vector3(mount_x_, mount_y_, mount_z_));
            tf2::Quaternion q_mount;
            q_mount.setRPY(mount_roll_, mount_pitch_, mount_yaw_);
            T_base_lidar.setRotation(q_mount);

            const tf2::Transform T_world_base = T_world_lidar * T_base_lidar.inverse();
            const tf2::Vector3 o = T_world_base.getOrigin();
            tf2::Matrix3x3 mb(T_world_base.getRotation());
            x = o.x(); y = o.y(); z = o.z();
            q = T_world_base.getRotation();
            mb.getRPY(roll, pitch, yaw);
        }

        ros2_tools::msg::LidarPose world;
        world.x=x; world.y=y; world.z=z;
        world.roll=roll; world.pitch=pitch; world.yaw=yaw;
        world_pub_->publish(world);
        // ── 方案1 v6：延迟锁原点 ──────────────────────────────────────
        // P0 修复（2026-12-10）：等待期间**不得直接 return 掉发布**。原实现
        // 未锁原点就整函数 return，导致 /lidar_data 停发、下游报 pose_stale，
        // 把「等收敛」变成新故障。
        // 但也不能原样转发原始位姿：EKF 收敛跳 14.7m 时下游会先见 +14.7m、
        // 锁定后再 −14.7m，两次人为跳变会污染 local_obstacle 的栅格。
        // 采用**冻结发布**：等待期把位姿固定在临时原点（≈0）持续以正常频率
        // 发布（下游不 stale），锁定后真实位姿相对新原点同样≈0 → 全程连续。
        // 真实位姿照旧写日志，ops 仍能看到 SLAM 的实际行为。
        // ── 清 0（reset_origin）：显式人工指令，跳过等待直接锁 ────────────
        // 放在等待块之前，锁完自然落入下面的正常归一化发布路径。
        if (!origin_ready_ && origin_force_immediate_) {
            origin_force_immediate_ = false;
            x0_   = normalize_start_ ? x   : 0;
            y0_   = normalize_start_ ? y   : 0;
            z0_   = normalize_start_ ? z   : 0;
            yaw0_ = normalize_start_ ? yaw : 0;
            origin_ready_ = true; origin_waiting_ = false;
            publishOrigin();
            RCLCPP_WARN(this->get_logger(),
                "清 0：导航原点立即设为 (%.3f, %.3f) yaw=%.2f deg",
                x0_, y0_, yaw0_*180/M_PI);
        }
        if (!origin_ready_) {
            const double now_s = this->now().seconds();
            auto wrap = [](double a) {
                a = std::fmod(a + M_PI, 2.0 * M_PI);
                if (a < 0) a += 2.0 * M_PI;
                return a - M_PI;
            };
            if (!origin_waiting_) {
                origin_waiting_         = true;
                origin_wait_start_      = now_s;
                origin_stable_since_    = now_s;
                origin_win_start_       = now_s;
                origin_sum_x_ = origin_sum_y_ = origin_sum_yaw_ = 0.0;
                origin_win_n_           = 0;
                origin_prev_mean_valid_ = false;
                origin_quiet_wins_      = 0;
                // ★ 临时原点：等待期先用第一帧当原点，让 /lidar_data 从第一帧
                //   起就是「相对原点」的连续坐标（而不是原始 SLAM 绝对值）。
                //   锁定成功后再把原点微调到稳定窗口均值 —— 两者只差噪声量级
                //   （实测量级 10cm 内），不会给下游制造米级跳变。
                x0_   = normalize_start_ ? x    : 0;
                y0_   = normalize_start_ ? y    : 0;
                z0_   = normalize_start_ ? z    : 0;
                yaw0_ = normalize_start_ ? yaw  : 0;
                RCLCPP_WARN(this->get_logger(),
                    "等待 EKF 收敛后锁定导航原点（%.1fs 窗口均值，需连续 %d 个安静窗口"
                    "（位移漂移 <%.0fmm、yaw <%.0f° 视为安静），最长等 %.1fs）",
                    origin_stable_s_, origin_need_quiet_,
                    origin_jump_gate_*1000.0,
                    origin_yaw_jump_tol_*180.0/M_PI, origin_max_wait_s_);
            } else {
                // 判据 v6（2026-12-10 定型，依据实测数据选定）：
                //   1) 用「窗口均值」而非逐帧比 —— 静止时单帧 x 极差 117mm 会
                //      让逐帧计时器每帧重置，3s 窗口永远不成立（达标率 1%）；
                //      相邻 3s 窗口均值差最大仅 37mm，区分度好。
                //   2) 「安静」= 相邻窗口均值差 <= origin_jump_gate_(0.5m)。
                //      0.5m 远大于 117mm 噪声、远小于 14.7m 灾难，中间余量足。
                //      慢漂移（10~50mm/s）也落在安静区内 —— 启动瞬间车静止，
                //      慢漂不是真实场景，不必为它牺牲锁定速度。
                //   3) 必须**连续** origin_need_quiet_(2) 个窗口安静才锁。
                //      只数 1 个窗口会在「跳变发生在窗口边界之后」时提前锁定
                //      （实测 win2/need2 在 14.7m@7.5s、@9.0s 两个场景下都锁在
                //      跳变之前，误差 14.7m）；连续 2 个窗口在全部跳变时序下都
                //      锁在跳变之后（6/6 通过）。
                origin_sum_x_   += x;
                origin_sum_y_   += y;
                origin_sum_yaw_ += yaw;
                ++origin_win_n_;
                if ((now_s - origin_win_start_) >= origin_stable_s_ && origin_win_n_ >= 5) {
                    const double n = static_cast<double>(origin_win_n_);
                    const double mx   = origin_sum_x_ / n;
                    const double my   = origin_sum_y_ / n;
                    const double myaw = origin_sum_yaw_ / n;
                    if (!origin_prev_mean_valid_) {
                        origin_quiet_wins_ = 0;   // 第一个窗口没有参照物
                    } else {
                        const double dpos = std::hypot(mx - origin_prev_mean_x_,
                                                       my - origin_prev_mean_y_);
                        const double dyaw = std::fabs(wrap(myaw - origin_prev_mean_yaw_));
                        const bool quiet = (dpos <= origin_jump_gate_ &&
                                            dyaw <= origin_yaw_jump_tol_);
                        if (quiet) {
                            ++origin_quiet_wins_;
                        } else {
                            origin_quiet_wins_ = 0;   // 检出跳变 → 安静链清零
                        }
                        RCLCPP_INFO(this->get_logger(),
                            "原点窗口: 均值漂移 %.1fmm/%.2f° -> %s（安静窗 %d/%d）",
                            dpos*1000.0, dyaw*180.0/M_PI,
                            quiet ? "安静" : "检出跳变，重新累计",
                            origin_quiet_wins_, origin_need_quiet_);
                    }
                    origin_prev_mean_x_   = mx;
                    origin_prev_mean_y_   = my;
                    origin_prev_mean_yaw_ = myaw;
                    origin_prev_mean_valid_ = true;
                    origin_sum_x_ = origin_sum_y_ = origin_sum_yaw_ = 0.0;
                    origin_win_n_ = 0;
                    origin_win_start_ = now_s;
                }
            }
            const bool stable_ok = (origin_quiet_wins_ >= origin_need_quiet_);
            const bool timeout   = (now_s - origin_wait_start_) >= origin_max_wait_s_;
            if (stable_ok || timeout) {
                // 锁定时用最近窗口的**均值**，不用单帧（单帧含 117mm 抖动）
                const double lx   = origin_prev_mean_valid_ ? origin_prev_mean_x_   : x;
                const double ly   = origin_prev_mean_valid_ ? origin_prev_mean_y_   : y;
                const double lyaw = origin_prev_mean_valid_ ? origin_prev_mean_yaw_ : yaw;
                x0_   = normalize_start_ ? lx : 0;
                y0_   = normalize_start_ ? ly : 0;
                z0_   = normalize_start_ ? z  : 0;
                yaw0_ = normalize_start_ ? lyaw : 0;
                origin_ready_ = true; origin_waiting_ = false;
                publishOrigin();
                if (timeout && !stable_ok)
                    RCLCPP_WARN(this->get_logger(),
                        "等待 EKF 收敛超时(%.1fs)，强制锁定；此原点可能不准"
                        "（安静窗仅 %d/%d）", origin_max_wait_s_,
                        origin_quiet_wins_, origin_need_quiet_);
                RCLCPP_INFO(this->get_logger(),
                    "导航原点: (%.3f, %.3f, %.3f), yaw=%.2f deg（等待 %.1fs，%s）",
                    x0_, y0_, z0_, yaw0_*180/M_PI, now_s-origin_wait_start_,
                    stable_ok ? "已收敛" : "超时兜底");
            } else {
                // 未锁定：**冻结发布**在临时原点（≈0），频率与真实一致，
                // 下游不 stale、也看不到 EKF 的米级跳变。
                auto wrap_pi_wait = [](double a) {
                    a = std::fmod(a + M_PI, 2.0 * M_PI);
                    if (a < 0) a += 2.0 * M_PI;
                    return a - M_PI;
                };
                lidar_pose.x = 0.0; lidar_pose.y = 0.0; lidar_pose.z = 0.0;
                tf2::Quaternion rot_w;
                rot_w.setRPY(0, 0, -yaw0_);
                double r_w, p_w, y_w;
                tf2::Matrix3x3(rot_w * q).getRPY(r_w, p_w, y_w);
                lidar_pose.roll  = wrap_pi_wait(r_w);
                lidar_pose.pitch = wrap_pi_wait(p_w);
                lidar_pose.yaw   = wrap_pi_wait(y_w);
                lidar_pub->publish(lidar_pose);
                RCLCPP_INFO_THROTTLE(this->get_logger(), *this->get_clock(), 2000,
                    "等待收敛中：发布冻结位姿(0,0)，SLAM 实际位姿 (%.2f, %.2f) yaw=%.1f°",
                    x, y, yaw*180.0/M_PI);
                return;   // 只跳过「锁定后段」，world/冻结位姿已发布
            }
        }
        const auto nav = world_to_navigation(x, y, z, x0_, y0_, z0_, yaw0_);
        x = nav[0]; y = nav[1]; z = nav[2];
        tf2::Quaternion rotation;
        rotation.setRPY(0,0,-yaw0_);
        tf2::Matrix3x3(rotation*q).getRPY(roll,pitch,yaw);

        // 归一化到 (-π, π]
        // 原为 [0, 2π)：副作用是"负零"会变成 2π —— 机器人水平静止时 pitch
        // 本应读 0，却读成 6.283，调 SLAM 时极易误判。改用 ROS 惯用的标准区间。
        // 消费端 RobotDogHAL 用 std::remainder 算角差，对区间不敏感。
        auto wrap_pi = [](double a) {
            a = std::fmod(a + M_PI, 2.0 * M_PI);
            if (a < 0) a += 2.0 * M_PI;
            return a - M_PI;
        };
        roll  = wrap_pi(roll);
        pitch = wrap_pi(pitch);
        yaw   = wrap_pi(yaw);

        // 填充并发布LidarPose消息
        lidar_pose.x = x;
        lidar_pose.y = y;
        lidar_pose.z = z;
        lidar_pose.roll = roll;
        lidar_pose.pitch = pitch;
        lidar_pose.yaw = yaw;

        lidar_pub->publish(lidar_pose);

        log(x, y, z, roll, pitch, yaw); // 低频打印日志
    }

    // 低频打印当前位姿日志
    void log(double x, double y, double z, double roll, double pitch, double yaw) {
        RCLCPP_INFO_THROTTLE(
            this->get_logger(),
            *this->get_clock(),
            5000, // 5秒打印一次
            "Position=(%.2f, %.2f, %.2f), Orientation=(%.2f, %.2f, %.2f) rad",
            x, y, z, roll, pitch, yaw);
    }

private:
    void publishOrigin() {
        std::ostringstream out;
        out << std::setprecision(17)
            << "{\"frame\":\"" << (normalize_start_ ? "startup_navigation" : "slam_world")
            << "\",\"session_id\":\"" << session_id_ << "\",\"x\":" << x0_ << ",\"y\":" << y0_
            << ",\"z\":" << z0_ << ",\"yaw\":" << yaw0_ << "}";
        std_msgs::msg::String msg; msg.data=out.str(); origin_pub_->publish(msg);
    }
    std::string session_id_;
    bool normalize_start_=true, origin_ready_=false;
    double origin_stable_s_{3.0}, origin_pos_tol_{0.05},
           origin_yaw_tol_{2.0*M_PI/180.0}, origin_max_wait_s_{20.0};
    // 方案1 v6：米级跳变门（安静窗判据）+ 连续安静窗计数
    double origin_jump_gate_{0.5};
    double origin_yaw_jump_tol_{10.0*M_PI/180.0};
    int    origin_need_quiet_{2};
    int    origin_quiet_wins_{0};
    bool   origin_force_immediate_{false};   // reset_origin 清 0 时跳过等待
    bool   origin_waiting_{false};
    double origin_wait_start_{0.0}, origin_stable_since_{0.0};
    // 方案1 修订：窗口均值累加器（替代逐帧参考点）
    double origin_win_start_{0.0};
    double origin_sum_x_{0.0}, origin_sum_y_{0.0}, origin_sum_yaw_{0.0};
    int    origin_win_n_{0};
    double origin_prev_mean_x_{0.0}, origin_prev_mean_y_{0.0}, origin_prev_mean_yaw_{0.0};
    bool   origin_prev_mean_valid_{false};
    double x0_=0, y0_=0, z0_=0, yaw0_=0;
    rclcpp::Publisher<ros2_tools::msg::LidarPose>::SharedPtr world_pub_;
    rclcpp::Publisher<std_msgs::msg::String>::SharedPtr origin_pub_;
    rclcpp::TimerBase::SharedPtr origin_timer_;
    bool using_gazebo_; // 仿真开关
    bool   apply_mount_ = true;   // 是否把位姿从雷达系换算到车体系
    double mount_x_ = 0.286, mount_y_ = 0.0, mount_z_ = 0.0;
    double mount_roll_ = 0.0, mount_pitch_ = -3.0 * M_PI / 4.0, mount_yaw_ = M_PI;
    
    rclcpp::Publisher<ros2_tools::msg::LidarPose>::SharedPtr lidar_pub;
    rclcpp::Subscription<nav_msgs::msg::Odometry>::SharedPtr odom_sub;
    rclcpp::Subscription<std_msgs::msg::Empty>::SharedPtr reset_sub_;
    rclcpp::Subscription<nav_msgs::msg::Odometry>::SharedPtr local_position_sub;

    ros2_tools::msg::LidarPose lidar_pose;
};

int main(int argc, char **argv) {
    rclcpp::init(argc, argv);
    auto node = std::make_shared<LidarDataNode>();
    RCLCPP_INFO(rclcpp::get_logger("rclcpp"), "Lidar_data_node started");
    rclcpp::spin(node);
    rclcpp::shutdown();
    return 0;
}