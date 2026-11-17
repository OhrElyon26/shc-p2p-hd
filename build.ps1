# SHC-P2P build script - Windows, VS 2022 Build Tools + Rust MSVC toolchain.
#
#   .\build.ps1            # DLL + harness + both sidecar architectures
#   .\build.ps1 -SkipRust  # DLL + harness only
#   .\build.ps1 -Test      # build, then run the COM contract harness
#
param(
    [switch]$SkipRust,
    [switch]$Test
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force -Path $dist | Out-Null

# cargo writes its progress to stderr. With $ErrorActionPreference='Stop'
# PowerShell turns the first such line into a terminating NativeCommandError,
# so the script used to abort *after* a perfectly good compile and never
# reached the second architecture (or the artifact copy). Run cargo with
# 'Continue' and judge it by $LASTEXITCODE only.
function Invoke-Cargo {
    param([string[]]$Arguments)
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & cargo @Arguments
        $code = $LASTEXITCODE
    } finally { $ErrorActionPreference = $previous }
    if ($code -ne 0) { throw "cargo $($Arguments -join ' ') failed with exit code $code" }
}

function Find-VsInstall {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($p) { return $p.Trim() }
    }
    foreach ($c in @("${env:ProgramFiles}\Microsoft Visual Studio\2022\Community",
                     "${env:ProgramFiles}\Microsoft Visual Studio\2022\Professional",
                     "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools")) {
        if (Test-Path "$c\VC\Auxiliary\Build\vcvarsall.bat") { return $c }
    }
    throw "Visual Studio 2022 with C++ x86 tools not found."
}

$vs = Find-VsInstall
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvarsall.bat'
Write-Host "== SHC-P2P build ==" -ForegroundColor Cyan
Write-Host "VS: $vs"

$bat = Join-Path $env:TEMP ("shc-p2p-build-" + [guid]::NewGuid().ToString('N') + ".bat")
$batText = @"
@echo off
call "$vcvars" x86 >nul || exit /b 1
cd /d "$root"
if not exist dist mkdir dist
if not exist buildobj mkdir buildobj
rc /nologo /fo buildobj\dplayx.res dll\dplayx.rc || exit /b 1
cl /nologo /LD /MT /O1 /Os /Gy /GL /GR- /EHs-c- /D_HAS_EXCEPTIONS=0 /Gw /GF /Oy /W3 /GS- /D_CRT_SECURE_NO_WARNINGS /Fo:buildobj\ /Fe:dist\dplayx.dll dll\dplayx.cpp buildobj\dplayx.res /link /DEF:dll\dplayx.def /MACHINE:X86 /DYNAMICBASE:NO /NXCOMPAT /INCREMENTAL:NO /OPT:REF /OPT:ICF /LTCG /IMPLIB:buildobj\dplayx.lib ws2_32.lib ole32.lib || exit /b 1
cl /nologo /MT /O1 /EHa /W3 /D_CRT_SECURE_NO_WARNINGS /Fo:buildobj\ /Fe:dist\contract_test.exe tests\contract\contract_test.cpp /link /MACHINE:X86 /DYNAMICBASE:NO /NXCOMPAT /INCREMENTAL:NO ws2_32.lib ole32.lib || exit /b 1
cl /nologo /MT /O1 /EHa /W3 /D_CRT_SECURE_NO_WARNINGS /Fo:buildobj\ /Fe:dist\wire_codec_test.exe tests\contract\wire_codec_test.cpp /link /MACHINE:X86 /DYNAMICBASE:NO /NXCOMPAT /INCREMENTAL:NO || exit /b 1
"@
Set-Content -LiteralPath $bat -Value $batText -Encoding ASCII
& cmd.exe /c "`"$bat`""
$code = $LASTEXITCODE
Remove-Item -LiteralPath $bat -ErrorAction SilentlyContinue
if ($code -ne 0) { throw "MSVC build failed with exit code $code" }

# Older versions of this script sent /Fo straight to dist\ and let the linker
# drop the import library there, so a rebuilt tree could still carry
# dplayx.obj/.res/.exp/.lib next to the shipped DLL. Sweep them.
foreach ($stale in @('dplayx.obj','dplayx.res','dplayx.exp','dplayx.lib','contract_test.obj')) {
    $path = Join-Path $dist $stale
    if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force }
}

if (-not $SkipRust) {
    Write-Host "== sidecar (release, x86_64) ==" -ForegroundColor Cyan
    Push-Location (Join-Path $root 'sidecar')
    try {
        Invoke-Cargo @('build', '--release', '--target', 'x86_64-pc-windows-msvc')
        Copy-Item 'target\x86_64-pc-windows-msvc\release\shc-p2p.exe' (Join-Path $dist 'shc-p2p-x64.exe') -Force

        Write-Host "== sidecar (release, i686 for Win7/32-bit) ==" -ForegroundColor Cyan
        Invoke-Cargo @('build', '--release', '--target', 'i686-pc-windows-msvc')
        Copy-Item 'target\i686-pc-windows-msvc\release\shc-p2p.exe' (Join-Path $dist 'shc-p2p.exe') -Force
    } finally {
        Pop-Location
    }
}

Write-Host "== artifacts ==" -ForegroundColor Cyan
# Plain string output: Format-Table can be pushed out of sequence by the
# interleaved cargo stderr stream and then throws a format-state error.
Get-ChildItem $dist | Sort-Object Name |
    ForEach-Object { Write-Host ("{0,12:N0}  {1}" -f $_.Length, $_.Name) }

if ($Test) {
    Write-Host "== contract harness ==" -ForegroundColor Cyan
    Push-Location $dist
    try { & .\contract_test.exe .\dplayx.dll; if ($LASTEXITCODE -ne 0) { throw "contract tests failed" } }
    finally { Pop-Location }
    Write-Host "== wire codec harness ==" -ForegroundColor Cyan
    Push-Location $dist
    try { & .\wire_codec_test.exe; if ($LASTEXITCODE -ne 0) { throw "wire codec tests failed" } }
    finally { Pop-Location }
}














