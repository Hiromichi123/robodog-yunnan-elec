#pragma once
#include <cmath>
#include <array>

namespace local_safety {
// The ground robot's obstacle grid is SE(2): XY follows navigation, while
// classification height follows the calibrated chassis, never SLAM world Z.
inline std::array<double,3> planar_obstacle_point(double bx,double by,double bz,
        double nav_x,double nav_y,double nav_yaw) {
    const double co=std::cos(nav_yaw),si=std::sin(nav_yaw);
    return {{nav_x+co*bx-si*by,nav_y+si*bx+co*by,bz}};
}

inline bool sensor_return_in_range(double x, double y, double z, double minimum, double maximum) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    const double range = std::hypot(x, y, z);
    return range >= minimum && range <= maximum;
}
inline bool inside_self_box(double x, double y, double z, double half_length, double half_width,
                            double min_z, double max_z) {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
        std::abs(x) <= half_length && std::abs(y) <= half_width && z >= min_z && z <= max_z;
}
}
