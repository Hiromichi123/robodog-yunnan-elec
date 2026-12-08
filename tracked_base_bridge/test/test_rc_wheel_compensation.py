"""RC mixed navigation must compensate wheel startup, not two independent axes."""
from dataclasses import replace
import math
import pytest
from tracked_base_bridge.core import Config,Mapping

def config(compensated=True):
    throttle=Mapping(1200,1500,1800,False,.02,50)
    return Config(max_vx_mps=.7,max_wz_rps=.7,drive_mode='rc_mixed',
                  left=throttle,right=replace(throttle,inverted=True),
                  rc_wheel_compensation=compensated)

def wheel_offsets(pulses):
    # Receiver polarity is inverted for steering: undo that before the mix.
    throttle=pulses[0]-1500
    steering=1500-pulses[1]
    return throttle-steering,throttle+steering

def test_small_heading_correction_does_not_cancel_inner_wheel():
    old=wheel_offsets(config(False).mix(.2,.17))
    new=wheel_offsets(config().mix(.2,.17))
    assert 0 < old[0] < 50
    assert new[0] >= 50 and new[1] > new[0]
    # Switching correction sign switches the faster wheel, not the stopped wheel.
    assert wheel_offsets(config().mix(.2,-.17)) == tuple(reversed(new))

@pytest.mark.parametrize('value',[-.7,-.4,-.2,-.02,0.,.02,.2,.4,.7])
def test_pure_throttle_and_pure_turn_keep_existing_mapping(value):
    new,old=config(),config(False)
    assert new.mix(value,0.)==old.mix(value,0.)
    assert new.mix(0.,value)==old.mix(0.,value)

@pytest.mark.parametrize('v,w',[(.2,.17),(.2,-.17),(-.2,.17),(-.2,-.17),(.7,.7),(.7,-.7),(0.,0.)])
def test_symmetric_bounded_receiver_mix(v,w):
    c=config()
    pulses=c.mix(v,w)
    assert all(1200<=p<=1800 for p in pulses)
    positive=wheel_offsets(pulses)
    negative=wheel_offsets(c.mix(-v,-w))
    assert all(a==-b for a,b in zip(positive,negative))
    assert all(abs(x)<=300 for x in positive)

def test_neutral_and_intentional_pivot():
    assert config().mix(0.,0.)==(1500,1500)
    left,right=wheel_offsets(config().mix(.2,.2))
    assert left==0 and right>=50

def test_zero_minimum_does_not_add_artificial_bias():
    c=config()
    c=replace(c,left=replace(c.left,min_effective_us=0),
              right=replace(c.right,min_effective_us=0))
    left,right=wheel_offsets(c.mix(.2,.17))
    assert 0<left<50 and right>left

def test_bad_compensation_flag_rejected():
    with pytest.raises(ValueError):
        replace(config(),rc_wheel_compensation='yes').validate()
