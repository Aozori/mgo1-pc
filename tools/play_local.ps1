# Start the local test server (MariaDB, mgops, STUN, web stand-in) if it isn't
# running yet, then the game in a live window. Everything listens on 127.0.0.1.
#
#   powershell -ExecutionPolicy Bypass -File tools\play_local.ps1 -Iso "D:\path\to\disc2.iso"
#
# -Iso can be left out when the MGO_ISO environment variable holds the path.
# -NoGame starts only the servers; -Extra passes more options to mgo1-run.
# See docs/LOCAL_SERVER.md for the one-time setup of server\.
param(
    [string]$Iso = $env:MGO_ISO,
    [switch]$NoGame,
    [string[]]$Extra = @()
)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Server = Join-Path $Root 'server'

function Test-Tcp([int]$Port) { [bool](Get-NetTCPConnection -LocalAddress 127.0.0.1 -LocalPort $Port -State Listen -ErrorAction SilentlyContinue) }
function Test-Udp([int]$Port) { [bool](Get-NetUDPEndpoint -LocalAddress 127.0.0.1 -LocalPort $Port -ErrorAction SilentlyContinue) }
function Wait-Tcp([int]$Port, [string]$Name) {
    for ($i = 0; $i -lt 60; $i++) { if (Test-Tcp $Port) { return }; Start-Sleep -Milliseconds 500 }
    throw "$Name did not start listening on port $Port (see the logs in server\)"
}

if (-not (Test-Path (Join-Path $Server 'mgops\bin'))) { throw "server\ is not set up yet; see docs\LOCAL_SERVER.md" }

if (Test-Tcp 3306) { 'database: already running' } else {
    'database: starting'
    Start-Process -WindowStyle Hidden -FilePath (Join-Path $Server 'mariadb\bin\mysqld.exe') `
        -ArgumentList "--defaults-file=`"$Server\data\my.ini`"", '--console' `
        -RedirectStandardError (Join-Path $Server 'mariadb.log') -RedirectStandardOutput (Join-Path $Server 'mariadb.out.log')
    Wait-Tcp 3306 'MariaDB'
}

if (Test-Tcp 5731) { 'mgops: already running' } else {
    'mgops: starting'
    New-Item -ItemType Directory -Force (Join-Path $Server 'tmp') | Out-Null
    Start-Process -WindowStyle Hidden -WorkingDirectory (Join-Path $Server 'mgops') -FilePath (Join-Path $Root 'jdk\bin\java.exe') `
        -ArgumentList "-Djdk.net.unixdomain.tmpdir=$Server\tmp", '-cp', '"bin;lib/*"', 'com.savemgo.mgo1.GameServer' `
        -RedirectStandardOutput (Join-Path $Server 'mgops.log') -RedirectStandardError (Join-Path $Server 'mgops.err.log')
    Wait-Tcp 5731 'mgops'
}

if (Test-Udp 3478) { 'stun: already running' } else {
    'stun: starting'
    Start-Process -WindowStyle Hidden -WorkingDirectory $Root -FilePath 'python' -ArgumentList '-I', 'tools\stun_server.py' `
        -RedirectStandardOutput (Join-Path $Server 'stun.log') -RedirectStandardError (Join-Path $Server 'stun.err.log')
}

if (Test-Tcp 80) { 'web: already running' } else {
    'web: starting'
    Start-Process -WindowStyle Hidden -WorkingDirectory $Root -FilePath 'python' `
        -ArgumentList '-I', 'tools\mgo_web.py', '--mariadb', 'server\mariadb\bin\mariadb.exe', '--password-file', 'server\mgops.pw' `
        -RedirectStandardOutput (Join-Path $Server 'web.log') -RedirectStandardError (Join-Path $Server 'web.err.log')
    Wait-Tcp 80 'the web stand-in'
}

if ($NoGame) { return }
if (-not $Iso) { throw 'pass -Iso "<path to the disc 2 ISO>" (or set MGO_ISO)' }
if (-not (Test-Path -LiteralPath $Iso)) { throw "ISO not found: $Iso" }

''
'Controls: arrows = D-pad, I/J/K/L = triangle/square/cross/circle (circle = OK), Enter = START,'
'          Backspace = SELECT, Q/E = L1/R1, 1/3 = L2/R2, hold Tab = fast forward, F12 = screenshot.'
''
$exe = Join-Path $Root 'runtime\build\mgo1-run.exe'
Push-Location $Root
try {
    & $exe 'disc\MGS3_N.unpacked.bin' --iso $Iso --quiet --window --resolve '*=127.0.0.1' --web-base 'http://127.0.0.1/us/mgs3/' @Extra
} finally { Pop-Location }
