// Update-proof function lookup (see sig_scan.h). Reads only the game's own code and unwind table.
#include "sig_scan.h"
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <vector>
#ifndef SIGSCAN_NO_MODLOG
#include "../common/log.h"
#endif

namespace sigscan {

static void DefaultLog(const char* m) {
#ifndef SIGSCAN_NO_MODLOG
    LOGI("%s", m);
#else
    printf("%s\n", m);
#endif
}
static LogFn g_log = DefaultLog;
void SetLog(LogFn fn) { g_log = fn ? fn : DefaultLog; }
static void L(const char* fmt, ...) {
    char b[512];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof(b), fmt, a); va_end(a);
    g_log(b);
}

struct Image {
    uint8_t* base = nullptr;
    uint8_t* text = nullptr; size_t textSize = 0;
    const RUNTIME_FUNCTION* pdata = nullptr; size_t pdataCount = 0;
};
static bool OpenImage(void* base, Image& im) {
    im.base = (uint8_t*)(base ? base : GetModuleHandleW(nullptr));
    auto* dos = (IMAGE_DOS_HEADER*)im.base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = (IMAGE_NT_HEADERS64*)(im.base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        if (!memcmp(sec[i].Name, ".text", 5)) { im.text = im.base + sec[i].VirtualAddress; im.textSize = sec[i].Misc.VirtualSize; }
    auto& ex = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (ex.VirtualAddress && ex.Size) { im.pdata = (const RUNTIME_FUNCTION*)(im.base + ex.VirtualAddress); im.pdataCount = ex.Size / sizeof(RUNTIME_FUNCTION); }
    return im.text != nullptr;
}

static const RUNTIME_FUNCTION* Lookup(const Image& im, uint32_t rva) {
    size_t lo = 0, hi = im.pdataCount;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const RUNTIME_FUNCTION& f = im.pdata[mid];
        if (rva < f.BeginAddress) hi = mid;
        else if (rva >= f.EndAddress) lo = mid + 1;
        else return &f;
    }
    return nullptr;
}
// Follows UNW_FLAG_CHAININFO entries back to the function's primary entry.
static const RUNTIME_FUNCTION* Primary(const Image& im, const RUNTIME_FUNCTION* f) {
    for (int guard = 0; f && guard < 16; ++guard) {
        if (f->UnwindData & 1) return f;  // (indirect entry, not used by MSVC x64 for code ranges)
        const uint8_t* ui = im.base + f->UnwindData;
        uint8_t flags = ui[0] >> 3, codes = ui[2];
        if (!(flags & 4)) return f;  // UNW_FLAG_CHAININFO
        const RUNTIME_FUNCTION* parent = (const RUNTIME_FUNCTION*)(ui + 4 + ((codes + 1) & ~1) * 2);
        f = Lookup(im, parent->BeginAddress);
    }
    return f;
}
bool FunctionAt(void* base, const void* addr, uintptr_t* start, uint32_t* size) {
    Image im;
    if (!OpenImage(base, im) || !im.pdata) return false;
    const RUNTIME_FUNCTION* f = Primary(im, Lookup(im, (uint32_t)((const uint8_t*)addr - im.base)));
    if (!f) return false;
    if (start) *start = (uintptr_t)(im.base + f->BeginAddress);
    if (size) *size = f->EndAddress - f->BeginAddress;
    return true;
}

static bool Parse(const char* s, std::vector<uint8_t>& b, std::vector<uint8_t>& m) {
    b.clear(); m.clear();
    while (*s) {
        while (*s == ' ') ++s;
        if (!*s) break;
        if (s[0] == '?') { b.push_back(0); m.push_back(0); s += (s[1] == '?') ? 2 : 1; continue; }
        unsigned v = 0;
        if (sscanf_s(s, "%2x", &v) != 1) return false;
        b.push_back((uint8_t)v); m.push_back(1); s += 2;
    }
    return !b.empty();
}
// Address of the only match in .text, nullptr if none or several (*count = matches, capped at 2).
static uint8_t* ScanUnique(const Image& im, const char* pat, int* count) {
    *count = 0;
    std::vector<uint8_t> b, m;
    if (!pat || !Parse(pat, b, m)) return nullptr;
    size_t first = 0;
    while (first < m.size() && !m[first]) ++first;
    if (first == m.size()) return nullptr;
    uint8_t* found = nullptr;
    const uint8_t* end = im.text + im.textSize - b.size();
    const uint8_t* p = im.text + first;
    while (p <= end + first) {
        p = (const uint8_t*)memchr(p, b[first], (size_t)(end + first - p) + 1);
        if (!p) break;
        const uint8_t* c = p - first;
        bool ok = true;
        for (size_t i = 0; i < b.size() && ok; ++i) if (m[i] && c[i] != b[i]) ok = false;
        if (ok) { if (++*count > 1) return nullptr; found = (uint8_t*)c; }
        ++p;
    }
    return found;
}

// Shape check for a function found by pattern: an unwind entry starting exactly there (unless the tested
// build's function is a leaf), with a size near the tested one.
static bool ShapeOk(const Image& im, const Func& f, uint8_t* cand, const char* via) {
    if (!f.size) return true;
    const RUNTIME_FUNCTION* e = im.pdata ? Primary(im, Lookup(im, (uint32_t)(cand - im.base))) : nullptr;
    if (!e || im.base + e->BeginAddress != cand) { L("Lookup: %s %s match at exe+0x%X is not a function start - rejected", f.name, via, (unsigned)(cand - im.base)); return false; }
    uint32_t sz = e->EndAddress - e->BeginAddress;
    if (sz < f.size / 2 || sz > f.size * 2 + 64) { L("Lookup: %s %s match at exe+0x%X has size 0x%X (expected about 0x%X) - rejected", f.name, via, (unsigned)(cand - im.base), sz, f.size); return false; }
    return true;
}

void* Find(const Func& f, void* base, int* how) {
    if (how) *how = 0;
    Image im;
    if (!OpenImage(base, im)) { L("Lookup: %s: cannot read the game's headers", f.name); return nullptr; }
    // 1. known address
    uint8_t* known = im.base + f.rva;
    if (f.rva + f.sigLen <= im.textSize + (size_t)(im.text - im.base) && f.rva >= (uint32_t)(im.text - im.base) &&
        !memcmp(known, f.sig, f.sigLen)) {
        if (how) *how = 1;
        return known;
    }
    L("Lookup: %s not at its known address exe+0x%X (different game build?) - searching", f.name, f.rva);
    // 2. start pattern
    int n = 0;
    if (uint8_t* c = ScanUnique(im, f.start, &n)) {
        if (ShapeOk(im, f, c, "start pattern")) {
            L("Lookup: %s found by start pattern at exe+0x%X", f.name, (unsigned)(c - im.base));
            if (how) *how = 2;
            return c;
        }
    } else if (f.start) L("Lookup: %s start pattern: %s", f.name, n ? "several matches" : "no match");
    // 3. body anchor
    if (uint8_t* c = ScanUnique(im, f.body, &n)) {
        uint8_t* s = nullptr;
        if (f.bodyOff >= 0) s = c - f.bodyOff;
        else {
            const RUNTIME_FUNCTION* e = im.pdata ? Primary(im, Lookup(im, (uint32_t)(c - im.base))) : nullptr;
            if (e) s = im.base + e->BeginAddress;
        }
        if (s && ShapeOk(im, f, s, "body anchor")) {
            L("Lookup: %s found by body anchor at exe+0x%X", f.name, (unsigned)(s - im.base));
            if (how) *how = 3;
            return s;
        }
    } else if (f.body) L("Lookup: %s body anchor: %s", f.name, n ? "several matches" : "no match");
    L("Lookup: %s NOT FOUND - the features that need it stay off", f.name);
    return nullptr;
}

}  // namespace sigscan
