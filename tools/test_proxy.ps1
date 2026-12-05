# Tests build\dxgi.dll against the stand-in host (no game involved).
# -Overlay adds a fake overlay that inline-hooks Present like the Steam overlay.
param([switch]$Overlay, [switch]$CameraScan, [switch]$XrBench, [int]$Seconds = 4)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$t = Join-Path $env:TEMP 'rcvr_proxy_test'
Remove-Item $t -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$t\rcvr" | Out-Null
Copy-Item "$root\build\testhost.exe" "$t\Roadcraft - Retail.exe"
Copy-Item "$root\build\dxgi.dll" $t
Copy-Item "$root\build\openxr_loader.dll" "$t\rcvr\"
Set-Content "$t\rcvr\rcvr.ini" "[VR]`r`nEnabled=1" -Encoding ASCII
$args2 = @("$Seconds"); if ($Overlay) { $args2 += '--overlay' }
if ($CameraScan) { $args2[0] = '30'; $env:RCVR_AUTOSCAN = '1' } else { Remove-Item Env:RCVR_AUTOSCAN -ErrorAction SilentlyContinue }
if ($XrBench) { $env:RCVR_XRBENCH = '1' } else { Remove-Item Env:RCVR_XRBENCH -ErrorAction SilentlyContinue }
$p = Start-Process -FilePath "$t\Roadcraft - Retail.exe" -ArgumentList $args2 -NoNewWindow -PassThru -Wait -RedirectStandardOutput "$t\stdout.txt"
Get-Content "$t\stdout.txt"
Write-Host ("exit code: 0x{0:X8}" -f $p.ExitCode)
Write-Host "---- rcvr.log ----"
Get-Content "$t\rcvr\logs\rcvr.log"
