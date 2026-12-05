# Installs RoadCraft VR into the game's bin\pc folder.
# Adds files only: dxgi.dll and the rcvr\ folder. No original game file is modified or overwritten.
# An existing rcvr.ini is backed up, then updated to the current layout with your values kept.
# Works from the release download (files\ folder) or from a source build (build\ + dist\).
param(
  [string]$GameDir = ''
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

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
  foreach ($c in $cands) { if (Test-Path (Join-Path $c 'root\bin\pc\Roadcraft - Retail.exe')) { return $c } }
  return $null
}

if (-not $GameDir) { $GameDir = Find-RoadCraft }
if (-not $GameDir) {
  Write-Host 'Could not find RoadCraft automatically.'
  Write-Host 'In Steam: right-click RoadCraft > Manage > Browse local files, copy that folder path from the address bar.'
  $GameDir = (Read-Host 'Paste the RoadCraft folder path here and press Enter').Trim('"', ' ')
}
$bin = Join-Path $GameDir 'root\bin\pc'
if (-not (Test-Path (Join-Path $bin 'Roadcraft - Retail.exe'))) { throw "RoadCraft not found at $GameDir (expected root\bin\pc\Roadcraft - Retail.exe inside it)" }
if (Get-Process -Name 'Roadcraft - Retail' -ErrorAction SilentlyContinue) { throw 'RoadCraft is running - close the game first, then run the installer again.' }

# Where the mod's files are: release download or source build.
if (Test-Path (Join-Path $root 'files\dxgi.dll')) {
  $srcDll = Join-Path $root 'files\dxgi.dll'; $srcLoader = Join-Path $root 'files\rcvr\openxr_loader.dll'; $template = Join-Path $root 'files\rcvr\rcvr.ini'
} else {
  $srcDll = Join-Path $root 'build\dxgi.dll'; $srcLoader = Join-Path $root 'build\openxr_loader.dll'; $template = Join-Path $root 'dist\rcvr\rcvr.ini'
}
foreach ($f in $srcDll, $srcLoader, $template) { if (-not (Test-Path $f)) { throw "Missing $f - re-download the release (or run build.ps1 for a source build)" } }

$target = Join-Path $bin 'dxgi.dll'
if ((Test-Path $target) -and -not (Test-Path (Join-Path $bin 'rcvr\.installed'))) {
  # Someone else's dxgi.dll (e.g. ReShade). Back it up rather than clobber it; uninstall puts it back.
  $bak = "$target.rcvr-backup-$(Get-Date -Format yyyyMMdd-HHmmss)"
  Copy-Item $target $bak
  Write-Warning "Another mod's dxgi.dll was found. It was backed up to $bak and will be restored on uninstall."
}
New-Item -ItemType Directory -Force (Join-Path $bin 'rcvr\logs') | Out-Null
Copy-Item $srcDll $target -Force
Copy-Item $srcLoader (Join-Path $bin 'rcvr\openxr_loader.dll') -Force
Unblock-File $target -ErrorAction SilentlyContinue
Unblock-File (Join-Path $bin 'rcvr\openxr_loader.dll') -ErrorAction SilentlyContinue

# Settings: the current layout, keeping every value the user already had.
$ini = Join-Path $bin 'rcvr\rcvr.ini'
if (Test-Path $ini) {
  $stamp = Get-Date -Format yyyyMMdd-HHmmss
  Copy-Item $ini "$ini.backup-$stamp"
  $old = @{}; $sec = ''
  foreach ($l in Get-Content $ini) {
    if ($l -match '^\s*\[(.+)\]') { $sec = $Matches[1] }
    elseif ($l -match '^\s*([^;=\s][^=]*?)\s*=(.*)$') { $old["$sec|$($Matches[1])"] = $Matches[2] }
  }
  $kept = 0; $sec = ''
  $out = foreach ($l in Get-Content $template) {
    if ($l -match '^\s*\[(.+)\]') { $sec = $Matches[1]; $l }
    elseif ($l -match '^\s*([^;=\s][^=]*?)\s*=(.*)$' -and $old.ContainsKey("$sec|$($Matches[1])")) { $kept++; "$($Matches[1])=$($old["$sec|$($Matches[1])"])" }
    else { $l }
  }
  Set-Content -Path $ini -Value $out -Encoding ASCII
  Write-Host "Your settings were kept ($kept values); the previous file is saved as rcvr.ini.backup-$stamp"
} else {
  Copy-Item $template $ini
}
Set-Content (Join-Path $bin 'rcvr\.installed') (Get-Date -Format o)
Write-Host ''
Write-Host "RoadCraft VR is installed in: $bin" -ForegroundColor Green
Write-Host "Settings file: $ini"
