#Requires -RunAsAdministrator
# Runs every probe case on small virtual-disk volumes on Windows. Needs an elevated PowerShell
# (creating and attaching a VHDX). ReFS on client Windows is created as a Dev Drive, which has a
# 50 GB minimum; the VHDX is dynamic and the probe fills it by allocation, not by writing data.
# Before formatting, the script checks that the disk is the file-backed VHDX it just attached.
param(
    [string]$Out = "",
    [string[]]$FileSystems = @('NTFS', 'ReFS', 'exFAT', 'FAT32')
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$probe = Join-Path $here 'build\probe.exe'
$probeEha = Join-Path $here 'build\probe_eha.exe'
if (-not $Out) {
    $Out = Join-Path $here ("results\windows-{0}-{1}.jsonl" -f $env:COMPUTERNAME, (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
$work = Join-Path $env:TEMP 'gyldan-space-probe'
$mnt = Join-Path $work 'mnt'
$vhd = Join-Path $work 'vol.vhdx'
New-Item -ItemType Directory -Force $work | Out-Null
$utf8 = New-Object System.Text.UTF8Encoding($false)

function Add-Line([string]$line) { [System.IO.File]::AppendAllText($Out, $line + "`n", $utf8) }

function Invoke-Diskpart([string[]]$lines) {
    $script = Join-Path $work 'diskpart.txt'
    $log = Join-Path $work 'diskpart.log'
    [System.IO.File]::WriteAllLines($script, $lines)
    $p = Start-Process -FilePath diskpart.exe -ArgumentList "/s `"$script`"" -NoNewWindow -PassThru -RedirectStandardOutput $log
    $null = $p.Handle  # keeps the process handle, so ExitCode is set after a timed wait
    if (-not $p.WaitForExit(180000)) { try { $p.Kill() } catch { }; throw "diskpart timed out: $($lines -join '; ')" }
    $p.WaitForExit()
    if ($p.ExitCode -ne 0) {
        $text = ((Get-Content $log -Raw -ErrorAction SilentlyContinue) -replace '\s+', ' ')
        if ($text.Length -gt 300) { $text = $text.Substring($text.Length - 300) }
        throw "diskpart failed ($($p.ExitCode)): $($lines -join '; '): $text"
    }
}

$maxVolumeMB = 52224

function Get-ProbePartition([long]$maxBytes = [long]$maxVolumeMB * 1MB) {
    $image = Get-DiskImage -ImagePath $vhd
    if (-not $image.Attached) { throw "probe VHDX is not attached" }
    $disk = $image | Get-Disk
    if ($disk.BusType -ne 'File Backed Virtual' -or $disk.Size -gt $maxBytes) {
        throw ("refusing to use disk {0}: bus {1}, size {2}" -f $disk.Number, $disk.BusType, $disk.Size)
    }
    $part = Get-Partition -DiskNumber $disk.Number | Where-Object Type -ne 'Reserved' | Select-Object -Last 1
    if (-not $part) { throw "no partition on probe disk $($disk.Number)" }
    return $part
}

function New-ProbeVolume([string]$fs) {
    if (Test-Path $vhd) { Remove-Item $vhd -Force }
    New-Item -ItemType Directory -Force $mnt | Out-Null
    # 51 GiB for ReFS, so the partition stays above the 50 GB Dev Drive minimum.
    $sizeMB = if ($fs -eq 'ReFS') { $maxVolumeMB } else { 256 }
    Invoke-Diskpart @("create vdisk file=`"$vhd`" maximum=$sizeMB type=expandable", "select vdisk file=`"$vhd`"",
        'attach vdisk', 'create partition primary')
    $part = Get-ProbePartition ([long]$sizeMB * 1MB)
    Format-ProbeVolume $part $fs
    $part | Add-PartitionAccessPath -AccessPath "$mnt\"
    Write-Host ("volume: " + ((cmd /c "fsutil fsinfo volumeinfo `"$mnt`" 2>&1" | Select-Object -First 4) -join '; '))
    return $sizeMB
}

function Get-ProbeFileSystem($part) {
    return (Get-Partition -DiskNumber $part.DiskNumber -PartitionNumber $part.PartitionNumber | Get-Volume).FileSystem
}

# Client Windows formats ReFS only as a Dev Drive, so ReFS tries several ways. Every format is
# checked: a Format-Volume that returns without error has left a volume unformatted before.
function Format-ProbeVolume($part, [string]$fs) {
    $attempts = if ($fs -ne 'ReFS') {
        @({ $part | Format-Volume -FileSystem $fs -NewFileSystemLabel probe -Confirm:$false -Force })
    } else {
        @({ $part | Format-Volume -FileSystem ReFS -NewFileSystemLabel probe -Confirm:$false -Force },
          { $part | Format-Volume -FileSystem ReFS -DevDrive -NewFileSystemLabel probe -Confirm:$false -Force },
          { $part | Format-Volume -DevDrive -NewFileSystemLabel probe -Confirm:$false -Force },
          {
              $part | Add-PartitionAccessPath -AssignDriveLetter
              $letter = (Get-Partition -DiskNumber $part.DiskNumber -PartitionNumber $part.PartitionNumber).DriveLetter
              if (-not $letter) { throw 'no drive letter assigned' }
              $text = cmd /c "format.com ${letter}: /DevDrv /Q /Y /V:probe 2>&1"
              Write-Host ("format.com: " + (($text | Select-Object -Last 3) -join '; '))
              $part | Remove-PartitionAccessPath -AccessPath "${letter}:\"
          })
    }
    $notes = @()
    foreach ($attempt in $attempts) {
        try { & $attempt | Out-Null } catch { $notes += $_.Exception.Message.Trim(); continue }
        $got = Get-ProbeFileSystem $part
        Write-Host "format: asked $fs, volume reports '$got'"
        if ($got -eq $fs) { return }
        $notes += "volume reports '$got'"
    }
    throw "could not format $fs`: $($notes -join ' | ')"
}

function Remove-ProbeAccessPath {
    try { Get-ProbePartition | Remove-PartitionAccessPath -AccessPath "$mnt\" -ErrorAction SilentlyContinue } catch { }
}

function Restart-ProbeVolume([int]$sizeMB) {
    Remove-ProbeAccessPath
    Invoke-Diskpart @("select vdisk file=`"$vhd`"", 'detach vdisk')
    Invoke-Diskpart @("select vdisk file=`"$vhd`"", 'attach vdisk')
    $part = Get-ProbePartition ([long]$sizeMB * 1MB)
    if (-not (Test-Path (Join-Path $mnt 'commit.bin'))) { $part | Add-PartitionAccessPath -AccessPath "$mnt\" }
}

function Remove-ProbeVolume {
    Remove-ProbeAccessPath
    try { Invoke-Diskpart @("select vdisk file=`"$vhd`"", 'detach vdisk') } catch { }
    Remove-Item $vhd -Force -ErrorAction SilentlyContinue
    # rmdir without /s: removes a leftover mount point without following it.
    if (Test-Path $mnt) { cmd /c "rmdir `"$mnt`" 2>nul" }
}

function Invoke-Probe([string]$exe, [string]$probeArgs, [string]$label) {
    Write-Host ("{0:HH:mm:ss} {1}" -f (Get-Date), $label)
    $stdout = Join-Path $work 'probe.out'
    $stderr = Join-Path $work 'probe.err'
    $p = Start-Process -FilePath $exe -ArgumentList "$probeArgs --dir $mnt --label $label" -NoNewWindow -PassThru `
        -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    $null = $p.Handle  # keeps the process handle, so ExitCode is set after a timed wait
    if ($p.WaitForExit(300000)) {
        $p.WaitForExit()
        $status = $p.ExitCode
        if ($null -eq $status) { $status = 'null' }
    } else {
        try { $p.Kill() } catch { }
        $status = 'null'
        Add-Line ('{{"event":"timeout","label":"{0}"}}' -f $label)
    }
    foreach ($l in (Get-Content $stdout -ErrorAction SilentlyContinue)) { Add-Line $l }
    Add-Line ('{{"event":"exit","label":"{0}","args":"{1}","status":{2}}}' -f $label, $probeArgs, $status)
}

$cases = @(
    @('alloc-timing', $probe, 'alloc-timing'),
    @('fill-seh', $probe, 'sparse-fill --variant seh'),
    @('fill-translator', $probeEha, 'sparse-fill --variant translator'),
    @('fill-none', $probe, 'sparse-fill --variant none'),
    @('fill-seh-continue', $probe, 'sparse-fill --variant seh --after-fault 16'),
    @('fill-seh-sleep', $probe, 'sparse-fill --variant seh --sleep 15'),
    @('overwrite', $probe, 'overwrite --variant seh'),
    @('overwrite-clone', $probe, 'overwrite --variant seh --clone 1')
)

Remove-ProbeVolume  # a volume left attached by an interrupted run
foreach ($fs in $FileSystems) {
    foreach ($c in $cases + , @('commit-fail', $probe, 'commit-fail --variant seh')) {
        $label = "$fs/$($c[0])"
        try { $sizeMB = New-ProbeVolume $fs }
        catch {
            Add-Line ('{{"event":"skipped","label":"{0}","reason":"{1}"}}' -f $label, ($_.Exception.Message -replace '[\\"]', "'"))
            Remove-ProbeVolume
            continue
        }
        Invoke-Probe $c[1] $c[2] $label
        if ($c[0] -eq 'commit-fail') {
            # A durable checkpoint, then a transaction that ran out of space: remount and verify.
            try { Restart-ProbeVolume $sizeMB; Invoke-Probe $probe 'verify' "$fs/verify" }
            catch { Add-Line ('{{"event":"skipped","label":"{0}/verify","reason":"{1}"}}' -f $fs, ($_.Exception.Message -replace '[\\"]', "'")) }
        }
        Remove-ProbeVolume
    }
}
Write-Host "results: $Out"
