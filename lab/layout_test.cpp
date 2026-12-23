// SPDX-License-Identifier: GPL-2.0-or-later
#include "MonitorLayout.h"
#include <cassert>
#include <iostream>
int main() {
    KRdp::Layout l;
    l.add({0,0,1970,1108});
    assert(!l.dual(1970,1108,2));
    l.add({1970,0,1920,1080});
    assert(l.dual(3890,1108,2));
    assert(!l.dual(3890,1108,1));
    assert(!l.dual(1920,1080,2));
    assert(l.relative(1).x==1970);
    KRdp::Layout left;
    left.add({1920,0,1920,1080});
    left.add({0,0,1920,1080});
    assert(left.dual(3840,1080,2) && left.relative(1).x==-1920);
    KRdp::Layout mirror;
    mirror.add({0,0,1920,1080});
    mirror.add({0,0,1920,1080});
    assert(!mirror.dual(1920,1080,2));
    std::cout<<"PASS layout: mixed scale, single client, mismatched capture, left, mirrored\n";
}
