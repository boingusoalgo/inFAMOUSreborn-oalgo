# Recorded routes for unattended runs (dot-sourced by run_bench.ps1).
#
# A route is a file of "x y z" lines (centimetres, z up), Cole's positions about every 2 m along a walk,
# written by run_bench.ps1 -RecordRoute from the trainer's position log (TRAINER_POS_LOG). An
# unattended run walks it with the left stick: it learns how the stick maps to directions on the
# ground from Cole's own movement (the camera turns as he goes, so this is updated all the time),
# steers towards a point a few metres ahead on the route, and at the end turns round and walks it
# back (pingpong), for as long as the run lasts.

function Get-Angle([double]$dx, [double]$dy) { return [math]::Atan2($dy, $dx) }
function Get-Wrap([double]$a) { while ($a -gt [math]::PI) { $a -= 2 * [math]::PI }; while ($a -le -[math]::PI) { $a += 2 * [math]::PI }; return $a }

function Read-Route([string]$file) {
  $pts = @()
  foreach ($line in Get-Content $file) {
    $f = $line.Trim() -split "\s+"
    if ($f.Count -ge 2 -and $f[0] -match "^-?\d") { $pts += , @([double]$f[0], [double]$f[1]) }
  }
  return , $pts
}

# Positions from the trainer's log lines "[TRAINER] pos x y z".
function Get-LoggedPositions([string]$text) {
  $out = @()
  foreach ($m in [regex]::Matches($text, "\[TRAINER\] pos (-?[\d.]+) (-?[\d.]+) (-?[\d.]+)")) {
    $out += , @([double]$m.Groups[1].Value, [double]$m.Groups[2].Value, [double]$m.Groups[3].Value)
  }
  return , $out
}

# Keeps one point every $Spacing cm of travel.
function Convert-ToRoute($positions, [double]$Spacing = 200) {
  $route = @(); $last = $null
  foreach ($p in $positions) {
    if (-not $last -or [math]::Sqrt([math]::Pow($p[0] - $last[0], 2) + [math]::Pow($p[1] - $last[1], 2)) -ge $Spacing) {
      $route += , $p; $last = $p
    }
  }
  return , $route
}

function New-RouteFollower($pts) {
  return @{
    pts = $pts; dir = 1; k = 0; phase = "calib"; t0 = (Get-Date); p0 = $null
    sgn = -1.0; delta = $null; theta = 0.0; last = $null; lastT = $null; stuckSince = $null; unstickUntil = $null
    laps = 0; lookahead = 350.0
  }
}

function Format-Stick([double]$theta) {
  $x = [int][math]::Round(128 + 127 * [math]::Sin($theta)); $y = [int][math]::Round(128 - 127 * [math]::Cos($theta))
  return "0 0 $x $y 128 128"
}

# One control step: $pos = Cole's newest position (or $null). Returns the PAD_FILE stick line to send, or $null.
function Step-RouteFollower($f, $pos) {
  $now = Get-Date
  if (-not $pos) { return $null }
  switch ($f.phase) {
    "calib" {
      # Push the stick one way until Cole has moved a metre: that movement says where the stick points
      # on the ground. (Turning the stick clockwise turns him clockwise seen from above: sgn = -1 with
      # the game's x/y; measured on the PC.) Blocked (a wall)? Try the next quarter turn.
      if (-not $f.p0) { $f.p0 = $pos; $f.t0 = $now; return (Format-Stick $f.theta) }
      $mx = $pos[0] - $f.p0[0]; $my = $pos[1] - $f.p0[1]
      if ([math]::Sqrt($mx * $mx + $my * $my) -lt 100) {
        if (($now - $f.t0).TotalSeconds -gt 2.5) { $f.theta = Get-Wrap ($f.theta + [math]::PI / 2); $f.p0 = $pos; $f.t0 = $now; return (Format-Stick $f.theta) }
        return $null
      }
      $f.delta = Get-Wrap ((Get-Angle $mx $my) - $f.sgn * $f.theta)
      # Start from the nearest route point.
      $best = 0; $bd = [double]::MaxValue
      for ($i = 0; $i -lt $f.pts.Count; $i++) { $d = [math]::Pow($f.pts[$i][0] - $pos[0], 2) + [math]::Pow($f.pts[$i][1] - $pos[1], 2); if ($d -lt $bd) { $bd = $d; $best = $i } }
      $f.k = $best; $f.phase = "follow"; $f.last = $pos; $f.lastT = $now
      Write-Host ("  route: following from point {0} of {1}" -f $best, $f.pts.Count)
    }
  }
  # follow: learn the stick-to-ground offset from the last movement
  $dt = ($now - $f.lastT).TotalSeconds
  $mx = $pos[0] - $f.last[0]; $my = $pos[1] - $f.last[1]; $moved = [math]::Sqrt($mx * $mx + $my * $my)
  if ($dt -gt 0.1) {
    if ($moved -gt 25) {
      $obs = Get-Wrap ((Get-Angle $mx $my) - $f.sgn * $f.theta)
      $f.delta = Get-Wrap ($f.delta + 0.35 * (Get-Wrap ($obs - $f.delta)))
      $f.stuckSince = $null
    } elseif (-not $f.stuckSince) { $f.stuckSince = $now }
    $f.last = $pos; $f.lastT = $now
  }
  # advance along the route: the nearest point in a short window ahead
  $n = $f.pts.Count
  $bestI = $f.k; $bd = [double]::MaxValue
  for ($j = 0; $j -le 6; $j++) {
    $i = $f.k + $f.dir * $j; if ($i -lt 0 -or $i -ge $n) { break }
    $d = [math]::Pow($f.pts[$i][0] - $pos[0], 2) + [math]::Pow($f.pts[$i][1] - $pos[1], 2)
    if ($d -lt $bd) { $bd = $d; $bestI = $i }
  }
  $f.k = $bestI
  $endI = if ($f.dir -gt 0) { $n - 1 } else { 0 }
  if ($f.k -eq $endI -and [math]::Sqrt($bd) -lt 250) { $f.dir = -$f.dir; $f.laps++; Write-Host "  route: end reached, turning round ($($f.laps))" }
  # target: the first point at least lookahead ahead
  $ti = $f.k
  while ($true) {
    $nx = $ti + $f.dir; if ($nx -lt 0 -or $nx -ge $n) { break }
    $ti = $nx
    if ([math]::Sqrt([math]::Pow($f.pts[$ti][0] - $pos[0], 2) + [math]::Pow($f.pts[$ti][1] - $pos[1], 2)) -ge $f.lookahead) { break }
  }
  $want = Get-Angle ($f.pts[$ti][0] - $pos[0]) ($f.pts[$ti][1] - $pos[1])
  $f.theta = Get-Wrap ($f.sgn * (Get-Wrap ($want - $f.delta)))
  # blocked for 2 s (a car, a pedestrian): step sideways for a moment
  if ($f.stuckSince -and ($now - $f.stuckSince).TotalSeconds -gt 2 -and -not $f.unstickUntil) { $f.unstickUntil = $now.AddSeconds(0.7) }
  if ($f.unstickUntil) {
    if ($now -lt $f.unstickUntil) { return (Format-Stick (Get-Wrap ($f.theta + [math]::PI / 2))) }
    $f.unstickUntil = $null; $f.stuckSince = $null
  }
  return (Format-Stick $f.theta)
}
