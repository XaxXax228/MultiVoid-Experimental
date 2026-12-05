param(
    [Parameter(Mandatory)][string]$Setup,
    [Parameter(Mandatory)][string]$Game,
    [Parameter(Mandatory)][string]$LoaderArchive,
    [Parameter(Mandatory)][string]$TestRoot,
    [Parameter(Mandatory)][ValidatePattern('^[0-9A-Fa-f]{64}$')][string]$ExpectedDllHash
)
$ErrorActionPreference = 'Stop'
$Setup = (Resolve-Path -LiteralPath $Setup).Path
$Game = (Resolve-Path -LiteralPath $Game).Path
$LoaderArchive = (Resolve-Path -LiteralPath $LoaderArchive).Path
$profile = Join-Path $TestRoot ('Windows ' + [char]0x0422 + [char]0x0435 + [char]0x0441 + [char]0x0442)
$badGame = Join-Path $TestRoot 'wrong game version'
if ((Test-Path -LiteralPath $profile) -or (Test-Path -LiteralPath $badGame)) {
    throw 'Select an empty test location.'
}
New-Item -ItemType Directory -Path "$badGame/VotV/Binaries/Win64" -Force | Out-Null
[IO.File]::WriteAllText("$badGame/VotV/Binaries/Win64/VotV-Win64-Shipping.exe", 'wrong game')

function Invoke-Setup([string]$Command, [int]$Expected = 0) {
    $argsText = "$Command --profile `"$profile`""
    $process = Start-Process -FilePath $Setup -ArgumentList $argsText -WindowStyle Hidden -PassThru -Wait
    if ($process.ExitCode -ne $Expected) {
        throw "Expected setup exit $Expected, received $($process.ExitCode) for $Command."
    }
}

Invoke-Setup "--install --game `"$badGame`" --loader-archive `"$LoaderArchive`"" 1
if (Test-Path -LiteralPath "$profile/Game") { throw 'Wrong game was copied.' }
Invoke-Setup "--install --game `"$Game`" --loader-archive `"$LoaderArchive`""
$dll = "$profile/Shim/mod/MultiVoid_Experimental/dlls/main.dll"
$originalHash = (Get-FileHash -LiteralPath $dll).Hash
if ($originalHash -ne $ExpectedDllHash) {
    throw 'Wrong installed mod binary.'
}

$preserve = @(
    "$profile/UserData/VotV/Saved/SaveGames/s_DistributionTest.sav",
    "$profile/Shim/mod/MultiVoid_Experimental/coop_players/s_DistributionTest/guest.json",
    "$profile/Shim/mod/Other Mod/data.txt"
)
foreach ($file in $preserve) {
    New-Item -ItemType Directory -Path (Split-Path -Parent $file) -Force | Out-Null
    [IO.File]::WriteAllText($file, 'Keep this file')
}
Invoke-Setup '--install'
[IO.File]::WriteAllText($dll, 'Modified old fork payload')
Invoke-Setup '--install'
if ((Get-FileHash -LiteralPath $dll).Hash -ne $originalHash) { throw 'Repair did not restore the mod.' }
$backedUp = Get-ChildItem -LiteralPath "$profile/Backups" -Recurse -Filter main.dll -File | Where-Object {
    [IO.File]::ReadAllText($_.FullName) -eq 'Modified old fork payload'
}
if (!$backedUp) { throw 'Repair did not save the modified old payload.' }

Invoke-Setup '--uninstall'
Invoke-Setup '--uninstall'
if (Test-Path -LiteralPath $dll) { throw 'Uninstall left the owned DLL.' }
foreach ($file in $preserve) {
    if ([IO.File]::ReadAllText($file) -ne 'Keep this file') { throw "Uninstall changed $file" }
}
'PASS Windows x64 reject/install/repeat/backup/repair/uninstall and keep saves, inventory and another mod'
