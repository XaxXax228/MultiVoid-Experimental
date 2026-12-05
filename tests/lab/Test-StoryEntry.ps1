# Dot-sourced by the MultiVoid paired game Lab, using two scratch profiles.
function Wait-StorySample($side, $stage, $row, $pattern) {
    $log = Join-Path (PeerDir $side) 'UE4SS.log'
    $deadline = (Get-Date).AddSeconds(18)
    do {
        if (!(LivePeer $side)) { throw "$side exited during $row $stage" }
        $line = Select-String -LiteralPath $log -Pattern "\[MV-LAB-STORY-ENTRY\] $side $stage $row $pattern" | Select-Object -Last 1
        if ($line) { return $line.Line }
        Start-Sleep -Milliseconds 300
    } while ((Get-Date) -lt $deadline)
    return $null
}

$null = Wait-Line Host 'rig: READY peer-world-ready slot=1' 210
$simultaneous = $env:VOTVCOOP_LAB_STORY_SIMULTANEOUS -eq '1'
$storyResults = foreach ($row in 'arirShip','obelisk') {
    [IO.File]::WriteAllText($fixtureCommand, "outside/$row")
    foreach ($side in 'Host','Client') {
        if (!(Wait-StorySample $side outside $row 'shots=1 armed=\d distance=[1-9]\d{3,}')) { throw "Invalid outside setup for $side $row" }
    }
    [IO.File]::WriteAllText($fixtureCommand, "arm/$row")
    if (!(Wait-StorySample Host arm $row 'shots=1 armed=1')) { throw "Host did not arm $row" }
    $enter = "enter/$row"
    if ($simultaneous) { $enter += '/' + ([DateTimeOffset]::UtcNow.ToUnixTimeSeconds()+2) }
    [IO.File]::WriteAllText($fixtureCommand, $enter)
    if (!(Wait-StorySample Client enter $row 'shots=1 armed=\d distance=[0-9]$')) { throw "Guest did not reach $row or consumed it locally" }
    $distance = if ($simultaneous) { '[0-9]$' } else { '[1-9]\d{3,}' }
    $hostShot = Wait-StorySample Host enter $row "shots=0 armed=\d distance=$distance"
    $fallback = Select-String -LiteralPath (Join-Path (PeerDir Host) 'multivoid.log') -Pattern "placed-prank: remote entry dispatched to the host's event_$row" -Quiet
    if ($hostShot) { Start-Sleep -Seconds 10 } # Keep recording the native scene after entry.
    if ($row -eq 'arirShip' -and $env:VOTVCOOP_LAB_SHIP_PHASE -eq '1') {
        $phaseResults = foreach ($stage in 'enter','leave') {
            if ($stage -eq 'leave') { [IO.File]::WriteAllText($fixtureCommand, 'leave/arirShip') }
            $deadline = (Get-Date).AddSeconds(18)
            do {
                $states = @(foreach ($side in 'Host','Client') {
                    $log = Join-Path (PeerDir $side) 'UE4SS.log'
                    $line = Select-String -LiteralPath $log -Pattern "$side $stage arirShip scene visible=\w+ light=(?<light>[.\d]+) phase=(?<phase>[.\d]+) material=(?<material>[-.\d]+)" | Select-Object -Last 1
                    if ($line) {
                        $m=$line.Matches[0].Groups
                        [pscustomobject]@{Light=[double]$m['light'].Value;Phase=[double]$m['phase'].Value;Material=[double]$m['material'].Value}
                    }
                })
                $on = $stage -eq 'enter'
                $ok = $states.Count -eq 2 -and $states[0].Material -ge 0 -and $states[1].Material -ge 0 -and
                    (($on -and $states[0].Phase -gt 0.9 -and $states[0].Light -gt 90000) -or
                    (!$on -and $states[0].Phase -lt 0.01 -and $states[0].Light -lt 1)) -and
                    [math]::Abs($states[0].Light - $states[1].Light) -lt 1 -and
                    [math]::Abs($states[0].Phase - $states[1].Phase) -lt 0.01 -and
                    [math]::Abs($states[0].Material - $states[1].Material) -lt 0.01
                if ($ok) {break}
                Start-Sleep -Milliseconds 400
            } while ((Get-Date) -lt $deadline)
            [pscustomobject]@{Stage=$stage; Matched=$ok; Readings=$states}
        }
        $phaseResults | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $run 'ariral-visit-appearance.json')
    }
    $delta = $null
    if ($simultaneous) {
        $stamps = foreach ($side in 'Host','Client') {
            $log = Join-Path (PeerDir $side) 'UE4SS.log'
            $match = Select-String -LiteralPath $log -Pattern "^\[(?<ts>[\d: .-]+)\].*\[MV-LAB-STORY-ENTRY\] $side enter $row shots=\d armed=\d distance=[0-9]$" | Select-Object -First 1
            if (!$match) { throw "Missing $side entry timestamp for $row" }
            [datetime]::Parse($match.Matches[0].Groups['ts'].Value, [cultureinfo]::InvariantCulture)
        }
        $delta = [math]::Abs(($stamps[0] - $stamps[1]).TotalMilliseconds)
    }
    [pscustomobject]@{ Event=$row; GuestAtCenter=$true; GuestShots=1; HostConsumed=[bool]$hostShot; HostFallback=$fallback; EntryDeltaMs=$delta }
}
$storyResults | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $run 'story-entry.json')
[IO.File]::WriteAllText($fixtureCommand, "restore/obelisk")
foreach ($side in 'Host','Client') {
    $log = Join-Path (PeerDir $side) 'UE4SS.log'
    $deadline = (Get-Date).AddSeconds(10)
    while (!(Select-String -Quiet -LiteralPath $log -Pattern "\[MV-LAB-STORY-ENTRY\] $side restored")) {
        if ((Get-Date) -ge $deadline) { throw "$side did not restore after StoryEntry" }
        Start-Sleep -Milliseconds 250
    }
}
$verdict = ($storyResults | Format-Table | Out-String)
if (@($storyResults | Where-Object { !$_.HostConsumed -or (!$simultaneous -and !$_.HostFallback) -or ($simultaneous -and $_.EntryDeltaMs -gt 500) }).Count) { throw "Story entry failed. $verdict" }
if (@($phaseResults | Where-Object { $_ -and !$_.Matched }).Count) { throw "Ariral Visit phase mismatch. See ariral-visit-appearance.json." }
