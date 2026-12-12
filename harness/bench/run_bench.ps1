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

  -Unattended: nobody at the PC. The script answers the boot dialog itself (PAD_FILE), the game puts
  Cole on the scene's start spot by itself (TRAINER_POS_AUTO; with an older build that lacks it, the
  script presses F9 in the game window instead), and the warm-up starts once the log shows he held
  there. A game that does not reach the scene within -ReadyTimeout seconds, stops logging for
  -HangSeconds, or exits early is closed and the run is tried again (-Retries). The PC is kept awake
  for the session. Failed tries keep their folder, renamed *_failedN, with the reason in run.json.
  run_bench_all.ps1 runs every scene this way in one go.
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][string]$Scene,
  [string]$Install = "",
  [ValidateSet("timing", "breakdown", "capture", "spuwait", "mainprof")][string]$Profile = "timing",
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
  [string]$SaveName = "", # the save folder in it to load (default: the newest one that is not an autosave)
  [switch]$Unattended,
  [int]$ReadyTimeout = 300,     # -Unattended: seconds from launch until Cole must be on the start spot
  [int]$HangSeconds = 60,       # -Unattended: no new log output for this long = the game hung
  [int]$Retries = 2,            # -Unattended: extra tries for a run that failed
  [int]$AutoRestoreFrames = 240, # -Unattended: frames Cole must be loaded before the position is restored
  [string[]]$GameEnv = @(),      # extra KEY=VALUE settings for the game, on top of launch.txt and the profile (A/B of a switch)
  [int]$Screenshots = 0,         # every this many seconds of warm-up and measuring, save a picture of the screen (shots\)
  [switch]$RecordRoute,          # you walk the scene's route once; it is saved as bench-saves\<scene>\route.txt (needs a save folder)
  [switch]$Foreground            # -Unattended: put the game window in front (the old way). By default it starts and stays behind your windows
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
$Out = (Resolve-Path $Out).Path   # absolute: the game runs in another folder

function Resolve-InstallPath([string]$p) {
  if ([System.IO.Path]::IsPathRooted($p)) { return $p }
  return (Join-Path $Install $p)
}

# ---- launch.txt: exe, cwd, args, env (same rules as the launcher, installer/src/bin/infamous-launch.rs) ---
# PowerShell names ignore case: $exe below is the -Exe parameter, so keep what was passed first.
$exeOverride = $Exe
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
if ($exeOverride) { $exe = (Resolve-Path $exeOverride).Path }   # e.g. the capture build: infamous-recomp\build-capture\inFamousRecomp.exe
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
# -GameEnv: one "K=V" per item; a single item may also hold several separated by ";" (easier to pass
# through powershell -File).
$extraEnv = [ordered]@{}
foreach ($item in $GameEnv) {
  foreach ($kv in ($item -split ";")) {
    $l = $kv.Trim(); $i = $l.IndexOf("="); if ($i -lt 1) { continue }
    $extraEnv[$l.Substring(0, $i)] = $l.Substring($i + 1)
  }
}
foreach ($k in $extraEnv.Keys) { $envs[$k] = $extraEnv[$k] }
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
$settingsSaved = "$settings.bench-backup"   # the player's own settings while a run has them changed
if (Test-Path $settingsSaved) {
  # A run before this one was stopped before it could put them back: they are in the backup file.
  Copy-Item $settingsSaved $settings -Force
  Write-Warning "Put back settings.ini from an interrupted benchmark run."
}
if (Test-Path $settings) { $settingsBackup = Get-Content $settings -Raw; Copy-Item $settings $settingsSaved -Force }
$benchKeys = [ordered]@{ PRESENT_VSYNC = "0"; UI_FPS_CAP = "0"; FRAME_GEN = "off"; RES_SCALE = $ResScale; RESOLUTION = ""
               FSR_FG = "0"; UPSCALER = "off" }   # RESOLUTION (v258 menu) would override RES_SCALE; the last two: builds from before frame generation only (comparisons)
# settings.ini wins over the environment in the game, so a -GameEnv value for one of these keys (e.g. RES_SCALE=3,
# FRAME_GEN=dlss for a frame generation test) goes into settings.ini instead of the default.
foreach ($k in @($benchKeys.Keys)) { if ($extraEnv.Contains($k)) { $benchKeys[$k] = $extraEnv[$k] } }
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

# ---- unattended helpers ---------------------------------------------------------------------------
. (Join-Path $here "route.ps1")
if ($RecordRoute) {
  # Recording uses the unattended start (dialog, start spot), then hands over to you.
  if (-not $SaveDir) { throw "-RecordRoute needs the scene's save folder (bench-saves\$Scene) to keep the route in." }
  $Unattended = [switch]$true; $Repeat = 1; $Retries = 0
}
if ($Unattended) {
  Add-Type -Namespace BenchNative -Name U -MemberDefinition @'
[DllImport("kernel32.dll")] public static extern uint SetThreadExecutionState(uint f);
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(System.IntPtr h);
[DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr h, int cmd);
[DllImport("user32.dll")] public static extern bool IsIconic(System.IntPtr h);
[DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
[DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, System.UIntPtr extra);
[DllImport("user32.dll")] public static extern bool PrintWindow(System.IntPtr h, System.IntPtr hdc, uint flags);
[DllImport("user32.dll")] public static extern bool GetClientRect(System.IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool GetLastInputInfo(ref LASTINPUTINFO li);
[System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
[System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential)] public struct LASTINPUTINFO { public uint cbSize; public uint dwTime; }
public static uint IdleMs() { var li = new LASTINPUTINFO(); li.cbSize = 8; if (!GetLastInputInfo(ref li)) return 0; return (uint)System.Environment.TickCount - li.dwTime; }
'@
  # Starts the game without taking the focus, and switches Windows' background throttling off for it.
  Add-Type -Path (Join-Path $here "launch.cs")
  # Keep the PC and the display awake for the session (no sleep, no screen lock from idling).
  [void][BenchNative.U]::SetThreadExecutionState([uint32]2147483651)   # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED
}

# Reads what the game appended to its log since the last call (the game keeps the file open).
function Read-LogTail($state) {
  if (-not (Test-Path $state.path)) { return "" }
  try {
    $fs = [System.IO.File]::Open($state.path, "Open", "Read", "ReadWrite, Delete")
    try {
      if ($fs.Length -le $state.pos) { return "" }
      [void]$fs.Seek($state.pos, "Begin")
      $buf = New-Object byte[] ($fs.Length - $state.pos)
      $n = $fs.Read($buf, 0, $buf.Length)
      $state.pos += $n; $state.lastGrowth = Get-Date
      $text = $state.carry + [System.Text.Encoding]::UTF8.GetString($buf, 0, $n)
      $cut = $text.LastIndexOf("`n")
      if ($cut -lt 0) { $state.carry = $text; return "" }
      $state.carry = $text.Substring($cut + 1)
      return $text.Substring(0, $cut + 1)
    } finally { $fs.Dispose() }
  } catch { return "" }
}

# The game itself (inFamousRecomp.exe): the process the runner started, or (attended runs) the
# child of the cmd.exe that redirects its logs.
function Get-GameProcess([int]$cmdPid) {
  $p = Get-Process -Id $cmdPid -ErrorAction SilentlyContinue
  if ($p -and $p.ProcessName -ne "cmd") { return $p }
  $c = Get-CimInstance Win32_Process -Filter "ParentProcessId=$cmdPid" -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($c) { return Get-Process -Id $c.ProcessId -ErrorAction SilentlyContinue }
  return $null
}

# Puts the game window in front (-Foreground). Not needed any more: a background game window ran at
# a flat 30 fps because Windows throttles a process whose window is covered (its 1 ms timer stops
# counting); the runner now switches that off for the game ([BenchNative.Launch]::NoThrottle).
# Alt is tapped first so Windows lets this process move the focus. Returns whether it worked.
function Set-GameForeground([int]$cmdPid) {
  $g = Get-GameProcess $cmdPid
  if (-not $g -or $g.MainWindowHandle -eq [IntPtr]::Zero) { return $false }
  $h = $g.MainWindowHandle
  foreach ($i in 1..3) {
    if ([BenchNative.U]::GetForegroundWindow() -eq $h) { return $true }
    if ([BenchNative.U]::IsIconic($h)) { [void][BenchNative.U]::ShowWindow($h, 9) }
    [BenchNative.U]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero); [BenchNative.U]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
    [void][BenchNative.U]::SetForegroundWindow($h)
    Start-Sleep -Milliseconds 300
  }
  return ([BenchNative.U]::GetForegroundWindow() -eq $h)
}

# Older builds have no TRAINER_POS_AUTO: press F9 in the game window (the trainer reads F9 only
# while the game has focus). Alt is tapped first so Windows lets this process move the focus.
function Send-F9([int]$cmdPid) {
  $g = Get-GameProcess $cmdPid
  if (-not $g -or $g.MainWindowHandle -eq [IntPtr]::Zero) { return $false }
  $h = $g.MainWindowHandle
  if ([BenchNative.U]::IsIconic($h)) { [void][BenchNative.U]::ShowWindow($h, 9) }
  [BenchNative.U]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero); [BenchNative.U]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
  [void][BenchNative.U]::SetForegroundWindow($h)
  Start-Sleep -Milliseconds 300
  [BenchNative.U]::keybd_event(0x78, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 200
  [BenchNative.U]::keybd_event(0x78, 0, 2, [UIntPtr]::Zero)
  return $true
}

# A small JPEG of the game window, to check afterwards what a run did. The window draws itself into
# the picture (PrintWindow), so it works while other windows cover it; failing that, the screen.
function Save-Screenshot([string]$path) {
  try {
    Add-Type -AssemblyName System.Windows.Forms, System.Drawing
    if ($script:gameHwnd -and $script:gameHwnd -ne [IntPtr]::Zero) {
      $rc = New-Object BenchNative.U+RECT
      if ([BenchNative.U]::GetClientRect($script:gameHwnd, [ref]$rc) -and $rc.Right -gt 16 -and $rc.Bottom -gt 16) {
        $bmp = New-Object System.Drawing.Bitmap $rc.Right, $rc.Bottom
        $g = [System.Drawing.Graphics]::FromImage($bmp); $hdc = $g.GetHdc()
        $ok = [BenchNative.U]::PrintWindow($script:gameHwnd, $hdc, 3)   # PW_CLIENTONLY | PW_RENDERFULLCONTENT
        $g.ReleaseHdc($hdc)
        if ($ok) {
          $w = 960; $h = [int]($rc.Bottom * $w / $rc.Right)
          $small = New-Object System.Drawing.Bitmap $bmp, $w, $h
          $small.Save($path, [System.Drawing.Imaging.ImageFormat]::Jpeg)
          $g.Dispose(); $bmp.Dispose(); $small.Dispose(); return
        }
        $g.Dispose(); $bmp.Dispose()
      }
    }
    $b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
    $g = [System.Drawing.Graphics]::FromImage($bmp); $g.CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
    $w = 960; $h = [int]($b.Height * $w / $b.Width)
    $small = New-Object System.Drawing.Bitmap $bmp, $w, $h
    $small.Save($path, [System.Drawing.Imaging.ImageFormat]::Jpeg)
    $g.Dispose(); $bmp.Dispose(); $small.Dispose()
  } catch { }
}

function Write-Pad([string]$path, [string]$value) {
  # The game reads this file several times a second; a write that meets its read fails with
  # "Stream was not readable", so try again for a moment instead of stopping the run.
  for ($i = 0; $i -lt 20; $i++) {
    try { [System.IO.File]::WriteAllText($path, $value, [System.Text.Encoding]::ASCII); return } catch { Start-Sleep -Milliseconds 15 }
  }
  Write-Warning "could not write $path (pad input skipped once)"
}

function Stop-Game($proc) {
  if ($proc -and -not $proc.HasExited) { & taskkill /T /F /PID $proc.Id 2>&1 | Out-Null }
  try { [void]$proc.WaitForExit(15000) } catch { }
  Start-Sleep -Seconds 2
}

# Unattended: from launch until Cole is on the start spot. Returns "" when ready, else the reason.
function Wait-SceneReady($proc, $log, [bool]$hasPos, $info) {
  $padFile = $envs["PAD_FILE"]
  $t0 = Get-Date
  $auto = $false; $dialogs = 0; $f9 = 0; $lastF9 = [datetime]::MinValue; $restoring = $false
  $firstWorld = $null; $tries = 0
  while ($true) {
    $el = ((Get-Date) - $t0).TotalSeconds
    if ($proc.HasExited) { return "the game exited while loading (code $($proc.ExitCode))" }
    if ($el -gt $ReadyTimeout) { return "not in the scene after $ReadyTimeout s" }
    if ($el -gt 60 -and ((Get-Date) - $log.lastGrowth).TotalSeconds -gt $HangSeconds) { return "the log stopped for $HangSeconds s while loading" }
    foreach ($l in ((Read-LogTail $log) -split "`n")) {
      if ($l -match "^\[uiov\] dialog open") {
        # Answer it with CROSS (OK / YES), as a player would.
        $dialogs++; Start-Sleep -Milliseconds 500
        Write-Pad $padFile "0x4000"
        Write-Host "  boot dialog answered: $($l.Substring(0, [math]::Min(90, $l.Length)))"
      }
      elseif ($l -match "^\[TRAINER\] auto restore position: on") { $auto = $true }
      elseif ($l -match "^\[TRAINER\] auto restore position: done") { $info.restore = "auto"; return "" }
      elseif ($l -match "^\[TRAINER\] auto restore position: gave up") { return "the position did not hold after 3 restores" }
      elseif ($l -match "^\[TRAINER\] restore position: no saved position") { return "the game could not read the position file" }
      elseif ($l -match "^\[TRAINER\] restore position from") { $restoring = $true; $tries++ }
      elseif ($l -match "^\[TRAINER\] restore position: \d+ frames after release Cole is (\d+) cm") {
        $info.restore_cm = [int]$Matches[1]; $restoring = $false
        if (-not $auto) {
          if ($info.restore_cm -le 150) { $info.restore = "f9"; return "" }
          if ($tries -ge 3) { return "the position did not hold after 3 restores" }
          $lastF9 = [datetime]::MinValue   # press again now
        }
      }
      elseif ($l -match "^\[FRAMEPCT\] t=" -and -not $firstWorld) { $firstWorld = Get-Date }
    }
    if (-not $hasPos) {
      # No start spot for this scene: ready once the world renders (first telemetry window).
      if ($firstWorld) { $info.restore = "none"; return "" }
    } elseif (-not $auto -and -not $restoring) {
      # Older build: press F9 once the world is up, again every 10 s until the trainer reacts.
      $since = if ($firstWorld) { ((Get-Date) - $firstWorld).TotalSeconds } else { -1 }
      if ($since -ge 5 -and ((Get-Date) - $lastF9).TotalSeconds -ge 10) {
        if (Send-F9 $proc.Id) { $f9++; $lastF9 = Get-Date; Write-Host "  pressed F9 in the game window ($f9)" }
      }
    }
    Start-Sleep -Milliseconds 500
  }
}

# Unattended: what a player does on the start spot before the scene begins (e.g. the fight scene's
# talk to the quest giver), from bench-saves\<scene>\start.txt, KEY=VALUE lines:
#   press=0x1000      PS3 button mask to press (PAD_FILE encoding; 0x1000 = TRIANGLE)
#   until=<regex>     the scene has begun once a game log line matches this
#   every=5           seconds between presses while it has not
#   timeout=90        give up (and retry the run) after this many seconds
#   settle=0          seconds to wait after the match before the warm-up
#   pre=40,128,128,128,0.3 ...
#                     first, hold both sticks (left x,y, right x,y; 0-255, 128 = centre, y 0 = up) for
#                     this many seconds, step by step, then centre them: walk up to someone, turn the camera
#   route=0:128,0 70:128,255
#                     left stick during warm-up and measuring (the city scene's walk): from <s> seconds
#                     after the warm-up starts hold the stick at <x>,<y> (0-255, 128 = centre, y 0 = forward)
#   cycle=0x0C00,12,128,128,128,128,0.4 ...
#                     during warm-up and measuring, over and over: press <mask> for <hold> polls with the
#                     sticks at lx,ly,rx,ry, then wait <seconds> (the fight scene's attack loop)
#   follow=route.txt  during warm-up and measuring, walk this recorded route there and back (route.ps1)
#   stop=route-end    end the run once the follower reaches the route's end (one lap: an out-and-back
#                     recording ends where it started); -Seconds stays the upper limit
# Returns "" when done (or there is no start.txt), else the reason it failed.
function Start-SceneAction($proc, $log, [string]$file, $info) {
  if (-not (Test-Path $file)) { return "" }
  $cfg = @{ press = ""; until = ""; every = "5"; timeout = "90"; settle = "0"; route = ""; pre = ""; cycle = "" }
  foreach ($line in Get-Content $file) {
    $l = $line.Trim(); if (-not $l -or $l.StartsWith("#")) { continue }
    $i = $l.IndexOf("="); if ($i -gt 0) { $cfg[$l.Substring(0, $i).Trim()] = $l.Substring($i + 1).Trim() }
  }
  $info.route = @(); $info.cycle = @()
  foreach ($seg in ($cfg.cycle -split "\s+" | Where-Object { $_ })) {
    $v = $seg -split ","
    if ($v.Count -ne 7) { return "bad cycle step '$seg' in $file" }
    $info.cycle += , @($v[0], [int]$v[1], [int]$v[2], [int]$v[3], [int]$v[4], [int]$v[5], [double]$v[6])
  }
  foreach ($seg in ($cfg.route -split "\s+" | Where-Object { $_ })) {
    if ($seg -match "^(\d+(?:\.\d+)?):(\d+),(\d+)$") { $info.route += , @([double]$Matches[1], [int]$Matches[2], [int]$Matches[3]) }
    else { return "bad route step '$seg' in $file" }
  }
  $padFile = $envs["PAD_FILE"]
  if ($cfg.pre) {
    foreach ($seg in ($cfg.pre -split "\s+" | Where-Object { $_ })) {
      if ($seg -notmatch "^(\d+),(\d+),(\d+),(\d+),(\d+(?:\.\d+)?)$") { return "bad pre step '$seg' in $file" }
      Write-Pad $padFile "0 0 $($Matches[1]) $($Matches[2]) $($Matches[3]) $($Matches[4])"
      Start-Sleep -Milliseconds ([int](1000 * [double]$Matches[5]))
    }
    Write-Pad $padFile "0 0 128 128 128 128"
    Start-Sleep -Milliseconds 1000
    if ($Screenshots -gt 0) { $sd = Join-Path (Split-Path -Parent $log.path) "shots"; New-Item -ItemType Directory -Force -Path $sd | Out-Null; Save-Screenshot (Join-Path $sd "start_pre.jpg") }
  }
  if (-not $cfg.press) { return "" }
  $t0 = Get-Date; $last = [datetime]::MinValue; $n = 0
  while ($true) {
    if ($proc.HasExited) { return "the game exited while starting the scene" }
    $el = ((Get-Date) - $t0).TotalSeconds
    foreach ($l in ((Read-LogTail $log) -split "`n")) {
      if ($cfg.until -and $l -match $cfg.until) {
        $info.start_action = "pressed $($cfg.press) x$n, began after $([math]::Round($el)) s"
        Write-Host "  scene started ($($info.start_action)): $($l.Trim())"
        if ([int]$cfg.settle -gt 0) { Start-Sleep -Seconds ([int]$cfg.settle) }
        return ""
      }
    }
    if ($el -gt [int]$cfg.timeout) { return "the scene did not start (no log line matching '$($cfg.until)' after $n presses of $($cfg.press))" }
    if (((Get-Date) - $last).TotalSeconds -ge [double]$cfg.every) {
      Write-Pad $padFile "$($cfg.press) 20"
      $n++; $last = Get-Date
      if ($Screenshots -gt 0) { $sd = Join-Path (Split-Path -Parent $log.path) "shots"; New-Item -ItemType Directory -Force -Path $sd | Out-Null; Save-Screenshot (Join-Path $sd ("start_{0:D2}.jpg" -f $n)) }
      if (-not $cfg.until) { $info.start_action = "pressed $($cfg.press)"; return "" }
    }
    Start-Sleep -Milliseconds 250
  }
}

# ---- runs ---------------------------------------------------------------------------------------
# Any error that stops the script closes the game too, so it never keeps running under the next run.
trap { if ($proc -and -not $proc.HasExited) { Stop-Game $proc }; break }
$runDirs = @()
$failures = @()
try {
  Write-BenchSettings
  for ($r = 1; $r -le $Repeat; $r++) {
   $maxTries = if ($Unattended) { 1 + [math]::Max(0, $Retries) } else { 1 }
   for ($try = 1; $try -le $maxTries; $try++) {
    $dir = Join-Path $Out ("{0}_{1}_{2}_r{3}" -f $session, $Label, $Scene, $r)
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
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
    if ($Unattended) {
      $envs["PAD_FILE"] = Join-Path $dir "pad.txt"
      Write-Pad $envs["PAD_FILE"] ""
      if ($envs.Contains("TRAINER_POS_FILE")) { $envs["TRAINER_POS_AUTO"] = [string]$AutoRestoreFrames } else { $envs.Remove("TRAINER_POS_AUTO") }
    }

    # The scene's start actions (-Unattended): the save folder's start.txt, else the one kept with the
    # harness. Its env=KEY=VALUE lines go into the game's environment (e.g. TRAINER_GOD=1).
    $startFile = if ($SaveDir -and (Test-Path (Join-Path $dir "savedata\start.txt"))) { Join-Path $dir "savedata\start.txt" } else { Join-Path $here "scenes\$Scene.start.txt" }
    # follow=<route file>: walk a recorded route (route.ps1); it is looked for in the save folder, then here.
    $followFile = $null; $stopAtEnd = $false; $envs.Remove("TRAINER_POS_LOG")
    if ($Unattended -and -not $RecordRoute -and (Test-Path $startFile)) {
      foreach ($line in Get-Content $startFile) {
        if ($line.Trim() -match "^env=([A-Za-z0-9_]+)=(.*)$") { $envs[$Matches[1]] = $Matches[2] }
        if ($line.Trim() -match "^stop=route-end$") { $stopAtEnd = $true }
        if ($line.Trim() -match "^follow=(.+)$") {
          $fn = $Matches[1].Trim()
          foreach ($c in @((Join-Path $dir "savedata\$fn"), (Join-Path $here "scenes\$fn"))) { if (Test-Path $c) { $followFile = $c; break } }
          if (-not $followFile) { throw "The '$Scene' start file wants route '$fn', which is not in $SaveDir or $(Join-Path $here 'scenes'). Record it with -RecordRoute." }
        }
      }
    }
    if ($followFile -or $RecordRoute) { $envs["TRAINER_POS_LOG"] = "6" }
    $quoted = (@($exe) + $args_ | ForEach-Object { '"' + $_ + '"' }) -join " "
    Write-Host ""
    $tryNote = if ($try -gt 1) { ", try $try of $maxTries" } else { "" }
    Write-Host "Run $r of $Repeat ($Label, scene '$Scene', profile $Profile$tryNote)"
    $script:gameHwnd = [IntPtr]::Zero
    if ($Unattended) {
      # Started straight from here, its window shown without the focus (unless -Foreground), so you can
      # keep using the PC. The logs go to the same two files as before.
      $genv = @{}; foreach ($e in [Environment]::GetEnvironmentVariables().GetEnumerator()) { $genv[[string]$e.Key] = [string]$e.Value }
      foreach ($k in $envs.Keys) { $genv[[string]$k] = [string]$envs[$k] }
      $gpid = [BenchNative.Launch]::Start($quoted, $genv, $cwd, (-not $Foreground), $outLog, $errLog)
      $proc = Get-Process -Id $gpid
      [void]$proc.Handle   # keep a handle, so the exit code can still be read after the game has gone
    } else {
      $psi = New-Object System.Diagnostics.ProcessStartInfo
      $psi.FileName = $env:ComSpec
      $psi.Arguments = "/d /c `"$quoted 1>`"$outLog`" 2>`"$errLog`"`""
      $psi.WorkingDirectory = $cwd
      $psi.UseShellExecute = $false
      foreach ($k in $envs.Keys) { $psi.EnvironmentVariables[$k] = [string]$envs[$k] }
      $proc = [System.Diagnostics.Process]::Start($psi)
    }
    $tStart = Get-Date; $samples = 0; $fgSamples = 0; $activeSamples = 0
    $fail = ""; $info = @{ restore = ""; restore_cm = $null; start_action = ""; foreground = $null; throttle_off = $null }
    $log = @{ path = $errLog; pos = 0L; carry = ""; lastGrowth = (Get-Date) }
    if ($Unattended) {
      Write-Host "  waiting for the game to load the save and reach the start spot (up to $ReadyTimeout s)..."
      $fail = Wait-SceneReady $proc $log ($envs.Contains("TRAINER_POS_FILE")) $info
      if (-not $fail) { Write-Host ("  in the scene after {0:N0} s (position: {1}{2})" -f ((Get-Date) - $tStart).TotalSeconds, $info.restore, $(if ($null -ne $info.restore_cm) { ", $($info.restore_cm) cm off" } else { "" })) }
      if (-not $fail) {
        $proc.Refresh(); $script:gameHwnd = $proc.MainWindowHandle
        $info.throttle_off = [BenchNative.Launch]::NoThrottle($proc.Id)
        if (-not $info.throttle_off) { Write-Host "  WARNING: could not switch off Windows' background throttling for the game; a covered game window may run slow." -ForegroundColor Yellow }
        if ($Foreground) {
          $info.foreground = Set-GameForeground $proc.Id
          if (-not $info.foreground) { Write-Host "  WARNING: could not bring the game window to the front." -ForegroundColor Yellow }
        }
      }
      if (-not $fail -and $RecordRoute) {
        # Everything the log says from here on is the route.
        $null = Read-LogTail $log; $recStart = $log.pos
        Write-Host ""
        Write-Host "Recording. Walk the route in the game now (from the start spot to the end of it, one way)."
        Write-Host "Then come back here and press Enter."
        [void](Read-Host)
        $fs = [System.IO.File]::Open($errLog, "Open", "Read", "ReadWrite, Delete")
        try { [void]$fs.Seek($recStart, "Begin"); $sr = New-Object System.IO.StreamReader $fs; $text = $sr.ReadToEnd() } finally { $fs.Dispose() }
        $positions = Get-LoggedPositions $text
        Stop-Game $proc
        if ($positions.Count -lt 2) { throw "No positions in the log: this build has no TRAINER_POS_LOG (rebuild the game with this branch's trainer.cpp)." }
        $pts = Convert-ToRoute $positions 200
        $routeFile = Join-Path $SaveDir "route.txt"
        $lines = @("# inFamous bench route, recorded $(Get-Date -Format s): x y z in cm, about every 2 m") + ($pts | ForEach-Object { "{0:F1} {1:F1} {2:F1}" -f $_[0], $_[1], $_[2] })
        Set-Content -Path $routeFile -Value $lines -Encoding ASCII
        $len = 0.0; for ($i = 1; $i -lt $pts.Count; $i++) { $len += [math]::Sqrt([math]::Pow($pts[$i][0] - $pts[$i - 1][0], 2) + [math]::Pow($pts[$i][1] - $pts[$i - 1][1], 2)) }
        Write-Host ("Saved {0} points, {1:N0} m, to {2}" -f $pts.Count, ($len / 100), $routeFile)
        $recordedRoute = $routeFile
        break
      }
      if (-not $fail) {
        # The scene's start actions: the save folder's start.txt, else the one kept with the harness.
        $fail = Start-SceneAction $proc $log $startFile $info
      }
    } elseif ($NoPrompt) {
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
    if (-not $fail) {
      $tEnd = $tMeasure.AddSeconds($total)
      $step = 0; $route = @(); if ($info.route) { $route = $info.route }   # not "if" as an expression: that would flatten the steps
      $nextShot = 0
      if ($Screenshots -gt 0) { New-Item -ItemType Directory -Force -Path (Join-Path $dir "shots") | Out-Null }
      $follower = $null; $lastStick = ""; $lastPos = $null; $lastPosT = Get-Date
      $cycle = @(); if ($info.cycle) { $cycle = $info.cycle }; $ci = 0; $cNext = Get-Date; $info.cycles = 0
      if ($Unattended -and $followFile) { $follower = New-RouteFollower (Read-Route $followFile); $info.route_file = $followFile }
      # How much of the measuring the game had the focus, and how much of it someone used the PC
      # (keyboard or mouse in the last 2 s), for judging the numbers afterwards.
      $samples = 0; $fgSamples = 0; $activeSamples = 0
      while ((Get-Date) -lt $tEnd) {
        if ($proc.HasExited) { break }
        if ($Unattended -and ((Get-Date) - $tMeasure).TotalSeconds -ge $Warmup) {
          $samples++
          if ($script:gameHwnd -ne [IntPtr]::Zero -and [BenchNative.U]::GetForegroundWindow() -eq $script:gameHwnd) { $fgSamples++ }
          if ([BenchNative.U]::IdleMs() -lt 2000) { $activeSamples++ }
        }
        if ($Screenshots -gt 0 -and ((Get-Date) - $tMeasure).TotalSeconds -ge $nextShot) {
          Save-Screenshot (Join-Path $dir ("shots\t{0:D3}.jpg" -f [int]$nextShot)); $nextShot += $Screenshots
        }
        if ($Unattended) {
          while ($step -lt $route.Count -and ((Get-Date) - $tMeasure).TotalSeconds -ge $route[$step][0]) {
            Write-Pad $envs["PAD_FILE"] "0 0 $($route[$step][1]) $($route[$step][2]) 128 128"
            Write-Host "  stick $($route[$step][1]),$($route[$step][2]) at $($route[$step][0]) s"
            $step++; Start-Sleep -Milliseconds 120   # the game reads the file every 50 ms and empties it
          }
          $txt = Read-LogTail $log
          if (((Get-Date) - $log.lastGrowth).TotalSeconds -gt $HangSeconds) { $fail = "the log stopped for $HangSeconds s (hung)"; break }
          while ($cycle.Count -gt 0 -and (Get-Date) -ge $cNext) {
            $c = $cycle[$ci]
            Write-Pad $envs["PAD_FILE"] "$($c[0]) $($c[1]) $($c[2]) $($c[3]) $($c[4]) $($c[5])"
            $cNext = (Get-Date).AddSeconds([math]::Max(0.1, $c[6]))
            $ci = ($ci + 1) % $cycle.Count; if ($ci -eq 0) { $info.cycles++ }
          }
          if ($follower) {
            $ps = Get-LoggedPositions $txt
            if ($ps.Count -gt 0) { $lastPos = $ps[$ps.Count - 1]; $lastPosT = Get-Date }
            elseif (((Get-Date) - $lastPosT).TotalSeconds -gt 10) { $fail = "no position in the log for 10 s (this build has no TRAINER_POS_LOG?)"; break }
            $cmd = Step-RouteFollower $follower $lastPos
            if ($cmd -and $cmd -ne $lastStick) { Write-Pad $envs["PAD_FILE"] $cmd; $lastStick = $cmd }
            $info.route_laps = $follower.laps
            if ($stopAtEnd -and $follower.laps -ge 1) {
              $el = ((Get-Date) - $tMeasure).TotalSeconds
              if ($el -lt $Warmup + 30) { $fail = "the route ended after $([int]$el) s, too short to measure (record a longer route)"; break }
              $info.stopped_at_end = [math]::Round($el - $Warmup, 1)
              Write-Host ("  route: back at the end after {0:N0} s of measuring, run ends (stop=route-end)" -f ($el - $Warmup))
              break
            }
          }
        }
        $s = ((Get-Date) - $tMeasure).TotalSeconds
        $phase = if ($s -lt $Warmup) { "warm-up" } else { "measuring" }
        Write-Progress -Activity "Bench $Label / $Scene run $r" -Status ("{0}, {1:N0} s left" -f $phase, ($total - $s)) -PercentComplete ([math]::Min(100, 100 * $s / $total))
        if ($follower -or $cycle.Count -gt 0) { Start-Sleep -Milliseconds 100 } else { Start-Sleep -Seconds 1 }
      }
      Write-Progress -Activity "Bench" -Completed
    }
    $crashed = $proc.HasExited
    if ($crashed -and -not $fail -and $Unattended) { $fail = "the game exited during the run (code $($proc.ExitCode))" }
    Stop-Game $proc
    $run = [ordered]@{
      scene = $Scene; label = $Label; profile = $Profile; repeat = $r
      measure_seconds = $(if ($info.stopped_at_end) { $info.stopped_at_end } else { $Seconds }); warmup_seconds = $Warmup; res_scale = $ResScale; affinity = $Affinity
      started = $tStart.ToString("s"); measure_started = $tMeasure.ToString("s")
      game_exited_early = $crashed
      profile_env = $profEnv; game_env = $extraEnv; sysinfo = (Split-Path -Leaf $sysPath); save_dir = $SaveDir; save_name = $SaveName
      position_file = $(if ($envs.Contains("TRAINER_POS_FILE")) { $envs["TRAINER_POS_FILE"] } else { "" })
      unattended = [bool]$Unattended; try = $try; status = $(if ($fail) { "failed" } else { "ok" }); failure = $fail
      position_restore = $info.restore; position_restore_cm = $info.restore_cm; start_action = $info.start_action; game_foreground = $info.foreground
      route_file = $info.route_file; route_ends_reached = $info.route_laps; stopped_at_route_end = [bool]$info.stopped_at_end; action_cycles = $info.cycles
      background_throttle_off = $info.throttle_off
      game_focused_pct = $(if ($samples) { [math]::Round(100.0 * $fgSamples / $samples, 1) } else { $null })
      user_active_pct = $(if ($samples) { [math]::Round(100.0 * $activeSamples / $samples, 1) } else { $null })
      exe = $exe
    }
    $run | ConvertTo-Json -Depth 4 | Set-Content -Path (Join-Path $dir "run.json") -Encoding UTF8
    if ($fail) {
      # Keep the failed try for a look, under a name budget.py's *_<label>_<scene>_r* globs do not match.
      $failDir = Join-Path $Out ("{0}_{1}_{2}_failed{3}_r{4}" -f $session, $Label, $Scene, $try, $r)
      if (Test-Path $failDir) { Remove-Item -Recurse -Force $failDir }
      Move-Item $dir $failDir
      $failures += "run $r try ${try}: $fail"
      Write-Warning "Run $r, try $try failed: $fail (kept in $failDir)"
      continue
    }
    if ($crashed) { Write-Warning "The game closed before the end of the run; the result may be incomplete." }
    if ($samples -and $activeSamples / $samples -gt 0.05) { Write-Host ("  note: the PC was in use for {0:N0}% of the measuring; that can lower the numbers." -f (100.0 * $activeSamples / $samples)) -ForegroundColor Yellow }
    & $Python (Join-Path $here "parse_log.py") $errLog --measure-seconds $Seconds --out (Join-Path $dir "run.parsed.json") 2>&1 | Write-Host
    $runDirs += $dir
    break
   }
  }
} finally {
  if ($null -ne $settingsBackup) { Set-Content -Path $settings -Value $settingsBackup -NoNewline -Encoding ASCII }
  elseif (Test-Path $settings) { Remove-Item $settings }
  Remove-Item $settingsSaved -ErrorAction SilentlyContinue
  if ($Unattended) { [void][BenchNative.U]::SetThreadExecutionState([uint32]2147483648) }
}

if ($recordedRoute) {
  Write-Host "Now add 'follow=route.txt' to harness\bench\scenes\$Scene.start.txt (or bench-saves\$Scene\start.txt)."
  exit 0
}
$summary = [ordered]@{
  session = $session; label = $Label; scene = $Scene; profile = $Profile
  ok_runs = @($runDirs | ForEach-Object { Split-Path -Leaf $_ }); repeats = $Repeat; failures = $failures
  budget = ""
}
Write-Host ""
if ($runDirs.Count -gt 0) {
  Write-Host "Budget table for this session:"
  $md = Join-Path $Out "budget_${session}_${Label}_${Scene}.md"
  & $Python (Join-Path $here "budget.py") --a @runDirs --label-a $Label --md $md
  $summary.budget = Split-Path -Leaf $md
} else {
  Write-Warning "No run of '$Scene' completed."
}
$summary | ConvertTo-Json -Depth 4 | Set-Content -Path (Join-Path $Out "summary_${session}_${Label}_${Scene}.json") -Encoding UTF8
if ($runDirs.Count -lt $Repeat) { exit 1 }
