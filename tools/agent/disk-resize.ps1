$ErrorActionPreference='Stop'
# The agent supplies only validated integers. Target 0 reconciles startup,
# 1 restores, 2 repeats final verification, and 64..65535 prepares.
# Exit codes are decoded by the host using src/core/disk_shrink.h.
$lock=[Threading.Mutex]::new($false,'Global\AppSandboxVolumeMaintenance')
try { if(!$lock.WaitOne(0)){exit 18} } catch [Threading.AbandonedMutexException] {}
$letter=$env:SystemDrive[0]
$reg='HKLM:\SOFTWARE\AppSandbox\DiskResize'
function Read-Layout {
    $p=Get-Partition -DriveLetter $letter
    $d=Get-Disk -Number $p.DiskNumber
    $v=Get-Volume -DriveLetter $letter
    if(!$p.IsBoot -or $d.PartitionStyle -ne 'GPT' -or $d.IsReadOnly -or $v.FileSystem -ne 'NTFS' -or $p.Type -ne 'Basic'){exit 11}
    if(Get-Partition -DiskNumber $d.Number | Where-Object {$_.Offset -gt $p.Offset}){exit 11}
    if($d.HealthStatus -ne 'Healthy' -or $v.HealthStatus -ne 'Healthy'){exit 12}
    $ntfs=Get-CimInstance Win32_Volume | Where-Object {$_.DriveLetter -eq $env:SystemDrive}
    if($ntfs.DirtyBitSet -ne $false){exit 12}
    if([math]::Abs([double]$v.Size-$p.Size) -gt 1MB){exit 15}
}
function Confirm-Filesystem {
    # Scan only. Do not authorize a repair or clear the hold on an unknown result.
    try {
        $scan=Repair-Volume -DriveLetter $letter -Scan -ErrorAction Stop
        if([string]$scan -ne 'NoErrorsFound'){exit 29}
    } catch {exit 29}
}
function Limit {
    $min=[math]::Ceiling(($range.SizeMin+$p.Offset+1MB)/1GB)
    $kind=20
    $ev=Get-WinEvent -FilterHashtable @{LogName='Application'; Id=259; StartTime=$since} -MaxEvents 1 -ErrorAction SilentlyContinue
    if($ev -and $ev.Message -match [regex]::Escape($env:SystemDrive)){
        if($ev.Message -match '\$Mft::\$BITMAP'){$kind=21}
        elseif($ev.Message -match 'pagefile\.sys'){$kind=22}
        elseif($ev.Message -match '\$UsnJrnl'){$kind=23}
    }
    exit ($kind*100000+[int]$min)
}
$err=17
try {
    $hold=$null
    if(Test-Path -LiteralPath $reg){$hold=(Get-Item -LiteralPath $reg).GetValue('Pending')}
    if($null -ne $hold -and ($hold -isnot [string] -or $hold -notmatch '^([0-9]{1,5}):([0-9]{1,5})$')){exit 17}
    if(!$hold -and $target -eq 1){exit 2700000}
    if(!$hold -and $target -eq 0){
        $err=14
        $p=Get-Partition -DriveLetter $letter
        $max=(Get-PartitionSupportedSize -DriveLetter $letter).SizeMax
        if($max -gt ($p.Size+1MB)){Resize-Partition -DriveLetter $letter -Size $max -Confirm:$false}
        exit 0
    }
    $err=11
    . Read-Layout
    $before=$d.Size
    $start=$p.Offset
    # Recheck even if a previous service removed Pending and then exited
    # before the host received its verification result.
    if($target -eq 2 -and !$hold){
        if($before -ne ($original*1GB)){exit 16}
        if($p.Size+$start -gt $before -or $p.Size+$start -lt ($before-2MB)){exit 15}
        Confirm-Filesystem
        exit (2600000+$original)
    }
    if($hold){
        $old,$goal=$hold.Split(':')
        $old=[int]$old
        $goal=[int]$goal
        if($goal -lt 64 -or $old -le $goal -or $old -gt 65536){exit 17}
        if($before -eq ($goal*1GB)){
            if($target -eq 2 -and $original -ne $goal){exit 16}
            if($p.Size+$start -gt $before -or $p.Size+$start -lt ($before-2MB)){exit 15}
            Confirm-Filesystem
            $err=17
            Remove-ItemProperty -LiteralPath $reg -Name Pending
            if($target -le 2){exit (2600000+$goal)}
            $hold=$null
        } else {
            # Growth can outlive the host record. Report the journal on boot,
            # but only an explicit Restore matching the live disk may expand it.
            if($before -lt ($old*1GB) -or $target -eq 2){exit 16}
            if(!$target){exit (2500000+$goal)}
            if($before -gt ($old*1GB) -and $target -ne 1){exit 16}
        }
    }
    if($before -ne ($original*1GB)){exit 16}
    $err=13
    $since=Get-Date
    $range=Get-PartitionSupportedSize -DriveLetter $letter
    if(!$range.SizeMin -or !$range.SizeMax){exit 13}
    if($target -eq 1){
        if(!$hold){exit 2700000}
        $size=$range.SizeMax
        if($size -lt $p.Size -or $size+$start -gt $before -or $size+$start -lt ($before-2MB)){exit 15}
    } else {
        if($target -lt 64 -or $target -ge $original){exit 16}
        $size=[math]::Floor((($target*1GB)-$start-1MB)/1MB)*1MB
        if($size -lt $range.SizeMin){
            if($hold){exit (2500000+$goal)}
            Limit
        }
        if($size -gt $range.SizeMax -or $size -gt $p.Size){exit 11}
        $err=17
        $value=[string]$original+':'+$target
        if(!(Test-Path -LiteralPath $reg)){New-Item -Path $reg -Force | Out-Null}
        New-ItemProperty -LiteralPath $reg -Name Pending -Value $value -PropertyType String -Force | Out-Null
        if((Get-Item -LiteralPath $reg).GetValue('Pending') -ne $value){exit 17}
    }
    $err=14
    if($p.Size -ne $size){Resize-Partition -DriveLetter $letter -Size $size -Confirm:$false}
    $err=15
    . Read-Layout
    if($d.Size -ne $before -or $p.Offset -ne $start -or $p.Size -ne $size){exit 15}
    Confirm-Filesystem
    if($target -eq 1){
        $err=17
        Remove-ItemProperty -LiteralPath $reg -Name Pending
        exit 2700000
    }
    exit (2400000+$target)
} catch {exit $err}
