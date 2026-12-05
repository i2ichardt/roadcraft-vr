// Camera discovery for RoadCraft (Milestone 3 groundwork) - v2.
//
// 1. SetFov observation hook (exe RVA 0x1307A10, vtable slot 21 of the class at RVA 0x396D518):
//    stores a validated FOV at [this+0x6C]. Counts calls per object; the object updated every
//    frame is the active camera ("hot camera").
// 2. Projection-matrix scan (F9): finds 4x4 perspective projections matching the back-buffer
//    aspect. Jittered ones (TAA/DLSS sub-pixel offsets) rank first: that is the main render view.
//    Square "projections" (probes, lights, shadow cascades) are ignored.
// 3. Watch (20 s): rotation blocks within +-1 KB of each projection are sampled; afterwards the
//    block that rotated the most is reported as the BEST VIEW CANDIDATE, with the camera's
//    world position and yaw/pitch derived from it.
// 4. Write-watch (3 s): a hardware data breakpoint (debug register DR0, write, 4 bytes) is set on
//    the best candidate on every thread. A vectored exception handler records which instructions
//    write it, with a short call stack. That code is where the VR head pose will later be applied.
//
// Read-only with respect to game memory (debug registers are restored afterwards).

#include "camera_finder.h"
#include "sig_scan.h"
#include "stereo.h"
#include "research.h"
#include "../common/log.h"
#include <MinHook.h>
#include <tlhelp32.h>
#include <intrin.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>

namespace camfind {

static uintptr_t ExeBase() { return (uintptr_t)GetModuleHandleW(nullptr); }

static bool SafeRead(const void* src, void* dst, size_t n) {
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void Where(uintptr_t addr, char* out, size_t n) {
    HMODULE m = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)addr, &m) && m) {
        char p[MAX_PATH]; GetModuleFileNameA(m, p, MAX_PATH);
        const char* s = strrchr(p, '\\');
        snprintf(out, n, "%s+0x%llx", s ? s + 1 : p, (unsigned long long)(addr - (uintptr_t)m));
    } else snprintf(out, n, "%p", (void*)addr);
}

// ------------------------------------------------------------------ SetFov hook
static const uint32_t kSetFovRva = 0x1307A10;
static const uint8_t kSetFovSig[] = {0x48, 0x8B, 0xC4, 0x55, 0x53, 0x48, 0x8D, 0x68, 0xA1, 0x48, 0x81,
                                     0xEC, 0xF8, 0x00, 0x00, 0x00, 0x0F, 0x29, 0x70, 0xD8, 0x48, 0x8B, 0xD9};
using PFN_SetFov = void(__fastcall*)(void* self, float fov);
static PFN_SetFov o_SetFov = nullptr;

static const int kMaxCams = 32;
struct CamStat { std::atomic<void*> self{nullptr}; std::atomic<int> calls{0}; std::atomic<float> fov{0.f}; std::atomic<DWORD> tick{0};
                 std::atomic<uint64_t> head{0}; std::atomic<bool> main{false}; };  // head = first 8 bytes of the object when the game last set its FOV
static CamStat g_cams[kMaxCams];
static std::atomic<int> g_setFovCalls{0};
// Stereo culling FOV: while > 0, every camera FOV the game sets is raised to at least this value so the
// game's culling / streaming frustum covers the whole headset view (rendering uses the per-eye projection).
static std::atomic<float> g_fovOverride{0.f};
static std::atomic<float> g_mainFov{0.f};  // the main view camera's own FOV (from the stereo module)
static bool NearMain(float f) { float m = g_mainFov.load(); return m > 0.f && fabsf(f - m) < 0.6f; }
static const uint32_t kCameraVtblRva = 0x396D518;  // class whose vtable slot 21 is SetFov

static void __fastcall Hook_SetFov(void* self, float fov) {
    int n = ++g_setFovCalls;
    CamStat* slot = nullptr;
    bool isNew = false;
    for (auto& c : g_cams) if (c.self.load() == self) { slot = &c; break; }
    if (!slot) {
        for (auto& c : g_cams) {
            void* expected = nullptr;
            if (c.self.compare_exchange_strong(expected, self)) { slot = &c; isNew = true; break; }
        }
    }
    if (!slot) {  // table full: recycle the least recently used entry (cameras come and go with each scene)
        CamStat* old = &g_cams[0];
        for (auto& c : g_cams) if (GetTickCount() - c.tick.load() > GetTickCount() - old->tick.load()) old = &c;
        old->self = self; old->calls = 0; old->main = false; slot = old; isNew = true;
    }
    uint64_t head = 0; SafeRead(self, &head, 8);
    if (slot) { ++slot->calls; slot->fov = fov; slot->tick = GetTickCount(); slot->head = head; }
    if (isNew || n <= 10) {
        float before = 0.f;
        SafeRead((char*)self + 0x6C, &before, 4);
        LOGI("SetFov #%d this=%p fov=%.2f (was %.2f)%s caller=exe+0x%llx", n, self, fov, before,
             isNew ? " [new camera object]" : "", (unsigned long long)((uintptr_t)_ReturnAddress() - ExeBase()));
    }
    float ov = g_fovOverride.load();
    // Only the main view camera is widened; others (shadows, effects: 35 deg etc.) keep their FOV.
    if (slot && ov > 0.f && !slot->main && NearMain(fov)) {
        slot->main = true;
        static std::atomic<int> marks{0};
        if (marks++ < 60) LOGI("Culling FOV: camera object %p (FOV %.1f) widened as main view (main view FOV %.1f)", self, fov, g_mainFov.load());
    }
    bool raise = slot && slot->main && ov > 0.f && fov < ov;
    o_SetFov(self, raise ? ov : fov);
}

// Called on the game thread. Applies / removes the culling FOV on the camera object(s) of the main view:
// those whose last game-set FOV equals the main view's own FOV and that still look the same (first 8 bytes
// unchanged since that call; SetFov's `this` is a sub-object, so a class vtable check doesn't work). From
// then on every SetFov call on them is widened. (The splash / menu camera sets its FOV only once, seconds
// before stereo starts; the in-game camera sets it every frame.)
int MainCameraObjects(void** out, int max) {
    int n = 0;
    DWORD now = GetTickCount();
    for (auto& c : g_cams) {
        void* s = c.self.load();
        if (s && c.main.load() && now - c.tick.load() < 2000 && n < max) out[n++] = s;
    }
    return n;
}

void SetFovOverride(float ov, float mainFov) {
    if (mainFov > 0.f && fabsf(mainFov - g_mainFov.load()) >= 0.6f) {
        // The main view changed (inside <-> outside view): only cameras with its FOV stay widened. Unmarked
        // cameras get their own FOV back with their next SetFov call (active cameras call it every frame).
        // Some cameras (the inside view) set their FOV rarely, so the new main view's cameras are widened
        // here at once rather than at their next SetFov call; the others get their own FOV back now too.
        g_mainFov = mainFov;
        float ov = g_fovOverride.load();
        int widened = 0, dropped = 0;
        for (auto& c : g_cams) {
            void* self = c.self.load();
            if (!self) continue;
            bool want = ov > 0.f && NearMain(c.fov.load());
            if (want == c.main.load()) continue;
            uint64_t v = 0;
            bool same = SafeRead(self, &v, 8) && v != 0 && v == c.head.load();  // object still alive and unchanged
            c.main = want;
            if (!same) continue;
            float f = c.fov.load();
            o_SetFov(self, (want && f < ov) ? ov : f);
            want ? ++widened : ++dropped;
        }
        static std::atomic<int> reports{0};
        if (reports++ < 40) LOGI("Culling FOV: main view FOV now %.1f (%d camera object(s) widened, %d back to their own FOV)", mainFov, widened, dropped);
    } else if (mainFov > 0.f) g_mainFov = mainFov;
    if (!o_SetFov || g_fovOverride.load() == ov) return;
    g_fovOverride = ov;
    int applied = 0;
    for (auto& c : g_cams) {
        void* self = c.self.load();
        uint64_t v = 0;
        if (ov > 0.f) c.main = NearMain(c.fov.load());
        if (!self || !c.main || !SafeRead(self, &v, 8) || v != c.head.load() || v == 0) { if (ov <= 0.f) c.main = false; continue; }
        float f = c.fov.load();
        o_SetFov(self, (ov > 0.f && f < ov) ? ov : f);
        if (ov <= 0.f) c.main = false;
        ++applied;
    }
    if (ov > 0.f) LOGI("Culling FOV raised to %.0f deg on %d main-view camera object(s) (game FOV %.1f)", ov, applied, g_mainFov.load());
    else LOGI("Culling FOV override off, %d camera object(s) restored", applied);
}

static CamStat* HotCamera() {
    CamStat* best = nullptr;
    for (auto& c : g_cams) if (c.self.load() && (!best || c.calls > best->calls)) best = &c;
    return best;
}

// ------------------------------------------------------------------ projection scan
struct ProjHit { const float* addr; bool columnMajor; bool jittered; float a, b, c, d, jx, jy; };
struct RotBlock { int offset; float firstR0[3], firstR2[3]; float maxAngle; };
static const int kMaxRaw = 512, kKeep = 24, kMaxRot = 6, kLogged = 12;
static ProjHit g_raw[kMaxRaw];
static int g_rawCount = 0, g_totalHits = 0;
static ProjHit g_hits[kKeep];
static RotBlock g_rot[kKeep][kMaxRot];
static int g_rotCount[kKeep];
static int g_hitCount = 0;
static float g_aspect = 16.f / 9.f;
static std::atomic<bool> g_scanning{false};

static inline bool Z(float v) { return std::fabs(v) < 1e-6f; }
static inline bool One(float v) { return std::fabs(std::fabs(v) - 1.f) < 1e-3f; }

static bool IsProjection(const float* M, ProjHit& h) {
    float a = M[0], b = M[5];
    if (!(a > 0.2f && a < 10.f && b > 0.2f && b < 10.f)) return false;
    float r = b / a, asp = g_aspect;
    if (std::fabs(r - asp) / asp > 0.03f && std::fabs(1.f / r - asp) / asp > 0.03f) return false;  // must match screen
    if (Z(M[1]) && Z(M[2]) && Z(M[3]) && Z(M[4]) && Z(M[6]) && Z(M[7]) && Z(M[12]) && Z(M[13]) && Z(M[15]) &&
        One(M[11]) && std::fabs(M[8]) < 0.1f && std::fabs(M[9]) < 0.1f && !Z(M[14]) && std::isfinite(M[10])) {
        h = {M, false, !Z(M[8]) || !Z(M[9]), a, b, M[10], M[14], M[8], M[9]};
        return true;
    }
    if (Z(M[1]) && Z(M[3]) && Z(M[4]) && Z(M[7]) && Z(M[8]) && Z(M[9]) && Z(M[12]) && Z(M[13]) && Z(M[15]) &&
        One(M[14]) && std::fabs(M[2]) < 0.1f && std::fabs(M[6]) < 0.1f && !Z(M[11]) && std::isfinite(M[10])) {
        h = {M, true, !Z(M[2]) || !Z(M[6]), a, b, M[10], M[11], M[2], M[6]};
        return true;
    }
    return false;
}

static void ScanRegion(const char* base, size_t size) {
    __try {
        for (size_t off = 0; off + 64 <= size; off += 16) {
            uint32_t m1 = *(const uint32_t*)(base + off + 4);
            if (m1 != 0 && m1 != 0x80000000u) continue;
            ProjHit h;
            if (!IsProjection((const float*)(base + off), h)) continue;
            ++g_totalHits;
            if (g_rawCount < kMaxRaw) g_raw[g_rawCount++] = h;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static bool IsRotation3(const float* m) {
    const float* r[3] = {m, m + 4, m + 8};
    for (int i = 0; i < 3; ++i) {
        float len = r[i][0] * r[i][0] + r[i][1] * r[i][1] + r[i][2] * r[i][2];
        if (std::fabs(len - 1.f) > 2e-3f) return false;
    }
    for (int i = 0; i < 3; ++i)
        for (int j = i + 1; j < 3; ++j)
            if (std::fabs(r[i][0] * r[j][0] + r[i][1] * r[j][1] + r[i][2] * r[j][2]) > 2e-3f) return false;
    int axis = 0;
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) if (One(r[i][k])) ++axis;
    return axis < 3;
}

static void FindRotations(int hi) {
    g_rotCount[hi] = 0;
    const char* p = (const char*)g_hits[hi].addr;
    float buf[12];
    for (int off = -0x400; off <= 0x400 && g_rotCount[hi] < kMaxRot; off += 4) {
        if (off > -48 && off < 64) continue;
        if (!SafeRead(p + off, buf, sizeof(buf)) || !IsRotation3(buf)) continue;
        RotBlock& rb = g_rot[hi][g_rotCount[hi]++];
        rb.offset = off; rb.maxAngle = 0;
        memcpy(rb.firstR0, buf, 12); memcpy(rb.firstR2, buf + 8, 12);
        off += 44;
    }
}

static float AngleDeg(const float* a, const float* b) {
    float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    d = d > 1.f ? 1.f : (d < -1.f ? -1.f : d);
    return std::acos(d) * 57.29578f;
}

// Interprets a rotation block + translation column (column-major 3x4 view: rows r0,r1,r2 with
// translation in element 3 of each row) as a world->camera transform and returns camera pos.
static void CameraFromView(const float* m, float pos[3]) {
    float t[3] = {m[3], m[7], m[11]};
    // pos = -R^T t  (rows of R are m[0..2], m[4..6], m[8..10])
    for (int k = 0; k < 3; ++k) pos[k] = -(m[0 + k] * t[0] + m[4 + k] * t[1] + m[8 + k] * t[2]);
}

static void SampleWatch(int s) {
    float buf[16];
    for (int i = 0; i < g_hitCount; ++i) {
        ProjHit h;
        bool valid = SafeRead(g_hits[i].addr, buf, 64) && IsProjection(buf, h);
        if (i < kLogged && (s % 4 == 0)) {
            if (valid)
                LOGI("  s%02d P%d %p hfov %.2f vfov %.2f near/c=%.6g d=%.6g jit=%.5f,%.5f", s, i, g_hits[i].addr,
                     2.f * std::atan(1.f / h.a) * 57.2958f, 2.f * std::atan(1.f / h.b) * 57.2958f, h.c, h.d, h.jx, h.jy);
            else
                LOGI("  s%02d P%d %p no longer a projection", s, i, g_hits[i].addr);
        }
        for (int k = 0; k < g_rotCount[i]; ++k) {
            RotBlock& r = g_rot[i][k];
            if (!SafeRead((const char*)g_hits[i].addr + r.offset, buf, 48)) continue;
            float ang = std::max(AngleDeg(r.firstR0, buf), AngleDeg(r.firstR2, buf + 8));
            if (ang > r.maxAngle) r.maxAngle = ang;
            if (i < kLogged && (s % 4 == 0)) {
                float pos[3]; CameraFromView(buf, pos);
                LOGI("      R%d %+05d r0(%+.3f %+.3f %+.3f) r1(%+.3f %+.3f %+.3f) r2(%+.3f %+.3f %+.3f) t(%.2f %.2f %.2f) camPos(%.2f %.2f %.2f) rot %.1f",
                     k, r.offset, buf[0], buf[1], buf[2], buf[4], buf[5], buf[6], buf[8], buf[9], buf[10],
                     buf[3], buf[7], buf[11], pos[0], pos[1], pos[2], ang);
            }
        }
    }
}

// ------------------------------------------------------------------ hardware write-watch
static const int kMaxWriters = 16;
struct Writer { uintptr_t rip; std::atomic<int> hits; uintptr_t stack[8]; int depth; DWORD tid; };
static Writer g_writers[kMaxWriters];
static std::atomic<int> g_writerCount{0};
static std::atomic<bool> g_watchActive{false};
static uintptr_t g_watchAddr = 0;

static int UnwindStack(CONTEXT ctx, uintptr_t* out, int max) {
    int n = 0;
    for (; n < max; ++n) {
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (!fn) {  // leaf function: return address on top of stack
            if (!SafeRead((void*)ctx.Rsp, &ctx.Rip, 8)) break;
            ctx.Rsp += 8;
        } else {
            void* handlerData = nullptr; DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
        }
        if (!ctx.Rip) break;
        out[n] = (uintptr_t)ctx.Rip;
    }
    return n;
}

static LONG CALLBACK WatchVeh(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    if (!(c->Dr6 & 0x1)) return EXCEPTION_CONTINUE_SEARCH;  // not our DR0 hit
    c->Dr6 = 0;
    if (!g_watchActive) return EXCEPTION_CONTINUE_EXECUTION;
    uintptr_t rip = (uintptr_t)c->Rip;  // instruction AFTER the write (data breakpoints trap after)
    int n = g_writerCount.load();
    for (int i = 0; i < n; ++i) if (g_writers[i].rip == rip) { ++g_writers[i].hits; return EXCEPTION_CONTINUE_EXECUTION; }
    int idx = g_writerCount.fetch_add(1);
    if (idx < kMaxWriters) {
        Writer& w = g_writers[idx];
        w.rip = rip; w.hits = 1; w.tid = GetCurrentThreadId();
        w.depth = UnwindStack(*c, w.stack, 8);
    } else g_writerCount = kMaxWriters;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static int SetDr0OnAllThreads(uintptr_t addr, bool enable) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{sizeof(te)};
    DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    int count = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != (DWORD)-1) {
            CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &ctx)) {
                if (enable) {
                    ctx.Dr0 = addr;
                    ctx.Dr7 = (ctx.Dr7 & ~0xF0003ull) | 0x1ull | (0x1ull << 16) | (0x3ull << 18);  // L0, write, 4 bytes
                } else {
                    ctx.Dr0 = 0;
                    ctx.Dr7 &= ~0xF0003ull;
                }
                ctx.Dr6 = 0;
                if (SetThreadContext(t, &ctx)) ++count;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return count;
}

static void WriteWatch(uintptr_t addr, int ms) {
    g_writerCount = 0;
    g_watchAddr = addr;
    PVOID veh = AddVectoredExceptionHandler(1, WatchVeh);
    g_watchActive = true;
    int n = SetDr0OnAllThreads(addr, true);
    LOGI("=== Write-watch on %p for %d ms (hardware breakpoint on %d threads). Keep moving. ===", (void*)addr, ms, n);
    Sleep(ms);
    g_watchActive = false;
    SetDr0OnAllThreads(addr, false);
    Sleep(50);  // let in-flight exceptions drain before removing the handler
    RemoveVectoredExceptionHandler(veh);
    int wc = std::min(g_writerCount.load(), kMaxWriters);
    LOGI("Write-watch finished: %d distinct writing instruction(s)", wc);
    for (int i = 0; i < wc; ++i) {
        Writer& w = g_writers[i];
        char loc[160]; Where(w.rip, loc, sizeof(loc));
        LOGI("  WRITER %d: after %s  hits=%d tid=%lu", i, loc, w.hits.load(), w.tid);
        for (int k = 0; k < w.depth; ++k) { Where(w.stack[k], loc, sizeof(loc)); LOGI("      #%d %s", k, loc); }
    }
}

// ------------------------------------------------------------------ scan thread
static DWORD WINAPI ScanThread(void*) {
    LOGI("=== Projection scan v2 started (aspect %.4f) ===", g_aspect);
    if (CamStat* hc = HotCamera()) {
        LOGI("Hot camera (most SetFov calls): %p calls=%d fov=%.2f", hc->self.load(), hc->calls.load(), hc->fov.load());
        float f[128];
        if (SafeRead(hc->self.load(), f, sizeof(f))) {
            for (int row = 0; row < 128; row += 16) {
                char line[512]; int n = 0;
                for (int k = 0; k < 16; ++k) n += snprintf(line + n, sizeof(line) - n, "%.4g ", f[row + k]);
                LOGI("  hotcam+0x%03X: %s", row * 4, line);
            }
        }
    }
    g_rawCount = 0; g_totalHits = 0; g_hitCount = 0;
    LARGE_INTEGER t0, t1, f; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&f);
    unsigned long long scanned = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (char* p = nullptr; VirtualQuery(p, &mbi, sizeof(mbi)); p = (char*)mbi.BaseAddress + mbi.RegionSize) {
        DWORD prot = mbi.Protect;
        bool rw = (prot & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)) != 0;
        bool bad = (prot & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) != 0;
        if (mbi.State != MEM_COMMIT || !rw || bad) continue;
        ScanRegion((const char*)mbi.BaseAddress, mbi.RegionSize);
        scanned += mbi.RegionSize;
    }
    QueryPerformanceCounter(&t1);
    // jittered first, then by address
    std::stable_sort(g_raw, g_raw + g_rawCount, [](const ProjHit& x, const ProjHit& y) { return x.jittered > y.jittered; });
    int jittered = 0;
    for (int i = 0; i < g_rawCount; ++i) jittered += g_raw[i].jittered;
    g_hitCount = std::min(g_rawCount, kKeep);
    memcpy(g_hits, g_raw, sizeof(ProjHit) * g_hitCount);
    LOGI("Scanned %.1f MB in %.2f s: %d screen-aspect projections (%d jittered), analysing %d", scanned / 1048576.0,
         double(t1.QuadPart - t0.QuadPart) / f.QuadPart, g_totalHits, jittered, g_hitCount);
    for (int i = 0; i < g_hitCount; ++i) {
        FindRotations(i);
        const ProjHit& h = g_hits[i];
        LOGI("  P%d %p %s%s hfov %.2f c=%.6g d=%.6g jitter=%.5f,%.5f, %d rotation blocks", i, h.addr,
             h.columnMajor ? "col-major" : "row-major", h.jittered ? " JITTERED" : "",
             2.f * std::atan(1.f / h.a) * 57.2958f, h.c, h.d, h.jx, h.jy, g_rotCount[i]);
    }
    LOGI("=== Watch phase: 20 s. Look left/right, up/down, then drive. ===");
    for (int s = 0; s < 40; ++s) { SampleWatch(s); Sleep(500); }

    // pick the block that rotated most
    int bi = -1, bk = -1; float best = 0;
    for (int i = 0; i < g_hitCount; ++i)
        for (int k = 0; k < g_rotCount[i]; ++k)
            if (g_rot[i][k].maxAngle > best) { best = g_rot[i][k].maxAngle; bi = i; bk = k; }
    if (bi < 0 || best < 5.f) {
        LOGW("No rotation block followed the view (max %.1f deg). Scan again while looking around.", best);
    } else {
        const char* blk = (const char*)g_hits[bi].addr + g_rot[bi][bk].offset;
        float m[12]; float pos[3] = {};
        if (SafeRead(blk, m, 48)) CameraFromView(m, pos);
        LOGI("BEST VIEW CANDIDATE: %p (P%d %+d bytes), rotated %.1f deg during watch; projection %p %s%s; camPos(%.2f %.2f %.2f)",
             blk, bi, g_rot[bi][bk].offset, best, g_hits[bi].addr, g_hits[bi].columnMajor ? "col-major" : "row-major",
             g_hits[bi].jittered ? " jittered" : "", pos[0], pos[1], pos[2]);
        WriteWatch((uintptr_t)blk, 3000);
        LOGI("Projection writers:");
        WriteWatch((uintptr_t)g_hits[bi].addr, 1500);
    }
    LOGI("=== Scan finished. Press F9 again for a new scan. ===");
    g_scanning = false;
    return 0;
}

// ------------------------------------------------------------------ view probe (v3)
// exe RVA 0x1FA8FA0 = UploadViewConstants(RenderView* rv, ViewConstants* dst, bool flag).
// Mapped from the disassembly (see docs): rv+0x3EC view matrix, rv+0x46C[2] projection
// (double-buffered by flag), rv+0x62C[2] previous view-proj, rv+0x744[2] view-proj (+inverse?),
// rv+0x7C4[2], rv+0x6AC camera world position, rv+0xA88 world origin offset.
static const uint32_t kUploadViewRva = 0x1FA8FA0;
static const uint8_t kUploadViewSig[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x45, 0x0F,
                                         0xB6, 0xC0, 0x4C, 0x8D, 0x99, 0xC4, 0x07, 0x00, 0x00, 0x48, 0x8B, 0xD9};
using PFN_UploadView = uint64_t(__fastcall*)(void* rv, void* dst, uint8_t flag);  // return value passed through
static PFN_UploadView o_UploadView = nullptr;

struct ViewStat { std::atomic<void*> rv{nullptr}; std::atomic<int> calls{0}; std::atomic<int> lastFlag{0}; };
static const int kMaxViews = 32;
static ViewStat g_views[kMaxViews];
static std::atomic<int> g_uploadCalls{0};

static uint64_t __fastcall Hook_UploadView(void* rv, void* dst, uint8_t flag) {
    ++g_uploadCalls;
    ViewStat* slot = nullptr;
    for (auto& v : g_views) if (v.rv.load() == rv) { slot = &v; break; }
    if (!slot)
        for (auto& v : g_views) { void* e = nullptr; if (v.rv.compare_exchange_strong(e, rv)) { slot = &v; break; } }
    if (slot) { ++slot->calls; slot->lastFlag = flag; }
    stereo::OnUploadView(rv);
    return o_UploadView(rv, dst, flag);
}

static bool ViewProjOf(void* rv, int flag, ProjHit& h) {
    float m[16];
    const char* p = (const char*)rv + 0x46C + ((flag ^ 1) * 64);
    return SafeRead(p, m, 64) && IsProjection(m, h);
}

static void DumpFloats(const char* tag, const void* base, int from, int to) {
    for (int off = from; off < to; off += 64) {
        float f[16];
        if (!SafeRead((const char*)base + off, f, 64)) { LOGI("  %s+0x%03X: <unreadable>", tag, off); continue; }
        char line[600]; int n = 0;
        for (int k = 0; k < 16; ++k) n += snprintf(line + n, sizeof(line) - n, "%.5g ", f[k]);
        LOGI("  %s+0x%03X: %s", tag, off, line);
    }
}

// exe RVA 0x1FA9B50 = CopyFrameViews(dst, src): memcpy(dst, src, 0x2AF20). Once per frame the game
// copies its staging block of RenderViews (stride 0xAB0) into the renderer; every write the probe saw
// on rv+0x3EC/0x46C/0x6AC came from this copy (caller exe+0x1A78326, dst = [exe+0x5867A00]+0x170).
static const uint32_t kFrameCopyRva = 0x1FA9B50;
static const uint8_t kFrameCopySig[] = {0x41, 0xB8, 0x20, 0xAF, 0x02, 0x00, 0xE9};
static const size_t kFrameBlock = 0x2AF20;
using PFN_FrameCopy = void*(__fastcall*)(void* dst, const void* src);
static PFN_FrameCopy o_FrameCopy = nullptr;
static std::atomic<char*> g_copyDst{nullptr};
static std::atomic<const char*> g_copySrc{nullptr};
static std::atomic<int> g_copyCalls{0};

// Nudge test: after the copy, move the main view's eye sideways by g_nudgeMeters along the camera's
// right axis, keeping every derived matrix in the RenderView consistent. Proves we can override the
// camera before rendering (the basis for per-eye stereo and head tracking).
static std::atomic<void*> g_nudgeRV{nullptr};
static std::atomic<bool> g_nudgeOn{false};
static float g_nudgeMeters = 0.5f;
static std::atomic<int> g_nudgeApplied{0};
static const int kNudgeFrom = 0x3B0, kNudgeTo = 0xAC0;

static bool Near(float a, float b, float tol) { return std::fabs(a - b) <= tol * (1.f + std::fabs(b)); }

static void ApplyNudge(char* rv, int flag) {
    float V[16], P[16], pos[3];
    memcpy(V, rv + 0x3EC, 64);
    memcpy(P, rv + 0x46C + ((flag ^ 1) * 64), 64);
    memcpy(pos, rv + 0x6AC, 12);
    if (!One(V[15]) || !Z(V[3]) || !Z(P[1])) return;          // not the layout we mapped: do nothing
    const float d = g_nudgeMeters;
    const float right[3] = {V[0], V[4], V[8]};                // row-vector view: column 0 = camera right (world)
    float VP[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) { float a = 0; for (int k = 0; k < 4; ++k) a += V[r * 4 + k] * P[k * 4 + c]; VP[r * 4 + c] = a; }
    bool first = g_nudgeApplied.load() == 0;
    char done[512]; int dn = 0; done[0] = 0;
    for (int off = kNudgeFrom; off + 64 <= kNudgeTo; off += 4) {
        float* B = (float*)(rv + off);
        // eye position copies
        if (off + 12 <= kNudgeTo && Near(B[0], pos[0], 1e-6f) && Near(B[1], pos[1], 1e-6f) && Near(B[2], pos[2], 1e-6f)) {
            for (int i = 0; i < 3; ++i) B[i] += d * right[i];
            if (first) dn += snprintf(done + dn, sizeof(done) - dn, "pos@%X ", off);
            off += 8; continue;
        }
        // world view matrix copies: translate in view space (x_view' = x_view - d)
        bool isV = true;
        for (int i = 0; i < 16 && isV; ++i) isV = Near(B[i], V[i], 1e-5f);
        if (isV) {
            B[12] -= d;
            if (first) dn += snprintf(done + dn, sizeof(done) - dn, "view@%X ", off);
            off += 60; continue;
        }
        // world view-projection copies (z column and jitter may differ): VP' row3 = VP row3 - d * P row0
        bool isVP = std::fabs(VP[12]) > 1.f;   // has world translation (camera-relative ones are skipped)
        for (int r = 0; r < 4 && isVP; ++r)
            for (int c : {0, 1, 3}) if (!Near(B[r * 4 + c], VP[r * 4 + c], 3e-3f)) { isVP = false; break; }
        if (isVP) {
            for (int c = 0; c < 4; ++c) B[12 + c] -= d * P[c];
            if (first) dn += snprintf(done + dn, sizeof(done) - dn, "viewproj@%X ", off);
            off += 60; continue;
        }
    }
    if (first) LOGI("Nudge %.2f m applied to RenderView %p: %s", d, rv, done);
    ++g_nudgeApplied;
}

static void* __fastcall Hook_FrameCopy(void* dst, const void* src) {
    research::OnFrameViews(src);
    void* r = o_FrameCopy(dst, src);
    stereo::OnFrameViewsCopied();
    ++g_copyCalls;
    g_copyDst = (char*)dst; g_copySrc = (const char*)src;
    char* rv = (char*)g_nudgeRV.load();
    if (g_nudgeOn && rv && rv >= (char*)dst && rv + kNudgeTo <= (char*)dst + kFrameBlock) {
        int flag = 1;
        for (auto& v : g_views) if (v.rv.load() == rv) { flag = v.lastFlag; break; }
        ApplyNudge(rv, flag);
    }
    return r;
}

static void* PickMainView() {
    void* main = nullptr; int mainCalls = -1;
    for (auto& v : g_views) {
        void* rv = v.rv.load(); if (!rv) continue;
        ProjHit h{};
        if (ViewProjOf(rv, v.lastFlag, h) && h.jittered && v.calls > mainCalls) { main = rv; mainCalls = v.calls; }
    }
    return main;
}

static DWORD WINAPI ViewProbeThread(void*) {
    LOGI("=== View probe started (UploadView calls so far: %d) ===", g_uploadCalls.load());
    void* main = nullptr; int mainCalls = -1;
    for (auto& v : g_views) {
        void* rv = v.rv.load();
        if (!rv) continue;
        int flag = v.lastFlag;
        ProjHit h{}; bool isP = ViewProjOf(rv, flag, h);
        float pos[3] = {}; SafeRead((char*)rv + 0x6AC, pos, 12);
        LOGI("  RenderView %p calls=%d flag=%d proj=%s%s hfov=%.2f pos(%.2f %.2f %.2f)", rv, v.calls.load(), flag,
             isP ? (h.columnMajor ? "col" : "row") : "none", isP && h.jittered ? " JITTERED" : "",
             isP ? 2.f * std::atan(1.f / h.a) * 57.2958f : 0.f, pos[0], pos[1], pos[2]);
        if (isP && h.jittered && v.calls > mainCalls) { main = rv; mainCalls = v.calls; }
    }
    if (!main) {
        LOGW("No jittered main render view identified; falling back to the most-called view");
        for (auto& v : g_views) if (v.rv.load() && v.calls > mainCalls) { main = v.rv.load(); mainCalls = v.calls; }
    }
    if (!main) { LOGW("No render views captured yet"); g_scanning = false; return 0; }
    LOGI("MAIN RENDER VIEW: %p", main);
    g_nudgeRV = main;
    LOGI("-- dump t=0 (rv+0x3C0 .. +0xAC0) --");
    DumpFloats("rv", main, 0x3C0, 0xAC0);
    Sleep(1000);
    LOGI("-- dump t=1s --");
    DumpFloats("rv", main, 0x3C0, 0xAC0);
    LOGI("=== Watch: 5 s of main view samples ===");
    for (int s = 0; s < 10; ++s) {
        float v[16], pos[3];
        if (SafeRead((char*)main + 0x3EC, v, 64) && SafeRead((char*)main + 0x6AC, pos, 12))
            LOGI("  s%02d view r0(%.4f %.4f %.4f) r3(%.3f %.3f %.3f)  pos(%.3f %.3f %.3f)",
                 s, v[0], v[1], v[2], v[12], v[13], v[14], pos[0], pos[1], pos[2]);
        Sleep(500);
    }
    char* dst = g_copyDst.load(); const char* src = g_copySrc.load();
    LOGI("Frame copy: calls=%d dst=%p src=%p (main view at dst+0x%llX)", g_copyCalls.load(), dst, src,
         dst ? (unsigned long long)((char*)main - dst) : 0ull);
    if (dst && src && (char*)main >= dst && (char*)main < dst + kFrameBlock) {
        uintptr_t staging = (uintptr_t)src + ((char*)main - dst);
        LOGI("Staging main view at %p", (void*)staging);
        DumpFloats("staging", (void*)staging, 0x3C0, 0x480);
        LOGI("Writers of STAGING view matrix (+0x3EC):");
        WriteWatch(staging + 0x3EC, 2500);
        LOGI("Writers of STAGING camera position (+0x6AC):");
        WriteWatch(staging + 0x6AC, 1500);
        LOGI("Writers of STAGING projection (+0x46C):");
        WriteWatch(staging + 0x46C, 1500);
    } else {
        LOGW("Frame copy hook has not seen the main view's block; staging watch skipped");
    }
    LOGI("=== View probe finished. F9 = view probe again, F8 = projection scan, F7 = nudge test. ===");
    g_scanning = false;
    return 0;
}

static bool g_viewHook = false, g_copyHook = false;
static int g_nudgeKey = VK_F7;
static bool g_nudgeKeyWasDown = false;

// ------------------------------------------------------------------ public API
static int g_scanKey = VK_F9;
static int g_projScanKey = VK_F8;
static bool g_keyWasDown = false, g_projKeyWasDown = false;

void Init(const wchar_t* iniPath) {
    g_scanKey = GetPrivateProfileIntW(L"CameraFinder", L"ScanKey", VK_F9, iniPath);
    g_projScanKey = GetPrivateProfileIntW(L"CameraFinder", L"ProjectionScanKey", VK_F8, iniPath);
    const bool diag = GetPrivateProfileIntW(L"VR", L"DiagnosticKeys", 0, iniPath) != 0;
    if (!diag) g_scanKey = g_projScanKey = 0;
    if (!GetPrivateProfileIntW(L"CameraFinder", L"HookSetFov", 1, iniPath)) return;
    static const sigscan::Func fSetFov{"SetFov", kSetFovRva, kSetFovSig, sizeof(kSetFovSig),
        "48 8B C4 55 53 48 8D 68 A1 48 81 EC F8 00 00 00 0F 29 70 D8 48 8B D9",
        "0F 2F 35 ?? ?? ?? ?? 76 1C 0F 2F 35 ?? ?? ?? ?? 73 13 F3 0F 11 71 6C", -1, 0xAB};
    static const sigscan::Func fUploadView{"UploadView", kUploadViewRva, kUploadViewSig, sizeof(kUploadViewSig),
        "48 89 5C 24 08 57 48 83 EC 50 45 0F B6 C0 4C 8D 99 C4 07 00 00 48 8B D9",
        "4C 8D 91 44 07 00 00 41 8B C0", -1, 0xD3};
    static const sigscan::Func fFrameCopy{"FrameCopy", kFrameCopyRva, kFrameCopySig, sizeof(kFrameCopySig),
        "41 B8 20 AF 02 00 E9 ?? ?? ?? ?? CC", nullptr, 0, 0};   // leaf: a 0x2AF20-byte copy, then a jump
    const uintptr_t exe = (uintptr_t)ExeBase();
    uint8_t* target = (uint8_t*)sigscan::Find(fSetFov);
    MH_STATUS s = MH_UNKNOWN;
    if (!target) {
        LOGW("SetFov not found in this game build - SetFov hook skipped");
    } else {
        s = MH_CreateHook(target, (void*)&Hook_SetFov, (void**)&o_SetFov);
        if (s == MH_OK) s = MH_EnableHook(target);
        LOGI("SetFov observation hook at exe+0x%X: %s", (unsigned)((uintptr_t)target - exe), MH_StatusToString(s));
    }

    uint8_t* uv = (uint8_t*)sigscan::Find(fUploadView);
    if (!uv) {
        LOGW("UploadView not found in this game build - view probe unavailable (F9 falls back to projection scan)");
        return;
    }
    s = MH_CreateHook(uv, (void*)&Hook_UploadView, (void**)&o_UploadView);
    if (s == MH_OK) s = MH_EnableHook(uv);
    g_viewHook = (s == MH_OK);
    LOGI("UploadView observation hook at exe+0x%X: %s", (unsigned)((uintptr_t)uv - exe), MH_StatusToString(s));

    g_nudgeKey = diag ? GetPrivateProfileIntW(L"CameraFinder", L"NudgeKey", VK_F7, iniPath) : 0;
    wchar_t nb[32];
    GetPrivateProfileStringW(L"CameraFinder", L"NudgeMeters", L"0.5", nb, 32, iniPath);
    g_nudgeMeters = (float)_wtof(nb);
    if (!(g_nudgeMeters > -2.f && g_nudgeMeters < 2.f)) g_nudgeMeters = 0.5f;
    uint8_t* fc = (uint8_t*)sigscan::Find(fFrameCopy);
    if (!fc) {
        LOGW("FrameCopy not found in this game build - staging watch and nudge test unavailable");
        return;
    }
    s = MH_CreateHook(fc, (void*)&Hook_FrameCopy, (void**)&o_FrameCopy);
    if (s == MH_OK) s = MH_EnableHook(fc);
    g_copyHook = (s == MH_OK);
    LOGI("FrameCopy hook at exe+0x%X: %s (nudge key %d, %.2f m)", (unsigned)((uintptr_t)fc - exe), MH_StatusToString(s), g_nudgeKey, g_nudgeMeters);
}

void OnFrame(HWND, UINT w, UINT h) {
    if (w && h) g_aspect = float(w) / float(h);
    bool bench = GetEnvironmentVariableW(L"RCVR_AUTOSCAN", nullptr, 0) != 0;  // bench testing only
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId() && !bench) { g_keyWasDown = false; return; }
    bool down = g_scanKey && (GetAsyncKeyState(g_scanKey) & 0x8000) != 0;
    static int frames = 0;
    if (bench && ++frames == 30) { down = true; g_keyWasDown = false; }
    if (down && !g_keyWasDown && !g_scanning.exchange(true)) {
        HANDLE t = CreateThread(nullptr, 0, g_viewHook ? ViewProbeThread : ScanThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t); else g_scanning = false;
    }
    g_keyWasDown = down;
    bool pdown = g_projScanKey && (GetAsyncKeyState(g_projScanKey) & 0x8000) != 0;
    if (pdown && !g_projKeyWasDown && !g_scanning.exchange(true)) {
        HANDLE t = CreateThread(nullptr, 0, ScanThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t); else g_scanning = false;
    }
    g_projKeyWasDown = pdown;
    bool ndown = g_nudgeKey && (GetAsyncKeyState(g_nudgeKey) & 0x8000) != 0;
    if (ndown && !g_nudgeKeyWasDown && g_copyHook) {
        if (!g_nudgeOn) {
            void* m = PickMainView();
            if (m) { g_nudgeRV = m; g_nudgeApplied = 0; g_nudgeOn = true; LOGI("Nudge ON: main view %p, %.2f m to the right", m, g_nudgeMeters); }
            else LOGW("Nudge: no main render view identified yet");
        } else {
            g_nudgeOn = false; LOGI("Nudge OFF (applied on %d frames)", g_nudgeApplied.load());
        }
    }
    g_nudgeKeyWasDown = ndown;
}

} // namespace camfind
