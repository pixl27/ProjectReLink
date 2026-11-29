/* (relink) The Insert menu's Monitor row (gpu/vk/vk_menu.cpp, monitor= in relink_options.ini; HOS_MONITOR over it): 0 Auto, the
   monitor Windows opens the window on (as before the row), else the nth monitor in EnumDisplayMonitors' order, 1 the first. The
   menu numbers its choices in the same order (vk_menu.cpp monitor_list). A monitor no longer connected is Auto */
#pragma once
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef struct { int want, seen; HMONITOR found; } hos_monitor_find;
static BOOL CALLBACK hos_monitor_find_one(HMONITOR m, HDC dc, LPRECT r, LPARAM p) {
    (void)dc, (void)r;
    hos_monitor_find *f = (hos_monitor_find *)p;
    if (++f->seen == f->want) {
        f->found = m;
        return FALSE;
    }
    return TRUE;
}
/* the nth monitor (1 the first), NULL for 0 or one that is not there */
static inline HMONITOR hos_monitor_nth(int n) {
    hos_monitor_find f = {n, 0, NULL};
    if (n > 0) EnumDisplayMonitors(NULL, NULL, hos_monitor_find_one, (LPARAM)&f);
    return f.found;
}
#endif
