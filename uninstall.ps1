# Removes RoadCraft VR from the game folder, restoring a stock install.
# Deletes only what the installer added: dxgi.dll (ours) and the rcvr\ folder. A dxgi.dll from another mod
# that the installer backed up is put back. -KeepSettings keeps rcvr\rcvr.ini and the logs.
param(
  [string]$GameDir = '',
  [switch]$KeepSettings,
  [switch]$KeepLogs   # older name for -KeepSettings
)
$ErrorActionPreference = 'Stop'

function Find-RoadCraft {
  $cands = @('C:\Program Files (x86)\Steam\steamapps\common\RoadCraft')
  $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
  if ($steam) {
    $cands += Join-Path $steam 'steamapps\common\RoadCraft'
    $vdf = Join-Path $steam 'steamapps\libraryfolders.vdf'
    if (Test-Path $vdf) {
      foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) {
        $cands += Join-Path ($m.Groups[1].Value -replace '\\\\', '\') 'steamapps\common\RoadCraft'
      }
    }
  }
  foreach ($c in $cands) { if (Test-Path (Join-Path $c 'root\bin\pc\rcvr\.installed')) { return $c } }
  return $null
}

if (-not $GameDir) { $GameDir = Find-RoadCraft }
if (-not $GameDir) {
  Write-Host 'Could not find an installed copy of RoadCraft VR automatically.'
  $GameDir = (Read-Host 'Paste the RoadCraft folder path (Steam > RoadCraft > Manage > Browse local files) and press Enter').Trim('"', ' ')
}
$bin = Join-Path $GameDir 'root\bin\pc'
if (-not (Test-Path (Join-Path $bin 'rcvr\.installed'))) { Write-Host "RoadCraft VR is not installed in $GameDir."; return }
if (Get-Process -Name 'Roadcraft - Retail' -ErrorAction SilentlyContinue) { throw 'RoadCraft is running - close the game first, then run the uninstaller again.' }
$dll = Join-Path $bin 'dxgi.dll'
if (Test-Path $dll) { Remove-Item $dll -Force }
$bak = Get-ChildItem $bin -Filter 'dxgi.dll.rcvr-backup-*' | Sort-Object Name | Select-Object -Last 1
if ($bak) { Move-Item $bak.FullName $dll; Write-Host "Put back the other mod's dxgi.dll ($($bak.Name))" }
if ($KeepSettings -or $KeepLogs) {
  Remove-Item (Join-Path $bin 'rcvr\.installed')
  Remove-Item (Join-Path $bin 'rcvr\openxr_loader.dll') -ErrorAction SilentlyContinue
  Write-Host "Settings and logs kept in $bin\rcvr (delete that folder to remove them)."
} else {
  Remove-Item (Join-Path $bin 'rcvr') -Recurse -Force
}
Write-Host ''
Write-Host 'RoadCraft VR removed. The game is back to normal.' -ForegroundColor Green
Write-Host 'Optional check: Steam > RoadCraft > Properties > Installed Files > Verify integrity of game files.'
