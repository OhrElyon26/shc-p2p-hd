# DLL <-> sidecar integration test.
# Proves the real dplayx.dll and the real sidecar agree on the SCDP wire format:
# HELLO/HELLO_ACK and HOST_START/HOST_READY are observed in the DLL log.
param([string]$Dist = "")

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path | Split-Path -Parent
if (-not $Dist) { $Dist = Join-Path $root 'dist' }

$sidecar = Join-Path $Dist 'shc-p2p.exe'
$dll = Join-Path $Dist 'dplayx.dll'
$harness = Join-Path $Dist 'contract_test.exe'
foreach ($f in $sidecar, $dll, $harness) {
    if (-not (Test-Path $f)) { throw "missing $f - run build.ps1 first" }
}

$cfg = Join-Path $Dist 'dplayx.cfg'
$oldCfg = $null
if (Test-Path $cfg) { $oldCfg = Get-Content -Raw -LiteralPath $cfg }
@"
[bridge]
out_port=19200
in_port=19201
"@ | Set-Content -LiteralPath $cfg -Encoding ASCII

$logPath = Join-Path $env:LOCALAPPDATA 'StrongholdCrusaderHD\dplayx.log'
Remove-Item $logPath -ErrorAction SilentlyContinue

$env:SHC_P2P_BRIDGE_IN = '19200'
$env:SHC_P2P_DLL_PORT = '19201'
$env:SHC_P2P_DATA_DIR = (Join-Path $Dist 'it-host')
$env:SHC_P2P_LAN = '0'
$p = Start-Process -FilePath $sidecar -ArgumentList '--headless', '--host' -PassThru `
    -RedirectStandardOutput (Join-Path $Dist 'it-host.out') `
    -RedirectStandardError (Join-Path $Dist 'it-host.err')
try {
    Start-Sleep -Seconds 4
    Push-Location $Dist
    try {
        $out = & $harness $dll
        $hcode = $LASTEXITCODE
        $out | Select-Object -Last 1
        if ($hcode -ne 0) { throw "contract harness failed with exit code $hcode" }
    } finally { Pop-Location }
    $ok = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 300
        $log = Get-Content $logPath -Raw -ErrorAction SilentlyContinue
        if ($log -and ($log -match 'hello ack') -and ($log -match 'host ready')) { $ok = $true; break }
    }
    if (-not $ok) { $len = if ($log) { $log.Length } else { -1 }; throw "DLL log does not show bridge handshake (len=$len hello=$([bool]($log -match 'hello ack')) host=$([bool]($log -match 'host ready')))" }
    Write-Host "DLL<->sidecar OK: HELLO/ACK and HOST_START/READY observed"
} finally {
    if ($p -and -not $p.HasExited) { $p.Kill() }
    if ($oldCfg) { Set-Content -LiteralPath $cfg -Value $oldCfg -Encoding ASCII }
    else { Remove-Item $cfg -ErrorAction SilentlyContinue }
}



