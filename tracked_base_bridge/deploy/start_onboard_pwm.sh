#!/bin/bash
set -e
source /opt/ros/jazzy/setup.bash
source /home/jinjiao/ros2_ws/install/local_setup.bash
resolve_chip() {
    local expected="$1" chip
    for chip in /sys/class/pwm/pwmchip*; do
        if [ "$(basename "$(readlink -f "$chip/device")")" = "$expected" ]; then
            basename "$chip"
            return
        fi
    done
    echo "Missing PWM controller $expected" >&2
    return 1
}
throttle=$(resolve_chip 27331000.pwm)
steering=$(resolve_chip 2ade6000.pwm)
exec /usr/bin/python3 /home/jinjiao/ros2_ws/install/lib/tracked_base_bridge/tracked_base_bridge \
  --ros-args --params-file /home/jinjiao/ros2_ws/install/share/tracked_base_bridge/config/tracked_base.yaml \
  -p left_chip:="$throttle" -p right_chip:="$steering" \
  -p allow_hardware:=true -p mapping_confirmed:=true
