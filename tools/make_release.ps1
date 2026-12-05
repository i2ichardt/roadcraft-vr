# Packages the current build into release\RoadCraftVR-<version>.zip for players.
param([Parameter(Mandatory)][string]$Version, [string]$RepoUrl = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$name = "RoadCraftVR-$Version"
$out = Join-Path $root "release\$name"
if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory -Force "$out\files\rcvr", "$out\licenses" | Out-Null

Copy-Item "$root\build\dxgi.dll" "$out\files\dxgi.dll"
Copy-Item "$root\build\openxr_loader.dll" "$out\files\rcvr\openxr_loader.dll"
Copy-Item "$root\dist\rcvr\rcvr.ini" "$out\files\rcvr\rcvr.ini"
Copy-Item "$root\install.ps1", "$root\uninstall.ps1", "$root\release\Install.bat", "$root\release\Uninstall.bat" $out
Copy-Item "$root\LICENSE" "$out\licenses\RoadCraftVR-LICENSE.txt"
Copy-Item "$root\third_party\minhook\LICENSE.txt" "$out\licenses\MinHook-LICENSE.txt"
Copy-Item "$root\third_party\openxr\LICENSE.txt" "$out\licenses\OpenXR-loader-LICENSE.txt"

# The guide as plain text (Markdown markup removed) for Notepad.
$md = Get-Content "$root\README.md" -Raw
$txt = $md -replace '\*\*', '' -replace '`', '' -replace '\[([^\]]+)\]\(#[^)]*\)', '$1' -replace '\[([^\]]+)\]\(\.\./\.\./([^)]*)\)', ('$1 (' + $RepoUrl + '/$2)') -replace '\[([^\]]+)\]\(([^)]*)\)', '$1 ($2)' -replace '(?m)^> ', '' -replace '(?m)^---\s*$', ('-' * 70)
Set-Content "$out\HOW TO USE - READ ME FIRST.txt" $txt -Encoding UTF8
if ($RepoUrl) { Set-Content "$out\Online guide and updates.url" "[InternetShortcut]`r`nURL=$RepoUrl" -Encoding ASCII }

$zip = Join-Path $root "release\$name.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $out -DestinationPath $zip
Write-Host "Release package: $zip ($([math]::Round((Get-Item $zip).Length / 1MB, 2)) MB)"
