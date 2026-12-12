#include "../src/TrajectorySteps.h"
#include <cassert>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <vector>
struct Packet { int x,y; };
int main() {
    for (int groups : {2,4,6}) for (int sign : {-1,1}) {
        float curve[20] = {};
        for (int i=0;i<10;++i) {
            const double t=i/10.0;
            curve[i*2]=float(sign*120*t*t);
            curve[i*2+1]=float(-80*t+15*std::sin(3.141592653589793*t));
        }
        trajectory_steps::prepare(sign*60,-40,curve,.5f,true);
        std::vector<Packet> packets;
        int totalX=0,totalY=0,pauses=0;
        for (int batch=0;batch<3;++batch) {
            const auto actual=trajectory_steps::emit(sign*60,-40,curve,groups,[&](int x,int y) {
                packets.push_back({x,y});totalX+=x;totalY+=y;return true;
            },[&] { ++pauses; });
            assert(actual.x==sign*60 && actual.y==-40);
        }
        assert(totalX==sign*180 && totalY==-120);
        assert(packets.size()==size_t(groups*3) && pauses==3*(groups-1));
        assert(std::abs(packets[0].x)!=std::abs(packets[1].x));
    }
    // Tiny commands retain their integer count and require one device write.
    for (int x : {-1,0,1}) for (int y : {-1,0,1}) {
        float unstable[20];
        for (int i=0;i<20;++i) unstable[i]=(i%2?-1:1)*2;
        int calls=0;
        const auto actual=trajectory_steps::emit(float(x),float(y),unstable,6,[&](int dx,int dy) {
            ++calls;assert(dx==x && dy==y);return true;
        },[] { assert(false); });
        assert(actual.x==x && actual.y==y && calls==int(x!=0 || y!=0));
    }
    // Device failure or cancellation returns only completed writes.
    for (int groups : {2,4,6}) for (int success=0;success<groups;++success) {
        float curve[20] = {};
        trajectory_steps::prepare(60,30,curve,1,false);
        int calls=0,sentX=0,sentY=0;
        const auto actual=trajectory_steps::emit(60,30,curve,groups,[&](int x,int y) {
            if (calls++==success) return false;
            sentX+=x;sentY+=y;return true;
        },[] {});
        assert(calls==success+1 && actual.x==sentX && actual.y==sentY);
    }
    // A slow hardware pause can make the source observation expire.
    {
        float curve[20] = {};
        trajectory_steps::prepare(60,30,curve,1,false);
        int age=0,calls=0;
        const auto actual=trajectory_steps::emit(60,30,curve,6,[&](int,int) {
            if (age>=125) return false;
            ++calls;return true;
        },[&] { age+=70; });
        assert(calls==2 && actual.x==20 && actual.y==10);
    }
    float invalid[20]={};invalid[3]=std::numeric_limits<float>::infinity();
    trajectory_steps::prepare(60,-40,invalid,1,true);
    assert(invalid[10]==30 && invalid[11]==-20);
}
