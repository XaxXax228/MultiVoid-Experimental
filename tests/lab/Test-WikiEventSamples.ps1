# Dot-sourced by Test-Event after both isolated peers start.
$wikiToken = [Guid]::NewGuid().ToString('N')
$wikiPhases = [ordered]@{
    'eggvasion-native' = $null
    'eggvasion-controller' = $null
    'eggvasion-eggs' = $null
    'superfog-native' = $null
    'superfog-guest-density' = $null
    'superfog-native-clear' = $null
    'superfog-guest-clear' = $null
}

function Set-WikiEventStage([string]$stage) {
    [IO.File]::WriteAllText($fixtureCommand, "$wikiToken $stage")
}

function Get-WikiEventSample([string]$side, [string]$stage) {
    if (!(LivePeer $side)) { throw "$side stopped during $stage" }
    $log = Join-Path (PeerDir $side) 'UE4SS.log'
    if (!(Test-Path -LiteralPath $log)) { return }
    $pattern = "\[MV-LAB-WIKI-EVENT-SAMPLES\] $side $wikiToken $stage (?<fields>.*)"
    $line = Select-String -LiteralPath $log -Pattern $pattern | Select-Object -Last 1
    if (!$line) { return }
    $values = [ordered]@{}
    foreach ($field in [regex]::Matches($line.Matches[0].Groups['fields'].Value, '([a-z]+)=(-?\d+(?:[.,]\d+)?)', 'IgnoreCase')) {
        $values[$field.Groups[1].Value] = [double]::Parse($field.Groups[2].Value.Replace(',', '.'), [Globalization.CultureInfo]::InvariantCulture)
    }
    [pscustomobject]$values
}

function Wait-WikiEventPair([string]$stage, [int]$seconds, [scriptblock]$condition, [int]$requiredSamples = 1) {
    $deadline = (Get-Date).AddSeconds($seconds)
    $previousHostSequence = 0
    $previousGuestSequence = 0
    $matched = 0
    do {
        $hostSample = Get-WikiEventSample 'Host' $stage
        $guestSample = Get-WikiEventSample 'Client' $stage
        if ($hostSample -and $guestSample -and $hostSample.seq -ne $previousHostSequence -and $guestSample.seq -ne $previousGuestSequence) {
            $previousHostSequence = $hostSample.seq
            $previousGuestSequence = $guestSample.seq
            $matched = if (& $condition $hostSample $guestSample) { $matched + 1 } else { 0 }
            if ($matched -ge $requiredSamples) { break }
        }
        Start-Sleep -Milliseconds 400
    } while ((Get-Date) -lt $deadline)
    @{ Host = $hostSample; Guest = $guestSample; Observed = ($matched -ge $requiredSamples) }
}

function Get-WikiEventIds([string]$side, $baseline) {
    $ids = @{
        'superEgger_C' = [Collections.Generic.HashSet[string]]::new()
        'eg_C' = [Collections.Generic.HashSet[string]]::new()
    }
    $log = Join-Path (PeerDir $side) 'multivoid.log'
    $pattern = if ($side -eq 'Host') {
        "(?:npc-sync\[ex-spawn\]: enrolled|world-actor\[host ex-enroll\]:) '(?<class>eg_C|superEgger_C)' eid=(?<id>\d+)\b"
    } else {
        "materialized mirror eid=(?<id>\d+) class='(?<class>eg_C|superEgger_C)'"
    }
    if (Test-Path -LiteralPath $log) {
        foreach ($line in Select-String -LiteralPath $log -Pattern $pattern) {
            $class = $line.Matches[0].Groups['class'].Value
            $id = $line.Matches[0].Groups['id'].Value
            if (!$baseline -or !$baseline[$class].Contains($id)) { $null = $ids[$class].Add($id) }
        }
    }
    return $ids
}

function Set-WikiEventVerdict([string]$phase, [string]$outcome, [string]$detail) {
    $wikiPhases[$phase] = [pscustomobject]@{ Phase = $phase; Outcome = $outcome; Detail = $detail }
}

$wikiFailure = ''
try {
    $null = Wait-Line Host 'rig: READY peer-world-ready slot=1' 210
    if ($env:VOTVCOOP_LAB_FOG_ONLY -eq '1') {
        foreach ($name in @($wikiPhases.Keys | Where-Object { $_ -like 'eggvasion-*' })) { $wikiPhases.Remove($name) }
    } else {
    Set-WikiEventStage 'before-eggs'
    $beforeEggs = Wait-WikiEventPair 'before-eggs' 12 {
        param($hostSample, $guestSample)
        $hostSample.controllers -eq 0 -and $guestSample.controllers -eq 0
    }
    if ($beforeEggs.Observed) {
        $hostIdsBefore = Get-WikiEventIds 'Host'
        $guestIdsBefore = Get-WikiEventIds 'Client'
        Set-WikiEventStage 'eggvasion'
        $eggDeadline = (Get-Date).AddSeconds(43)
        do {
            $hostEggs = Get-WikiEventSample 'Host' 'eggvasion'
            $guestEggs = Get-WikiEventSample 'Client' 'eggvasion'
            $hostEggIds = Get-WikiEventIds 'Host' $hostIdsBefore
            $guestEggIds = Get-WikiEventIds 'Client' $guestIdsBefore
            $nativeEggs = $hostEggs.eggCalled -eq 1 -and $hostEggs.controllers -eq 1 -and
                $hostEggs.expected -gt 1 -and ($hostEggs.peakEggs - $beforeEggs.Host.eggs) -gt 1
            $controllerMatched = $hostEggIds['superEgger_C'].Count -eq 1 -and
                $hostEggIds['superEgger_C'].SetEquals($guestEggIds['superEgger_C']) -and $guestEggs.controllers -eq 1
            $batchMatched = $nativeEggs -and $hostEggIds['eg_C'].Count -eq $hostEggs.expected -and
                $hostEggIds['eg_C'].SetEquals($guestEggIds['eg_C']) -and
                ($guestEggs.peakEggs - $beforeEggs.Guest.eggs) -le $hostEggs.expected -and
                ($guestEggs.peakEggs - $beforeEggs.Guest.eggs) -gt 1
            if ($controllerMatched -and $batchMatched) { break }
            Start-Sleep -Milliseconds 550
        } while ((Get-Date) -lt $eggDeadline)

        $nativeStatus = if ($nativeEggs) { 'PASS' } else { 'UNCONFIRMED' }
        $controllerStatus = if ($controllerMatched) { 'PASS' } elseif ($nativeEggs -and $guestEggs) { 'FAIL' } else { 'UNCONFIRMED' }
        $batchStatus = if ($batchMatched) { 'PASS' } elseif ($nativeEggs -and $guestEggs) { 'FAIL' } else { 'UNCONFIRMED' }
        $missing = @($hostEggIds['eg_C'] | Where-Object { !$guestEggIds['eg_C'].Contains($_) } | Sort-Object)
        $extra = @($guestEggIds['eg_C'] | Where-Object { !$hostEggIds['eg_C'].Contains($_) } | Sort-Object)
        $guestBrainRefused = Select-String -LiteralPath (Join-Path (PeerDir 'Client') 'multivoid.log') -SimpleMatch 'spawn_authority[superEgger.ReceiveBeginPlay]: client-refuse' -Quiet
        Set-WikiEventVerdict 'eggvasion-native' $nativeStatus "runEvent=$($hostEggs.eggCalled) liveController=$($hostEggs.controllers) grid=$($hostEggs.expected) hostLivePeak=$($hostEggs.peakEggs)"
        Set-WikiEventVerdict 'eggvasion-controller' $controllerStatus "hostEIDs=$($hostEggIds['superEgger_C'] -join ',') guestEIDs=$($guestEggIds['superEgger_C'] -join ',') guestLive=$($guestEggs.controllers) guestBrainRefused=$guestBrainRefused"
        Set-WikiEventVerdict 'eggvasion-eggs' $batchStatus "expected=$($hostEggs.expected) hostIDs=$($hostEggIds['eg_C'].Count) guestIDs=$($guestEggIds['eg_C'].Count) guestLivePeak=$($guestEggs.peakEggs) missing=$($missing -join ',') extra=$($extra -join ',')"
    }

    }
    Set-WikiEventStage 'before-fog'
    $beforeFog = Wait-WikiEventPair 'before-fog' 10 {
        param($hostSample, $guestSample)
        $hostSample.fog -eq 0 -and $guestSample.fog -eq 0 -and $hostSample.rolling -eq 0 -and $guestSample.rolling -eq 0
    }
    if ($beforeFog.Observed) {
        Set-WikiEventStage 'superfog'
        $activeFog = Wait-WikiEventPair 'superfog' 36 {
            param($hostSample, $guestSample)
            $hostRise = $hostSample.density - $beforeFog.Host.density
            $guestRise = $guestSample.density - $beforeFog.Guest.density
            $tolerance = [Math]::Max(0.01, $hostRise * 0.20)
            $beforeFog.Host.density -ge 0 -and $beforeFog.Guest.density -ge 0 -and
                $hostSample.fogStarted -eq 1 -and $hostSample.fog -eq 1 -and $hostSample.thick -gt 0.005 -and
                $hostSample.rolling -eq 0 -and $guestSample.rolling -eq 0 -and $guestSample.fog -le 1 -and
                $hostRise -ge 0.005 -and $guestRise -ge 0.005 -and
                [Math]::Abs($hostSample.density - $guestSample.density) -le $tolerance
        } 3
        $nativeFog = $activeFog.Host.fogStarted -eq 1 -and $activeFog.Host.fog -eq 1 -and $activeFog.Host.rolls -gt 0
        $hasDensityMeasurements = $activeFog.Host -and $activeFog.Guest -and $beforeFog.Host.density -ge 0 -and
            $beforeFog.Guest.density -ge 0 -and $activeFog.Host.density -ge 0 -and $activeFog.Guest.density -ge 0 -and
            $activeFog.Host.rolling -eq 0 -and $activeFog.Guest.rolling -eq 0 -and
            ($activeFog.Host.density - $beforeFog.Host.density) -ge 0.005
        $fogStatus = if ($nativeFog) { 'PASS' } else { 'UNCONFIRMED' }
        $densityStatus = if ($activeFog.Observed) { 'PASS' } elseif ($nativeFog -and $hasDensityMeasurements) { 'FAIL' } else { 'UNCONFIRMED' }
        Set-WikiEventVerdict 'superfog-native' $fogStatus "nativeRolls=$($activeFog.Host.rolls) hostController=$($activeFog.Host.fog) alpha=$($activeFog.Host.alpha) thick=$($activeFog.Host.thick)"
        Set-WikiEventVerdict 'superfog-guest-density' $densityStatus "baseline=$($beforeFog.Host.density)/$($beforeFog.Guest.density) heightFog=$($activeFog.Host.density)/$($activeFog.Guest.density) finalDensity=$($activeFog.Host.finalDensity)/$($activeFog.Guest.finalDensity) guestController=$($activeFog.Guest.fog)"

        if ($env:VOTVCOOP_LAB_FOG_REJOIN -eq '1' -and $nativeFog) {
            $wikiPhases['superfog-rejoin'] = $null
            Stop-TestPeer Client
            Start-TestPeer Client
            $null = Wait-Line Client 'rig: READY joined' 240
            $rejoin = Wait-WikiEventPair 'superfog' 24 {
                param($h,$g)
                $rise = $h.density - $beforeFog.Host.density
                $h.fog -eq 1 -and $h.rolls -eq $activeFog.Host.rolls -and $g.fog -eq 0 -and
                    $h.rolling -eq 0 -and $g.rolling -eq 0 -and $rise -ge 0.005 -and
                    $g.density -gt ($beforeFog.Guest.density + 0.005) -and
                    [Math]::Abs($h.density - $g.density) -le [Math]::Max(0.01,$rise * 0.20)
            } 3
            $status = if ($rejoin.Observed) { 'PASS' } elseif ($rejoin.Host.fog -eq 1 -and $rejoin.Guest) { 'FAIL' } else { 'UNCONFIRMED' }
            Set-WikiEventVerdict 'superfog-rejoin' $status "heightFog=$($rejoin.Host.density)/$($rejoin.Guest.density) controllers=$($rejoin.Host.fog)/$($rejoin.Guest.fog) hostRolls=$($activeFog.Host.rolls)/$($rejoin.Host.rolls)"
        }
        if ($nativeFog) {
            Set-WikiEventStage 'superfog-clear'
            $clearedFog = Wait-WikiEventPair 'superfog-clear' 19 {
                param($hostSample, $guestSample)
                $ended = Select-String -Quiet -LiteralPath (Join-Path (PeerDir Host) 'multivoid.log') -Pattern 'event_active: END class=superFog_C n=\d+ elapsed='
                $nativeEnd = ($hostSample.fog -eq 0 -or ($ended -and $hostSample.alpha -gt 1)) -and
                    $hostSample.thick -ge 0 -and $hostSample.thick -le 0.001 -and
                    [Math]::Abs($hostSample.density - $beforeFog.Host.density) -le 0.01
                if (!$activeFog.Observed) { return $nativeEnd }
                $nativeEnd -and $guestSample.fog -eq 0 -and $guestSample.rolling -eq 0 -and $guestSample.density -ge 0 -and
                    [Math]::Abs($guestSample.density - $beforeFog.Guest.density) -le 0.01
            } 2
            $ended = Select-String -Quiet -LiteralPath (Join-Path (PeerDir Host) 'multivoid.log') -Pattern 'event_active: END class=superFog_C n=\d+ elapsed='
            $hostCleared = $clearedFog.Host -and ($clearedFog.Host.fog -eq 0 -or ($ended -and $clearedFog.Host.alpha -gt 1)) -and
                $clearedFog.Host.thick -ge 0 -and $clearedFog.Host.thick -le 0.001 -and
                [Math]::Abs($clearedFog.Host.density - $beforeFog.Host.density) -le 0.01
            $hostClearStatus = if ($hostCleared) { 'PASS' } elseif ($clearedFog.Host) { 'FAIL' } else { 'UNCONFIRMED' }
            $guestClearStatus = if ($activeFog.Observed -and $clearedFog.Observed) { 'PASS' }
                elseif ($activeFog.Observed -and $hostCleared -and $clearedFog.Guest.density -ge 0 -and $clearedFog.Guest.rolling -eq 0) { 'FAIL' }
                else { 'UNCONFIRMED' }
            Set-WikiEventVerdict 'superfog-native-clear' $hostClearStatus "nativeEnd=$ended UObject count=$($clearedFog.Host.fog) finalAlpha=$($clearedFog.Host.alpha) thick=$($clearedFog.Host.thick) heightFog=$($clearedFog.Host.density)"
            Set-WikiEventVerdict 'superfog-guest-clear' $guestClearStatus "guestOnset=$densityStatus controller=$($clearedFog.Guest.fog) heightFog=$($clearedFog.Guest.density) baseline=$($beforeFog.Guest.density)"
        }
    }
} catch {
    $wikiFailure = $_.Exception.Message
} finally {
    Set-WikiEventStage 'done'
}

foreach ($phase in @($wikiPhases.Keys)) {
    if ($null -ne $wikiPhases[$phase]) { continue }
    $detail = if ($wikiFailure) { $wikiFailure } else { 'Required clean baseline or preceding native phase was not observed' }
    Set-WikiEventVerdict $phase 'UNCONFIRMED' $detail
}
$wikiReport = @($wikiPhases.Values)
$wikiReport | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath (Join-Path $run 'wiki-event-samples.json') -Encoding UTF8
$verdict = ($wikiReport | ForEach-Object { "VERDICT $($_.Phase) $($_.Outcome) -- $($_.Detail)" }) -join [Environment]::NewLine
if (@($wikiReport | Where-Object Outcome -ne 'PASS').Count) { throw $verdict }
