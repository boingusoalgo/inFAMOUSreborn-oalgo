<#
.SYNOPSIS
  Copies the rebuild harness, and optionally the capture-build source changes, from this checkout
  into an existing inFamous install made by Setup.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File harness\install_into.ps1 -Install "C:\Games\inFamous"
  powershell -ExecutionPolicy Bypass -File harness\install_into.ps1 -Install "C:\Games\inFamous" -CaptureSources

.NOTES
  Without -CaptureSources only harness\ is copied: enough for baseline runs (run_bench.ps1).
  -CaptureSources also copies the source files the capture build needs. Each replaced file is kept
  as <name>.pre-harness. They change nothing in your normal build (all of it is behind PORT_CAPTURE),
  but Setup's "Update" will put the upstream versions back; run this again after an update.
#>
param(
  [Parameter(Mandatory = $true)][string]$Install,
  [switch]$CaptureSources,
  [switch]$Force
)
# The fork commit these source changes were made on. A file in the install that differs from it is
# newer (or older) upstream code: copying ours over it would silently undo those changes.
$BaseCommit = "06a6555"
$ErrorActionPreference = "Stop"
$repo = (Resolve-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) "..")).Path
$Install = (Resolve-Path $Install).Path
if (-not (Test-Path (Join-Path $Install "infamous-recomp")) -or -not (Test-Path (Join-Path $Install "ps3recomp"))) {
  throw "$Install does not look like an inFamous install (no infamous-recomp\ and ps3recomp\ folders)."
}
if ($repo -eq $Install) { Write-Host "This checkout is the install; nothing to copy."; exit 0 }

$dst = Join-Path $Install "harness"
New-Item -ItemType Directory -Force -Path $dst | Out-Null
Copy-Item -Recurse -Force (Join-Path $repo "harness\*") $dst
Write-Host "Copied harness\ to $dst"

if ($CaptureSources) {
  $files = @(
    "ps3recomp\runtime\spu\spu_capture_glue.c",
    "ps3recomp\runtime\spu\spu_capture_glue.h",
    "ps3recomp\runtime\spu\spu_channels.c",
    "ps3recomp\runtime\spu\spu_context.h",
    "ps3recomp\runtime\spu\spu_dma.h",
    "ps3recomp\libs\video\cellGcmSys.c",
    "infamous-recomp\main.cpp",
    "infamous-recomp\CMakeLists.txt"
  )
  $mismatch = @()
  foreach ($f in $files) {
    $to = Join-Path $Install $f
    if (-not (Test-Path $to)) { continue }
    $baseText = $null
    try { $baseText = (git -C $repo show "${BaseCommit}:$($f -replace '\\','/')" 2>$null) -join "`n" } catch { }
    if ($null -eq $baseText -or $baseText -eq "") { continue }   # new file in this branch, or no git
    $cur = (Get-Content $to) -join "`n"
    if ($cur -ne $baseText) { $mismatch += $f }
  }
  if ($mismatch.Count -and -not $Force) {
    Write-Warning ("These install files differ from the version the capture changes were made on ($BaseCommit), " +
                   "so copying would replace newer code:`n  " + ($mismatch -join "`n  ") +
                   "`nUse a clone of this branch as the install instead, or pass -Force if you are sure.")
    exit 1
  }
  foreach ($f in $files) {
    $to = Join-Path $Install $f
    if ((Test-Path $to) -and -not (Test-Path "$to.pre-harness")) { Copy-Item $to "$to.pre-harness" }
    Copy-Item -Force (Join-Path $repo $f) $to
    Write-Host "  $f"
  }
  Write-Host "Capture-build sources copied. Next: harness\capture\build_capture.cmd"
}
