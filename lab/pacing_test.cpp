// SPDX-License-Identifier: GPL-2.0-or-later
#include "FramePacing.h"
#include <cassert>
#include <iostream>
using namespace std::chrono_literals;
int main() {
    KRdp::FramePacing p;
    auto t = KRdp::FramePacing::Clock::time_point{};
    assert(p.sample(t,30ms,2,0)==60);
    assert(p.sample(t+=500ms,80ms,5,0)==60);
    assert(p.sample(t+=500ms,30ms,2,3)==45);
    assert(p.sample(t+=10ms,30ms,9,6)==45);
    for(int i=0;i<20;i++) assert(p.sample(t+=500ms,30ms,10,0)>=10);
    assert(p.sample(t+=500ms,30ms,10,0)==10);
    for(int i=0;i<10;i++) p.sample(t+=500ms,30ms,1,0);
    assert(p.sample(t,30ms,1,0)==60);
    // Low-RTT ACK batching (pending=3 at 12 ms) must stay at 60 and recover cleanly.
    assert(p.sample(t+=500ms,12ms,3,0)==60);
    assert(p.sample(t+=500ms,12ms,4,0)==60);
    assert(p.sample(t+=500ms,12ms,5,0)==45);
    for(int i=0;i<6;i++) p.sample(t+=500ms,12ms,3,0);
    assert(p.sample(t,12ms,3,0)==60);
    std::cout<<"PASS pacing: normal, backlog, cooldown, floor, recovery, low-rtt\n";
}
