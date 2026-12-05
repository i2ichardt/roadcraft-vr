# Builds RoadCraft VR components with MSVC (Visual Studio 2026 / Build Tools).
# Usage:  powershell -ExecutionPolicy Bypass -File build.ps1
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out  = Join-Path $root 'build'
New-Item -ItemType Directory -Force $out, "$out\obj_proxy", "$out\obj_test" | Out-Null

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC x64 toolset not found' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

$xrInc = "/I`"$root\third_party\openxr\include`""
$xrLib = "/LIBPATH:`"$root\third_party\openxr\lib`""
$mh    = "$root\third_party\minhook"
$mhInc = "/I`"$mh\include`""
$mhSrc = "`"$mh\src\hook.c`" `"$mh\src\buffer.c`" `"$mh\src\trampoline.c`" `"$mh\src\hde\hde64.c`""
$common = '/nologo /EHsc /O2 /MT /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN'
$cpp = "$common /std:c++20"

$cmds = @(
  "cl $cpp $xrInc `"$root\src\probe\probe.cpp`" /Fo`"$out\\`" /Fe`"$out\rcvr_probe.exe`" /link $xrLib",
  # dxgi.dll proxy (C++ module + MinHook C sources)
  "cl $cpp /LD $mhInc $xrInc `"$root\src\proxy\proxy.cpp`" `"$root\src\proxy\camera_finder.cpp`" `"$root\src\proxy\stereo.cpp`" `"$root\src\proxy\sl_probe.cpp`" `"$root\src\proxy\ui_sep.cpp`" `"$root\src\proxy\dbg_trace.cpp`" `"$root\src\proxy\display_modes.cpp`" `"$root\src\proxy\mirror.cpp`" `"$root\src\proxy\mp_guard.cpp`" `"$root\src\proxy\research.cpp`" `"$root\src\proxy\sig_scan.cpp`" $mhSrc /Fo`"$out\obj_proxy\\`" /Fe`"$out\dxgi.dll`" /link /DEF:`"$root\src\proxy\dxgi.def`" user32.lib",
  "cl $common $mhInc `"$root\src\testhost\testhost.cpp`" $mhSrc /Fo`"$out\obj_test\\`" /Fe`"$out\testhost.exe`""
)
foreach ($c in $cmds) {
  cmd /c "`"$vcvars`" >nul 2>&1 && $c"
  if ($LASTEXITCODE -ne 0) { throw "Build failed: $c" }
}
Copy-Item "$root\third_party\openxr\lib\openxr_loader.dll" $out -Force
Write-Host "Build OK -> $out"
