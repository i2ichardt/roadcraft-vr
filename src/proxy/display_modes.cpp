// See display_modes.h.
#include "display_modes.h"
#include "../common/log.h"
#include <MinHook.h>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <string>
#include <cmath>

using namespace rcvr;

namespace dispmodes {

struct Mode { DWORD w, h; };
static Mode g_extra[8];
static int g_nExtra = 0;
static bool g_on = false;

using PFN_EnumW = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*);
using PFN_ChangeExW = LONG(WINAPI*)(LPCWSTR, DEVMODEW*, HWND, DWORD, LPVOID);
static PFN_EnumW o_EnumW = nullptr;
static PFN_ChangeExW o_ChangeExW = nullptr;

// Per display device: how many real modes it has, and the best real mode as a template for ours.
struct Dev { wchar_t name[40]; DWORD realCount; bool counted; DEVMODEW tmpl; bool haveTmpl; };
static Dev g_devs[8];
static SRWLOCK g_lock = SRWLOCK_INIT;
static std::atomic<int> g_served{0}, g_enumCalls{0};

static Dev* FindDev(LPCWSTR name) {
    const wchar_t* n = name ? name : L"";
    for (auto& d : g_devs) if (d.name[0] || d.counted || d.haveTmpl) { if (!wcsncmp(d.name, n, 39)) return &d; }
    for (auto& d : g_devs) if (!d.name[0] && !d.counted && !d.haveTmpl) { wcsncpy_s(d.name, n, _TRUNCATE); return &d; }
    return &g_devs[0];
}

static bool IsExtra(DWORD w, DWORD h) {
    for (int i = 0; i < g_nExtra; ++i) if (g_extra[i].w == w && g_extra[i].h == h) return true;
    return false;
}

static BOOL WINAPI Hook_EnumW(LPCWSTR dev, DWORD i, DEVMODEW* dm) {
    BOOL r = o_EnumW(dev, i, dm);
    if (!g_on || !dm || i == ENUM_CURRENT_SETTINGS || i == ENUM_REGISTRY_SETTINGS) return r;
    if (g_enumCalls++ == 0) LOGI("Display modes: the game enumerates display modes (EnumDisplaySettingsW)");
    AcquireSRWLockExclusive(&g_lock);
    Dev* d = FindDev(dev);
    if (r) {
        // template: the 32-bit mode with the highest refresh at the largest size
        if (dm->dmBitsPerPel >= 32 && (!d->haveTmpl || dm->dmPelsWidth * dm->dmPelsHeight > d->tmpl.dmPelsWidth * d->tmpl.dmPelsHeight ||
            (dm->dmPelsWidth * dm->dmPelsHeight == d->tmpl.dmPelsWidth * d->tmpl.dmPelsHeight && dm->dmDisplayFrequency > d->tmpl.dmDisplayFrequency))) {
            d->tmpl = *dm; d->haveTmpl = true;
        }
        ReleaseSRWLockExclusive(&g_lock);
        return r;
    }
    if (!d->counted) { d->realCount = i; d->counted = true; }
    DWORD k = i >= d->realCount ? i - d->realCount : 0xFFFFFFFF;
    if (k < (DWORD)g_nExtra && d->haveTmpl) {
        WORD size = dm->dmSize, extra = dm->dmDriverExtra;
        DEVMODEW t = d->tmpl;
        DEVMODEW cur{}; cur.dmSize = sizeof(cur);
        if (o_EnumW(dev, ENUM_CURRENT_SETTINGS, &cur)) t = cur;  // the monitor's current refresh/format
        memcpy(dm, &t, size < sizeof(DEVMODEW) ? size : sizeof(DEVMODEW));
        dm->dmSize = size; dm->dmDriverExtra = extra;
        dm->dmPelsWidth = g_extra[k].w; dm->dmPelsHeight = g_extra[k].h;
        dm->dmFields |= DM_PELSWIDTH | DM_PELSHEIGHT;
        r = TRUE;
        if (g_served++ < 16) LOGI("Display modes: offering %ux%u @%u Hz as mode %u of %ls", g_extra[k].w, g_extra[k].h, t.dmDisplayFrequency, i, dev ? dev : L"(primary)");
    }
    ReleaseSRWLockExclusive(&g_lock);
    return r;
}

static LONG WINAPI Hook_ChangeExW(LPCWSTR dev, DEVMODEW* dm, HWND hwnd, DWORD flags, LPVOID param) {
    if (g_on && dm && (dm->dmFields & DM_PELSWIDTH) && IsExtra(dm->dmPelsWidth, dm->dmPelsHeight)) {
        LOGW("Display modes: the game tried to switch the monitor to %ux%u - refused (use Display Mode: Windowed for the VR resolutions)",
             dm->dmPelsWidth, dm->dmPelsHeight);
        return DISP_CHANGE_BADMODE;
    }
    return o_ChangeExW(dev, dm, hwnd, flags, param);
}

// ---- game window: allow it to be larger than the monitor
static HWND g_hwnd = nullptr;
static WNDPROC g_oldProc = nullptr;
static bool g_unicode = true;
static bool g_remap = false;

// ---- mouse remap. When the window is larger than the monitor, the whole client area is mapped
// (uniformly, centred) onto its visible part, so the cursor can reach every point of the game image.
// The game reads the cursor with GetCursorPos + ScreenToClient (exe+0x236b960) and sets it with
// ClientToScreen + SetCursorPos, so those two conversions are remapped for the game window only.
using PFN_Conv = BOOL(WINAPI*)(HWND, LPPOINT);
static PFN_Conv o_ScreenToClient = nullptr, o_ClientToScreen = nullptr;
BOOL RealClientToScreen(HWND h, POINT* p) { return o_ClientToScreen ? o_ClientToScreen(h, p) : ClientToScreen(h, p); }
BOOL RealScreenToClient(HWND h, POINT* p) { return o_ScreenToClient ? o_ScreenToClient(h, p) : ScreenToClient(h, p); }

bool GetFit(HWND h, Fit& f) {
    f = {};
    if (!g_on || !g_remap || !h || h != g_hwnd) return false;
    RECT cr{};
    if (!GetClientRect(h, &cr) || cr.right <= 0 || cr.bottom <= 0) return false;
    POINT o{0, 0};
    if (!RealClientToScreen(h, &o)) return false;
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    RECT cs{o.x, o.y, o.x + cr.right, o.y + cr.bottom}, vis{};
    if (!IntersectRect(&vis, &cs, &mi.rcMonitor) || EqualRect(&vis, &cs)) return false;  // fully on screen: nothing to do
    float vw = float(vis.right - vis.left), vh = float(vis.bottom - vis.top);
    f.s = fminf(vw / cr.right, vh / cr.bottom);
    f.left = vis.left + 0.5f * (vw - cr.right * f.s);
    f.top = vis.top + 0.5f * (vh - cr.bottom * f.s);
    f.originX = o.x; f.originY = o.y; f.clientW = cr.right; f.clientH = cr.bottom;
    return f.s > 0.f;
}

static BOOL WINAPI Hook_ScreenToClient(HWND h, LPPOINT p) {
    Fit f;
    if (p && GetFit(h, f)) {
        static std::atomic<int> logged{0};
        if (logged++ == 0) LOGI("Mouse remap active: client %ldx%ld shown in %.0fx%.0f at %.0f,%.0f on the monitor", f.clientW, f.clientH, f.clientW * f.s, f.clientH * f.s, f.left, f.top);
        p->x = lroundf((p->x - f.left) / f.s); p->y = lroundf((p->y - f.top) / f.s);
        return TRUE;
    }
    return o_ScreenToClient(h, p);
}
static BOOL WINAPI Hook_ClientToScreen(HWND h, LPPOINT p) {
    Fit f;
    if (p && GetFit(h, f)) { p->x = lroundf(f.left + p->x * f.s); p->y = lroundf(f.top + p->y * f.s); return TRUE; }
    return o_ClientToScreen(h, p);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    // Mouse messages carry client coordinates (the wheel ones carry screen coordinates: left alone).
    if ((msg >= WM_MOUSEMOVE && msg <= WM_MBUTTONDBLCLK) || (msg >= WM_XBUTTONDOWN && msg <= WM_XBUTTONDBLCLK)) {
        Fit f;
        if (GetFit(h, f)) {
            float sx = f.originX + (float)(short)LOWORD(lp), sy = f.originY + (float)(short)HIWORD(lp);
            long cx = lroundf((sx - f.left) / f.s), cy = lroundf((sy - f.top) / f.s);
            lp = MAKELPARAM((WORD)(short)cx, (WORD)(short)cy);
        }
    }
    LRESULT r = g_unicode ? CallWindowProcW(g_oldProc, h, msg, wp, lp) : CallWindowProcA(g_oldProc, h, msg, wp, lp);
    if (msg == WM_GETMINMAXINFO && lp) {
        auto* mm = (MINMAXINFO*)lp;
        if (mm->ptMaxTrackSize.x < 4200) mm->ptMaxTrackSize.x = 4200;
        if (mm->ptMaxTrackSize.y < 4200) mm->ptMaxTrackSize.y = 4200;
        if (mm->ptMaxSize.x < 4200) mm->ptMaxSize.x = 4200;
        if (mm->ptMaxSize.y < 4200) mm->ptMaxSize.y = 4200;
    }
    return r;
}

void OnGameWindow(HWND hwnd) {
    if (!g_on || !hwnd || hwnd == g_hwnd || !IsWindow(hwnd)) return;
    if (g_hwnd) return;  // one game window; never re-subclass
    g_unicode = IsWindowUnicode(hwnd) != FALSE;
    LONG_PTR old = g_unicode ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)&WndProc) : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, (LONG_PTR)&WndProc);
    if (!old) { LOGW("Display modes: could not subclass the game window"); return; }
    g_oldProc = (WNDPROC)old; g_hwnd = hwnd;
    RECT rc{}; GetClientRect(hwnd, &rc);
    LOGI("Display modes: game window %p (client %ldx%ld) may now be sized beyond the monitor", hwnd, rc.right - rc.left, rc.bottom - rc.top);
}

void Init(const wchar_t* ini) {
    if (!GetPrivateProfileIntW(L"VR", L"ExtraResolutions", 1, ini)) return;
    wchar_t buf[256];
    GetPrivateProfileStringW(L"VR", L"ExtraResolutionList", L"1440x1440,1600x1600,1920x1920,2160x2160", buf, 256, ini);
    for (wchar_t* p = buf; *p && g_nExtra < 8;) {
        unsigned w = 0, h = 0;
        if (swscanf_s(p, L"%ux%u", &w, &h) == 2 && w >= 640 && h >= 480 && w <= 4096 && h <= 4096) g_extra[g_nExtra++] = {w, h};
        wchar_t* c = wcschr(p, L',');
        if (!c) break;
        p = c + 1;
    }
    if (!g_nExtra) return;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) u32 = LoadLibraryW(L"user32.dll");
    void* e = u32 ? (void*)GetProcAddress(u32, "EnumDisplaySettingsW") : nullptr;
    void* c = u32 ? (void*)GetProcAddress(u32, "ChangeDisplaySettingsExW") : nullptr;
    MH_STATUS s1 = e ? MH_CreateHook(e, (void*)&Hook_EnumW, (void**)&o_EnumW) : MH_ERROR_FUNCTION_NOT_FOUND;
    if (s1 == MH_OK) s1 = MH_EnableHook(e);
    MH_STATUS s2 = c ? MH_CreateHook(c, (void*)&Hook_ChangeExW, (void**)&o_ChangeExW) : MH_ERROR_FUNCTION_NOT_FOUND;
    if (s2 == MH_OK) s2 = MH_EnableHook(c);
    g_on = (s1 == MH_OK);
    if (g_on && GetPrivateProfileIntW(L"VR", L"MouseRemap", 1, ini)) {
        void* a = (void*)GetProcAddress(u32, "ScreenToClient");
        void* b = (void*)GetProcAddress(u32, "ClientToScreen");
        MH_STATUS s3 = a ? MH_CreateHook(a, (void*)&Hook_ScreenToClient, (void**)&o_ScreenToClient) : MH_ERROR_FUNCTION_NOT_FOUND;
        if (s3 == MH_OK) s3 = MH_EnableHook(a);
        MH_STATUS s4 = b ? MH_CreateHook(b, (void*)&Hook_ClientToScreen, (void**)&o_ClientToScreen) : MH_ERROR_FUNCTION_NOT_FOUND;
        if (s4 == MH_OK) s4 = MH_EnableHook(b);
        g_remap = s3 == MH_OK && s4 == MH_OK;
        LOGI("Mouse remap for windows larger than the monitor: %s (ScreenToClient %s, ClientToScreen %s)", g_remap ? "on" : "OFF",
             MH_StatusToString(s3), MH_StatusToString(s4));
    }
    std::string list;
    for (int i = 0; i < g_nExtra; ++i) { char t[24]; snprintf(t, sizeof t, "%s%ux%u", i ? ", " : "", g_extra[i].w, g_extra[i].h); list += t; }
    LOGI("Display modes: extra VR resolutions %s (enum hook %s, change guard %s)", list.c_str(), MH_StatusToString(s1), MH_StatusToString(s2));
}

}  // namespace dispmodes
