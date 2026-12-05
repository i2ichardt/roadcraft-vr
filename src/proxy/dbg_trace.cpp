// See dbg_trace.h.
#include "dbg_trace.h"
#include "../common/log.h"
#include <tlhelp32.h>
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace rcvr;

namespace dbgtrace {

struct Hit {
    uint64_t rip;
    uint64_t stack[5];   // exe return-address candidates found on the stack
    uint64_t value;      // the 8 bytes at the watched address right after the access
    uint32_t tid;
    uint32_t frame;      // derive-exit counter at the time
    uint32_t order;      // global hit index
    uint8_t slot;        // 0 view row0, 1 view translation, 2 world row0, 3 FOV
    uint8_t phase;       // 0 after CopyFrameViews, 1 inside derive, 2 derive done / before CopyFrameViews
};
static const uint32_t kMaxHits = 400000;
static Hit* g_hits = nullptr;
static std::atomic<uint32_t> g_nHits{0};
static std::atomic<bool> g_active{false};
static std::atomic<int> g_phase{0};
static std::atomic<uint32_t> g_frame{0};
static uintptr_t g_exeLo = 0, g_exeHi = 0, g_selfLo = 0, g_selfHi = 0;
static uintptr_t g_addr[4] = {};
static char g_names[4][16] = {"view", "viewT", "world", "fov"};
static PVOID g_veh = nullptr;
static std::wstring g_dir;

bool Active() { return g_active.load(std::memory_order_relaxed); }
void OnDeriveEnter() { if (Active()) g_phase = 1; }
void OnDeriveExit() { if (Active()) { g_frame.fetch_add(1); g_phase = 2; } }
void OnFrameCopy() { if (Active()) g_phase = 0; }

static void ModuleRange(HMODULE m, uintptr_t& lo, uintptr_t& hi) {
    auto* dos = (IMAGE_DOS_HEADER*)m;
    auto* nt = (IMAGE_NT_HEADERS*)((char*)m + dos->e_lfanew);
    lo = (uintptr_t)m; hi = lo + nt->OptionalHeader.SizeOfImage;
}

static LONG CALLBACK Veh(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    DWORD64 dr6 = c->Dr6;
    if (!(dr6 & 0xF)) return EXCEPTION_CONTINUE_SEARCH;  // a real single step: not ours
    c->Dr6 = 0;
    if (!g_active.load(std::memory_order_relaxed) || !g_hits) return EXCEPTION_CONTINUE_EXECUTION;
    uint32_t i = g_nHits.fetch_add(1);
    if (i >= kMaxHits) return EXCEPTION_CONTINUE_EXECUTION;
    Hit& h = g_hits[i];
    h.rip = c->Rip;
    h.tid = GetCurrentThreadId();
    h.frame = g_frame.load(std::memory_order_relaxed);
    h.phase = (uint8_t)g_phase.load(std::memory_order_relaxed);
    h.order = i;
    h.slot = (dr6 & 1) ? 0 : (dr6 & 2) ? 1 : (dr6 & 4) ? 2 : 3;
    h.value = 0;  // never read the watched address here: that would re-trigger the breakpoint recursively
    int n = 0;
    const uint64_t* sp = (const uint64_t*)c->Rsp;
    for (int k = 0; k < 64 && n < 5; ++k) {  // stack memory of the faulting thread is always readable
        uint64_t v = sp[k];
        if (v > g_exeLo && v < g_exeHi) h.stack[n++] = v;
    }
    for (; n < 5; ++n) h.stack[n] = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Sets (arm) or clears the debug registers on every thread of the process except the calling one.
static int ApplyAll(bool arm) {
    DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{sizeof(te)};
    int done = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != (DWORD)-1) {
            CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                if (arm) {
                    c.Dr0 = g_addr[0]; c.Dr1 = g_addr[1]; c.Dr2 = g_addr[2]; c.Dr3 = g_addr[3];
                    DWORD64 d7 = 0;
                    for (int s = 0; s < 4; ++s) if (g_addr[s]) d7 |= (1ull << (s * 2)) | (3ull << (16 + s * 4)) | (2ull << (18 + s * 4));  // local, read/write, 8 bytes
                    c.Dr7 = d7;
                } else { c.Dr0 = c.Dr1 = c.Dr2 = c.Dr3 = 0; c.Dr7 = 0; }
                c.Dr6 = 0;
                if (SetThreadContext(t, &c)) ++done;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return done;
}

static std::string Where(uint64_t a) {
    char b[48];
    if (a >= g_exeLo && a < g_exeHi) snprintf(b, sizeof b, "exe+0x%llx", (unsigned long long)(a - g_exeLo));
    else if (a >= g_selfLo && a < g_selfHi) snprintf(b, sizeof b, "rcvr+0x%llx", (unsigned long long)(a - g_selfLo));
    else snprintf(b, sizeof b, "0x%llx", (unsigned long long)a);
    return b;
}

static void Report() {
    uint32_t n = std::min(g_nHits.load(), kMaxHits);
    const char* kSlot[4] = {g_names[0], g_names[1], g_names[2], g_names[3]};
    LOGI("Camera read trace: %u accesses over %u frames", n, g_frame.load());
    // CSV with every access, for offline analysis
    std::wstring path = g_dir + L"\\trace_camera.csv";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w") == 0 && f) {
        fprintf(f, "order,frame,phase,slot,tid,rip,unused,s0,s1,s2,s3,s4\n");
        for (uint32_t i = 0; i < n; ++i) {
            const Hit& h = g_hits[i];
            fprintf(f, "%u,%u,%u,%s,%u,%s,%016llx", h.order, h.frame, h.phase, kSlot[h.slot], h.tid, Where(h.rip).c_str(), (unsigned long long)h.value);
            for (int k = 0; k < 5; ++k) fprintf(f, ",%s", h.stack[k] ? Where(h.stack[k]).c_str() : "");
            fprintf(f, "\n");
        }
        fclose(f);
    }
    // per RIP: count, phases, slots
    struct Agg { uint32_t count = 0, ph[3] = {}, sl[4] = {}; uint64_t s0 = 0, s1 = 0; uint32_t tid = 0; };
    std::map<uint64_t, Agg> by;
    for (uint32_t i = 0; i < n; ++i) {
        const Hit& h = g_hits[i];
        Agg& a = by[h.rip];
        if (!a.count) { a.s0 = h.stack[0]; a.s1 = h.stack[1]; a.tid = h.tid; }
        ++a.count; ++a.ph[h.phase % 3]; ++a.sl[h.slot & 3];
    }
    std::vector<std::pair<uint64_t, Agg>> v(by.begin(), by.end());
    std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.count > y.second.count; });
    int shown = 0;
    for (auto& [rip, a] : v) {
        if (shown++ >= 80) break;
        LOGI("  %-18s n=%-6u after-copy %-5u in-derive %-5u before-copy %-5u | %s %u %s %u %s %u %s %u | tid %u | stack %s %s",
             Where(rip).c_str(), a.count, a.ph[0], a.ph[1], a.ph[2], kSlot[0], a.sl[0], kSlot[1], a.sl[1], kSlot[2], a.sl[2], kSlot[3], a.sl[3], a.tid,
             a.s0 ? Where(a.s0).c_str() : "-", a.s1 ? Where(a.s1).c_str() : "-");
    }
    // the access order within one typical frame's derive -> CopyFrameViews window
    uint32_t mid = g_frame.load() / 2;
    std::string seq; uint64_t last = 0; int k = 0;
    for (uint32_t i = 0; i < n && k < 60; ++i) {
        const Hit& h = g_hits[i];
        if (h.frame != mid || h.phase != 2 || h.rip == last) continue;
        last = h.rip; ++k;
        seq += " " + Where(h.rip) + "/" + kSlot[h.slot];
    }
    LOGI("Camera read order in frame %u between derive and CopyFrameViews:%s", mid, seq.c_str());
}

static DWORD WINAPI Worker(LPVOID p) {
    DWORD ms = (DWORD)(uintptr_t)p;
    g_active = true;
    DWORD t0 = GetTickCount();
    int armed = 0;
    while (GetTickCount() - t0 < ms) {
        armed = ApplyAll(true);  // re-applied so threads created meanwhile are covered too
        Sleep(250);
    }
    g_active = false;
    int cleared = ApplyAll(false);
    Sleep(100);
    LOGI("Camera read trace stopped (%d threads armed, %d cleared)", armed, cleared);
    Report();
    return 0;
}

void Start(const char* cd, DWORD ms, const wchar_t* dir) {
    if (!cd) return;
    uintptr_t a[4] = {(uintptr_t)cd + 0x40, (uintptr_t)cd + 0x70, (uintptr_t)cd, (uintptr_t)cd + 0x2D0};
    const char* n[4] = {"view", "viewT", "world", "fov"};
    StartAddrs(a, n, ms, dir);
}

void StartAddrs(const uintptr_t addr[4], const char* const names[4], DWORD ms, const wchar_t* dir) {
    if (Active()) return;
    for (int i = 0; i < 4; ++i) if (addr[i] & 7) { LOGW("Camera read trace: address %p not 8-byte aligned", (void*)addr[i]); return; }
    if (!g_hits) g_hits = (Hit*)VirtualAlloc(nullptr, sizeof(Hit) * kMaxHits, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_hits) return;
    ModuleRange(GetModuleHandleW(nullptr), g_exeLo, g_exeHi);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&Start, &self);
    if (self) ModuleRange(self, g_selfLo, g_selfHi);
    for (int i = 0; i < 4; ++i) { g_addr[i] = addr[i]; strncpy_s(g_names[i], names[i] ? names[i] : "-", _TRUNCATE); }
    g_dir = dir;
    g_nHits = 0; g_frame = 0; g_phase = 0;
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, Veh);
    LOGI("Camera read trace for %u ms: %s %p, %s %p, %s %p, %s %p", ms, g_names[0], (void*)g_addr[0], g_names[1], (void*)g_addr[1],
         g_names[2], (void*)g_addr[2], g_names[3], (void*)g_addr[3]);
    if (HANDLE t = CreateThread(nullptr, 0, Worker, (LPVOID)(uintptr_t)ms, 0, nullptr)) CloseHandle(t);
}

}  // namespace dbgtrace
