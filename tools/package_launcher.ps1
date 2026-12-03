# Puts the launcher and the runtime into dist\MGO-Launcher\ (and a .zip of it) for
# testers: MGOLauncher.exe, mgo1-run.exe and a short readme. Build first
# (runtime\build.cmd). No game data is included: players build the game's files from their
# own disc image in the launcher.
#
#   powershell -ExecutionPolicy Bypass -File tools\package_launcher.ps1
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Build = Join-Path $Root 'runtime\build'
$Out = Join-Path $Root 'dist\MGO-Launcher'
foreach ($f in 'MGOLauncher.exe', 'mgo1-run.exe') {
    if (-not (Test-Path (Join-Path $Build $f))) { throw "$f not built: run runtime\build.cmd first" }
}
New-Item -ItemType Directory -Force $Out | Out-Null
Copy-Item (Join-Path $Build 'MGOLauncher.exe'), (Join-Path $Build 'mgo1-run.exe') $Out -Force
# Without debug information (much smaller); the build folder keeps the full exes, whose
# addresses match the "mgo1-run.exe+0x..." lines of crash reports from this package.
$Strip = Get-ChildItem (Join-Path $Root 'toolchain') -Recurse -Filter 'llvm-strip.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
if ($Strip) { foreach ($f in 'MGOLauncher.exe', 'mgo1-run.exe') { & $Strip.FullName --strip-debug (Join-Path $Out $f) } }
@'
MGO Launcher (public test)

1. Run MGOLauncher.exe.
2. PLAY > BROWSE: choose your disc image of Metal Gear Solid 3: Subsistence, Disc 2
   ("Persistence"), USA (SLUS-21243), as an .iso.
3. BUILD GAME: checks the image against the original disc and builds the game's files
   (a few seconds).
4. NETWORK SETTINGS: enter the revival service's DNS server (from its setup guide).
5. PLAY.

Everything stays in this folder: launcher.ini (settings), game\ (built from your disc),
memcard\ (the memory card), logs\ (the last run). If the game closes on an error, a
crash_*.txt report (and a .dmp) is saved here: please send it with logs\mgo1-run.log
when reporting the problem.

Needs Windows 10 or 11 (64-bit). A Vulkan-capable graphics driver is recommended.
'@ | Set-Content -Encoding utf8 (Join-Path $Out 'README.txt')
$Zip = Join-Path $Root 'dist\MGO-Launcher.zip'
if (Test-Path $Zip) { Remove-Item $Zip }
# Only these three files: the folder itself may have been played in (memory card, settings,
# logs and the game built from a disc, none of which may be handed out).
$Stage = Join-Path ([IO.Path]::GetTempPath()) ('mgo-package-' + [guid]::NewGuid())
$StageDir = Join-Path $Stage 'MGO-Launcher'
New-Item -ItemType Directory $StageDir | Out-Null
foreach ($f in 'MGOLauncher.exe', 'mgo1-run.exe', 'README.txt') { Copy-Item (Join-Path $Out $f) $StageDir }
Compress-Archive -Path $StageDir -DestinationPath $Zip
Remove-Item -Recurse -Force $Stage
"packaged: $Out and $Zip"
