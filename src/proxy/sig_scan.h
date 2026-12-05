// Update-proof function lookup. Each game function the mod hooks is found in layers:
//   1. Known address: the bytes at the address of the tested game build match its prologue (instant).
//   2. Start pattern: a byte pattern of the function's start (addresses and call targets wildcarded) that
//      matches exactly once in the game's code.
//   3. Body anchor: a pattern from inside the function built on values a patch rarely changes (record
//      sizes, field offsets); the function start comes from the exe's unwind table (.pdata), or from a
//      fixed offset for leaf functions that have no unwind entry.
//   4. Shape check: a function found by 2 or 3 must start exactly at an unwind-table entry and have about
//      the expected size, or it is not used.
//   5. Nothing found: nullptr, and the caller leaves that feature off (as before).
#pragma once
#include <cstdint>
#include <cstddef>

namespace sigscan {

struct Func {
    const char* name;
    uint32_t rva;            // address in the tested game build
    const uint8_t* sig;      // its first bytes there (exact)
    size_t sigLen;
    const char* start;       // start pattern, "48 8B ?? ..." (nullptr = none)
    const char* body;        // body anchor pattern (nullptr = none)
    int bodyOff;             // body anchor's offset from the function start; -1 = take the start from .pdata
    uint32_t size;           // function size in the tested build (from .pdata), 0 = leaf / unknown
};

// Looks the function up in the module at `base` (nullptr = the game exe). Logs how it was found.
// `how` (optional) receives 0 = not found, 1 = known address, 2 = start pattern, 3 = body anchor.
void* Find(const Func& f, void* base = nullptr, int* how = nullptr);

// Unwind-table lookup: start and size of the function containing `addr` (follows chained entries).
bool FunctionAt(void* base, const void* addr, uintptr_t* start, uint32_t* size);

// Logging hook for tests (default: the mod's log).
using LogFn = void (*)(const char* msg);
void SetLog(LogFn fn);

}  // namespace sigscan
