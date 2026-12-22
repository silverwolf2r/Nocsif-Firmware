<#
.SYNOPSIS
  Measures how long a Windows PC is held up when the watch's File Share drive appears.

.DESCRIPTION
  Start this, then turn File Share on at the watch. It reports, from the moment the disk arrived:
    letter   when Windows gave the drive a letter (no file-system access yet);
    mounted  when the first directory listing returned. Windows mounts a FAT32 volume by reading
             its WHOLE first FAT, and Explorer and file dialogs wait on that, so this is the stall;
    read     a cold sequential read of the largest file it can find (capped by -ReadMB), in MB/s.
  Read-only: nothing is written to the drive. Disk arrival comes from the Partition/Diagnostic
  event log (event 1006, model "TEST MSC Storage"), so no admin rights are needed.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\fileshare_mount_probe.ps1
#>
param(
    [int]$TimeoutSec = 180,   # how long to wait for the drive to appear
    [int]$ReadMB = 16         # cap for the cold read test (0 = skip it)
)

$started = Get-Date
$before = @([IO.DriveInfo]::GetDrives() | ForEach-Object { $_.Name })
Write-Host "Waiting for the File Share drive - turn File Share on at the watch now..."
$letter = $null
while (-not $letter -and ((Get-Date) - $started).TotalSeconds -lt $TimeoutSec) {
    Start-Sleep -Milliseconds 100
    $letter = [IO.DriveInfo]::GetDrives() | ForEach-Object { $_.Name } |
              Where-Object { $before -notcontains $_ } | Select-Object -First 1
}
if (-not $letter) { Write-Host "No new drive letter within $TimeoutSec s."; exit 1 }
$letterAt = Get-Date
Write-Host "Drive $letter appeared; listing it (this is what Explorer waits on)..."

$entries = @(Get-ChildItem -LiteralPath $letter -Force -ErrorAction SilentlyContinue)
$mountedAt = Get-Date
$free = (New-Object IO.DriveInfo $letter).AvailableFreeSpace
$freeAt = Get-Date

# Disk arrival, from the partition manager's log (the newest 1006 for the watch since we started).
$arrivedAt = $null
try {
    $arrivedAt = Get-WinEvent -FilterHashtable @{ LogName = 'Microsoft-Windows-Partition/Diagnostic'; Id = 1006; StartTime = $started } -ErrorAction Stop |
        Where-Object { $_.ToXml() -match 'TEST MSC Storage' } | Sort-Object TimeCreated | Select-Object -First 1 -ExpandProperty TimeCreated
} catch { }
if (-not $arrivedAt) { $arrivedAt = $letterAt }

"{0,-34} {1,8:N2} s" -f "disk arrived -> drive letter", ($letterAt - $arrivedAt).TotalSeconds
"{0,-34} {1,8:N2} s" -f "disk arrived -> drive opens", ($mountedAt - $arrivedAt).TotalSeconds
"{0,-34} {1,8:N2} s" -f "free-space query after that", ($freeAt - $mountedAt).TotalSeconds
"{0,-34} {1,8} entries, {2:N1} GB free" -f "root listing", $entries.Count, ($free / 1GB)

if ($ReadMB -gt 0) {
    $file = Get-ChildItem -LiteralPath $letter -Recurse -File -Depth 3 -ErrorAction SilentlyContinue |
            Sort-Object Length -Descending | Select-Object -First 1
    if ($file -and $file.Length -ge 1MB) {
        $want = [Math]::Min($file.Length, [int64]$ReadMB * 1MB)
        $buf = New-Object byte[] (1MB)
        $fs = [IO.File]::OpenRead($file.FullName)
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $got = 0
        while ($got -lt $want) {
            $n = $fs.Read($buf, 0, [int][Math]::Min($buf.Length, $want - $got))
            if ($n -le 0) { break }
            $got += $n
        }
        $sw.Stop(); $fs.Close()
        "{0,-34} {1,8:N2} MB/s  ({2:N1} MB of {3})" -f "cold read", (($got / 1MB) / $sw.Elapsed.TotalSeconds), ($got / 1MB), $file.Name
    } else {
        "cold read: no file of 1 MB or more found - skipped"
    }
}
