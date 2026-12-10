<#
.SYNOPSIS
  Builds a second copy of the game with PPU functions taken from the rebuild's translator, next to
  the normal build, and writes a launcher for it. The normal build (build-install) is not touched.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File rebuild\ppu\wire_build.ps1
  powershell -ExecutionPolicy Bypass -File rebuild\ppu\wire_build.ps1 -Mode HOT

.NOTES
  -Mode ALL   every function the translator handles (default)
  -Mode HOT   only the port's hot-function list (infamous-recomp\tools\v243A_mem_hot.txt)
  -Mode OFF   the old code, built the same way into its own folder: the fair thing to compare with
  -Out NAME   build into infamous-recomp\NAME instead (no launcher is written)
  -NoSummaries  the translation without the per-callee register summaries, to compare against

  The build goes to infamous-recomp\build-ppu2-<mode> with the same settings as build-install (read
  from its CMakeCache.txt). The launcher "Play inFamous (new PPU <mode>).cmd" is a copy of
  "Play inFamous.cmd" that starts the new exe; saves, settings and logs are shared with the normal game.
#>
param(
  [string]$Install = "",
  [ValidateSet("ALL", "HOT", "OFF")][string]$Mode = "ALL",
  [int]$Jobs = 0,
  [string]$Out = "",          # build folder name under infamous-recomp (default build-ppu2-<mode>); with it no launcher is written
  [switch]$NoSummaries        # translate without the per-callee register summaries (to compare)
)
$ErrorActionPreference = "Stop"
if (-not $Install) { $Install = Join-Path $PSScriptRoot "..\.." }
$Install = (Resolve-Path $Install).Path
$port = Join-Path $Install "infamous-recomp"
$cachePath = Join-Path $port "build-install\CMakeCache.txt"
if (-not (Test-Path $cachePath)) { throw "No $cachePath. Run the normal Setup build once first." }
if (-not (Test-Path (Join-Path $Install "rebuild\ppu\wire.cmake"))) { throw "rebuild\ppu is not in $Install." }
if (-not (Select-String -Path (Join-Path $port "CMakeLists.txt") -Pattern "PORT_PPU2" -Quiet)) {
  throw "infamous-recomp\CMakeLists.txt has no PORT_PPU2 option; copy the one from this branch."
}

# the normal build's settings
$cache = @{}
foreach ($line in Get-Content $cachePath) {
  if ($line -match '^([A-Za-z0-9_]+):([A-Z]+)=(.*)$') { $cache[$Matches[1]] = $Matches[3] }
}
$cmake = $cache["CMAKE_COMMAND"]
if (-not $cmake -or -not (Test-Path $cmake)) { $cmake = "cmake" }
$defs = @()
foreach ($k in $cache.Keys) {
  $keep = $k -in @("CMAKE_C_COMPILER", "CMAKE_CXX_COMPILER", "CMAKE_MAKE_PROGRAM", "CMAKE_BUILD_TYPE",
                   "PS3RECOMP_DIR", "RECOMP_DIR", "Python3_EXECUTABLE")
  if ($k -like "PORT_*" -and $k -notlike "PORT_PPU2*" -and $k -ne "PORT_SCRUB_PRIVATE") { $keep = $true }
  if ($keep -and $cache[$k] -ne "") { $defs += "-D$k=$($cache[$k])" }
}
$defs += "-DPORT_PPU2=$Mode"
$defs += "-DPORT_PPU2_SUMMARIES=" + $(if ($NoSummaries) { "OFF" } else { "ON" })

# the Visual Studio build environment, as Setup uses it
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
  $vs = & $vswhere -latest -products * -property installationPath | Select-Object -First 1
  $bat = Join-Path $vs "Common7\Tools\VsDevCmd.bat"
  if ($vs -and (Test-Path $bat)) {
    cmd /c "`"$bat`" -arch=x64 -host_arch=x64 >nul 2>&1 && set" | ForEach-Object {
      if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
    }
  }
}

$buildName = if ($Out) { $Out } else { "build-ppu2-" + $Mode.ToLower() }
$build = Join-Path $port $buildName
$log = Join-Path $port "$buildName.log"
if ($Jobs -le 0) { $Jobs = [Math]::Max(2, [Environment]::ProcessorCount - 2) }
Write-Host "Configuring $build (PORT_PPU2=$Mode)"
$ErrorActionPreference = "Continue"
& $cmake -S $port -B $build -G Ninja @defs 2>&1 | Tee-Object -FilePath $log | Select-String -Pattern "Lifted PPU|PGO|Error|error" | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Write-Host "Configure failed. Log: $log"; exit 1 }
Write-Host "Building (log: $log). The first build takes a while."
& $cmake --build $build --parallel $Jobs 2>&1 | Tee-Object -FilePath $log -Append | Select-String -Pattern "PPU2|error:|FAILED:|LNK\d+|warning: compiling with" | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Write-Host "BUILD FAILED. Log: $log"; exit 1 }
$ErrorActionPreference = "Stop"

# launcher: the normal one, pointed at the new exe
$play = Join-Path $Install "Play inFamous.cmd"
if ($Out) {
  Write-Host "Build OK: $build\inFamousRecomp.exe"
} elseif (Test-Path $play) {
  $name = if ($Mode -eq "OFF") { "Play inFamous (old PPU rebuilt).cmd" } else { "Play inFamous (new PPU $Mode).cmd" }
  $out = Join-Path $Install $name
  $enc = [Text.Encoding]::Default
  $text = [IO.File]::ReadAllText($play, $enc)
  if ($text -notmatch "build-install") { throw "Play inFamous.cmd does not mention build-install; start $build\inFamousRecomp.exe by hand." }
  [IO.File]::WriteAllText($out, $text.Replace("build-install", $buildName), $enc)
  Write-Host "Build OK. Start it with: $out"
} else {
  Write-Host "Build OK: $build\inFamousRecomp.exe (no Play inFamous.cmd found to copy)"
}
