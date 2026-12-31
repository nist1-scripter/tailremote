# Local test package. This is not a redistribution or licensing review.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Viewer,
    [Parameter(Mandatory)][string]$Destination,
    [string]$GstRoot = (Join-Path $env:LOCALAPPDATA 'Programs\gstreamer\1.0\msvc_x86_64')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (-not [Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell.' }

$Viewer = (Get-Item -LiteralPath $Viewer).FullName
$GstRoot = (Get-Item -LiteralPath $GstRoot).FullName
$Destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
if (Test-Path -LiteralPath $Destination) { throw "Choose a new destination: $Destination" }

$versions = Join-Path $GstRoot 'share\versions.txt'
if (-not (Select-String -LiteralPath $versions -Pattern '^gstreamer-1\.0 1\.28\.10$' -Quiet)) {
    throw 'Expected the verified GStreamer MSVC x64 1.28.10 SDK.'
}

# Find the native toolchain even outside a Developer Command Prompt.
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio C++ x64 Build Tools not found.' }
function Find-VCTool([string]$Pattern) {
    $item = Get-Item -Path (Join-Path $vs $Pattern) | Sort-Object FullName -Descending | Select-Object -First 1
    if (-not $item) { throw "Missing Visual Studio component: $Pattern" }
    return $item.FullName
}
$dumpbin = Find-VCTool 'VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe'
$crt = Find-VCTool 'VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT'

# Relative output paths are the keys. Resolve every dependency before writing.
$files = @{'bin\TailRemote Viewer.exe' = $Viewer}
$plugins = @(
    'coreelements', 'app', 'webrtc', 'nice', 'dtls', 'srtp', 'sctp', 'rtp', 'rtpmanager',
    'videoparsersbad', 'd3d11', 'libav', 'videoconvertscale',
    'opus', 'audioconvert', 'audioresample', 'wasapi2', 'wasapi', 'autodetect'
)
function Add-SdkFile([string]$Relative) {
    $files[$Relative] = (Get-Item -LiteralPath (Join-Path $GstRoot $Relative)).FullName
}
foreach ($plugin in $plugins) { Add-SdkFile "lib\gstreamer-1.0\gst$plugin.dll" }
$scanner = 'libexec\gstreamer-1.0\gst-plugin-scanner.exe'
if (Test-Path -LiteralPath (Join-Path $GstRoot $scanner)) { Add-SdkFile $scanner }
# GLib discovers its TLS backend at runtime instead of importing it directly.
Add-SdkFile 'lib\gio\modules\gioopenssl.dll'
Add-SdkFile 'etc\ssl\certs\ca-certificates.crt'
$pending = @($files.Values | Where-Object { $_ -match '\.(exe|dll)$' })
$seen = @{}
while ($pending.Count) {
    $imports = & $dumpbin /nologo /dependents @pending
    if ($LASTEXITCODE -ne 0) { throw "dumpbin failed: $imports" }
    $pending = @()
    foreach ($line in $imports) {
        if ($line -notmatch '^\s+([\w.+-]+\.dll)\s*$') { continue }
        $dll = $Matches[1]
        if ($seen.ContainsKey($dll)) { continue }
        $seen[$dll] = $true
        if ($dll -match '^(api|ext)-ms-') { continue }
        $source = Join-Path $GstRoot "bin\$dll"
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            if ($dll -match '^(msvcp|vcruntime|concrt)140') {
                $source = Join-Path $crt $dll
            } elseif (Test-Path -LiteralPath (Join-Path $env:SystemRoot "System32\$dll") -PathType Leaf) {
                continue
            } else {
                throw "Missing dependency: $dll"
            }
        }
        $files["bin\$dll"] = (Get-Item -LiteralPath $source).FullName
        $pending += $source
    }
}
if (-not $files.ContainsKey('bin\gstreamer-1.0-0.dll')) { throw 'GStreamer import scan failed.' }

$null = New-Item -ItemType Directory -Path $Destination
foreach ($relative in $files.Keys) {
    $target = Join-Path $Destination $relative
    $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
    [IO.File]::Copy($files[$relative], $target)
}
$null = [IO.Directory]::CreateDirectory((Join-Path $Destination 'share'))
Copy-Item -LiteralPath $versions -Destination (Join-Path $Destination 'share\versions.txt') -ErrorAction Stop
Copy-Item -LiteralPath (Join-Path $GstRoot 'share\licenses') -Destination (Join-Path $Destination 'share\licenses') -Recurse
foreach ($doc in @('LICENSE', 'THIRD_PARTY_LICENSES.md')) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "..\..\$doc") -Destination $Destination
}
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'README.md') -Destination $Destination

$launcher = @'
@echo off
setlocal DisableDelayedExpansion
set "PATH=%~dp0bin;%SystemRoot%\System32;%SystemRoot%"
set "GST_PLUGIN_PATH="
set "GST_PLUGIN_PATH_1_0="
set "GST_PLUGIN_SYSTEM_PATH=%~dp0lib\gstreamer-1.0"
set "GST_PLUGIN_SYSTEM_PATH_1_0=%~dp0lib\gstreamer-1.0"
set "GST_PLUGIN_SCANNER="
set "GST_PLUGIN_SCANNER_1_0="
if exist "%~dp0libexec\gstreamer-1.0\gst-plugin-scanner.exe" set "GST_PLUGIN_SCANNER_1_0=%~dp0libexec\gstreamer-1.0\gst-plugin-scanner.exe"
set "GIO_MODULE_DIR=%~dp0lib\gio\modules"
start "" /D "%~dp0bin" "%~dp0bin\TailRemote Viewer.exe"
'@
Set-Content -LiteralPath (Join-Path $Destination 'TailRemote Viewer.cmd') -Value ($launcher -replace '\r?\n', "`r`n") -Encoding ASCII
$hashes = Get-ChildItem -LiteralPath $Destination -Recurse -File | Sort-Object FullName | ForEach-Object {
    $path = $_.FullName.Substring($Destination.Length + 1).Replace('\', '/')
    '{0}  {1}' -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), $path
}
Set-Content -LiteralPath (Join-Path $Destination 'SHA256SUMS.txt') -Value $hashes -Encoding ASCII
Write-Host "Local viewer bundle: $Destination ($($files.Count) runtime files)"
