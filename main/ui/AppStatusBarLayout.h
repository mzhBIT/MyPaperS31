#pragma once
#include <algorithm>

namespace app_status_bar_layout {
constexpr int height=72, center_y=40, pixels=28;
struct Rect {
    int x,y,w,h;
    bool contains(int px,int py)const{return px>=x && px<x+w && py>=y && py<y+h;}
};
constexpr int network_left(int width, bool cellular, bool bluetooth = false) {
    return width - (cellular ? 204 : bluetooth ? 156 : 144);
}
constexpr int transport_center(int width, bool cellular) { return width - (cellular ? 158 : 114); }
constexpr int bluetooth_center(int width, bool cellular, bool transport) {
    return transport ? transport_center(width, cellular) - 28 : width - (cellular ? 155 : 102);
}
inline Rect title(int width, int clock_right, bool cellular = false, bool bluetooth = false,
                  int notices_width = 0) {
    const int center=width/2;
    const int left=clock_right+notices_width+16;
    const int right=network_left(width,cellular,bluetooth);
    const int half=std::max(0,std::min(center-left,right-center));
    return {center-half,0,2*half,height};
}
inline bool back_hit(int x,int y) {return Rect{0,height,100,158-height}.contains(x,y);}
inline bool contains(int x,int y,int width) {return Rect{0,0,width,height}.contains(x,y);}
}
