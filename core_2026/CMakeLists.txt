cmake_minimum_required(VERSION 3.8)
project(core_2026)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# ── 依赖 ──────────────────────────────────────────────────────
find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(rcl_interfaces REQUIRED)
find_package(std_srvs REQUIRED)
find_package(Threads REQUIRED)
find_package(std_msgs REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(nav_msgs REQUIRED)
find_package(ros2_tools REQUIRED)
find_package(messages REQUIRED)
# mavros_msgs 只被 quad_node / car_mission_node / test_max_curvature（无人机、小车）
# 使用；dog_node 不链接它。本机（NanoPi M5，JXG 机器狗）没有 mavros_msgs，
# 故改为 QUIET，缺失时只构建 dog_node。依赖齐全的机器上行为与上游一致。
find_package(mavros_msgs QUIET)

# ── RPATH（必须写在 add_executable 之前！）──────────────────────
# CMAKE_INSTALL_RPATH 只在 **创建目标时** 被读去初始化目标的 INSTALL_RPATH 属性，
# 写在 add_executable 之后就完全无效 —— 上游那句就踩了这个坑（它在文件末尾），
# 所以 /usr/local/lib 从来没进过 RUNPATH。
#
# 为什么必须显式写：RoboStack/conda 不设 LD_LIBRARY_PATH，库全靠 RUNPATH 找。
# 而 dog_node 用老式 ament_target_dependencies 链接，传递依赖（tracetools/rclcpp）
# 没有对应的链接目录，-DCMAKE_INSTALL_RPATH_USE_LINK_PATH=ON 收集不到，
# 结果就是运行时 `librclcpp.so: cannot open shared object file`（已实测）。
#
# 两条都要：conda 的 lib（rclcpp 等）+ 工作区 install/lib（messages / ros2_tools）。
if(DEFINED ENV{CONDA_PREFIX})
  set(CMAKE_INSTALL_RPATH "$ENV{CONDA_PREFIX}/lib" "${CMAKE_INSTALL_PREFIX}/lib")
else()
  set(CMAKE_INSTALL_RPATH /usr/local/lib)
endif()

# ── 源文件 ────────────────────────────────────────────────────
set(SOURCES
  src/layer1_hal/drone_hal.cpp
  src/layer2_control/pid_controller.cpp
  src/layer2_control/flight_controller.cpp
  src/layer3_mission/mission_executor.cpp
  src/layer4_system/drone_system.cpp
  src/main.cpp
)

set(CAR_MISSION_SOURCES
  src/layer3_mission/car_mission_executor.cpp
)

set(TEST_MAX_CURVATURE_SOURCES
  src/layer3_mission/test_max_curvature.cpp
)

# ── 机器狗源文件 ──────────────────────────────────────────
set(DOG_SOURCES
  src/layer1_hal/robot_dog_hal.cpp
  src/layer1_hal/goto_tuning.cpp
  src/layer1_hal/goto_persistence.cpp
  src/layer1_hal/local_safety.cpp
  src/layer2_control/pid_controller.cpp
  src/layer2_control/flight_controller.cpp
  src/layer3_mission/mission_executor.cpp
  src/layer3_mission/dog_mission_executor.cpp
  src/layer3_mission/mission_plan.cpp
  src/layer3_mission/mission_channel.cpp
  src/layer3_mission/dog_plan_executor.cpp
  src/layer4_system/dog_system.cpp
  src/main_dog.cpp
)

# ── 机器狗目标（本机唯一需要构建的）────────────────────────────
add_executable(dog_node ${DOG_SOURCES})

target_include_directories(dog_node PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
  $<INSTALL_INTERFACE:include>
)

ament_target_dependencies(dog_node
  rcl_interfaces
  std_srvs
  rclcpp
  geometry_msgs
  nav_msgs
  std_msgs
  ros2_tools
  messages
)

add_executable(safe_getdown_selftest
  test/safe_getdown_selftest.cpp
  src/layer1_hal/robot_dog_hal.cpp
  src/layer1_hal/goto_tuning.cpp
  src/layer1_hal/goto_persistence.cpp
  src/layer1_hal/local_safety.cpp)
target_include_directories(safe_getdown_selftest PRIVATE src $ENV{CONDA_PREFIX}/include)
ament_target_dependencies(safe_getdown_selftest rclcpp rcl_interfaces std_srvs geometry_msgs nav_msgs std_msgs ros2_tools messages)

add_executable(takeoff_getdown_selftest test/takeoff_getdown_selftest.cpp)
target_include_directories(takeoff_getdown_selftest PRIVATE src $ENV{CONDA_PREFIX}/include)
install(TARGETS takeoff_getdown_selftest DESTINATION lib/${PROJECT_NAME})

# ── 任务书解析自测（不需要 ROS、不需要硬件）────────────────────
# 任务 JSON 是网页与狗之间的契约，而本包之前一个测试都没有。这个目标只链
# nlohmann + 标准库，所以**故意放在 mavros_msgs 那个 if 外面** ——
# test_max_curvature 就在里面，于是它在本机根本编不出来，别学它。
# 跑法：~/ros2_ws/build.sh --packages-select core_2026
#       ~/ros2_ws/build/core_2026/mission_plan_selftest
add_executable(mission_plan_selftest
  src/layer3_mission/mission_plan.cpp
  test/mission_plan_selftest.cpp
)
target_include_directories(mission_plan_selftest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  # nlohmann 在 conda 环境的 include 里。dog_node 是经 rclcpp 的 ament
  # include 间接拿到的，这个目标不依赖 ROS，得自己写清楚。
  $ENV{CONDA_PREFIX}/include
)
# 不 install：这是开发自测工具，不是运行时组件。
add_executable(local_safety_selftest test/local_safety_selftest.cpp src/layer1_hal/local_safety.cpp)
target_include_directories(local_safety_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
ament_target_dependencies(local_safety_selftest rclcpp rcl_interfaces ros2_tools std_msgs nav_msgs)
add_executable(local_recovery_selftest test/local_recovery_selftest.cpp)
target_include_directories(local_recovery_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# 振荡判定回归（v2.4-R13）。纯头文件，不依赖 ROS/硬件，必须有：
# R12 的 no_net_progress 判据曾因「跟上一窗口比」而被绕圈打穿，十轮预算要到
# 121s，永远追不上 75s 的 episode_timeout。这条用例把「约 60s 报
# stall_rounds_exhausted」和「合法绕障不误杀」两个方向都锁死。
add_executable(oscillation_selftest test/oscillation_selftest.cpp)
target_include_directories(oscillation_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(soft_buffer_selftest test/soft_buffer_selftest.cpp)
target_include_directories(soft_buffer_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(local_navigation_selftest test/local_navigation_selftest.cpp)
target_include_directories(local_navigation_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(goto_control_selftest test/goto_control_selftest.cpp)
target_include_directories(goto_control_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_executable(goto_config_selftest test/goto_config_selftest.cpp)
target_include_directories(goto_config_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(goto_config_selftest Threads::Threads)
add_executable(goto_tuning_selftest test/goto_tuning_selftest.cpp src/layer1_hal/goto_tuning.cpp src/layer1_hal/goto_persistence.cpp)
target_include_directories(goto_tuning_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
ament_target_dependencies(goto_tuning_selftest rclcpp rcl_interfaces std_srvs)
add_executable(goto_persistence_selftest test/goto_persistence_selftest.cpp src/layer1_hal/goto_persistence.cpp)
target_include_directories(goto_persistence_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src $ENV{CONDA_PREFIX}/include)

# ── 无人机 / 小车目标（需要 mavros_msgs，缺则整块跳过）──────────
if(mavros_msgs_FOUND)
  add_executable(quad_node ${SOURCES})
  add_executable(car_mission_node ${CAR_MISSION_SOURCES})
  add_executable(test_max_curvature ${TEST_MAX_CURVATURE_SOURCES})

  target_include_directories(quad_node PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
  )

  target_include_directories(car_mission_node PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
  )

  target_include_directories(test_max_curvature PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
  )

  ament_target_dependencies(quad_node
    rclcpp geometry_msgs nav_msgs std_msgs mavros_msgs ros2_tools messages)

  ament_target_dependencies(car_mission_node
    rclcpp geometry_msgs nav_msgs std_msgs mavros_msgs ros2_tools messages)

  ament_target_dependencies(test_max_curvature
    rclcpp geometry_msgs nav_msgs std_msgs mavros_msgs ros2_tools messages)
else()
  message(STATUS "core_2026: 缺 mavros_msgs，只构建 dog_node（跳过 quad_node / car_mission_node / test_max_curvature）")
endif()

# ── 安装 ──────────────────────────────────────────────────────
# 注：RPATH 在文件开头设置（必须早于 add_executable），见上方注释。
install(TARGETS dog_node DESTINATION lib/${PROJECT_NAME})
if(mavros_msgs_FOUND)
  install(TARGETS quad_node car_mission_node test_max_curvature DESTINATION lib/${PROJECT_NAME})
endif()
# 假 /lidar_data（无雷达台架联调，见 scripts/fake_lidar_data.py 的注释）。
# RENAME 去掉 .py：装出来是 lib/core_2026/fake_lidar_data，和别的节点一样用短名。
install(PROGRAMS scripts/fake_lidar_data.py
        DESTINATION lib/${PROJECT_NAME}
        RENAME fake_lidar_data)
# Project-owned rosbridge spin recovery; keep the installed upstream environment unchanged.
install(PROGRAMS scripts/rosbridge_guarded.py DESTINATION lib/${PROJECT_NAME} RENAME rosbridge_websocket)
install(FILES scripts/rosbridge_spin_guard.py DESTINATION lib/${PROJECT_NAME})
install(DIRECTORY launch/ DESTINATION share/${PROJECT_NAME}/)
install(FILES scripts/safety_config.py DESTINATION share/${PROJECT_NAME})
install(PROGRAMS scripts/start_local_safety.py DESTINATION lib/${PROJECT_NAME})

ament_package()

install(PROGRAMS scripts/drone_preset_bridge.py DESTINATION lib/${PROJECT_NAME})
install(PROGRAMS scripts/takeoff_thrust_receiver.py scripts/start_takeoff_receiver.sh
        DESTINATION lib/${PROJECT_NAME})
