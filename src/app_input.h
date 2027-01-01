#pragma once

#include "app_state.h"

namespace mm::app {

// 1. Win32 Input, Drag-Drop & IPC Delegation (implemented in src/app_input.cpp)
LRESULT HandleDropFiles(ViewerApp& app, WPARAM wp);
LRESULT HandleCopyData(ViewerApp& app, HWND hwnd, LPARAM lp);
LRESULT HandleKillFocus(ViewerApp& app);
LRESULT HandleWindowActivate(ViewerApp& app, WPARAM wp);
LRESULT HandleSetCursor(ViewerApp& app, HWND hwnd, WPARAM wp, LPARAM lp);
LRESULT HandleLButtonDown(ViewerApp& app, HWND hwnd, LPARAM lp);
LRESULT HandleLButtonUp(ViewerApp& app);
LRESULT HandleMouseMove(ViewerApp& app, HWND hwnd, LPARAM lp);
LRESULT HandleRButtonDown(ViewerApp& app, HWND hwnd, LPARAM lp);
LRESULT HandleRButtonUp(ViewerApp& app, LPARAM lp);
LRESULT HandleMButtonDown(ViewerApp& app, HWND hwnd, LPARAM lp);
LRESULT HandleXButtonUp(ViewerApp& app, HWND hwnd, WPARAM wp, LPARAM lp);
LRESULT HandleMouseWheel(ViewerApp& app, WPARAM wp, LPARAM lp);
LRESULT HandleKeyDown(ViewerApp& app, WPARAM wp, LPARAM lp);
LRESULT HandleKeyUp(ViewerApp& app, WPARAM wp);

} // namespace mm::app
