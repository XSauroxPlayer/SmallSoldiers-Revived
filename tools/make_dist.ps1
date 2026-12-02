# Builds the playable release: the game files from the original CD image plus our ddraw.dll, settings and readme.
# Usage: powershell -ExecutionPolicy Bypass -File tools/make_dist.ps1 -Iso "path\to\GLOBOTECH.iso"
# Writes dist\Small Soldiers\ and dist\SmallSoldiers-Revived.zip. Needs 7-Zip and Visual Studio 2022 (C++).
param([Parameter(Mandatory = $true)][string]$Iso)
$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $root "dist"
$game = Join-Path $dist "Small Soldiers"
$zip = Join-Path $dist "SmallSoldiers-Revived.zip"
$sevenZip = "$env:ProgramFiles\7-Zip\7z.exe"
if (-not (Test-Path $sevenZip)) { throw "7-Zip not found: $sevenZip" }

& (Join-Path $root "build.bat")
if ($LASTEXITCODE) { throw "build failed" }

# The files the game needs, as they are on the disc (the installer, DirectX 5 and the localized readmes are left out).
$files = "SmallSoldiers.exe", "EagleBaseDLL.dll", "EagleGUIDLL.dll", "EagleSoundDLL.dll", "16BitBlitters.dll",
         "MSS32.DLL", "MSVCP50.DLL", "Readme.txt", "Content"
Remove-Item $dist -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $game | Out-Null
& $sevenZip x -y "-o$game" $Iso @files | Out-Null
if ($LASTEXITCODE) { throw "extracting $Iso failed" }
if (-not (Test-Path (Join-Path $game "SmallSoldiers.exe"))) { throw "$Iso is not the Small Soldiers: Globotech Design Lab CD" }

Copy-Item (Join-Path $root "wrapper\build\ddraw\Release\ddraw.dll") $game
Copy-Item (Join-Path $root "wrapper\smallsoldiers.ini") $game
Copy-Item (Join-Path $root "docs\README-Revived.txt") $game

& $sevenZip a -tzip -mx=7 $zip $game | Out-Null
if ($LASTEXITCODE) { throw "zip failed" }
Write-Output "$zip ($([math]::Round((Get-Item $zip).Length / 1MB)) MB)"
