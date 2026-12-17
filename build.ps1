# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Stremio VI contributors
#
# Builds Stremio VI: compiles its two programs and puts together the folder and the zip of a release.
#
#   powershell -ExecutionPolicy Bypass -File build.ps1            everything goes to .\build
#   powershell -ExecutionPolicy Bypass -File build.ps1 -NoZip     stops before the zip
#
# What it needs:
#   Zig 0.17.1 for Windows                  extracted inside .\tools, or -Zig <path of zig.exe>
#   NuGet package Microsoft.Web.WebView2    extracted inside .\tools, or -WebView2 <folder>
#   the C# compiler of .NET Framework 4     comes with Windows
param(
    [string]$Zig,
    [string]$WebView2,
    [string]$Out,
    [switch]$NoZip
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
# inside .\tools the folders can have any name
if (-not $Zig) {
    $Zig = Get-ChildItem "$root\tools" -Filter zig.exe -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
}
if (-not $WebView2) {
    $WebView2 = Get-ChildItem "$root\tools" -Filter Microsoft.Web.WebView2.Core.dll -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.DirectoryName -like '*\lib\net462' } | Select-Object -First 1 | ForEach-Object { $_.Directory.Parent.Parent.FullName }
}
if (-not $Zig -or -not (Test-Path $Zig)) { throw 'Zig not found. Extract it inside the tools folder, or use -Zig.' }
if (-not $WebView2) { throw 'WebView2 SDK not found. Extract it inside the tools folder, or use -WebView2.' }
if (-not $Out) { $Out = Join-Path $root 'build' }
$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$core = Join-Path $WebView2 'lib\net462\Microsoft.Web.WebView2.Core.dll'
$loader = Join-Path $WebView2 'runtimes\win-x64\native\WebView2Loader.dll'

foreach ($f in $core, $loader) { if (-not (Test-Path $f)) { throw "WebView2 SDK: $f not found." } }
if (-not (Test-Path $csc)) { throw "C# compiler not found at $csc." }

# the DLL and the app always come from the same version
$dllVersion = [regex]::Match([IO.File]::ReadAllText("$root\src\dll\stremio_vi.c"), '#define SP_VERSION_STR "([\d.]+)"').Groups[1].Value
$version = [regex]::Match([IO.File]::ReadAllText("$root\src\host\App.cs"), 'const string Version = "([\d.]+)"').Groups[1].Value
if (-not $version -or $version -ne $dllVersion) { throw "The versions do not match: DLL '$dllVersion', app '$version'." }

$obj = Join-Path $Out 'obj'
$mod = Join-Path $Out 'Stremio-VI'
foreach ($p in $obj, $mod) { if (Test-Path $p) { Remove-Item -Recurse -Force $p } }
New-Item -ItemType Directory -Force -Path $obj, "$mod\StremioVI\licenses" | Out-Null

Write-Host "== StremioVI.dll $version"
& $Zig cc -target x86_64-windows-gnu -O2 -shared -s -Wall -o "$obj\StremioVI.dll" "$root\src\dll\stremio_vi.c" -lkernel32 -luser32 -lgdi32
if ($LASTEXITCODE -ne 0) { throw 'The DLL did not compile.' }

Write-Host "== StremioVIHost.exe $version"
$sources = Get-ChildItem "$root\src\host\*.cs" | ForEach-Object { $_.FullName }
& $csc /nologo /target:winexe /platform:x64 /optimize+ /warn:4 /codepage:65001 "/out:$obj\StremioVIHost.exe" "/r:$core" `
    /r:System.dll /r:System.Core.dll /r:System.Drawing.dll /r:System.Windows.Forms.dll /r:System.Web.Extensions.dll $sources
if ($LASTEXITCODE -ne 0) { throw 'The app did not compile.' }

# everything that goes in the zip (place in the zip = where it comes from)
$files = [ordered]@{
    'READ ME.txt'                               = "$root\package\READ ME.txt"
    'LICENSE.txt'                               = "$root\LICENSE"
    'StremioVI.dll'                             = "$obj\StremioVI.dll"
    'StremioVI\StremioVIHost.exe'               = "$obj\StremioVIHost.exe"
    'StremioVI\StremioVIHost.exe.config'        = "$root\package\StremioVIHost.exe.config"
    'StremioVI\StremioVI.ini'                   = "$root\package\StremioVI.ini"
    'StremioVI\inject.js'                       = "$root\src\web\inject.js"
    'StremioVI\Microsoft.Web.WebView2.Core.dll' = $core
    'StremioVI\WebView2Loader.dll'              = $loader
    'StremioVI\licenses\WebView2-LICENSE.txt'   = "$WebView2\LICENSE.txt"
    'StremioVI\licenses\WebView2-NOTICE.txt'    = "$WebView2\NOTICE.txt"
}
foreach ($name in $files.Keys) {
    $to = Join-Path $mod $name
    if ($name -eq 'READ ME.txt' -or $name -eq 'LICENSE.txt' -or $name -like '*.ini') {
        # Windows line ends; the .ini in UTF-16 because Windows only reads accents in an .ini that way
        $encoding = if ($name -like '*.ini') { [Text.Encoding]::Unicode } else { New-Object Text.UTF8Encoding($true) }
        [IO.File]::WriteAllText($to, ([IO.File]::ReadAllText($files[$name]) -replace "`r?`n", "`r`n"), $encoding)
    }
    else { Copy-Item -LiteralPath $files[$name] $to }
}
Write-Host "== folder: $mod"
if ($NoZip) { return }

$zip = Join-Path $Out "Stremio-VI-v$version.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$z = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
    foreach ($name in $files.Keys) {
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, (Join-Path $mod $name), $name.Replace('\', '/'), 'Optimal')
    }
}
finally { $z.Dispose() }
Write-Host ("== zip: {0} ({1:n0} KB)" -f $zip, ((Get-Item $zip).Length / 1KB))
