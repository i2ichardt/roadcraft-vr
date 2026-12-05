# Update-proofing: finding game functions after a patch

The mod hooks 9 functions inside `Roadcraft - Retail.exe`. A game patch moves them, so a fixed address
alone would break the mod (it used to switch the feature off with a "signature mismatch" warning).
`src/proxy/sig_scan.cpp` now finds each one in layers, reading only the game's code in memory
(no file on disk is touched):

1. **Known address** - the tested build's address still has the expected first bytes. Instant; this is
   the normal case and logs nothing extra.
2. **Start pattern** - the function's first bytes with addresses wildcarded, accepted only if it matches
   exactly once in the game's code.
3. **Body anchor** - a pattern from inside the function built on record sizes / field offsets (rarely
   changed by patches); the start comes from the exe's unwind table (.pdata).
4. **Shape check** - a hit from 2 or 3 must begin exactly at an unwind-table function start and be
   within half to double the tested size. Otherwise it is rejected.
5. **Not found** - the feature stays off, exactly as before (the game is never patched blindly).

The log shows `Lookup: ... found by start pattern / body anchor at exe+0x...` when the fallback was used,
then the usual `... hook at exe+0x...: MH_OK` line.

| Function | Tested address | Size | Body anchor |
|---|---|---|---|
| DeriveRenderView | 0x1FA8060 | 0x3CF | `0F 11 41 44 0F 10 4A 10 0F 29 78 D8` |
| BuildProjection | 0x23BDD10 | 0x163 | `F3 0F 10 81 D0 02 00 00 48 8B FA` |
| AddView | 0x1FA93E0 | 0x6BB | view count +0x2AC08 vs the 64-view limit |
| UI marker projection | 0x23BF410 | leaf | fixed offset 0x18 |
| Game camera view update | 0x244BA40 | 0x1D8 | `0F 29 78 D8 48 8D 51 20 44 0F 29 40 C8 ...` |
| PIP view (experiment) | 0x17540A0 | 0x82 | `48 8B FA 4D 85 C0 0F 85 ...` |
| SetFov | 0x1307A10 | 0xAB | FOV range checks, store to +0x6C |
| UploadView | 0x1FA8FA0 | 0xD3 | `4C 8D 91 44 07 00 00 41 8B C0` |
| FrameCopy | 0x1FA9B50 | leaf | (start pattern only: 0x2AF20-byte copy + jump) |

**Offline test:** `tools/sigtest/sigtest.cpp` loads the exe as data and checks every function through
each layer separately. Result on the current build (2026-12-05): ALL PASS.

**Limits:** a patch that rewrites one of these functions (not just moves it) can defeat all patterns;
the mod then turns that feature off and logs `NOT FOUND`. Struct offsets used by the hooks
(e.g. CamDesc fields) are not re-verified automatically; a big patch still needs a quick check.
