# Start the local test server (MariaDB, mgops, STUN, web stand-in) if it isn't
# running yet, then the game in a live window. By default everything listens on
# 127.0.0.1.
#
#   powershell -ExecutionPolicy Bypass -File tools\play_local.ps1 -Iso "D:\path\to\disc2.iso"
#
# -Iso can be left out when the MGO_ISO environment variable holds the path.
# -NoGame starts only the servers; -Extra passes more options to mgo1-run.
# -Server live connects to SaveMGO's live servers instead (no local servers are started;
#   host names go through this PC's DNS). The MGO_SERVER environment variable (local /
#   live) sets the default. -Server local is the default.
#   -Dns <server> (or MGO_DNS) is the DNS server that answers Konami's old host names for
#   the live service (the one in your PS2 / PCSX2 network settings).
# -Overlay starts the game with the FPS / ping overlay on (F9 toggles it in the window).
# -Scale N renders at N times the PS2 resolution (2-4, Vulkan; the GPU work grows N*N).
# -Address lan (or an IPv4 address) makes mgops, STUN and the web stand-in listen on
#   this PC's LAN address instead, so PCSX2 can join too (with the cheat file from
#   tools\make_pnach.py). That address is reachable from your local network.
# -Stop stops mgops, STUN and the web stand-in (the database keeps running), e.g.
#   before switching address.
# See docs/LOCAL_SERVER.md for the one-time setup of server\.
param(
    [string]$Iso = $env:MGO_ISO,
    [switch]$NoGame,
    [switch]$Overlay,
    [ValidateRange(1, 4)][int]$Scale = 1,
    [string]$Address = '127.0.0.1',
    [switch]$Stop,
    [string]$Server = $(if ($env:MGO_SERVER) { $env:MGO_SERVER } else { 'local' }),
    [string]$Dns = $env:MGO_DNS,
    [string[]]$Extra = @()
)
$ErrorActionPreference = 'Stop'
if ($Scale -gt 1) { $env:MGO_SCALE = "$Scale" }
$Root = Split-Path -Parent $PSScriptRoot
$Mode = $Server
if ($Mode -notin @('local', 'live')) { throw "-Server (or MGO_SERVER) must be local or live, not '$Mode'" }
$Server = Join-Path $Root 'server'

if ($Mode -eq 'live' -and -not $Stop) {   # SaveMGO's servers: nothing local to start
    if ($NoGame) { 'nothing to start for -Server live'; return }
    if (-not $Iso) { throw 'pass -Iso "<path to the disc 2 ISO>" (or set MGO_ISO)' }
    if (-not (Test-Path -LiteralPath $Iso)) { throw "ISO not found: $Iso" }
    'Connecting to the SaveMGO live servers (web base http://savemgo.com/us/mgs3/).'
    $exe = Join-Path $Root 'runtime\build\mgo1-run.exe'
    Push-Location $Root
    try {
        & $exe 'disc\MGS3_N.unpacked.bin' --iso $Iso --quiet --window --server live @(if ($Dns) { '--dns', $Dns }) @(if ($Overlay) { '--overlay' }) @Extra
    } finally { Pop-Location }
    return
}

function Get-Listener([int]$Port, [switch]$Udp) {
    if ($Udp) { Get-NetUDPEndpoint -LocalPort $Port -ErrorAction SilentlyContinue }
    else { Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue }
}
# True when something listens on $Port at $Addr; stops with a message when it listens
# on another address (a server started for the other mode).
function Test-Port([int]$Port, [string]$Addr, [string]$Name, [switch]$Udp) {
    $l = @(Get-Listener $Port -Udp:$Udp)
    if ($l | Where-Object { $_.LocalAddress -eq $Addr -or $_.LocalAddress -eq '0.0.0.0' }) { return $true }
    if ($l.Count) {
        throw "$Name is already listening on $($l[0].LocalAddress), not $Addr; run tools\play_local.cmd -Stop first"
    }
    return $false
}
function Wait-Port([int]$Port, [string]$Addr, [string]$Name) {
    for ($i = 0; $i -lt 60; $i++) { if (Test-Port $Port $Addr $Name) { return }; Start-Sleep -Milliseconds 500 }
    throw "$Name did not start listening on port $Port (see the logs in server\)"
}

if ($Stop) {
    foreach ($p in @(@{Port = 5731; Name = 'mgops'}, @{Port = 3478; Name = 'stun'; Udp = $true}, @{Port = 80; Name = 'web'})) {
        foreach ($l in @(Get-Listener $p.Port -Udp:([bool]$p.Udp))) {
            $proc = Get-Process -Id $l.OwningProcess -ErrorAction SilentlyContinue
            if ($proc -and $proc.ProcessName -in @('java', 'python', 'pythonw')) {
                Stop-Process -Id $proc.Id -Force
                "$($p.Name): stopped"
            } elseif ($proc) { "$($p.Name): port $($p.Port) belongs to $($proc.ProcessName); left alone" }
        }
    }
    return
}

if ($Address -eq 'lan') {
    $cfg = Get-NetIPConfiguration | Where-Object { $_.IPv4DefaultGateway -and $_.NetAdapter.Status -eq 'Up' } | Select-Object -First 1
    if (-not $cfg) { throw 'no network adapter with a default gateway; pass -Address <IPv4 address>' }
    $Address = @($cfg.IPv4Address)[0].IPAddress
    "LAN address: $Address (for PCSX2: python -I tools\make_pnach.py --ip $Address)"
}
$parsed = $null
if (-not [System.Net.IPAddress]::TryParse($Address, [ref]$parsed) -or $parsed.AddressFamily -ne 'InterNetwork') {
    throw "-Address must be 'lan' or an IPv4 address"
}

if (-not (Test-Path (Join-Path $Server 'mgops\bin'))) { throw "server\ is not set up yet; see docs\LOCAL_SERVER.md" }

if (Test-Port 3306 '127.0.0.1' 'MariaDB') { 'database: already running' } else {
    'database: starting'
    Start-Process -WindowStyle Hidden -FilePath (Join-Path $Server 'mariadb\bin\mysqld.exe') `
        -ArgumentList "--defaults-file=`"$Server\data\my.ini`"", '--console' `
        -RedirectStandardError (Join-Path $Server 'mariadb.log') -RedirectStandardOutput (Join-Path $Server 'mariadb.out.log')
    Wait-Port 3306 '127.0.0.1' 'MariaDB'
}

if (Test-Port 5731 $Address 'mgops') { 'mgops: already running' } else {
    # mgops listens on each lobby's address from the database and hands the same
    # address to clients, so it has to be the one this session uses.
    $env:MYSQL_PWD = (Get-Content (Join-Path $Server 'mgops.pw') -Raw).Trim()   # not on the command line
    try {
        # (--name=value forms: PowerShell 5.1 splits an argument like -h127.0.0.1 at the dot.)
        & (Join-Path $Server 'mariadb\bin\mariadb.exe') '--host=127.0.0.1' '--user=mgops' '--database=mgops' `
            "--execute=UPDATE lobbies SET ip='$Address'" '--batch' | Out-Null
        if ($LASTEXITCODE) { throw 'could not set the lobby address in the database' }
    } finally { Remove-Item Env:MYSQL_PWD }
    'mgops: starting'
    New-Item -ItemType Directory -Force (Join-Path $Server 'tmp') | Out-Null
    Start-Process -WindowStyle Hidden -WorkingDirectory (Join-Path $Server 'mgops') -FilePath (Join-Path $Root 'jdk\bin\java.exe') `
        -ArgumentList "-Djdk.net.unixdomain.tmpdir=$Server\tmp", '-cp', '"bin;lib/*"', 'com.savemgo.mgo1.GameServer' `
        -RedirectStandardOutput (Join-Path $Server 'mgops.log') -RedirectStandardError (Join-Path $Server 'mgops.err.log')
    Wait-Port 5731 $Address 'mgops'
}

if (Test-Port 3478 $Address 'stun' -Udp) { 'stun: already running' } else {
    'stun: starting'
    Start-Process -WindowStyle Hidden -WorkingDirectory $Root -FilePath 'python' -ArgumentList '-I', 'tools\stun_server.py', '--host', $Address `
        -RedirectStandardOutput (Join-Path $Server 'stun.log') -RedirectStandardError (Join-Path $Server 'stun.err.log')
}

if (Test-Port 80 $Address 'web') { 'web: already running' } else {
    'web: starting'
    Start-Process -WindowStyle Hidden -WorkingDirectory $Root -FilePath 'python' `
        -ArgumentList '-I', 'tools\mgo_web.py', '--host', $Address, '--mariadb', 'server\mariadb\bin\mariadb.exe', '--password-file', 'server\mgops.pw' `
        -RedirectStandardOutput (Join-Path $Server 'web.log') -RedirectStandardError (Join-Path $Server 'web.err.log')
    Wait-Port 80 $Address 'the web stand-in'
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
    & $exe 'disc\MGS3_N.unpacked.bin' --iso $Iso --quiet --window --resolve "*=$Address" --web-base "http://$Address/us/mgs3/" @(if ($Overlay) { '--overlay' }) @Extra
} finally { Pop-Location }
