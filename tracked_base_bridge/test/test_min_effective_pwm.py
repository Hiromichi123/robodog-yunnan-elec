import pytest
from tracked_base_bridge.core import Mapping, Config

@pytest.mark.parametrize('inverted', [False, True])
def test_minimum_keeps_stop_and_full_scale(inverted):
    mapping = Mapping(reverse_us=1200, forward_us=1800,
                      inverted=inverted, min_effective_us=50)
    mapping.validate()
    assert mapping.pulse(0) == 1500
    assert mapping.pulse(.02) == 1500
    assert abs(mapping.pulse(.02001)-1500) == 50
    assert abs(mapping.pulse(-.02001)-1500) == 50
    assert abs(mapping.pulse(1)-1500) == 300
    assert abs(mapping.pulse(-1)-1500) == 300

@pytest.mark.parametrize('minimum', [-1, 301, 50.0, True])
def test_invalid_minimum(minimum):
    with pytest.raises(ValueError):
        Mapping(reverse_us=1200, forward_us=1800, min_effective_us=minimum).validate()

def test_small_turn_does_not_move_throttle():
    config = Config(drive_mode='rc_mixed', max_vx_mps=.7, max_wz_rps=2.5,
        left=Mapping(reverse_us=1200, forward_us=1800, min_effective_us=50),
        right=Mapping(reverse_us=1200, forward_us=1800, inverted=True, min_effective_us=50))
    assert config.mix(0, .29) == (1500, 1426)
    assert config.mix(0, 0) == (1500, 1500)


def test_speed_is_continuous_above_minimum():
    m = Mapping(reverse_us=1200, forward_us=1800, deadband=0, min_effective_us=50)
    assert m.pulse(0) == 1500
    assert m.pulse(.1) == 1575
    assert m.pulse(.5) == 1675
    assert m.pulse(-.5) == 1325
    assert m.pulse(1) == 1800
    assert m.pulse(.1) < m.pulse(.2) < m.pulse(.3)
