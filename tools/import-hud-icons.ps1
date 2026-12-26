param(
    [string]$ClientDir = (Join-Path $PSScriptRoot '..\..'),
    [string]$Library
)
$ErrorActionPreference = 'Stop'
$client = (Resolve-Path -LiteralPath $ClientDir).Path
if (!$Library) { $Library = Join-Path $client 'Libs\SFmpq.dll' }
$lib = (Resolve-Path -LiteralPath $Library).Path
$root = Split-Path -Parent $PSScriptRoot
$cache = (New-Item -ItemType Directory -Force -Path (Join-Path $root '.cache\hud-import')).FullName
$tools = Join-Path $env:WINDIR 'Microsoft.NET\Framework\v4.0.30319'
$exe = Join-Path $cache 'ImportHudIcons.exe'

# SFmpq is x86. Keep the import outside the 64-bit WPF process.
Copy-Item -LiteralPath $lib -Destination (Join-Path $cache 'SFmpq.dll') -Force
& "$tools\csc.exe" /nologo /target:exe /platform:x86 /r:System.Drawing.dll "/out:$exe" (Join-Path $PSScriptRoot 'ImportHudIcons.cs')
if ($LASTEXITCODE -ne 0) { throw 'Could not compile the HUD icon importer.' }
$atlas = Join-Path $cache 'commands.png'
& $exe $client $atlas
if ($LASTEXITCODE -ne 0) { throw 'Could not read StarCraft command graphics.' }
$dest = (New-Item -ItemType Directory -Force -Path (Join-Path $root 'configurator\Assets\Hud')).FullName
Copy-Item -LiteralPath $atlas -Destination $dest -Force
