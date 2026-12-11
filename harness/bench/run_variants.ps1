<#
.SYNOPSIS
  Compares several variants of the game (another exe, other settings, or both) with nobody at the
  PC: every round runs each variant once per scene, in an order that rotates from round to round,
  so drift over the session (heat, background work) hits all variants alike. Then writes one
  comparison table per scene and variant against the first variant.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File harness\bench\run_variants.ps1 -Install "C:\Games\inFamous" -Rounds 5 `
    -Variants "ref|infamous-recomp\build-ppu2-hot\inFamousRecomp.exe|", `
              "new|infamous-recomp\build-ppu2-hot\inFamousRecomp.exe|SOME_SWITCH=1;OTHER=0"

.NOTES
  A variant is "label|exe|settings": label without "_" or spaces; exe relative to the install or
  absolute (empty = the one in installer\launch.txt); settings "KEY=VALUE;KEY=VALUE" (may be empty).
  The first variant is the reference; a single variant just gets a table per scene (a speed check).
  Defaults follow the fast workflow: scenes city + fight, fight capped at 60 s (-SceneSeconds). Results go to -Out (default <install>\bench-results\<Name>):
  the run folders, progress.log, cmp_<ref>_<label>_<scene>.md and summary.md.
  A run that fails is retried by run_bench.ps1; a variant that still has fewer runs just has fewer.
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][string[]]$Variants,
  [string]$Install = "",
  [string[]]$Scenes = @("city", "fight"),   # idle only for rendering / vertex-cache changes
  [int]$Rounds = 5,
  [string]$SceneSeconds = "fight=60",      # passed to run_bench_all.ps1: measuring cap per scene
  [string]$Profile = "timing",
  [string]$Name = "",
  [string]$Out = "",
  [int]$Screenshots = 0,
  [switch]$NoWarmLaunch,   # skip the unmeasured first launch of each variant (see below)
  [string]$Python = "python"
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = (Resolve-Path (Join-Path $here "..\..")).Path
if (-not $Install) {
  foreach ($c in @($repo, (Get-Location).Path)) { if (Test-Path (Join-Path $c "installer\launch.txt")) { $Install = $c; break } }
}
if (-not $Install) { throw "Pass -Install <your inFamous install folder>." }
$Install = (Resolve-Path $Install).Path
if ($Python -eq "python") {
  $venvPy = Join-Path $Install ".installer\venv\Scripts\python.exe"
  if (Test-Path $venvPy) { $Python = $venvPy }
}
if (-not $Name) { $Name = "variants-" + (Get-Date -Format "yyyyMMdd-HHmmss") }
if (-not $Out) { $Out = Join-Path $Install "bench-results\$Name" }
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path

$vars = @()
foreach ($v in $Variants) {
  $p = $v -split "\|", 3
  if ($p.Count -lt 1 -or -not $p[0] -or $p[0] -match "[_\s]") { throw "Bad variant '$v': want label|exe|settings, label without '_' or spaces." }
  $exe = if ($p.Count -gt 1) { $p[1].Trim() } else { "" }
  if ($exe -and -not [System.IO.Path]::IsPathRooted($exe)) { $exe = Join-Path $Install $exe }
  if ($exe -and -not (Test-Path $exe)) { throw "Variant '$($p[0])': no such exe: $exe" }
  $vars += [ordered]@{ label = $p[0]; exe = $exe; env = $(if ($p.Count -gt 2) { $p[2].Trim() } else { "" }) }
}
if ($vars.Count -lt 1) { throw "Give at least one variant (with several, the first is the reference)." }

$progress = Join-Path $Out "progress.log"
function Note([string]$s) { $line = "{0} {1}" -f (Get-Date -Format "HH:mm:ss"), $s; Write-Host $line; Add-Content -Path $progress -Value $line -Encoding UTF8 }
Note ("{0} rounds, scenes {1}, profile {2}" -f $Rounds, ($Scenes -join ","), $Profile)
foreach ($v in $vars) { Note ("variant {0}: exe {1}; settings {2}" -f $v.label, $(if ($v.exe) { $v.exe } else { "(launch.txt)" }), $(if ($v.env) { $v.env } else { "(none)" })) }

# ---- one unmeasured launch per variant before round 1 ------------------------------------------
# The first launch of an exe the GPU driver has not seen compiles its pipelines (NVIDIA DXCache), even
# with PSO_LIB=1: 3-21 ms per pipeline, ~50-100 pso spikes in the first city run (2026-12-11,
# bench-results\psolib-ab-20261211). That handicaps a freshly built variant in round 1, so every
# variant first runs city for 30 s into <Out>\warmup; those runs are not in the tables.
if (-not $NoWarmLaunch) {
  $wOut = Join-Path $Out "warmup"
  New-Item -ItemType Directory -Force -Path $wOut | Out-Null
  foreach ($v in $vars) {
    $a = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", (Join-Path $here "run_bench_all.ps1"),
           "-Label", $v.label, "-Repeat", "1", "-Profile", $Profile, "-Install", $Install, "-Out", $wOut, "-Python", $Python,
           "-Scenes", "city", "-SceneSeconds", "city=30")
    if ($v.exe) { $a += @("-Exe", $v.exe) }
    if ($v.env) { $a += @("-GameEnv", $v.env) }
    Note ("warm-up launch (not measured): {0}" -f $v.label)
    $ErrorActionPreference = "Continue"
    & powershell.exe @a *> (Join-Path $wOut ("console_warmup_{0}.log" -f $v.label))
    $ErrorActionPreference = "Stop"
    Note ("  exit {0}" -f $LASTEXITCODE)
  }
}

$n = 0
for ($round = 1; $round -le $Rounds; $round++) {
  for ($k = 0; $k -lt $vars.Count; $k++) {
    $v = $vars[($k + $round - 1) % $vars.Count]
    $n++
    $a = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", (Join-Path $here "run_bench_all.ps1"),
           "-Label", $v.label, "-Repeat", "1", "-Profile", $Profile, "-Install", $Install, "-Out", $Out, "-Python", $Python,
           "-Scenes", ($Scenes -join ","), "-SceneSeconds", $SceneSeconds)
    if ($v.exe) { $a += @("-Exe", $v.exe) }
    if ($v.env) { $a += @("-GameEnv", $v.env) }
    if ($Screenshots -gt 0) { $a += @("-Screenshots", $Screenshots) }
    Note ("round {0}/{1}: {2}" -f $round, $Rounds, $v.label)
    # Windows PowerShell turns a native program's stderr lines into errors once redirected; they
    # belong in the console log, not in a stop.
    $ErrorActionPreference = "Continue"
    & powershell.exe @a *> (Join-Path $Out ("console_{0:D2}_{1}.log" -f $n, $v.label))
    $ErrorActionPreference = "Stop"
    Note ("  exit {0}" -f $LASTEXITCODE)
  }
}

# ---- tables: every variant against the first, per scene ---------------------------------------
# budget.py is a native command: under "Stop", Windows PowerShell 5.1 turns any stderr line into a
# terminating error and the summary is lost, so the tables are made with "Continue"
$ErrorActionPreference = "Continue"
function Get-RunDirs([string]$label, [string]$scene) {
  @(Get-ChildItem -Directory -Path $Out -Filter "*_${label}_${scene}_r*" | Where-Object { Test-Path (Join-Path $_.FullName "run.parsed.json") } | ForEach-Object { $_.FullName })
}
$md = @("# Variants $Name", "")
foreach ($v in $vars) { $md += "- ``$($v.label)``: exe $(if ($v.exe) { $v.exe } else { '(launch.txt)' }); settings $(if ($v.env) { $v.env } else { '(none)' })" }
$ref = $vars[0]
foreach ($s in $Scenes) {
  $aDirs = Get-RunDirs $ref.label $s
  if ($vars.Count -eq 1 -and $aDirs) {   # one variant: a plain table (a speed check of one build)
    $one = Join-Path $Out "budget_$($ref.label)_$s.md"
    & $Python (Join-Path $here "budget.py") --a @aDirs --label-a $ref.label --md $one | Out-Null
    $md += ""; $md += "## ${s}: $($ref.label)"; $md += ""
    if (Test-Path $one) { $md += (Get-Content -Encoding UTF8 $one) }
  }
  foreach ($v in $vars | Select-Object -Skip 1) {
    $bDirs = Get-RunDirs $v.label $s
    if (-not $aDirs -or -not $bDirs) { $md += ""; $md += "## ${s}: $($ref.label) against $($v.label)"; $md += ""; $md += "No completed runs for one side."; continue }
    $cmp = Join-Path $Out "cmp_$($ref.label)_$($v.label)_$s.md"
    & $Python (Join-Path $here "budget.py") --a @aDirs --b @bDirs --label-a $ref.label --label-b $v.label --md $cmp | Out-Null
    $md += ""; $md += "## ${s}: $($ref.label) against $($v.label)"; $md += ""
    if (Test-Path $cmp) { $md += (Get-Content -Encoding UTF8 $cmp) }
  }
}
$sumPath = Join-Path $Out "summary.md"
Set-Content -Path $sumPath -Value $md -Encoding UTF8
Note "done: $sumPath"
