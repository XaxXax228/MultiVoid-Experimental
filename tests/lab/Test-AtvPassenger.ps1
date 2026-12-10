# Dot-sourced by the private Lab's Test-Event.ps1 with disposable Host and Client profiles.
$atvEvidence = [ordered]@{}
$atvSerial = 0
$atvVisualErrors = [Collections.Generic.List[string]]::new()

function Read-AtvSample([string]$side, [string]$stage, [int]$seconds = 14) {
    $script:atvSerial++
    $log = Join-Path (PeerDir $side) 'UE4SS.log'
    $prefix = "[MV-LAB-ATV-PASSENGER] $side "
    $offset = if (Test-Path -LiteralPath $log) {
        @(Select-String -LiteralPath $log -SimpleMatch $prefix).Count
    } else { 0 }
    [IO.File]::WriteAllText($fixtureCommand, "$side/$stage/$script:atvSerial")
    $until = [datetime]::UtcNow.AddSeconds($seconds)
    do {
        if (!(LivePeer $side)) { throw "$side exited during $stage" }
        $rows = @(Select-String -LiteralPath $log -SimpleMatch $prefix | Select-Object -Skip $offset)
        foreach ($sample in $rows) {
            $line = $sample.Line
            if ($line.Contains("$prefix"+'error ')) { throw $line }
            if (!$line.Contains("$prefix$stage ")) { continue }
            if ($line -match "driving=(\d+) seated=(\d+) gap=([\d.]+) moved=([-\d.]+) forward=([-\d.]+) collision=(\d+) puppet=([\d.]+) pitch=([-\d.]+) montage=(\d+) movement=(\d+) pelvis_forward=([-\d.]+) pelvis_height=([-\d.]+) left_grip=([-\d.]+) right_grip=([-\d.]+)") {
                return [pscustomobject]@{
                    Driver = [int]$Matches[1]; Seated = [int]$Matches[2]; Gap = [double]$Matches[3]
                    Moved = [double]$Matches[4]; Forward = [double]$Matches[5]; Collision = [int]$Matches[6]
                    Puppet = [double]$Matches[7]; Pitch = [double]$Matches[8]; Montage = [int]$Matches[9]; Movement = [int]$Matches[10]
                    PelvisForward = [double]$Matches[11]; PelvisHeight = [double]$Matches[12]
                    LeftGrip = [double]$Matches[13]; RightGrip = [double]$Matches[14]
                }
            }
        }
        Start-Sleep -Milliseconds 160
    } while ([datetime]::UtcNow -lt $until)
    throw "$side did not produce an ATV sample during $stage"
}

function Confirm-AtvSample([string]$side, [string]$label, [scriptblock]$condition, [int]$attempts = 9) {
    for ($i = 0; $i -lt $attempts; $i++) {
        $sample = Read-AtvSample $side sample
        if (& $condition $sample) {
            $atvEvidence[$label] = $sample
            return
        }
        Start-Sleep -Milliseconds 400
    }
    $atvEvidence[$label] = $sample
    throw "$label failed on $side. Last sample $($sample | ConvertTo-Json -Compress)"
}

function Start-AtvDriver([string]$driver) {
    $null = Read-AtvSample $driver approach
    Start-Sleep -Milliseconds 700
    $null = Read-AtvSample $driver driver
    Confirm-AtvSample $driver "$driver drove from the vanilla seat" { param($s) $s.Driver -eq 1 }
    $null = Read-AtvSample $driver park
}

function Invoke-PairedRide([string]$driver, [string]$passenger, [switch]$DriverExit) {
    Start-AtvDriver $driver
    $null = Read-AtvSample $passenger far
    $null = Read-AtvSample $passenger use
    Confirm-AtvSample $passenger "$passenger could not board $driver from far away" {
        param($s) $s.Seated -eq 0 -and $s.Gap -gt 350
    }
    $null = Read-AtvSample $passenger approach
    Start-Sleep -Milliseconds 850
    $null = Read-AtvSample $passenger use
    Confirm-AtvSample $passenger "$passenger boarded behind $driver" {
        param($s) $s.Seated -eq 1 -and $s.Driver -eq 0 -and $s.Collision -eq 0 -and
            $s.Forward -ge -102 -and $s.Forward -le -66
    }
    Confirm-AtvSample $driver "$driver saw the passenger at the rear seat" {
        param($s) $s.Driver -eq 1 -and $s.Puppet -lt 45
    }
    try {
        $null = Read-AtvSample $passenger look
        Confirm-AtvSample $passenger "$passenger could look around while seated" {
            param($s) $s.Seated -eq 1 -and [math]::Abs($s.Pitch - 24) -le 8
        }
    } catch { $atvVisualErrors.Add($_.Exception.Message) }
    if ($env:VOTVCOOP_VERIFY_ATV_POSE -eq '1') {
        try {
            Confirm-AtvSample $driver "$driver saw the passenger on the rear seat" {
                param($s) $s.Montage -eq 1 -and [math]::Abs($s.PelvisForward + 84) -lt 20 -and
                    $s.PelvisHeight -ge 65 -and $s.PelvisHeight -le 135
            }
            $null = Wait-Line $driver 'stock Omega seat pose.*\(passenger\)' 10
        } catch { $atvVisualErrors.Add($_.Exception.Message) }
        try {
            Confirm-AtvSample $passenger "$passenger saw the driver on the front seat" {
                param($s) $s.Montage -eq 1 -and [math]::Abs($s.PelvisForward + 25) -lt 20 -and
                    $s.PelvisHeight -ge 65 -and $s.PelvisHeight -le 135
            }
            $null = Wait-Line $passenger 'stock Omega seat pose.*\(driver\)' 10
        } catch { $atvVisualErrors.Add($_.Exception.Message) }
    }
    if ($env:VOTVCOOP_VERIFY_ATV_GRIP -eq '1') {
        Confirm-AtvSample $passenger "$passenger saw the driver's wrists at the parked bar" {
            param($s) $s.LeftGrip -ge 0 -and $s.LeftGrip -le 10 -and
                $s.RightGrip -ge 0 -and $s.RightGrip -le 10
        }
    }
    if ($env:VOTVCOOP_ATV_CAPTURE_TEST -eq '1') {
        try { Save-PairFrames "$driver-driving" } catch { Write-Warning $_.Exception.Message }
    }
    $null = Read-AtvSample $passenger mark
    # The second driver travels back along the first driver's path through the garage.
    $direction = if ($DriverExit) { 'reverse' } else { 'drive' }
    $null = Read-AtvSample $driver $direction
    try {
        Confirm-AtvSample $passenger "$passenger travelled with $driver" {
            param($s) $s.Seated -eq 1 -and $s.Moved -ge 90 -and $s.Forward -ge -102 -and $s.Forward -le -66
        }
        if ($env:VOTVCOOP_VERIFY_ATV_GRIP -eq '1') {
            Confirm-AtvSample $passenger "$passenger saw the driver's wrists at the moving bar" {
                param($s) $s.LeftGrip -ge 0 -and $s.LeftGrip -le 10 -and
                    $s.RightGrip -ge 0 -and $s.RightGrip -le 10
            }
        }
    } finally { $null = Read-AtvSample $driver park }
    if ($DriverExit) { $null = Read-AtvSample $driver driver_exit }
    else { $null = Read-AtvSample $passenger leave }
    Confirm-AtvSample $passenger "$passenger returned to walking" {
        param($s) $s.Seated -eq 0 -and $s.Driver -eq 0 -and $s.Collision -eq 1 -and $s.Movement -eq 1
    }
    if (!$DriverExit) {
        Confirm-AtvSample $driver "$driver kept control after passenger exited" { param($s) $s.Driver -eq 1 }
        $null = Read-AtvSample $passenger approach
        Start-Sleep -Milliseconds 700
        $null = Read-AtvSample $passenger use
        Confirm-AtvSample $passenger "$passenger reboarded the same ATV" { param($s) $s.Seated -eq 1 }
        $null = Read-AtvSample $driver driver_exit
        Confirm-AtvSample $passenger "$passenger dismounted when $driver got off" {
            param($s) $s.Seated -eq 0 -and $s.Collision -eq 1 -and $s.Movement -eq 1
        }
    }
    Confirm-AtvSample $driver "$driver freed the driver seat" { param($s) $s.Driver -eq 0 }
    if ($env:VOTVCOOP_VERIFY_ATV_POSE -eq '1') {
        Confirm-AtvSample $driver "$driver's passenger returned to the ordinary pose" { param($s) $s.Montage -eq 0 }
        Confirm-AtvSample $passenger "$passenger's driver returned to the ordinary pose" { param($s) $s.Montage -eq 0 }
    }
}

try {
    $null = Wait-Line Host 'rig: READY peer-world-ready slot=1' 230
    $null = Wait-Line Client 'rig: READY joined' 45
    Invoke-PairedRide Host Client
    Invoke-PairedRide Client Host -DriverExit
    if ($atvVisualErrors.Count) {
        $atvEvidence["Visual failures"] = $atvVisualErrors.ToArray()
        throw ($atvVisualErrors -join [Environment]::NewLine)
    }
    $verdict = 'PASS'
} finally {
    $atvEvidence | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $run 'atv-passenger.json')
}
