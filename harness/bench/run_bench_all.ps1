<#
.SYNOPSIS
  Runs the benchmark for every scene with nobody at the PC (run_bench.ps1 -Unattended per scene),
  then writes one report for the whole batch.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File harness\bench\run_bench_all.ps1 -Label new
  powershell -ExecutionPolicy Bypass -File harness\bench\run_bench_all.ps1 -Label new -Exe infamous-recomp\build-ppu2-all\inFamousRecomp.exe -Breakdown

.NOTES
  Each scene runs -Repeat times; a run that hangs, crashes or does not reach the scene is closed
  and tried again (-Retries), and a scene that still fails does not stop the others. With
  -Breakdown each scene also gets one run with the breakdown profile. -CompareTo <label> adds an
  old-against-new table per scene from the newest earlier runs with that label.
  The report: bench-results\batch_<date>_<label>.md (and .json). Exit code 0 only when every run
  completed.
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][string]$Label,
  [string[]]$Scenes = @("city", "fight", "idle"),
  [int]$Repeat = 3,
  [string]$Profile = "timing",
  [switch]$Breakdown,
  [string]$CompareTo = "",
  [string]$Install = "",
  [string]$Exe = "",
  [string]$Out = "",
  [string]$Affinity = "",
  [int]$Retries = 2,
  [int]$ReadyTimeout = 300,
  [int]$HangSeconds = 60,
  [int]$Screenshots = 0,
  [string]$GameEnv = "",   # extra game settings for every run: "KEY=VALUE;KEY=VALUE" (see run_bench.ps1 -GameEnv)
  [string]$SceneSeconds = "fight=60",   # measuring cap per scene: "scene=S,scene=S"; scenes not named keep run_bench.ps1's default (120)
  [string]$Python = "python"
)
$ErrorActionPreference = "Stop"
$Scenes = @($Scenes | ForEach-Object { $_ -split "," } | ForEach-Object { $_.Trim() } | Where-Object { $_ })   # "a,b" through powershell -File is one string
$here =Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = (Resolve-Path (Join-Path $here "..\..")).Path
if (-not $Out) { $Out = Join-Path $repo "bench-results" }
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path
if (-not $Install) {
  foreach ($c in @($repo, (Get-Location).Path)) { if (Test-Path (Join-Path $c "installer\launch.txt")) { $Install = $c; break } }
}
if ($Python -eq "python" -and $Install) {
  $venvPy = Join-Path $Install ".installer\venv\Scripts\python.exe"
  if (Test-Path $venvPy) { $Python = $venvPy }
}

$running = Get-Process -Name inFamousRecomp -ErrorAction SilentlyContinue
if ($running) { throw "The game is already running (PID $($running.Id -join ', ')). Close it first: the benchmark needs the PC to itself." }

$batch = Get-Date -Format "yyyyMMdd-HHmmss"
$t0 = Get-Date
$jobs = @()
foreach ($s in $Scenes) { $jobs += [ordered]@{ scene = $s; profile = $Profile; repeat = $Repeat } }
if ($Breakdown) { foreach ($s in $Scenes) { $jobs += [ordered]@{ scene = $s; profile = "breakdown"; repeat = 1 } } }

$results = @()
foreach ($j in $jobs) {
  $before = @(Get-ChildItem -Path $Out -Filter "summary_*_${Label}_$($j.scene).json" -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })
  $a = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", (Join-Path $here "run_bench.ps1"),
         "-Scene", $j.scene, "-Label", $Label, "-Profile", $j.profile, "-Repeat", $j.repeat, "-Unattended",
         "-Retries", $Retries, "-ReadyTimeout", $ReadyTimeout, "-HangSeconds", $HangSeconds, "-Out", $Out, "-Python", $Python)
  if ($Install) { $a += @("-Install", $Install) }
  if ($Exe) { $a += @("-Exe", (Resolve-Path $Exe).Path) }
  if ($Affinity) { $a += @("-Affinity", $Affinity) }
  if ($Screenshots -gt 0) { $a += @("-Screenshots", $Screenshots) }
  foreach ($ss in ($SceneSeconds -split "[,;]")) {
    $kv = $ss.Trim() -split "=", 2
    if ($kv.Count -eq 2 -and $kv[0].Trim() -eq $j.scene) { $a += @("-Seconds", [int]$kv[1].Trim()) }
  }
  if ($GameEnv) { $a += @("-GameEnv", $GameEnv) }
  Write-Host ""
  Write-Host "=== $($j.scene) ($($j.profile), $($j.repeat) run(s)) ==="
  $ts = Get-Date
  & powershell.exe @a
  $code = $LASTEXITCODE
  $sum = Get-ChildItem -Path $Out -Filter "summary_*_${Label}_$($j.scene).json" -ErrorAction SilentlyContinue |
         Where-Object { $before -notcontains $_.FullName } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
  $info = if ($sum) { Get-Content $sum.FullName -Raw | ConvertFrom-Json } else { $null }
  $results += [ordered]@{
    scene = $j.scene; profile = $j.profile; repeat = $j.repeat; exit_code = $code
    ok_runs = $(if ($info) { @($info.ok_runs) } else { @() })
    failures = $(if ($info) { @($info.failures) } else { @("run_bench.ps1 stopped before writing a summary (exit $code)") })
    budget = $(if ($info) { $info.budget } else { "" })
    minutes = [math]::Round(((Get-Date) - $ts).TotalMinutes, 1)
  }
}

# ---- report -----------------------------------------------------------------------------------
$md = @("# Benchmark batch $batch, label ``$Label``", "")
$md += "Started $($t0.ToString('yyyy-MM-dd HH:mm')), took $([math]::Round(((Get-Date) - $t0).TotalMinutes)) min. Exe: $(if ($Exe) { $Exe } else { 'from installer\launch.txt' })."
$md += ""
$md += "| Scene | Profile | Completed | Failed tries | Budget table |"
$md += "|---|---|---|---|---|"
foreach ($r in $results) {
  $md += "| $($r.scene) | $($r.profile) | $($r.ok_runs.Count) of $($r.repeat) | $($r.failures.Count) | $($r.budget) |"
}
$fails = @($results | Where-Object { $_.failures.Count -gt 0 })
if ($fails) {
  $md += ""; $md += "## Failed tries"; $md += ""
  foreach ($r in $fails) { foreach ($f in $r.failures) { $md += "- $($r.scene) ($($r.profile)): $f" } }
}
foreach ($r in $results) {
  if (-not $r.budget) { continue }
  $md += ""; $md += "## $($r.scene) ($($r.profile))"; $md += ""
  $md += (Get-Content (Join-Path $Out $r.budget))
  if ($CompareTo -and $r.profile -eq $Profile) {
    # The newest earlier session of the other label for this scene and profile.
    $other = Get-ChildItem -Directory -Path $Out -Filter "*_${CompareTo}_$($r.scene)_r*" | Where-Object {
      $rj = Join-Path $_.FullName "run.json"
      (Test-Path $rj) -and ((Get-Content $rj -Raw | ConvertFrom-Json).profile -eq $r.profile)
    } | Group-Object { $_.Name.Split("_")[0] } | Sort-Object Name -Descending | Select-Object -First 1
    if ($other) {
      $cmp = Join-Path $Out "compare_${batch}_${CompareTo}_vs_${Label}_$($r.scene).md"
      $aDirs = @($other.Group | ForEach-Object { $_.FullName })
      $bDirs = @($r.ok_runs | ForEach-Object { Join-Path $Out $_ })
      & $Python (Join-Path $here "budget.py") --a @aDirs --b @bDirs --label-a $CompareTo --label-b $Label --md $cmp | Out-Null
      if (Test-Path $cmp) { $md += ""; $md += "### $CompareTo against $Label"; $md += ""; $md += (Get-Content $cmp) }
    }
  }
}
$mdPath = Join-Path $Out "batch_${batch}_${Label}.md"
Set-Content -Path $mdPath -Value $md -Encoding UTF8
[ordered]@{ batch = $batch; label = $Label; exe = $Exe; scenes = $results } | ConvertTo-Json -Depth 5 |
  Set-Content -Path (Join-Path $Out "batch_${batch}_${Label}.json") -Encoding UTF8
Write-Host ""
Write-Host "Report: $mdPath"
$allOk = -not ($results | Where-Object { $_.ok_runs.Count -lt $_.repeat })
if ($allOk) { exit 0 } else { exit 1 }
