#pragma once

#include "app_state.h"

namespace mm::app {

// 1. Viewport Resize Bridge (implemented in src/app_webtoon.cpp)
//    ViewerApp webtoon layout, scroll clamping, prefetch, scrub bar, OSD, and FrameTick
//    methods are declared in app_state.h and implemented in src/app_webtoon.cpp.
void HandleWindowResize(ViewerApp& app, int width, int height);

} // namespace mm::app
