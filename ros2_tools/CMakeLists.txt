cmake_minimum_required(VERSION 3.8)
project(ros2_tools)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# RoboStack 不设置 LD_LIBRARY_PATH；生成的消息库也需要自己的间接依赖搜索路径。
if(DEFINED ENV{CONDA_PREFIX})
  list(APPEND CMAKE_INSTALL_RPATH "$ENV{CONDA_PREFIX}/lib" "${CMAKE_INSTALL_PREFIX}/lib")
endif()

if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(std_msgs REQUIRED)
find_package(rosidl_default_generators REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(tf2 REQUIRED)
find_package(tf2_ros REQUIRED)
find_package(tf2_geometry_msgs REQUIRED)
find_package(nav_msgs REQUIRED)
find_package(sensor_msgs REQUIRED)

# ── 可选依赖 ──────────────────────────────────────────────────────
# OpenCV / cv_bridge / realsense2 只被 ground_camera_node 和 d435_node 使用。
# 本机（NanoPi M5，JXG 机器狗）不需要这两个节点，且 RoboStack aarch64 上没有
# realsense2 包。改为 QUIET：缺失时跳过对应目标，而不是让整个包 configure 失败。
# 依赖齐全的机器上行为与上游完全一致。
find_package(OpenCV QUIET)
find_package(cv_bridge QUIET)
find_package(realsense2 QUIET)

rosidl_generate_interfaces(${PROJECT_NAME}
  "msg/LidarPose.msg"
  "msg/LocalSafetyMap.msg"
  DEPENDENCIES std_msgs nav_msgs
)
ament_export_dependencies(rosidl_default_runtime)

# ── 必需目标 ──────────────────────────────────────────────────────
add_executable(lidar_data_node src/lidar_data_node.cpp)
add_executable(lidar_to_px4_bridge src/lidar_to_px4_bridge.cpp)

# ── 可选目标（缺依赖就跳过）────────────────────────────────────────
if(OpenCV_FOUND AND cv_bridge_FOUND)
  add_executable(ground_camera_node src/ground_camera_node.cpp)
  ament_target_dependencies(ground_camera_node rclcpp sensor_msgs OpenCV cv_bridge)
else()
  message(STATUS "ros2_tools: 缺 OpenCV/cv_bridge，跳过 ground_camera_node")
endif()

if(OpenCV_FOUND AND cv_bridge_FOUND AND realsense2_FOUND)
  add_executable(d435_node src/d435_node.cpp)
  target_include_directories(d435_node PRIVATE ${realsense2_INCLUDE_DIRS})
  target_link_libraries(d435_node ${realsense2_LIBRARY})
  ament_target_dependencies(d435_node rclcpp sensor_msgs OpenCV cv_bridge realsense2)
else()
  message(STATUS "ros2_tools: 缺 realsense2，跳过 d435_node")
endif()

target_include_directories(lidar_data_node PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
rosidl_get_typesupport_target(cpp_typesupport_target ${PROJECT_NAME} "rosidl_typesupport_cpp")
target_link_libraries(lidar_data_node ${cpp_typesupport_target})

ament_target_dependencies(lidar_data_node rclcpp std_msgs geometry_msgs tf2 tf2_geometry_msgs nav_msgs)
ament_target_dependencies(lidar_to_px4_bridge rclcpp geometry_msgs nav_msgs)

add_executable(local_obstacle_node src/local_obstacle_node.cpp)
target_include_directories(local_obstacle_node PRIVATE include $ENV{CONDA_PREFIX}/include)
target_link_libraries(local_obstacle_node ${cpp_typesupport_target})
ament_target_dependencies(local_obstacle_node
  rclcpp std_msgs nav_msgs sensor_msgs geometry_msgs tf2 tf2_ros tf2_geometry_msgs)
add_executable(jt16_navigation_preview src/jt16_navigation_preview.cpp)
target_include_directories(jt16_navigation_preview PRIVATE ../core_2026/src include $ENV{CONDA_PREFIX}/include)
target_link_libraries(jt16_navigation_preview ${cpp_typesupport_target})
ament_target_dependencies(jt16_navigation_preview rclcpp std_msgs nav_msgs geometry_msgs)

# v2.4-R12: pure-function regression test for the R11 map-readiness rejection.
# No ROS dependency, so it builds and runs standalone with plain g++ too.
add_executable(map_error_policy_selftest test/map_error_policy_selftest.cpp)
target_include_directories(map_error_policy_selftest PRIVATE include)

# v2.4-R18: pose-jump fault self-healing decision, also pure and ROS-free.
add_executable(pose_recovery_policy_selftest test/pose_recovery_policy_selftest.cpp)
target_include_directories(pose_recovery_policy_selftest PRIVATE include)

# v2.4-R19: cross-process timing test. Catches the race that R18's 19+11
# single-sided cases all missed: producer latches a jump, executor must wait
# for the self-heal verdict instead of failing in 100 ms.
add_executable(r19_cross_process_timing_selftest test/r19_cross_process_timing_selftest.cpp)
target_include_directories(r19_cross_process_timing_selftest PRIVATE include)

add_executable(local_safety_evidence_selftest test/local_safety_evidence_selftest.cpp)
target_include_directories(local_safety_evidence_selftest PRIVATE include)
add_executable(bounded_pose_buffer_selftest test/bounded_pose_buffer_selftest.cpp)
target_include_directories(bounded_pose_buffer_selftest PRIVATE include)
ament_target_dependencies(bounded_pose_buffer_selftest tf2)

if(BUILD_TESTING)
  find_package(ament_lint_auto REQUIRED)
  set(ament_cmake_copyright_FOUND TRUE)
  set(ament_cmake_cpplint_FOUND TRUE)
  ament_lint_auto_find_test_dependencies()
endif()

install(TARGETS lidar_data_node local_obstacle_node jt16_navigation_preview DESTINATION lib/${PROJECT_NAME})
install(TARGETS lidar_to_px4_bridge DESTINATION lib/${PROJECT_NAME})
# 注：上游此处重复 install 了一次 lidar_to_px4_bridge，已去掉（无功能影响）
if(TARGET ground_camera_node)
  install(TARGETS ground_camera_node DESTINATION lib/${PROJECT_NAME})
endif()
if(TARGET d435_node)
  install(TARGETS d435_node DESTINATION lib/${PROJECT_NAME})
endif()
install(DIRECTORY msg DESTINATION share/${PROJECT_NAME})

ament_package()
