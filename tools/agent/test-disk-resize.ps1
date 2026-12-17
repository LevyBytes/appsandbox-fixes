# Run without elevation. Storage calls and the guest registry are simulated.
$ErrorActionPreference='Stop'
$program=Join-Path $PSScriptRoot 'disk-resize.ps1'
# Match start_disk_task's RCDATA and quoted command-line constraints.
$bytes=[IO.File]::ReadAllBytes($program)
if(!$bytes.Length -or $bytes.Length -gt 10000 -or $bytes -contains 0 -or $bytes -contains 34){
    throw 'Guest resource is empty, too long or contains a NUL or double quote'
}
[void][Text.UTF8Encoding]::new($false,$true).GetString($bytes)
$tokens=$null
$errors=$null
[void][Management.Automation.Language.Parser]::ParseFile($program,[ref]$tokens,[ref]$errors)
if($errors){throw ($errors|Out-String)}
function Get-Partition {
    param($DriveLetter,$DiskNumber)
    [pscustomobject]@{IsBoot=$true; DiskNumber=2; Type='Basic'; Offset=329MB; Size=$mock.partSize}
    if($mock.trailing -and $null -ne $DiskNumber){[pscustomobject]@{Offset=400GB}}
}
function Get-Disk {param($Number) [pscustomobject]@{Number=2;Size=$mock.capacity; PartitionStyle='GPT'; HealthStatus='Healthy'; IsReadOnly=$false}}
function Get-Volume {param($DriveLetter) [pscustomobject]@{FileSystem='NTFS'; HealthStatus='Healthy';Size=$mock.partSize-4KB}}
function Get-CimInstance { [pscustomobject]@{DriveLetter=$env:SystemDrive; DirtyBitSet=$mock.dirty} }
function Get-PartitionSupportedSize {
    param($DriveLetter)
    $max=if($mock.maximum){$mock.maximum}else{$mock.capacity-329MB-16384}
    [pscustomobject]@{SizeMin=$mock.minimum; SizeMax=$max}
}
function Repair-Volume {
    param($DriveLetter,[switch]$Scan,$ErrorAction)
    if(!$Scan){throw 'Only scans are permitted'}
    if($mock.scanFailure){return 'ScanRequired'}
    'NoErrorsFound'
}
function Get-WinEvent { [pscustomobject]@{Message='Windows ('+$env:SystemDrive+') \$Mft::$BITMAP'} }
function Test-Path {param($LiteralPath) return $true}
function Get-Item {param($LiteralPath) return $mock.store}
function New-Item {throw 'Unexpected write'}
function New-ItemProperty {
    param($LiteralPath,$Name,$Value,$PropertyType,[switch]$Force)
    if($mock.failMarker){throw 'Could not persist hold'}
    $mock.store[$Name]=$Value
}
function Remove-ItemProperty {param($LiteralPath,$Name) $mock.store.Remove($Name)}
function Resize-Partition {
    param($DriveLetter,$Size,$Confirm)
    if($mock.partSize -gt $Size -and !$mock.store.ContainsKey('Pending')){throw 'Missing hold'}
    $mock.changes++
    if($mock.fail){throw 'Interrupted resize'}
    if(!$mock.noChange){$mock.partSize=$Size}
}
function Test-DiskResult([int]$original,[int]$target,[int]$expected) {
    & $program
    if($LASTEXITCODE -ne $expected){throw "For $original/$target expected $expected got $LASTEXITCODE"}
}
$mock=@{}
$mock.store=@{}
$mock.store|Add-Member ScriptMethod GetValue {param($k) $this[$k]}
$mock.capacity=448GB
$mock.partSize=480691338752
$mock.minimum=419530599936
$mock.changes=0
$mock.dirty=$false
Test-DiskResult 448 256 2100392
$mock.minimum=150GB
$mock.dirty=$true
Test-DiskResult 448 256 12
$mock.dirty=$false
$mock.trailing=$true
Test-DiskResult 448 256 11
$mock.trailing=$false
Test-DiskResult 449 256 16
$mock.failMarker=$true
Test-DiskResult 448 256 17
$mock.failMarker=$false
if($mock.changes -or $mock.store.Count){throw 'Failed checks must leave disk untouched'}
$mock.fail=$true
Test-DiskResult 448 256 14
$mock.fail=$false
Test-DiskResult 0 0 2500256
$mock.noChange=$true
Test-DiskResult 448 256 15
$mock.noChange=$false
$mock.scanFailure=$true
Test-DiskResult 448 256 29
$mock.scanFailure=$false
Test-DiskResult 448 256 2400256
$before=$mock.changes
Test-DiskResult 0 0 2500256
if($mock.changes -ne $before -or $mock.partSize -ne (256GB-330MB)){throw 'Boot expanded a pending partition'}
Test-DiskResult 448 1 2700000
if($mock.store.Count -or $mock.partSize -lt 447GB){throw 'Cancel failed'}
Test-DiskResult 448 256 2400256
$mock.capacity=256GB
$mock.dirty=$true
Test-DiskResult 0 0 12
if(!$mock.store.Count){throw 'Failed verification cleared the hold'}
$mock.dirty=$false
$mock.scanFailure=$true
Test-DiskResult 0 0 29
if(!$mock.store.Count){throw 'Unsuccessful scan released hold'}
$mock.scanFailure=$false
Test-DiskResult 0 0 2600256
if($mock.store.Count){throw 'Verified hold still exists'}
Test-DiskResult 256 2 2600256
$mock.scanFailure=$true
Test-DiskResult 256 2 29
$mock.scanFailure=$false
Test-DiskResult 128 2 16
$mock.store.Pending='448:256'
$mock.minimum=80GB
Test-DiskResult 256 128 2400128
if($mock.store.Pending -ne '256:128' -or $mock.partSize -ne (128GB-330MB)){throw 'Lost next preparation'}
$mock.capacity=128GB
Test-DiskResult 128 2 2600128
$mock.capacity=512GB
Test-DiskResult 0 0 0
if($mock.partSize -lt 511GB){throw 'Normal growth broken'}
# Lose the host record after preparing 256 -> 128, then grow the VHDX.
$mock.capacity=256GB
$mock.partSize=256GB-330MB
Test-DiskResult 256 128 2400128
Test-DiskResult 0 0 2500128
$before=$mock.changes
$mock.capacity=192GB
Test-DiskResult 192 1 16
$mock.capacity=512GB
Test-DiskResult 256 1 16
Test-DiskResult 512 2 16
Test-DiskResult 512 96 16
foreach($mockMax in 96GB,255GB,512GB){
    $mock.maximum=$mockMax
    Test-DiskResult 512 1 15
}
$mock.maximum=$null
if($mock.changes -ne $before -or $mock.store.Pending -ne '256:128'){throw 'Unsafe stale journal change'}
Test-DiskResult 512 1 2700000
if($mock.store.Count -or $mock.partSize -ne (512GB-329MB-16384)){throw 'Restore used the old capacity'}
# A restart before Restore must still surface the journal without expanding.
$mock.store.Pending='256:128'
$mock.partSize=128GB-330MB
Test-DiskResult 0 0 2500128
if($mock.partSize -ne (128GB-330MB)){throw 'Unrequested expansion'}
$mock.scanFailure=$true
Test-DiskResult 512 1 29
if($mock.store.Pending -ne '256:128'){throw 'Lost pending restore after failed scan'}
$mock.scanFailure=$false
Test-DiskResult 512 1 2700000
if($mock.store.Count -or $mock.partSize -ne (512GB-329MB-16384)){throw 'Restore retry failed'}
'PASS restore after growth, stale size rejection, rediscovery and failed scan retry'
'PASS simulated minimum, blockers, interrupted resize, restart hold, cancellation, verification and growth'
