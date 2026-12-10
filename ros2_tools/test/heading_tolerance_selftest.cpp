#include <cassert>
#include <cmath>
#include <limits>
#include "layer2_control/heading_tolerance.hpp"
int main(){
 const double rad=std::acos(-1.)/180.;
 local_nav::HeadingTolerance h;h.validate();
 h.start_deg=8.;h.stop_deg=4.;h.validate();
 // Noise about straight ahead must not cause alternating steering.
 for(int i=0;i<100;i++)assert(h.update((i%2?1:-1)*7.*rad,.1,.25)==0.);
 assert(!h.correcting());
 auto w=h.update(9*rad,.1,.25);assert(w>0&&w<=.03+1e-9);
 assert(h.correcting());assert(h.update(6*rad,.1,.25)>0.);
 assert(h.update(3*rad,.1,.25)==0.);assert(!h.correcting());
 assert(h.update(7.5*rad,.1,.25)==0.);
 assert(h.update(-9*rad,.1,.25)<0.);
 h.reset();double previous=0;
 for(int i=0;i<40;i++){
  w=h.update(50*rad,.1,.25);assert(std::abs(w-previous)<=.03+1e-9);assert(w<=.25);previous=w;
 }
 for(int i=0;i<40;i++){
  w=h.update(-50*rad,.1,.25);assert(std::abs(w-previous)<=.03+1e-9);assert(w>=-.25);previous=w;
 }
 assert(h.update(0,.1,.25)==0.); // Immediate neutral at tolerance, no delayed stop.
 assert(h.update(std::numeric_limits<double>::quiet_NaN(),.1,.25)==0.);
 h.reset();h.start_deg=40.;h.stop_deg=20.;h.validate();
 assert(h.update(39*rad,.1,.25)==0.);
 assert(h.update(41*rad,.1,.25)>0.);
 assert(h.update(30*rad,.1,.25)>0.);
 assert(h.update(19*rad,.1,.25)==0.);
 h.stop_deg=h.start_deg;
 bool rejected=false;try{h.validate();}catch(const std::invalid_argument&){rejected=true;}assert(rejected);
}
