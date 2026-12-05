# Dot-sourced by Test-Event once both disposable peers are in the same world.
$wikiOutputToken = [guid]::NewGuid().ToString('N')
$wikiOutputResults = @()

function Get-GearOrientation($pose) {
    # FRotator rows contain whole-degree pitch, yaw and roll. At 90 degrees
    # several yaw/roll pairs encode the same orientation.
    $radians = [math]::PI / 360
    $p, $y, $r = ([int]$pose[4] * $radians), ([int]$pose[5] * $radians), ([int]$pose[6] * $radians)
    $cp, $cy, $cr = [math]::Cos($p), [math]::Cos($y), [math]::Cos($r)
    $sp, $sy, $sr = [math]::Sin($p), [math]::Sin($y), [math]::Sin($r)
    @(($sr*$cp*$cy-$cr*$sp*$sy), ($cr*$sp*$cy+$sr*$cp*$sy), ($cr*$cp*$sy-$sr*$sp*$cy), ($cr*$cp*$cy+$sr*$sp*$sy))
}

function Set-WikiOutputPhase([string]$Mode, [string]$Case) {
    [IO.File]::WriteAllText($fixtureCommand, "$wikiOutputToken $Mode $Case")
}

function Read-WikiOutputSample([string]$Side, [string]$Mode, [string]$Case) {
    if (!(LivePeer $Side)) { throw "$Side stopped during $Mode/$Case" }
    $log = Join-Path (PeerDir $Side) 'UE4SS.log'
    $pattern = "\[MV-LAB-WIKI-OUTPUT-SAMPLES\] $Side $wikiOutputToken $Mode $Case seq=(\d+) arm=(\d) a=(-?\d+) b=(-?\d+) first=([-,\w]+) second=([-,\w]+)"
    $match = Select-String -LiteralPath $log -Pattern $pattern -ErrorAction SilentlyContinue | Select-Object -Last 1
    if (!$match) { return }
    $fields = $match.Matches[0].Groups
    [pscustomobject]@{
        Sequence = [int]$fields[1].Value
        Armed = $fields[2].Value -eq '1'
        A = [int]$fields[3].Value
        B = [int]$fields[4].Value
        First = @($fields[5].Value.Split(',') | Where-Object { $_ -ne '-' })
        Second = @($fields[6].Value.Split(',') | Where-Object { $_ -ne '-' })
    }
}

function Get-WikiKeyDelta($After, $Before) {
    $After | Where-Object { $Before -cnotcontains $_ }
}

function Test-WikiKeySet($Left, $Right) {
    ($Left -join ',') -ceq ($Right -join ',')
}

function Compare-WikiOutput($Case, $HostBefore, $GuestBefore, $HostNow, $GuestNow) {
    $hostFirst = @(Get-WikiKeyDelta $HostNow.First $HostBefore.First)
    $guestFirst = @(Get-WikiKeyDelta $GuestNow.First $GuestBefore.First)
    $hostSecond = @(Get-WikiKeyDelta $HostNow.Second $HostBefore.Second)
    $guestSecond = @(Get-WikiKeyDelta $GuestNow.Second $GuestBefore.Second)
    switch ($Case) {
        'mushroom' {
            $activated = $HostNow.Armed -and $HostNow.A -eq 1 -and $HostNow.B -gt $HostBefore.B -and
                $hostFirst.Count -gt 0 -and $hostSecond.Count -gt 0
            $matched = $activated -and $GuestNow.A -eq 1 -and (Test-WikiKeySet $hostFirst $guestFirst) -and
                (Test-WikiKeySet $hostSecond $guestSecond)
            $detail = "new mushroom keys $($hostFirst.Count)/$($guestFirst.Count), new pit keys $($hostSecond.Count)/$($guestSecond.Count), spawners $($HostNow.B)/$($GuestNow.B)"
        }
        'war' {
            $hostHounds = $HostNow.A - $HostBefore.A
            $guestHounds = $GuestNow.A - $GuestBefore.A
            $hostBoars = $HostNow.B - $HostBefore.B
            $guestBoars = $GuestNow.B - $GuestBefore.B
            $activated = $HostNow.Armed -and $hostHounds -gt 0 -and $hostBoars -gt 0
            $matched = $activated -and $hostHounds -eq $guestHounds -and $hostBoars -eq $guestBoars -and
                $hostFirst.Count -eq $hostBoars -and (Test-WikiKeySet $hostFirst $guestFirst)
            $detail = "fossil hounds $hostHounds/$guestHounds, gray boars $hostBoars/$guestBoars and new boar keys $($hostFirst.Count)/$($guestFirst.Count)"
        }
        'meat' {
            $hostRemoved = @(Get-WikiKeyDelta $HostBefore.First $HostNow.First)
            $guestRemoved = @(Get-WikiKeyDelta $GuestBefore.First $GuestNow.First)
            $activated = $HostNow.Armed -and $hostRemoved.Count -gt 0 -and $hostSecond.Count -gt 0
            $matched = $activated -and (Test-WikiKeySet $hostRemoved $guestRemoved) -and
                (Test-WikiKeySet $hostSecond $guestSecond)
            $detail = "carcass removals $($hostRemoved.Count)/$($guestRemoved.Count), new type-7 blood keys $($hostSecond.Count)/$($guestSecond.Count)"
        }
        'gear' {
            $activated = $HostNow.Armed -and $HostBefore.A -eq 0 -and $GuestBefore.A -eq 0 -and
                $HostBefore.B -eq 0 -and $GuestBefore.B -eq 0 -and $HostNow.A -gt 0 -and $HostNow.B -eq 1
            $matched = $activated -and $HostNow.A -eq $GuestNow.A -and $GuestNow.B -eq 1
            $matchingPoses = 0
            for ($i = 0; $i -lt [Math]::Min($HostNow.First.Count, $GuestNow.First.Count); ++$i) {
                $h = $HostNow.First[$i].Split('T')
                $g = $GuestNow.First[$i].Split('T')
                if ($h.Count -ne 8 -or $g.Count -ne 8 -or $h[0] -cne $g[0]) { continue }
                $hq = Get-GearOrientation $h
                $gq = Get-GearOrientation $g
                $dot = 0.0
                foreach ($q in 0..3) { $dot += $hq[$q] * $gq[$q] }
                $pose = [math]::Abs($dot) -ge [math]::Cos([math]::PI / 180)
                foreach ($c in 1,2,3,7) {
                    $d = [math]::Abs(([int]$h[$c]) - ([int]$g[$c]))
                    $limit = if ($c -le 3) { 3 } else { 1 }
                    if ($d -gt $limit) { $pose = $false }
                }
                if ($pose) { ++$matchingPoses }
            }
            $matched = $matched -and $matchingPoses -eq $HostNow.A
            $detail = "mesh components $($HostNow.A)/$($GuestNow.A), matching mesh/position/rotation/scale $matchingPoses, active gear voice $($HostNow.B)/$($GuestNow.B)"
        }
        'phone' {
            $activated = $HostNow.Armed -and $HostBefore.B -eq 0 -and $GuestBefore.B -eq 0 -and
                $HostNow.A -gt 350 -and $GuestNow.A -gt 350 -and $HostNow.B -eq 1
            $matched = $activated -and $GuestNow.B -eq 1
            $detail = "red phone audio playing $($HostNow.B)/$($GuestNow.B), distances $($HostNow.A)/$($GuestNow.A)"
        }
    }
    [pscustomobject]@{ Activated = $activated; Matched = $matched; Detail = $detail }
}

$wikiOutputCases = [ordered]@{ mushroom = 3; war = 4; meat = 27; gear = 34; phone = 7 }
try {
    $null = Wait-Line Host 'rig: READY peer-world-ready slot=1' 210
    foreach ($wikiCase in $wikiOutputCases.Keys) {
        if ($env:VOTVCOOP_LAB_OUTPUT_CASE -and ($env:VOTVCOOP_LAB_OUTPUT_CASE -split ',') -notcontains $wikiCase) { continue }
        Set-WikiOutputPhase 'before' $wikiCase
        $beforeDeadline = (Get-Date).AddSeconds(9)
        do {
            $hostBefore = Read-WikiOutputSample 'Host' 'before' $wikiCase
            $guestBefore = Read-WikiOutputSample 'Client' 'before' $wikiCase
            $ready = $hostBefore -and $guestBefore -and ($wikiCase -ne 'meat' -or
                ($hostBefore.First.Count -gt 0 -and (Test-WikiKeySet $hostBefore.First $guestBefore.First)))
            if ($ready) { break }
            Start-Sleep -Milliseconds 400
        } while ((Get-Date) -lt $beforeDeadline)
        $verdictRow = [ordered]@{ Wiki = $wikiOutputCases[$wikiCase]; Phase = $wikiCase; Outcome = 'UNCONFIRMED'; Detail = 'no comparable baseline from both worlds' }
        if ($ready) {
            Set-WikiOutputPhase 'activate' $wikiCase
            $limit = (Get-Date).AddSeconds(25)
            $matched = 0
            $everMatched = 0
            $guestRang = $false
            $seen = 0
            $firstSeen = $null
            $lastHost = 0
            $lastGuest = 0
            $strongest = $null
            do {
                $hostNow = Read-WikiOutputSample 'Host' 'activate' $wikiCase
                $guestNow = Read-WikiOutputSample 'Client' 'activate' $wikiCase
                if ($hostNow -and $guestNow -and $hostNow.Sequence -gt $lastHost -and $guestNow.Sequence -gt $lastGuest) {
                    $lastHost = $hostNow.Sequence
                    $lastGuest = $guestNow.Sequence
                    $current = Compare-WikiOutput $wikiCase $hostBefore $guestBefore $hostNow $guestNow
                    if ($current.Activated) {
                        if (!$firstSeen) { $firstSeen = Get-Date }
                        $seen++
                        $strongest = $current
                    }
                    if ($wikiCase -eq 'phone' -and $firstSeen -and $guestNow.A -gt 350 -and $guestNow.B -eq 1) {
                        $guestRang = $true
                    }
                    if ($current.Matched) { $everMatched++ }
                    $matched = if ($current.Matched) { $matched + 1 } else { 0 }
                    if ($matched -ge 3) { break }
                }
                Start-Sleep -Milliseconds 500
            } while ((Get-Date) -lt $limit)
            if ($strongest) { $verdictRow.Detail = $strongest.Detail }
            else { $verdictRow.Detail = 'the expected stock output was not observed on the host' }
            if ($matched -ge 3) { $verdictRow.Outcome = 'PASS' }
            elseif ($everMatched -gt 0 -or $guestRang) { $verdictRow.Outcome = 'PARTIAL' }
            elseif ($seen -ge 4 -and ((Get-Date) - $firstSeen).TotalSeconds -ge 5) { $verdictRow.Outcome = 'NOT_SYNCED' }
        }
        $wikiOutputResults += [pscustomobject]$verdictRow
        if ($env:VOTVCOOP_LAB_MIRROR_CLEANUP -eq '1' -and $wikiCase -eq 'gear' -and $verdictRow.Outcome -eq 'PASS') {
            foreach ($stage in 'guestclear','hostclear') {
                Set-WikiOutputPhase $stage gear
                $side = if ($stage -eq 'guestclear') {'Client'} else {'Host'}
                $remaining = if ($stage -eq 'guestclear') {$hostNow.A} else {0}
                $voice = if ($stage -eq 'guestclear') {1} else {0}
                $limit = (Get-Date).AddSeconds(18)
                do {
                    $h = Read-WikiOutputSample Host $stage gear
                    $g = Read-WikiOutputSample Client $stage gear
                    $called = Select-String -Quiet -LiteralPath (Join-Path (PeerDir $side) 'UE4SS.log') -Pattern "$wikiOutputToken $stage gear cleanup before=$($hostNow.A),1 after=$remaining,$voice"
                    $ok = $called -and $h -and $g -and $h.A -eq $remaining -and $h.B -eq $voice -and $g.A -eq $remaining -and $g.B -eq $voice
                    if ($ok) { break }
                    Start-Sleep -Milliseconds 400
                } while ((Get-Date) -lt $limit)
                $wikiOutputResults += [pscustomobject]@{Wiki=34; Phase=$stage; Outcome=if($ok){'PASS'}else{'FAIL'}; Detail="native call on $side, host $($h.A)/$($h.B), guest $($g.A)/$($g.B), immediate callback result matched=$called"}
            }
        }
    }
} finally {
    Set-WikiOutputPhase 'done' 'phone'
    $wikiOutputResults | ConvertTo-Json -AsArray -Depth 3 |
        Set-Content -LiteralPath (Join-Path $run 'wiki-output-samples.json') -Encoding utf8
}
$verdict = ($wikiOutputResults | ForEach-Object { "VERDICT wiki-$($_.Wiki) $($_.Outcome) -- $($_.Detail)" }) -join [Environment]::NewLine
if (@($wikiOutputResults | Where-Object Outcome -ne 'PASS').Count) { throw $verdict }
