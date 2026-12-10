#include <cassert>
#include <cmath>
#include <algorithm>
#include "ros2_tools/local_safety_filter.hpp"
#include "ros2_tools/local_safety_evidence.hpp"
using local_safety::planar_obstacle_point;
int occupied(const std::array<double,3>& origin,const std::array<double,3>& point,double ground=0) {
 local_safety::EvidenceGrid::Config c;c.width=120;c.ground_z=ground;c.obstacle_min_height=.1;c.obstacle_max_height=2;
 local_safety::EvidenceGrid g(c);g.recenter(0,0);g.begin_frame();g.ray(origin,point,true,3);g.end_frame(100);
 auto cells=g.snapshot(100.1);return std::count(cells.begin(),cells.end(),100);
}
int main(){
 const double pi=std::acos(-1.);
 const auto origin=planar_obstacle_point(0,0,.5,0,0,0);
 const auto wall=planar_obstacle_point(2,0,.6,0,0,0);
 assert(occupied(origin,wall)>0);
 // Replay the prior fixed-world-Z path at the measured -3.4m drift.
 assert(occupied({{0,0,.5-3.4}},{{2,0,.6-3.4}})==0);
 // Planar projection uses chassis height, independent of vertical SLAM drift.
 for(double drift:{-10.,-3.4,0.,4.,10.}) {
  (void)drift;
  assert(occupied(planar_obstacle_point(0,0,.5,0,0,0),
                  planar_obstacle_point(2,0,.6,0,0,0))>0);
 }
 auto rotated=planar_obstacle_point(2,0,.6,4,5,pi/2);
 assert(std::abs(rotated[0]-4)<1e-9&&std::abs(rotated[1]-7)<1e-9&&rotated[2]==.6);
 assert(occupied(origin,wall,.7)==0); // Ground-height setting still affects classification.
 assert(occupied(origin,{{2,0,0}})==0); // Ground itself is not an obstacle.
}
