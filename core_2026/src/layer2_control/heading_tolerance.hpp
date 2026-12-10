#pragma once
#include <algorithm>
#include <cmath>
#include <stdexcept>
namespace local_nav {
// Stateful Schmitt trigger with bounded angular acceleration for nominal driving.
// Obstacle checks and emergency zero commands remain outside this controller.
class HeadingTolerance {
public:
    double start_deg{40.}, stop_deg{20.}, gain{.4}, angular_accel{.3};
    void validate() const {
        if (!std::isfinite(start_deg)||!std::isfinite(stop_deg)||!std::isfinite(gain)||
            !std::isfinite(angular_accel)||start_deg<.5||start_deg>90||
            stop_deg<0||stop_deg>=start_deg||gain<.05||gain>2||
            angular_accel<.05||angular_accel>2) throw std::invalid_argument("invalid heading tolerance");
    }
    void reset() {correcting_=false;rate_=0.;}
    double update(double error, double dt, double maximum) {
        if (!std::isfinite(error)||!std::isfinite(dt)||dt<0||
            !std::isfinite(maximum)||maximum<=0) {reset();return 0.;}
        const double unit=std::acos(-1.)/180.;
        error=std::remainder(error,2.*std::acos(-1.));
        if (std::abs(error)<=stop_deg*unit) correcting_=false;
        else if (std::abs(error)>=start_deg*unit) correcting_=true;
        if (!correcting_) {rate_=0.;return 0.;}
        const double desired=std::clamp(gain*(error-std::copysign(stop_deg*unit,error)),-maximum,maximum);
        const double step=angular_accel*std::clamp(dt,0.,.25);
        rate_=std::clamp(desired,rate_-step,rate_+step);
        return rate_;
    }
    bool correcting() const {return correcting_;}
private:
    bool correcting_{false};
    double rate_{0};
};
}
