<#
.SYNOPSIS
  Runs the installed game for a fixed scene with a fixed telemetry profile and keeps the log, the
  settings and a description of the PC, so runs can be compared later (budget.py).

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File harness\bench\run_bench.ps1 -Install "C:\Games\inFamous" -Scene city -Label old -Repeat 3

.NOTES
  For each repeat: the game starts with the launcher's own environment (installer\launch.txt) plus
  the profile (profiles\<Profile>.env); you load the scene's save and press Enter; the script waits
  -Warmup seconds, measures -Seconds, then closes the game. settings.ini is set to V-Sync off,
  no frame cap, no frame generation and -ResScale for the run and put back afterwards.
  Results: <Out>\<date>_<label>_<scene>_r<N>\ with game.err.log, run.json, settings.ini, run.parsed.json,
  and sysinfo.json once per session. Then: python harness\bench\budget.py --a <those folders>
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][string]$Scene,
  [string]$Install = "",
  [ValidateSet("timing", "breakdown", "capture")][string]$Profile = "timing",
  [int]$Seconds = 120,
  [int]$Warmup = 20,
  [int]$Repeat = 3,
  [string]$Label = "old",
  [string]$ResScale = "1",   # 720p: keeps the GPU out of the way so CPU-side changes show
  [string]$Affinity = "",
  [string]$Out = "",
  [switch]$NoPrompt,
  [int]$BootSeconds = 90,
  [string]$Python = "python",
  [string]$Exe = "",
  [string]$SaveDir = "",  # a copy of the savedata folder for this scene (default: <install>\bench-saves\<Scene> if it exists)
  [string]$SaveName = ""  # the save folder in it to load (default: the newest one that is not an autosave)
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = (Resolve-Path (Join-Path $here "..\..")).Path

# ---- find the install (the folder holding installer\launch.txt) ------------------------------
if (-not $Install) {
  foreach ($c in @($repo, (Get-Location).Path)) { if (Test-Path (Join-Path $c "installer\launch.txt")) { $Install = $c; break } }
}
if (-not $Install -or -not (Test-Path (Join-Path $Install "installer\launch.txt"))) {
  throw "Could not find installer\launch.txt. Pass -Install <your inFamous install folder> (the one Setup installed to)."
}
$Install = (Resolve-Path $Install).Path
# Python: the installer's own venv when no other was named (a fresh Windows has no python on PATH,
# only the Microsoft Store alias, which fails).
if ($Python -eq "python") {
  $venvPy = Join-Path $Install ".installer\venv\Scripts\python.exe"
  if (Test-Path $venvPy) { $Python = $venvPy }
}
if (-not $Out) { $Out = Join-Path $repo "bench-results" }
New-Item -ItemType Directory -Force -Path $Out | Out-Null

function Resolve-InstallPath([string]$p) {
  if ([System.IO.Path]::IsPathRooted($p)) { return $p }
  return (Join-Path $Install $p)
}

# ---- launch.txt: exe, cwd, args, env (same rules as the launcher, installer/src/bin/infamous-launch.rs) ---
$exe = $null; $cwd = $Install; $args_ = @(); $envs = [ordered]@{}
foreach ($line in Get-Content (Join-Path $Install "installer\launch.txt")) {
  $l = $line.TrimEnd()
  if (-not $l -or $l.StartsWith("#")) { continue }
  $i = $l.IndexOf("="); if ($i -lt 1) { continue }
  $k = $l.Substring(0, $i); $v = $l.Substring($i + 1)
  switch ($k) {
    "exe" { $exe = Resolve-InstallPath $v }
    "cwd" { $cwd = Resolve-InstallPath $v }
    "arg" { $args_ += (Resolve-InstallPath $v) }
    "env" { $j = $v.IndexOf("="); if ($j -gt 0) { $envs[$v.Substring(0, $j)] = $v.Substring($j + 1) } }
  }
}
if ($Exe) { $exe = (Resolve-Path $Exe).Path }   # e.g. the capture build: infamous-recomp\build-capture\inFamousRecomp.exe
if (-not $exe -or -not (Test-Path $exe)) { throw "launch.txt names no game executable, or it is missing: $exe" }

# ---- profile ---------------------------------------------------------------------------------
$profFile = Join-Path $here "profiles\$Profile.env"
$profEnv = [ordered]@{}
foreach ($line in Get-Content $profFile) {
  $l = $line.Trim()
  if (-not $l -or $l.StartsWith("#")) { continue }
  $i = $l.IndexOf("="); if ($i -lt 1) { continue }
  $profEnv[$l.Substring(0, $i)] = $l.Substring($i + 1)
}
foreach ($k in $profEnv.Keys) { $envs[$k] = $profEnv[$k] }
if ($Affinity) { $envs["PS3_AFFINITY"] = $Affinity }
# Per-scene saves: the game keeps one save, so each scene keeps its own copy of the savedata folder.
# Every run gets a fresh copy of it (SAVEDATA_ROOT), so autosaves during a run never change the scene.
if (-not $SaveDir) { $cand = Join-Path $Install "bench-saves\$Scene"; if (Test-Path $cand) { $SaveDir = $cand } }
if ($SaveDir) {
  $SaveDir = (Resolve-Path $SaveDir).Path
  # The game keeps an autosave (SUB_TITLE "(Autosave) ...") next to the manual save and resumes
  # from the first save the runtime lists. SAVEDATA_FIRST puts the scene's manual save first, so a
  # run never starts from an autosave, even one written after the manual save.
  if (-not $SaveName) {
    $manual = Get-ChildItem -Directory $SaveDir | Where-Object {
      $sfo = Join-Path $_.FullName "PARAM.SFO"
      (Test-Path $sfo) -and -not ((Get-Content $sfo -Raw) -match "(?m)^SUB_TITLE=\(Autosave\)")
    } | Sort-Object { (Get-Item (Join-Path $_.FullName "PARAM.SFO")).LastWriteTime } -Descending | Select-Object -First 1
    if ($manual) { $SaveName = $manual.Name }
  }
  if ($SaveName) {
    if (-not (Test-Path (Join-Path $SaveDir $SaveName))) { throw "No save folder '$SaveName' in $SaveDir" }
    $envs["SAVEDATA_FIRST"] = $SaveName
    Write-Host "Scene save: $SaveDir\$SaveName (a fresh copy of the folder for every run)"
  } else {
    Write-Warning "No manual save in $SaveDir (only autosaves): the game will load the newest save there."
  }
} else {
  Write-Warning "No bench-saves\$Scene folder: the game will use your normal save. See harness\bench\scenes.md."
}

# ---- settings.ini: bench values for the run, restored afterwards ------------------------------
$settings = Join-Path $cwd "settings.ini"
$settingsBackup = $null
if (Test-Path $settings) { $settingsBackup = Get-Content $settings -Raw }
$benchKeys = [ordered]@{ PRESENT_VSYNC = "0"; UI_FPS_CAP = "0"; FSR_FG = "0"; RES_SCALE = $ResScale }
function Write-BenchSettings {
  $lines = @()
  if ($settingsBackup) {
    foreach ($l in ($settingsBackup -split "`r?`n")) {
      $i = $l.IndexOf("=")
      if ($i -gt 0 -and $benchKeys.Contains($l.Substring(0, $i))) { continue }
      if ($l) { $lines += $l }
    }
  }
  foreach ($k in $benchKeys.Keys) { $lines += "$k=$($benchKeys[$k])" }
  Set-Content -Path $settings -Value $lines -Encoding ASCII
}

# ---- the PC, once per session ------------------------------------------------------------------
$session = Get-Date -Format "yyyyMMdd-HHmmss"
$sysPath = Join-Path $Out "sysinfo_$session.json"
try {
  $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
  $gpu = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -notmatch "Basic|Virtual|Remote" }
  $os = Get-CimInstance Win32_OperatingSystem
  $cs = Get-CimInstance Win32_ComputerSystem
  $plan = (powercfg /getactivescheme) -join " "
  $commit = ""
  try { $commit = (git -C $repo rev-parse HEAD 2>$null) } catch { }
  $sys = [ordered]@{
    cpu = $cpu.Name.Trim(); cores = $cpu.NumberOfCores; logical = $cpu.NumberOfLogicalProcessors; max_mhz = $cpu.MaxClockSpeed
    ram_gb = [math]::Round($cs.TotalPhysicalMemory / 1GB, 1)
    gpus = @($gpu | ForEach-Object { [ordered]@{ name = $_.Name; driver = $_.DriverVersion } })
    os = "$($os.Caption) $($os.Version) build $($os.BuildNumber)"
    power_plan = $plan
    exe = $exe; exe_time = (Get-Item $exe).LastWriteTime.ToString("s"); exe_sha256 = (Get-FileHash $exe -Algorithm SHA256).Hash
    harness_commit = $commit
  }
  $sys | ConvertTo-Json -Depth 4 | Set-Content -Path $sysPath -Encoding UTF8
  Write-Host "PC: $($sys.cpu), $($sys.logical) threads, $($sys.ram_gb) GB, GPU $(($sys.gpus | ForEach-Object { $_.name }) -join ', ')"
} catch { Write-Warning "Could not read the PC description: $_" }

# ---- runs ---------------------------------------------------------------------------------------
$runDirs = @()
try {
  Write-BenchSettings
  for ($r = 1; $r -le $Repeat; $r++) {
    $dir = Join-Path $Out ("{0}_{1}_{2}_r{3}" -f $session, $Label, $Scene, $r)
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $errLog = Join-Path $dir "game.err.log"; $outLog = Join-Path $dir "game.out.log"
    Copy-Item $settings (Join-Path $dir "settings.ini")
    if ($SaveDir) {
      $runSave = Join-Path $dir "savedata"
      Copy-Item -Recurse -Force $SaveDir $runSave
      $envs["SAVEDATA_ROOT"] = $runSave
      # The scene's start spot (trainer F7 writes it, F9 puts Cole back there): the game itself
      # always spawns at the same point after a load.
      $envs.Remove("TRAINER_POS_FILE")
      foreach ($pn in @("position.txt", "trainer-position.txt")) {
        $pf = Join-Path $runSave $pn
        if (Test-Path $pf) { $envs["TRAINER_POS_FILE"] = $pf; break }
      }
    }

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $env:ComSpec
    $quoted = (@($exe) + $args_ | ForEach-Object { '"' + $_ + '"' }) -join " "
    $psi.Arguments = "/d /c `"$quoted 1>`"$outLog`" 2>`"$errLog`"`""
    $psi.WorkingDirectory = $cwd
    $psi.UseShellExecute = $false
    foreach ($k in $envs.Keys) { $psi.EnvironmentVariables[$k] = [string]$envs[$k] }
    Write-Host ""
    Write-Host "Run $r of $Repeat ($Label, scene '$Scene', profile $Profile)"
    $proc = [System.Diagnostics.Process]::Start($psi)
    $tStart = Get-Date
    if ($NoPrompt) {
      Write-Host "Waiting $BootSeconds s for the game to reach the scene..."
      Start-Sleep -Seconds $BootSeconds
    } else {
      if ($envs.Contains("TRAINER_POS_FILE")) {
        Write-Host "Load the '$Scene' save, press F9 in the game (Cole goes to the scene's start), wait 3 s, then press Enter here (Alt+Tab back)."
      } else {
        Write-Host "Load the '$Scene' save, get to the start position, then press Enter here (Alt+Tab back)."
      }
      [void](Read-Host)
    }
    $tMeasure = Get-Date
    $total = $Warmup + $Seconds
    for ($s = 0; $s -lt $total; $s++) {
      if ($proc.HasExited) { break }
      $left = $total - $s
      $phase = if ($s -lt $Warmup) { "warm-up" } else { "measuring" }
      Write-Progress -Activity "Bench $Label / $Scene run $r" -Status "$phase, $left s left" -PercentComplete (100 * $s / $total)
      Start-Sleep -Seconds 1
    }
    Write-Progress -Activity "Bench" -Completed
    $crashed = $proc.HasExited
    if (-not $crashed) { & taskkill /T /F /PID $proc.Id | Out-Null }
    Start-Sleep -Seconds 2
    $run = [ordered]@{
      scene = $Scene; label = $Label; profile = $Profile; repeat = $r
      measure_seconds = $Seconds; warmup_seconds = $Warmup; res_scale = $ResScale; affinity = $Affinity
      started = $tStart.ToString("s"); measure_started = $tMeasure.ToString("s")
      game_exited_early = $crashed
      profile_env = $profEnv; sysinfo = (Split-Path -Leaf $sysPath); save_dir = $SaveDir; save_name = $SaveName
      position_file = $(if ($envs.Contains("TRAINER_POS_FILE")) { $envs["TRAINER_POS_FILE"] } else { "" })
    }
    $run | ConvertTo-Json -Depth 4 | Set-Content -Path (Join-Path $dir "run.json") -Encoding UTF8
    if ($crashed) { Write-Warning "The game closed before the end of the run; the result may be incomplete." }
    & $Python (Join-Path $here "parse_log.py") $errLog --measure-seconds $Seconds --out (Join-Path $dir "run.parsed.json") 2>&1 | Write-Host
    $runDirs += $dir
  }
} finally {
  if ($null -ne $settingsBackup) { Set-Content -Path $settings -Value $settingsBackup -NoNewline -Encoding ASCII }
  elseif (Test-Path $settings) { Remove-Item $settings }
}

Write-Host ""
Write-Host "Budget table for this session:"
& $Python (Join-Path $here "budget.py") --a @runDirs --label-a $Label --md (Join-Path $Out "budget_${session}_${Label}_${Scene}.md")
