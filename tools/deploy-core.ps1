param(
  [Parameter(Mandatory = $true)][string]$ClientDir,
  [string]$Configuration = "Release",
  [string[]]$Plan = @("coop_terran", "coop_protoss", "coop_zerg")
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dll = Join-Path $root "core\$Configuration\Mph.StarCraft1.AIProject.dll"
if (-not (Test-Path $dll)) { throw "Missing $dll - run tools\build-core.ps1 first." }
if (-not (Test-Path (Join-Path $ClientDir "bwapi-data"))) {
  throw "Not a StarCraft 1.16.1 + BWAPI client directory (no bwapi-data): $ClientDir"
}

$aiDir = Join-Path $ClientDir "bwapi-data\AI"
$plansDir = Join-Path $aiDir "plans"
$writeDir = Join-Path $ClientDir "bwapi-data\write"
foreach ($d in @($aiDir, $plansDir, $writeDir)) {
  if (-not (Test-Path $d)) { New-Item -ItemType Directory -Path $d -Force | Out-Null }
}

$dest = Join-Path $aiDir "Mph.StarCraft1.AIProject.dll"
try {
  Copy-Item -LiteralPath $dll -Destination $dest -Force -ErrorAction Stop
  Write-Host "Deployed DLL -> $dest"
} catch {
  $pending = "$dest.new"
  Copy-Item -LiteralPath $dll -Destination $pending -Force
  Write-Warning "DLL is locked (StarCraft still running?). New DLL copied to $pending - close the game and replace manually."
}

foreach ($name in $Plan) {
  $srcPlan = Join-Path $root "plans\$name.json"
  if (Test-Path -LiteralPath $srcPlan) {
    $destPlan = Join-Path $plansDir "$name.json"
    Copy-Item -LiteralPath $srcPlan -Destination $destPlan -Force
    Write-Host "Deployed plan -> $destPlan"
  } else {
    Write-Warning "Plan not found: $srcPlan"
  }
}

$ini = Join-Path $ClientDir "bwapi-data\bwapi.ini"
if (Test-Path $ini) {
  $text = Get-Content -LiteralPath $ini -Raw
  if ($text -notmatch '(?m)^ai\s*=\s*bwapi-data/AI/Mph\.StarCraft1\.AIProject\.dll') {
    $bak = "$ini.bak"
    if (-not (Test-Path $bak)) { Copy-Item -LiteralPath $ini -Destination $bak }
    $text = [regex]::Replace($text, '(?m)^ai\s*=.*$', 'ai     = bwapi-data/AI/Mph.StarCraft1.AIProject.dll')
    Set-Content -LiteralPath $ini -Value $text -Encoding ASCII
    Write-Host "Updated [ai] ai in $ini (backup: $bak)"
  }
}
