# Dot-sourced by Test-Event for the two disposable Lab peers.
$mapToken = [Guid]::NewGuid().ToString('N')
$mapEvents = [ordered]@{
    'white-door' = 'Placed door open interpolation and light'
    'telephone-booth' = 'Placed booth relocation through its native timer'
    'mannequins' = 'Existing keyed mannequins moved as a group to the native placement'
    'duck' = 'Placed duck relocation through the native below-world recovery branch'
    'church' = 'Placed church relocation through its native tick'
}

if ($env:VOTVCOOP_LAB_DOOR_ONLY -eq '1') { $mapEvents = [ordered]@{'white-door' = $mapEvents['white-door']} }
function Set-WikiMapStage([string]$stage) {
    [IO.File]::WriteAllText($fixtureCommand, "$mapToken $stage")
}

function Convert-WikiMapRoster([string]$text) {
    $result = @{}
    foreach ($entry in $text -split ';') {
        if ($entry -notmatch '^(?<key>[a-zA-Z0-9_-]+):(?<x>-?\d+(?:\.\d+)?),(?<y>-?\d+(?:\.\d+)?),(?<z>-?\d+(?:\.\d+)?)$') { continue }
        $culture = [Globalization.CultureInfo]::InvariantCulture
        $result[$Matches.key] = @{
            x = [double]::Parse($Matches.x, $culture)
            y = [double]::Parse($Matches.y, $culture)
            z = [double]::Parse($Matches.z, $culture)
        }
    }
    return $result
}

function Get-WikiMapSamples([string]$side, [string]$stage) {
    if (!(LivePeer $side)) { throw "$side stopped during $stage" }
    $results = @{}
    $log = Join-Path (PeerDir $side) 'UE4SS.log'
    if (!(Test-Path -LiteralPath $log)) { return $results }
    $pattern = "\[MV-LAB-WIKI-MAP-SAMPLES\] $side $mapToken $stage (?<event>[a-z-]+) (?<fields>.*)"
    foreach ($line in Select-String -LiteralPath $log -Pattern $pattern) {
        $groups = $line.Matches[0].Groups
        $fields = @{}
        foreach ($match in [regex]::Matches($groups['fields'].Value, '([a-zA-Z]+)=(\S*)')) {
            $label = $match.Groups[1].Value
            $value = $match.Groups[2].Value
            if ($label -eq 'poses') {
                $fields[$label] = Convert-WikiMapRoster $value
            } elseif ($value -match '^-?\d+(?:\.\d+)?$') {
                $fields[$label] = [double]::Parse($value, [Globalization.CultureInfo]::InvariantCulture)
            }
        }
        if ($fields.ContainsKey('seq')) { $results[$groups['event'].Value] = $fields }
    }
    return $results
}

function Get-WikiMapDistance2($a, $b, [switch]$Horizontal) {
    $dx = $a.x - $b.x
    $dy = $a.y - $b.y
    $dz = if ($Horizontal) { 0 } else { $a.z - $b.z }
    return $dx * $dx + $dy * $dy + $dz * $dz
}

function Measure-WikiMapEvent([string]$event, $hostBefore, $guestBefore, $hostNow, $guestNow) {
    $sample = @{ Native = $false; Matches = $false; GuestMeasured = $false; Note = '' }
    if (!$hostBefore -or !$hostNow -or $hostBefore.found -ne 1) { return $sample }
    $sample.GuestMeasured = [bool]($guestBefore -and $guestBefore.found -eq 1 -and $guestNow)
    if ($event -eq 'white-door') {
        $sample.Native = $hostNow.tries -gt 0 -and $hostBefore.alpha -le 0.2 -and $hostNow.peakAlpha -ge 0.55 -and $hostNow.peakLight -eq 1
        $sample.Matches = $sample.GuestMeasured -and $guestBefore.alpha -le 0.2 -and $guestNow.peakAlpha -ge 0.55 -and $guestNow.peakLight -eq 1
        $sample.Note = "peakAlpha=$($hostNow.peakAlpha)/$($guestNow.peakAlpha) light=$($hostNow.peakLight)/$($guestNow.peakLight)"
    } elseif ($event -eq 'mannequins') {
        if (!$hostBefore.poses -or !$hostNow.poses) { return $sample }
        $moved = @()
        $matched = @()
        foreach ($id in $hostBefore.poses.Keys) {
            $start = $hostBefore.poses[$id]
            $arrived = $hostNow.poses[$id]
            if (!$arrived -or (Get-WikiMapDistance2 $start $arrived) -lt 500*500 -or
                (Get-WikiMapDistance2 $hostBefore $arrived -Horizontal) -gt 275*275 -or
                [Math]::Abs($hostBefore.z - $arrived.z) -gt 1000) { continue }
            $moved += $id
            if ($guestNow -and $guestNow.poses -and $guestNow.poses[$id] -and
                (Get-WikiMapDistance2 $arrived $guestNow.poses[$id]) -le 65*65) {
                $matched += $id
            }
        }
        $sample.Native = $moved.Count -ge 2 -and ($hostNow.found -eq 0 -or $moved.Count -eq $hostBefore.poses.Count)
        $sample.Matches = $sample.GuestMeasured -and $moved.Count -ge 2 -and $matched.Count -eq $moved.Count
        $sample.Note = "hostMoved=$($moved.Count)/$($hostBefore.poses.Count) guestMatches=$($matched.Count) hostController=$($hostNow.found) keys=$($moved -join ',')"
    } else {
        $hostDistance2 = Get-WikiMapDistance2 $hostBefore $hostNow -Horizontal
        $sample.Native = $hostNow.found -eq 1 -and $hostDistance2 -ge 500*500
        if ($event -eq 'duck') {
            $sample.Native = $sample.Native -and $hostNow.recovered -eq 1 -and $hostNow.z -gt -200000
        } elseif ($event -eq 'telephone-booth') {
            $sample.Native = $sample.Native -and $hostNow.tries -gt 0
        }
        $sample.Matches = $sample.GuestMeasured -and $guestNow.found -eq 1 -and (Get-WikiMapDistance2 $hostNow $guestNow) -le 65*65
        $sample.Note = "host=($($hostNow.x),$($hostNow.y),$($hostNow.z)) guest=($($guestNow.x),$($guestNow.y),$($guestNow.z)) nativeCalls=$($hostNow.tries) recovered=$($hostNow.recovered)"
    }
    return $sample
}

$mapEvidence = @{}
foreach ($event in $mapEvents.Keys) {
    $mapEvidence[$event] = @{ FirstHost = $null; GuestSamples = 0; LastGuest = ''; MatchedSamples = 0; BestMatches = 0; LastHost = $null; LastGuestSample = $null; Note = '' }
}
$mapFailure = ''
$guardLog = @()
try {
    $null = Wait-Line Host 'rig: READY peer-world-ready slot=1' 210
    Set-WikiMapStage 'before'
    $mapDeadline = (Get-Date).AddSeconds(10)
    do {
        $mapHostBefore = Get-WikiMapSamples 'Host' 'before'
        $mapGuestBefore = Get-WikiMapSamples 'Client' 'before'
        if ($mapHostBefore.Count -eq $mapEvents.Count -and $mapGuestBefore.Count -eq $mapEvents.Count) { break }
        Start-Sleep -Milliseconds 400
    } while ((Get-Date) -lt $mapDeadline)
    foreach ($mapStage in 'activate','snapshot') {
        Set-WikiMapStage $mapStage
        $seconds = if ($mapStage -eq 'activate') { 36 } else { 6 }
        $mapDeadline = (Get-Date).AddSeconds($seconds)
        do {
            $mapHostNow = Get-WikiMapSamples 'Host' $mapStage
            $mapGuestNow = Get-WikiMapSamples 'Client' $mapStage
            foreach ($event in $mapEvents.Keys) {
                $hostReading = $mapHostNow[$event]
                $guestReading = $mapGuestNow[$event]
                if (!$hostReading) { continue }
                $result = Measure-WikiMapEvent $event $mapHostBefore[$event] $mapGuestBefore[$event] $hostReading $guestReading
                $evidence = $mapEvidence[$event]
                if ($result.Native -and !$evidence.FirstHost) { $evidence.FirstHost = Get-Date }
                if (!$evidence.FirstHost) { continue }
                $evidence.LastHost = $hostReading
                if ($guestReading) { $evidence.LastGuestSample = $guestReading }
                $evidence.Note = $result.Note
                $seen = "$mapStage/$($guestReading.seq)"
                if ($result.GuestMeasured -and $seen -ne $evidence.LastGuest) {
                    $evidence.LastGuest = $seen
                    $evidence.GuestSamples++
                    $evidence.MatchedSamples = if ($result.Native -and $result.Matches) { $evidence.MatchedSamples + 1 } else { 0 }
                    $evidence.BestMatches = [Math]::Max($evidence.BestMatches, $evidence.MatchedSamples)
                }
            }
            if ($env:VOTVCOOP_LAB_MIRROR_CLEANUP -eq '1' -and $mapEvidence['white-door'].BestMatches -ge 2) { break }
            Start-Sleep -Milliseconds 500
        } while ((Get-Date) -lt $mapDeadline)
    }
    if ($env:VOTVCOOP_LAB_MIRROR_CLEANUP -eq '1') {
        foreach ($stage in 'outer','inner','park','walkin','back') {
            Set-WikiMapStage $stage
            $side = 'Client'
            $wanted = if ($stage -in 'walkin','back') {0} else {1}
            $observation = switch ($stage) {
                walkin { "$mapToken $stage contactDistance=[01]$" }
                park { "$mapToken $stage direction=1 alpha=.+ parked=1$" }
                back { "$mapToken $stage direction=\d alpha=.+ parked=0$" }
                default { "$mapToken $stage contact before=1 after=1" }
            }
            $deadline = (Get-Date).AddSeconds(18)
            do {
                $triggered = Select-String -Quiet -LiteralPath (Join-Path (PeerDir $side) 'UE4SS.log') -Pattern $observation
                $hostMatched = Select-String -Quiet -LiteralPath (Join-Path (PeerDir Host) 'UE4SS.log') -Pattern "$mapToken $stage direction=$wanted"
                $guestMatched = Select-String -Quiet -LiteralPath (Join-Path (PeerDir Client) 'UE4SS.log') -Pattern "$mapToken $stage direction=$wanted"
                if ($triggered -and $hostMatched -and $guestMatched) { break }
                Start-Sleep -Milliseconds 300
            } while ((Get-Date) -lt $deadline)
            $guardLog += [pscustomobject]@{Stage=$stage; InvokedOn=$side; ExpectedAfter=$wanted; CallbackMatched=$triggered; Host=$hostMatched; Guest=$guestMatched}
        }
        $guardLog | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $run 'white-door-overlaps.json')
    }
} catch {
    $mapFailure = $_.Exception.Message
} finally {
    Set-WikiMapStage 'done'
}

$mapReport = @(foreach ($event in $mapEvents.Keys) {
    $evidence = $mapEvidence[$event]
    $seenHost = $null -ne $evidence.FirstHost
    $enoughGuest = $seenHost -and $evidence.GuestSamples -ge 4 -and ((Get-Date) - $evidence.FirstHost).TotalSeconds -ge 3
    $outcome = if ($evidence.BestMatches -ge 2) { 'PASS' } elseif ($enoughGuest -and !$mapFailure) { 'NOT_SYNCED' } else { 'UNCONFIRMED' }
    $detail = if ($seenHost) { $evidence.Note } elseif ($mapFailure) { $mapFailure } else { 'No attributable native host transition was observed' }
    $audio = 'NOT_MEASURED'
    if ($event -in 'white-door','duck') {
        $audio = if ($seenHost -and $mapHostBefore[$event].audio -eq 0 -and $mapGuestBefore[$event].audio -eq 0 -and
            $evidence.LastHost.peakAudio -eq 1 -and $evidence.LastGuestSample.peakAudio -eq 1) { 'COMPONENTS_ACTIVE' } else { 'UNCONFIRMED' }
    }
    [pscustomobject]@{
        Event = $event
        Scope = $mapEvents[$event]
        Outcome = $outcome
        HostNativeObserved = $seenHost
        GuestPostActivationSamples = $evidence.GuestSamples
        Audio = $audio
        Detail = $detail
    }
})
$mapReport | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath (Join-Path $run 'wiki-map-samples.json') -Encoding UTF8
$verdict = ($mapReport | ForEach-Object { "VERDICT $($_.Event) $($_.Outcome) -- native=$($_.HostNativeObserved) guestSamples=$($_.GuestPostActivationSamples) audio=$($_.Audio) $($_.Detail)" }) -join [Environment]::NewLine
if (@($mapReport | Where-Object Outcome -ne 'PASS').Count) { throw $verdict }
if (@($guardLog | Where-Object { !$_.CallbackMatched -or !$_.Host -or !$_.Guest }).Count) { throw 'Door overlap ownership check failed. See white-door-overlaps.json.' }
