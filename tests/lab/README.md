# Paired event regression fixtures

Each Lua file runs on the game thread in two isolated Voices of the Void 0.9.0n processes. Its `Test-*.ps1` driver selects the native action and compares observations from the host and guest. The [b60318 RC4 receipt](b60318-rc4.md) records the seven event checks from one run.

## Harness requirements

Running these fixtures requires the private Windows MultiVoid Experimental Lab, PowerShell 7, two prepared 0.9.0n game profiles with UE4SS and its `UEHelpers` module, and a candidate `main.dll`. The Lab supplies the scratch saves, unattended host and guest, network impairment and log collection. The game, profiles and launcher are separate from this repository.

Place each `.lua` file and its `Test-*.ps1` companion beside the private `Test-Event.ps1`. `Install-Build.ps1` and `Start-Peer.ps1` must accept b60318. The latter uses `LowIntegrityGame.cs` to launch the disposable profiles. `Test-EventWithBuild.ps1` and `Test-Event.ps1` must register the `EventSyncSuite` case. This case loads `WikiMapSamples`, `WikiEventSamples`, `WikiOutputSamples`, `StoryEntry` and `EvilSignal` in that order. It loads the Lua files into both profiles before launch, assigns each fixture its own `_ROLE` and `_COMMAND` environment variables, and dot-sources the PowerShell drivers after the guest is ready.

Drivers use the harness variables `$fixtureCommand` (stage file) and `$run` (result directory), plus `PeerDir`, `LivePeer`, `Wait-Line`, `Stop-TestPeer` and `Start-TestPeer`. They read `UE4SS.log` and `multivoid.log` from each peer. The build wrapper installs the same DLL in both scratch profiles and restores the previous test build on exit.

## Reproduce the seven-event run

In a fresh PowerShell 7 process, change to the private Lab script directory and set `$dll` to the candidate DLL's full path. The selections must be set before the peers launch.

```powershell
$env:VOTVCOOP_LAB_DOOR_ONLY = '1'
$env:VOTVCOOP_LAB_FOG_ONLY = '1'
$env:VOTVCOOP_LAB_OUTPUT_CASE = 'war,gear'
$env:VOTVCOOP_LAB_MIRROR_CLEANUP = '1'
$env:VOTVCOOP_LAB_FOG_REJOIN = '1'
$env:VOTVCOOP_LAB_EVIL_REJOIN = '1'
$env:VOTVCOOP_LAB_SHIP_PHASE = '1'
$env:VOTVCOOP_LAB_STORY_SIMULTANEOUS = '1'
./Test-EventWithBuild.ps1 -Dll $dll -Case EventSyncSuite -LagMs 70 -LossPct 1
```

`DOOR_ONLY` selects the White Door and `FOG_ONLY` selects Super Fog. `OUTPUT_CASE` accepts a comma-separated selection, including `war` and `gear`. `MIRROR_CLEANUP` exercises guest-only door callbacks, actual guest entry and both gear cleanup paths. The two `REJOIN` switches restart the guest process during their respective events. `SHIP_PHASE` measures the ship's material and light at appearance and departure. `STORY_SIMULTANEOUS` moves both players into each armed story volume together. Leave that switch unset to test a guest entering while the host stands outside.

The run directory contains `verdict.txt`, per-fixture JSON or text results, and logs from before and after each guest restart. A PASS applies to the measured phases recorded there. The complete event's remaining coverage is tracked in the release audit.

## Reproduce Howling Hoofprints

Install [HowlingHoofprints.lua](HowlingHoofprints.lua) and its [PowerShell driver](Test-HowlingHoofprints.ps1) beside the private Lab scripts. Register the `HowlingHoofprints` case in both wrappers and map it to `HOOFPRINTS` in the fixture table. Run with a fresh host and guest, using the candidate DLL's full path.

```powershell
./Test-EventWithBuild.ps1 -Dll $dll -Case HowlingHoofprints -ColdRejoin -LagMs 70 -LossPct 1
```

For the optional second guest, set `VOTVCOOP_LAB_HOOFPRINTS_OBSERVER_LOG` in the runner to that profile's `UE4SS.log` path. Once slot 1 is ready, launch the second guest with the same Lua module, `VOTVCOOP_LAB_HOOFPRINTS_ROLE=Observer` and `VOTVCOOP_LAB_HOOFPRINTS_COMMAND` set to the command path printed by the runner. The driver waits for slot 2. Compare the published b60317 DLL using the same two-profile case. [Control and candidate receipt](b60318-rc5-hoofprints.md)

## Reproduce the ATV passenger test

Register [AtvPassenger.lua](AtvPassenger.lua) and [Test-AtvPassenger.ps1](Test-AtvPassenger.ps1) as the `AtvPassenger` case with the `ATV_PASSENGER` fixture prefix. The private Lab's build installer and launcher must accept b60319. Run the case with a clean candidate DLL and disposable profiles.

```powershell
./Test-EventWithBuild.ps1 -Dll $dll -Case AtvPassenger -LagMs 70 -LossPct 1
```

The test calls the game's ordinary use event, reads who holds the driver pawn, and measures the rear rider and its mirrored avatar on both copies of the moving vehicle. It checks passenger exit and automatic release when the driver gets off. Set `VOTVCOOP_VERIFY_ATV_POSE=1` to require the Omega seat montage on both default avatars and check that it clears when they get off. Results are saved in `atv-passenger.json` beside the pair's logs.
