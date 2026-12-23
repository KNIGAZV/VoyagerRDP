// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <algorithm>
namespace KRdp {
struct ScreenBox {
    int x=0, y=0, w=0, h=0;
};
struct Layout {
    std::array<ScreenBox,2> screens{};
    int count=0;
    ScreenBox workspace{};
    bool dual(int width,int height,int requested) const {
        if(requested!=2 || count!=2 || workspace.w!=width || workspace.h!=height)
            return false;
        const auto &a=screens[0], &b=screens[1];
        if(a.w<=0 || b.w<=0 || a.h<=0 || b.h<=0) return false;
        const int dx=std::min(a.x+a.w,b.x+b.w)-std::max(a.x,b.x);
        const int dy=std::min(a.y+a.h,b.y+b.h)-std::max(a.y,b.y);
        return (dx==0 && dy>0) || (dy==0 && dx>0);
    }
    void add(ScreenBox s) {
        if(count>=2) {count=3; return;}
        screens[count++]=s;
        if(count==1) {workspace=s; return;}
        const auto &a=screens[0];
        const int x=std::min(a.x,s.x), y=std::min(a.y,s.y);
        workspace={x,y,std::max(a.x+a.w,s.x+s.w)-x,std::max(a.y+a.h,s.y+s.h)-y};
    }
    ScreenBox relative(int i) const {
        auto s=screens[i];
        s.x-=screens[0].x; s.y-=screens[0].y;
        return s;
    }
};
}
