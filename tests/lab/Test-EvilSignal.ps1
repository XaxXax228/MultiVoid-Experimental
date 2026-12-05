# Dot-sourced by Test-Event.ps1 after both scratch worlds are ready.
function Wait-EvilSample($side, $pattern) {
    $log = Join-Path (PeerDir $side) 'UE4SS.log'
    $deadline = (Get-Date).AddSeconds(24)
    do {
        if (!(LivePeer $side)) { throw "$side exited during Evil signal fixture" }
        $row = Select-String -LiteralPath $log -Pattern "\[MV-LAB-EVIL-SIGNAL\] $side ($pattern|ERROR .*)" | Select-Object -Last 1
        if ($row -and $row.Line -match '\] (Host|Client) ERROR ') { throw $row.Line }
        if ($row) { return $row.Line }
        Start-Sleep -Milliseconds 400
    } while ((Get-Date) -lt $deadline)
    throw "Timeout waiting for Evil signal $side $pattern"
}
$null = Wait-Line Host 'rig: READY peer-world-ready slot=1' 210
$hostLog = Join-Path (PeerDir Host) 'multivoid.log'
$guestLog = Join-Path (PeerDir Client) 'multivoid.log'
function Read-EvilLogSince($file, $offset) {
    $stream = [IO.File]::Open($file, 'Open', 'Read', [IO.FileShare]::ReadWrite)
    try {
        $null = $stream.Seek($offset, 'Begin')
        $reader = [IO.StreamReader]::new($stream, [Text.Encoding]::UTF8)
        try { $reader.ReadToEnd() } finally { $reader.Dispose() }
    } finally { $stream.Dispose() }
}
$hostBirthOffset = (Get-Item $hostLog).Length
if ($env:VOTVCOOP_LAB_EVIL_GUEST_PRESS -eq '1') {
    [IO.File]::WriteAllText($fixtureCommand, 'guestSetup')
    $null = Wait-EvilSample Host 'guestSetup ready=1'
    $null = Wait-EvilSample Client 'guestSetup ready=1'
    $beforePress = (Get-Item $guestLog).Length
    [IO.File]::WriteAllText($fixtureCommand, 'guestPress')
    $null = Wait-EvilSample Client 'guestPress submitted=1'
    $null = Wait-EvilSample Host 'guestPress latched=1'
    $null = Wait-Line Client 'desk_verb: CLIENT press #\d+ \(refiner start\) ran on the host' 15
    if ((Read-EvilLogSince $guestLog $beforePress) -notmatch 'desk_verb: CLIENT press #\d+ \(refiner start\) ran on the host') {
        throw 'Missing live acknowledgment for the guest refiner start'
    }
} else {
    [IO.File]::WriteAllText($fixtureCommand, 'arm')
}
$hostTick = Wait-EvilSample Host 'arm count=1 timer=[0-9.]+'
$guestTick = Wait-EvilSample Client 'arm count=1 timer=[0-9.]+'
if ($hostTick -notmatch 'timer=60\.0\b' -or $guestTick -notmatch 'timer=90\.0\b') {
    throw "Independent signal countdown: $hostTick / $guestTick"
}
$joinResult = 'Cold join not requested.'
if ($env:VOTVCOOP_LAB_EVIL_REJOIN -eq '1') {
    [IO.File]::WriteAllText($fixtureCommand, 'hold')
    $null = Wait-EvilSample Host 'hold active=1'
    Stop-TestPeer Client
    Start-TestPeer Client
    $null = Wait-Line Client 'rig: READY joined' 300
    [IO.File]::WriteAllText($fixtureCommand, 'rejoined')
    $hostJoin = Wait-EvilSample Host 'rejoined count=1 active=1'
    $guestJoin = Wait-EvilSample Client 'rejoined count=[01] active=[01]'
    $joinResult = "$hostJoin / $guestJoin"
}
$birth = [regex]::Matches((Read-EvilLogSince $hostLog $hostBirthOffset), "HOST broadcasting SPAWN cls='theEvil_C' key='([^']+)'")
if ($birth.Count -ne 1) { throw "Expected one host signal controller birth, observed $($birth.Count)" }
$controllerKey = $birth[0].Groups[1].Value
$literalKey = [regex]::Escape($controllerKey)
$beforeHostExpiry = (Get-Item $hostLog).Length
$beforeGuestExpiry = (Get-Item $guestLog).Length
[IO.File]::WriteAllText($fixtureCommand, 'expire')
# The English and Russian packages localize the same 82 UTF-16-unit body.
# email_wire encodes 8 header bytes plus 2 bytes per topic/body code unit.
$deadline = (Get-Date).AddSeconds(24)
$converged = $null
do {
    if (!(LivePeer Host) -or !(LivePeer Client)) { throw 'Evil signal peer exited at expiry' }
    $hostTail = Read-EvilLogSince $hostLog $beforeHostExpiry
    $guestTail = Read-EvilLogSince $guestLog $beforeGuestExpiry
    $hostDeath = [regex]::Matches($hostTail, "HOST broadcasting DESTROY actor=\S+ key='$literalKey' eid=(\d+)")
    $guestDeath = [regex]::Matches($guestTail, "OnDestroy: key '$literalKey' eid=(\d+) -> destroying local actor")
    $sent = [regex]::Matches($hostTail, "email_sync: row broadcast queued \((\d+) B, 1 piece\(s\), topic '([^']+)'\)")
    $applied = [regex]::Matches($guestTail, "email_sync: applied email from slot 0 \(topic '([^']+)'\)")
    if ($hostDeath.Count -gt 1 -or $guestDeath.Count -gt 1 -or $sent.Count -gt 1 -or $applied.Count -gt 1) {
        throw "Ambiguous or duplicate expiry: destroy=$($hostDeath.Count)/$($guestDeath.Count), mail=$($sent.Count)/$($applied.Count)"
    }
    if ($hostDeath.Count -and $guestDeath.Count -and $sent.Count -and $applied.Count) {
        $eid = $hostDeath[0].Groups[1].Value
        $topic = $sent[0].Groups[2].Value
        $bytes = [int]$sent[0].Groups[1].Value
        if ($eid -eq '0' -or $eid -ne $guestDeath[0].Groups[1].Value -or
            $topic -notin 'text box','текстовое поле' -or $applied[0].Groups[1].Value -cne $topic -or
            $bytes -ne (8 + 2 * ($topic.Length + 82))) {
            throw "Unexpected expiry receipts: $($hostDeath[0].Value) / $($guestDeath[0].Value) / $($sent[0].Value) / $($applied[0].Value)"
        }
        if (!$converged) { $converged = Get-Date }
        if (((Get-Date) - $converged).TotalSeconds -ge 2) { break }
    }
    Start-Sleep -Milliseconds 400
} while ((Get-Date) -lt $deadline)
if (!$converged -or ((Get-Date) - $converged).TotalSeconds -lt 2) {
    throw "Timeout waiting for signal ${controllerKey}: destroy=$($hostDeath.Count)/$($guestDeath.Count), mail=$($sent.Count)/$($applied.Count)"
}
if ($hostTick -match 'worldActor=1' -and $guestTick -match 'worldActor=1') {
    $null = Wait-EvilSample Host 'expire mail=1 controllers=0'
    $null = Wait-EvilSample Client 'expire mail=1 controllers=0'
}
$verdict = "VERDICT EvilSignal PASS $hostTick / $guestTick / $joinResult / key=$controllerKey eid=$eid retired on both peers, one host mail ($bytes B, $topic) applied once by guest"
$verdict | Set-Content -LiteralPath (Join-Path $run 'evil-signal.txt')
