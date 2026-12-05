// Offline check of the update-proof lookup against a game exe (loaded as data, never run).
// Build (x64 dev prompt): cl /nologo /EHsc /O2 /std:c++20 /DUNICODE /D_UNICODE sigtest.cpp
// Run:   sigtest.exe "<path>\Roadcraft - Retail.exe" Derive=1FA8060 AddView=1FA93E0 UiProj=23BF410 CamView=244BA40
// For each function: finds it by pattern, then checks known address, start pattern only, body anchor
// only, and that a wrong expected size is rejected. Prints ALL PASS or the failures.
#define SIGSCAN_NO_MODLOG
#include "../../src/proxy/sig_scan.cpp"
#include <cstdio>
using sigscan::Func;
struct T { const char* name; uint32_t rva; const char* start; const char* body; int off; uint32_t size; };
static const T kT[] = {
 {"Derive",0x0,"48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC C0 00 00 00 0F 10 02","0F 11 41 44 0F 10 4A 10 0F 29 78 D8",-1,0x3CF},
 {"Proj",0x23BDD10,"48 89 5C 24 08 57 48 81 EC 80 00 00 00 F3 0F 10 81 D0 02 00 00","F3 0F 10 81 D0 02 00 00 48 8B FA",-1,0x163},
 {"AddView",0x0,"48 89 5C 24 08 48 89 74 24 18 48 89 7C 24 20 48 89 54 24 10 55 41 54 41 55 41 56 41 57 48 8D AC 24 70","83 BB 08 AC 02 00 40 7D ?? 48 63 83 08 AC 02 00",-1,0x6BB},
 {"UiProj",0x0,"F3 0F 10 51 50 F3 0F 59 52 04 F3 0F 10 02 F3 0F","F3 0F 59 4A 08 F3 0F 58 D0 F3 0F 58 49 70 F3 0F 58 D1",0x18,0},
 {"CamView",0x0,"48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC 00 01 00 00 0F 29 70 E8 4C","0F 29 78 D8 48 8D 51 20 44 0F 29 40 C8 4C 8D 44 24 74",-1,0x1D8},
 {"AddPipView",0x17540A0,"48 89 5C 24 10 55 56 57 48 8D 6C 24 D0 48 81 EC 30 01 00 00 41 8B F1","48 8B FA 4D 85 C0 0F 85 ?? ?? ?? ?? E8 ?? ?? ?? ?? BB FF FF FF FF",-1,0x82},
 {"SetFov",0x1307A10,"48 8B C4 55 53 48 8D 68 A1 48 81 EC F8 00 00 00 0F 29 70 D8 48 8B D9","0F 2F 35 ?? ?? ?? ?? 76 1C 0F 2F 35 ?? ?? ?? ?? 73 13 F3 0F 11 71 6C",-1,0xAB},
 {"UploadView",0x1FA8FA0,"48 89 5C 24 08 57 48 83 EC 50 45 0F B6 C0 4C 8D 99 C4 07 00 00 48 8B D9","4C 8D 91 44 07 00 00 41 8B C0",-1,0xD3},
 {"FrameCopy",0x1FA9B50,"41 B8 20 AF 02 00 E9 ?? ?? ?? ?? CC",nullptr,0,0},
};
int wmain(int argc, wchar_t** argv) {
  HMODULE h = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
  if (!h) { printf("load failed %lu\n", GetLastError()); return 1; }
  uint8_t* base = (uint8_t*)((uintptr_t)h & ~(uintptr_t)3);
  // rvas from argv pairs name=hex override
  uint32_t rv[9]; for (int i=0;i<9;i++) rv[i]=kT[i].rva;
  for (int a=2;a<argc;a++){ wchar_t n[64]; unsigned v; if (swscanf_s(argv[a], L"%63[^=]=%x", n, 64, &v)==2) for(int i=0;i<9;i++){ wchar_t w[64]; swprintf(w,64,L"%S",kT[i].name); if(!wcscmp(w,n)) rv[i]=v; } }
  int fails=0;
  for (int i=0;i<9;i++) {
    const T& t=kT[i];
    // find truth by start pattern scan alone (no known addr)
    Func probe{t.name, 0xFFFFFFF0u, (const uint8_t*)"", 1, t.start, t.body, t.off, t.size};
    int how=0; uint8_t* truth=(uint8_t*)sigscan::Find(probe, base, &how);
    uint32_t tr = truth ? (uint32_t)(truth-base) : 0;
    uintptr_t fs=0; uint32_t fsz=0; if (truth) sigscan::FunctionAt(base, truth, &fs, &fsz);
    printf("== %-10s truth exe+0x%X (via %d) pdata size 0x%X expected-rva 0x%X %s\n", t.name, tr, how, fsz, rv[i], (rv[i] && rv[i]!=tr)?"MISMATCH":"");
    if (!truth) { fails++; continue; }
    uint8_t sig[16]; memcpy(sig, truth, 16);
    // 1 known
    Func f1{t.name, tr, sig, 16, t.start, t.body, t.off, t.size};
    uint8_t* r=(uint8_t*)sigscan::Find(f1, base, &how); if (r!=truth||how!=1){printf("FAIL known\n");fails++;}
    // 2 wrong rva -> start
    Func f2{t.name, tr+0x40, sig, 16, t.start, t.body, t.off, t.size};
    r=(uint8_t*)sigscan::Find(f2, base, &how); if (r!=truth||how!=2){printf("FAIL start (how %d)\n",how);fails++;}
    // 3 no start -> body
    if (t.body) { Func f3{t.name, tr+0x40, sig, 16, nullptr, t.body, t.off, t.size};
      r=(uint8_t*)sigscan::Find(f3, base, &how); if (r!=truth||how!=3){printf("FAIL body (how %d)\n",how);fails++;} }
    // 4 wrong size -> rejected
    if (t.size) { Func f4{t.name, tr+0x40, sig, 16, t.start, t.body, t.off, t.size*4};
      r=(uint8_t*)sigscan::Find(f4, base, &how); if (r){printf("FAIL shape not rejected\n");fails++;} }
  }
  printf(fails? "\n%d FAILURES\n" : "\nALL PASS\n", fails);
  return fails;
}
