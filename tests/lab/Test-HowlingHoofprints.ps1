# Dot-sourced by Test-Event for the two disposable Lab peers.
$hoofObserverLog = $env:VOTVCOOP_LAB_HOOFPRINTS_OBSERVER_LOG
$hoofRoles = @('Host', 'Client')
if ($hoofObserverLog) { $hoofRoles += 'Observer' }
$hoofEvidence = [ordered]@{}
$hoofPrefix = '[MV-LAB-HOOFPRINTS]'

function Set-HoofStage([string]$stage) {
    [IO.File]::WriteAllText($fixtureCommand, $stage)
}

function Get-HoofSample([string]$side, [string]$stage) {
    if ($side -eq 'Observer') { $path = $hoofObserverLog }
    else {
        if (!(LivePeer $side)) { throw "$side exited during hoofprints $stage" }
        $path = Join-Path (PeerDir $side) 'UE4SS.log'
    }
    if (!(Test-Path -LiteralPath $path -PathType Leaf)) { return }
    $pattern = [regex]::Escape("$hoofPrefix $side $stage ") +
        'shots=(?<shots>\d+) active=(?<active>\d+) collision=(?<collision>\S+) distance=(?<distance>\d+) puppets=(?<puppets>\d+) plays=(?<plays>\d+) playing=(?<playing>\d+) wave=(?<wave>\S+) attenuation=(?<attenuation>\S+) gain=(?<gain>\S+) origin=(?<origin>\S+) listener=(?<listener>\d+)$'
    $line = Select-String -LiteralPath $path -Pattern $pattern | Select-Object -Last 1
    if (!$line) { return }
    $g = $line.Matches[0].Groups
    [pscustomobject]@{
        Shots = [int]$g['shots'].Value
        Active = [int]$g['active'].Value
        Collision = $g['collision'].Value
        Distance = [int]$g['distance'].Value
        Puppets = [int]$g['puppets'].Value
        Plays = [int]$g['plays'].Value
        Playing = [int]$g['playing'].Value
        Wave = $g['wave'].Value
        Attenuation = $g['attenuation'].Value
        Gain = $g['gain'].Value
        Origin = $g['origin'].Value
        Listener = [int]$g['listener'].Value
    }
}

function Measure-HoofStage([string]$stage, [int]$seconds, [scriptblock]$ready, [string[]]$sides = $hoofRoles) {
    Set-HoofStage $stage
    $until = (Get-Date).AddSeconds($seconds)
    do {
        $samples = [ordered]@{}
        foreach ($side in $sides) {
            $value = Get-HoofSample $side $stage
            if ($value) { $samples[$side] = $value }
        }
        if ($samples.Count -eq $sides.Count -and (& $ready $samples)) { break }
        Start-Sleep -Milliseconds 250
    } while ((Get-Date) -lt $until)
    return $samples
}

function Valid-HoofEmitter($sample) {
    $sample.Wave -eq 'halloweenAmb_8' -and $sample.Attenuation -eq 'att_far_noAO' -and
        $sample.Gain -eq '2.00' -and $sample.Origin -eq '33367,3672,13561'
}

function Measure-HoofCues([string]$side, [string]$message) {
    $path = if ($side -eq 'Observer') { Join-Path (Split-Path -Parent $hoofObserverLog) 'multivoid.log' }
        else { Join-Path (PeerDir $side) 'multivoid.log' }
    if (!(Test-Path -LiteralPath $path -PathType Leaf)) { return 0 }
    @(Select-String -LiteralPath $path -SimpleMatch $message).Count
}

try {
    $null = Wait-Line Host 'rig: READY peer-world-ready slot=1' 210
    if ($hoofObserverLog) {
        Write-Host "HowlingHoofprints observer command: $fixtureCommand"
        $null = Wait-Line Host 'rig: READY peer-world-ready slot=2' 150
    }
    $requiredPuppets = $hoofRoles.Count - 1
    $hoofEvidence.Outside = Measure-HoofStage outside 16 {
        param($x)
        $x.Host.Distance -ge 1900 -and $x.Client.Distance -ge 1900 -and $x.Host.Puppets -ge $requiredPuppets
    }
    if ($hoofEvidence.Outside.Count -ne $hoofRoles.Count -or $hoofEvidence.Outside.Host.Puppets -lt $requiredPuppets -or
            $hoofEvidence.Outside.Host.Distance -lt 1900 -or $hoofEvidence.Outside.Client.Distance -lt 1900) {
        throw 'INVALID hoofprints fixture could not park players and isolate host puppet collisions.'
    }
    foreach ($side in $hoofRoles) {
        $sample = $hoofEvidence.Outside[$side]
        if ($sample.Shots -ne 1 -or $sample.Active -ne 1 -or $sample.Plays -ne 0 -or !(Valid-HoofEmitter $sample)) {
            throw "INVALID hoofprints fixture expected an armed, unused native volume and its exact emitter on $side."
        }
    }

    $hoofEvidence.Entry = Measure-HoofStage enter 10 {
        param($x)
        $x.Host.Shots -eq 0 -and $x.Host.Plays -eq 1 -and $x.Client.Distance -le 3 -and $x.Client.Plays -eq 1
    }
    $entry = $hoofEvidence.Entry
    if ($entry.Count -ne $hoofRoles.Count -or $entry.Host.Distance -lt 1900 -or
            $entry.Host.Puppets -lt $requiredPuppets -or $entry.Client.Distance -gt 3) {
        throw 'INVALID hoofprints fixture did not measure guest-only entry.'
    }
    if ($entry.Host.Shots -ne 0 -or $entry.Host.Plays -ne 1 -or $entry.Client.Plays -ne 1) {
        throw ('FAIL guest-only native one-shot mismatch. Host shots/plays {0}/{1}; guest shots/plays {2}/{3}.' -f
            $entry.Host.Shots,$entry.Host.Plays,$entry.Client.Shots,$entry.Client.Plays)
    }
    $hoofEvidence.Leave = Measure-HoofStage leave 8 {
        param($x) $x.Client.Distance -ge 1900
    }
    if ($hoofEvidence.Leave.Client.Distance -lt 1900) { throw 'INVALID guest did not leave the shack trigger.' }
    $hoofEvidence.Repeat = Measure-HoofStage repeat 6 { param($x) $false }
    $repeat = $hoofEvidence.Repeat
    if ($repeat.Count -ne $hoofRoles.Count -or $repeat.Client.Distance -gt 3) {
        throw 'INVALID guest did not re-enter the shack trigger.'
    }
    $hoofEvidence.HostCues = Measure-HoofCues Host 'world_sound: Howling Hoofprints sound sent'
    $hoofEvidence.ClientCues = Measure-HoofCues Client 'world_sound: Howling Hoofprints sound dispatched'
    if ($hoofObserverLog) {
        $hoofEvidence.ObserverCues = Measure-HoofCues Observer 'world_sound: Howling Hoofprints sound dispatched'
        if ($hoofEvidence.ObserverCues -ne 1 -or $repeat.Observer.Plays -gt 1) {
            throw 'FAIL the ready observer did not dispatch the earshot-dependent emitter exactly once.'
        }
    }
    if ($repeat.Host.Shots -ne 0 -or $repeat.Host.Plays -ne 1 -or $repeat.Client.Plays -ne 1 -or
            $hoofEvidence.HostCues -ne 1 -or $hoofEvidence.ClientCues -ne 1) {
        throw 'FAIL repeat entry fired or relayed an extra howl.'
    }
    Set-HoofStage restore
    $restoreUntil = (Get-Date).AddSeconds(8)
    foreach ($side in 'Host','Client') {
        $path = Join-Path (PeerDir $side) 'UE4SS.log'
        while (!(Select-String -Quiet -LiteralPath $path -SimpleMatch "$hoofPrefix $side restored")) {
            if ((Get-Date) -ge $restoreUntil) { throw "INVALID $side did not restore its scratch pose." }
            Start-Sleep -Milliseconds 200
        }
    }
    if ($ColdRejoin) {
        Copy-Item -LiteralPath (Join-Path (PeerDir Client) 'multivoid.log') -Destination (Join-Path $run 'Client-hoofprints-before-rejoin.log')
        Stop-TestPeer Client
        Set-HoofStage rejoin
        Start-TestPeer Client
        $hoofEvidence.Rejoin = Measure-HoofStage rejoin 110 {
            param($x) $x.Client.Shots -eq 0
        } @('Client')
        if (!$hoofEvidence.Rejoin.Client -or $hoofEvidence.Rejoin.Client.Shots -ne 0 -or
                $hoofEvidence.Rejoin.Client.Plays -ne 0 -or (Measure-HoofCues Client 'world_sound: Howling Hoofprints sound dispatched') -ne 0) {
            throw 'FAIL the cold guest did not retain the consumed native counter without replaying the howl.'
        }
    }
    $verdict = 'VERDICT HowlingHoofprints PASS -- guest-only native volume consumed once, one positional sound dispatch per ready peer, no second activation on re-entry'
    if ($ColdRejoin) { $verdict += ', cold guest loaded zero remaining shots without audio replay' }
} finally {
    Set-HoofStage restore
    $hoofEvidence | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $run 'howling-hoofprints.json') -Encoding utf8
}
if ($hoofObserverLog -and $env:VOTVCOOP_LAB_EVIL_GUEST_PRESS -eq '1') {
    $observerExe = Join-Path (Split-Path -Parent $hoofObserverLog) 'VotV-Win64-Shipping.exe'
    $until = (Get-Date).AddSeconds(30)
    while (Get-Process -Name VotV-Win64-Shipping -ErrorAction SilentlyContinue | Where-Object Path -eq $observerExe) {
        if ((Get-Date) -ge $until) { throw 'Observer remained connected before the paired refiner fixture.' }
        Start-Sleep -Milliseconds 250
    }
}
