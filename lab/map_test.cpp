// SPDX-License-Identifier: GPL-2.0-or-later
#include "DesktopMap.h"
#include <cassert>
#include <iostream>
using namespace KRdp;
int main() {
    // Mixed-DPI KDE layout: DP-1 left (0,0 1970x1108), DP-2 right primary (1970,0 1920x1080)
    // Passed primary-first to verify spatial sorting keeps left=left and right=right.
    QList<QRect> kde={{1970,0,1920,1080},{0,0,1970,1108}};
    auto m=DesktopMap::make(kde,{{0,0,1920,1080},{1920,0,1920,1080}},0);
    assert(m.source[0]==QRect(0,0,1970,1108) && m.source[1]==QRect(1970,0,1920,1080));
    assert(m.primaryTarget==0);
    assert(m.wireMonitors[0]==QRect(0,0,1920,1080) && m.wireMonitors[1]==QRect(1920,0,1920,1080));
    assert(m.input({1919,1079})==QPointF(1969,1107));
    assert(m.input({1920,0})==QPointF(1970,0));
    assert(m.input({3839,1079})==QPointF(3889,1079));

    // Client has primary on the right (0,0) and secondary on the left (-1920,0)
    auto rightPrimary=DesktopMap::make(kde,{{0,0,1920,1080},{-1920,0,1920,1080}},0);
    assert(rightPrimary.primaryTarget==1);
    assert(rightPrimary.target[0]==QRect(0,0,1920,1080) && rightPrimary.target[1]==QRect(1920,0,1920,1080));
    assert(rightPrimary.wireMonitors[0]==QRect(-1920,0,1920,1080) && rightPrimary.wireMonitors[1]==QRect(0,0,1920,1080));
    // Left client monitor maps to left KDE monitor (DP-1), right maps to right KDE monitor (DP-2)
    assert(rightPrimary.input({0,0})==QPointF(0,0));
    assert(rightPrimary.input({1920,0})==QPointF(1970,0));

    // Single-screen client (Android Windows App)
    auto phone=DesktopMap::make(kde,{});
    assert(phone.target.size()==1 && phone.canvas.size()==QSize(3890,1108) && phone.primaryTarget==0);

    // Invalid layouts rejected
    assert(!DesktopMap::valid({{0,0,800,600},{500,0,800,600}}));
    assert(!DesktopMap::valid({{0,0,8192,8192}}));

    // Picture order: left=red (DP-1), right=blue (DP-2) must stay left=red, right=blue even when primary is on right
    QImage sample(3890,1108,QImage::Format_RGB32); sample.fill(Qt::red);
    {QPainter p(&sample); p.fillRect(QRect(1970,0,1920,1080),Qt::blue);}
    auto out=rightPrimary.render(sample);
    assert(out.pixelColor(900,400)==Qt::red && out.pixelColor(2500,400)==Qt::blue);
    std::cout<<"PASS mixed DPI, spatial order, right-primary wireMonitors, boundaries, single, invalid layouts\n";
}
