# Runs the game from game/ for a few seconds with the disc image mounted, captures its OutputDebugString log
# and the wrapper log, closes it, unmounts the image and prints what happened.
# Usage: powershell -File tools/run_test.ps1 [-Seconds 20] [-GameArgs "windowed"] [-NoIso] [-Shots "5 10"] [-FrameShots 5] [-GameDir dist\Small Soldiers]
param([int]$Seconds = 20, [string]$GameArgs = "", [switch]$NoIso, [string]$Shots = "", [int]$FrameShots = 0, [string]$GameDir = "")

$root = Split-Path -Parent $PSScriptRoot
$game = if ($GameDir) { (Resolve-Path $GameDir).Path } else { Join-Path $root "game" }
$out = Join-Path $root "logs"
New-Item -ItemType Directory -Force $out | Out-Null
$dbg = Join-Path $out "debug_output.txt"
# -FrameShots n: our ddraw.dll saves the frame it shows every n seconds in game\shots (works with a covered window)
# tests read the full log (frame statistics every 2 s)
$env:SSW_LOG_LEVEL = 2
if ($FrameShots) { $env:SSW_SHOTS = $FrameShots; Remove-Item (Join-Path $game "shots") -Recurse -ErrorAction SilentlyContinue }

if (-not $NoIso) {
    # the CD image, anywhere in the project
    $iso = (Get-ChildItem $root -Recurse -Depth 3 -Filter GLOBOTECH.iso | Select-Object -First 1).FullName
    $img = Mount-DiskImage -ImagePath $iso -PassThru
    Write-Output "disc mounted on $(($img | Get-Volume).DriveLetter):"
}
try {
    $cap = Start-Process python -ArgumentList "-I", "`"$PSScriptRoot\dbwin.py`"", "`"$dbg`"", ($Seconds + 4) -PassThru -WindowStyle Hidden
    Start-Sleep -Milliseconds 800
    $t0 = Get-Date
    $start = @{ FilePath = (Join-Path $game "SmallSoldiers.exe"); WorkingDirectory = $game; PassThru = $true }
    if ($GameArgs) { $start.ArgumentList = $GameArgs }
    $p = Start-Process @start
    Add-Type -AssemblyName System.Drawing, System.Windows.Forms
    foreach ($at in ($Shots -split "[, ]+" | Where-Object { $_ } | ForEach-Object { [int]$_ })) {
        $left = $at * 1000 - ((Get-Date) - $t0).TotalMilliseconds
        if ($left -gt 0 -and $p.WaitForExit([int]$left)) { break }
        $b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
        $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
        $shot = Join-Path $out "shot_$at.png"
        $bmp.Save($shot); $g.Dispose(); $bmp.Dispose()
        Write-Output "screenshot $shot"
    }
    $p.WaitForExit([Math]::Max(0, $Seconds * 1000 - ((Get-Date) - $t0).TotalMilliseconds)) | Out-Null
    if ($p.HasExited) { Write-Output ("game exited after {0:n1}s with code 0x{1:X8}" -f ((Get-Date) - $t0).TotalSeconds, $p.ExitCode) }
    else { Write-Output "game still running after $Seconds s: closing it"; Stop-Process -Id $p.Id -Force }
    $cap.WaitForExit(15000) | Out-Null
} finally {
    if (-not $NoIso) { Dismount-DiskImage -ImagePath $iso | Out-Null; Write-Output "disc unmounted" }
}
Start-Sleep -Seconds 2
Get-WinEvent -FilterHashtable @{ LogName = 'Application'; Id = 1000; StartTime = $t0 } -ErrorAction SilentlyContinue |
    Where-Object { $_.Message -match 'SmallSoldiers' } | ForEach-Object { "WER: " + (($_.Message -split "`n")[0..4] -join " | ") }
Write-Output "---- game debug output ($dbg)"
if (Test-Path $dbg) { Get-Content $dbg | ForEach-Object { ($_ -split ' ', 3)[2] } }
