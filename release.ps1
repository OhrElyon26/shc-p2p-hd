# SHC-P2P release script — builds, tests, hashes, and cleans the dist folder.
param([switch]$SkipBuild)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$dist = Join-Path $root 'dist'

if (-not $SkipBuild) {
    # build.ps1 writes cargo progress to stderr and is judged by $LASTEXITCODE,
    # but PowerShell still raises a NativeCommandError under 'Stop'. Keep going.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { & (Join-Path $root 'build.ps1') -Test; $buildCode = $LASTEXITCODE }
    finally { $ErrorActionPreference = $previous }
    if ($buildCode -ne 0) { throw "build.ps1 failed" }
}

foreach ($f in 'README.md', 'LICENSE', 'RELEASE.md') {
    Copy-Item (Join-Path $root $f) (Join-Path $dist $f) -Force
}

$keep = @(
    'dplayx.dll', 'contract_test.exe', 'wire_codec_test.exe',
    'shc-p2p.exe', 'shc-p2p-x64.exe',
    'README.md', 'LICENSE', 'RELEASE.md', 'SHA256SUMS.txt'
)
Get-ChildItem -LiteralPath $dist -Force |
    Where-Object { $keep -notcontains $_.Name } |
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue

$artifacts = @(
    'dplayx.dll',
    'shc-p2p.exe',
    'shc-p2p-x64.exe',
    'contract_test.exe',
    'wire_codec_test.exe',
    'README.md',
    'LICENSE',
    'RELEASE.md'
)

$lines = @()
foreach ($a in $artifacts) {
    $p = Join-Path $dist $a
    if (-not (Test-Path $p)) { throw "missing artifact: $a" }
    $h = (Get-FileHash -Algorithm SHA256 -LiteralPath $p).Hash.ToLowerInvariant()
    $len = (Get-Item -LiteralPath $p).Length
    $lines += ("{0}  {1}" -f $h, $a)
    Write-Host ("{0,12:N0} B  {1}...  {2}" -f $len, $h.Substring(0, 16), $a)
}

$sums = Join-Path $dist 'SHA256SUMS.txt'
# Write the file byte-for-byte: Set-Content appends its own CRLF to the value,
# which left a stray \r on the last line and made `sha256sum -c` report
# "'RELEASE.md'$'\r': No such file or directory" for the final entry.
[System.IO.File]::WriteAllText(
    $sums,
    (($lines -join "`n") + "`n"),
    (New-Object System.Text.ASCIIEncoding))
Write-Host "`nwrote $sums"

$dll = (Get-Item (Join-Path $dist 'dplayx.dll')).Length
$exe = (Get-Item (Join-Path $dist 'shc-p2p.exe')).Length
$exe64 = (Get-Item (Join-Path $dist 'shc-p2p-x64.exe')).Length
Write-Host ("DLL:        {0,10:N0} B ({1,6:N1} KiB) - budget 160 KiB" -f $dll, ($dll / 1KB))
Write-Host ("sidecar x86:{0,10:N0} B ({1,6:N1} MiB) - budget 20 MiB" -f $exe, ($exe / 1MB))
Write-Host ("sidecar x64:{0,10:N0} B ({1,6:N1} MiB) - budget 20 MiB" -f $exe64, ($exe64 / 1MB))
