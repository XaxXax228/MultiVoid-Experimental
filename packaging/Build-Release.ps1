param(
    [Parameter(Mandatory)][string]$Game,
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$Dll,
    [string]$ForkUrl = 'https://github.com/XaxXax228/MultiVoid-Experimental',
    [string]$ReferencePackage,
    [string]$OutputDirectory = (Join-Path $BuildDirectory 'Artifacts'),
    [string]$SdkIncludes,
    [string]$SdkLibraries,
    [ValidateSet('all','package','installers')][string]$Part = 'all'
)
$ErrorActionPreference = 'Stop'
$source = $PSScriptRoot
$gamePath = (Resolve-Path -LiteralPath $Game).Path
$out = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $BuildDirectory, $out | Out-Null
$work = (Resolve-Path -LiteralPath $BuildDirectory).Path
$package = 'MultiVoid_Experimental_Sync-0.9.60318'
$packageZip = Join-Path $out "$package.zip"
$stamp = [regex]::Match([IO.File]::ReadAllText((Join-Path $source 'ReleaseInfo.cs')), 'ModHash\s*=\s*"([A-F0-9]{64})"')
if (!$stamp.Success) { throw 'Set ReleaseInfo.ModHash to the SHA-256 of the verified b60318 DLL.' }
$expected = $stamp.Groups[1].Value
$dllPath = (Resolve-Path -LiteralPath $Dll).Path
if ((Get-FileHash -LiteralPath $dllPath -Algorithm SHA256).Hash -cne $expected -or
    (Get-Item -LiteralPath $dllPath).VersionInfo.ProductVersion -cne '0.9.0n b60318') {
    throw 'The verified b60318 DLL is missing or changed.'
}

if ($Part -ne 'installers') {
    $reference = $ReferencePackage
    if (!$reference) {
        $reference = Join-Path $work 'MultiVoid_Experimental_Sync-0.9.60317.zip'
        if (!(Test-Path -LiteralPath $reference)) {
            Invoke-WebRequest 'https://github.com/XaxXax228/MultiVoid-Experimental/releases/download/v0.9.60317/MultiVoid_Experimental_Sync-0.9.60317.zip' -OutFile $reference
        }
    }
    if ((Get-FileHash -LiteralPath $reference -Algorithm SHA256).Hash -cne 'A68291E29A6236570A954E93908DBFB1DE459213D7B7F4683BA91410C48CF55F'.ToUpperInvariant()) {
        throw 'The verified Sync package used for notices and the icon has changed.'
    }
    $stage = Join-Path $work ('thunderstore-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path "$stage/mod/dlls" -Force | Out-Null
    Copy-Item -LiteralPath $dllPath -Destination "$stage/mod/dlls/main.dll"
    $original = [IO.Compression.ZipFile]::OpenRead($reference)
    try {
        foreach ($notice in 'LICENSE', 'THIRD-PARTY-NOTICES.md', 'icon.png', 'mod/enabled.txt') {
            [IO.Compression.ZipFileExtensions]::ExtractToFile($original.GetEntry($notice), (Join-Path $stage $notice))
        }
    } finally { $original.Dispose() }
    Copy-Item -LiteralPath (Join-Path $source 'README.md'),(Join-Path $source 'CHANGELOG.md') -Destination $stage
    $manifest = [ordered]@{
        name = 'MultiVoid_Experimental_Sync'
        version_number = '0.9.60318'
        website_url = $ForkUrl
        description = 'Unofficial co-op fork for VotV 0.9.0n. Shared world, signals and equipment. b60318 updates event synchronization. Everyone needs the same build. Original MultiVoid by Pelmentor.'
        dependencies = @('Thunderstore-unreal_shimloader-1.1.7')
    }
    [IO.File]::WriteAllText("$stage/manifest.json", ($manifest | ConvertTo-Json))

    $archive = Join-Path $stage '../package.zip'
    $archive = [IO.Path]::GetFullPath($archive)
    if (Test-Path -LiteralPath $archive) { Remove-Item -LiteralPath $archive }
    [IO.Compression.ZipFile]::CreateFromDirectory($stage, $archive, [IO.Compression.CompressionLevel]::Optimal, $false)
    Copy-Item -LiteralPath $archive -Destination $packageZip -Force
}
$payloadCheck = [IO.Compression.ZipFile]::OpenRead($packageZip)
try {
    $entry = $payloadCheck.GetEntry('mod/dlls/main.dll')
    if ($null -eq $entry) { throw 'The release ZIP has no main.dll.' }
    $stream = $entry.Open()
    try {
        if ([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream)) -cne $expected) {
            throw 'The release ZIP has a different DLL from the verified b60318 build.'
        }
    } finally { $stream.Dispose() }
} finally { $payloadCheck.Dispose() }

if ($Part -eq 'package') { return }

$inputs = Join-Path $work 'Inputs'
New-Item -ItemType Directory -Path $inputs -Force | Out-Null
Copy-Item -LiteralPath $packageZip -Destination "$inputs/Payload.zip" -Force
$baseline = @('VotV.exe', 'VotV/index', 'VotV/Binaries/Win64/VotV-Win64-Shipping.exe', 'VotV/Content/Paks/VotV-WindowsNoEditor.pak')
$gameFiles = @($baseline; foreach ($tree in 'Engine','VotV/Content/AppMerger','VotV/Config') {
    $folder = Join-Path $gamePath $tree
    if (Test-Path -LiteralPath $folder) {
        Get-ChildItem -LiteralPath $folder -File -Recurse | ForEach-Object {
            [IO.Path]::GetRelativePath($gamePath, $_.FullName).Replace('\', '/')
        }
    }
})
[IO.File]::WriteAllLines("$inputs/GameFiles.txt", [string[]]($gameFiles | Sort-Object -Unique))

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'MSVC x64 build tools are required for NativeLaunch.exe.' }
$vc = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$sdkEnv = if ($SdkIncludes -and $SdkLibraries) {
    @"
set "INCLUDE=$SdkIncludes\shared;$SdkIncludes\um;$SdkIncludes\ucrt;%INCLUDE%"
set "LIB=$SdkLibraries\um\x64;$SdkLibraries\ucrt\x64;%LIB%"
"@
} else { '' }
Copy-Item -LiteralPath (Join-Path $source 'NativeLaunch.cpp') -Destination $inputs -Force
$nativeBuild = Join-Path $inputs 'build-native.cmd'
@"
@echo off
call "$vc" >nul
if errorlevel 1 exit /b 1
$sdkEnv
cl /nologo /std:c++20 /utf-8 /O2 /MT /W4 /WX /DNDEBUG /Fe:NativeLaunch.exe NativeLaunch.cpp /link /SUBSYSTEM:WINDOWS /MACHINE:X64 user32.lib shell32.lib
"@ | Set-Content -LiteralPath $nativeBuild -Encoding Ascii
Push-Location -LiteralPath $inputs
try { & cmd.exe /d /c build-native.cmd; if ($LASTEXITCODE) { throw "MSVC exited $LASTEXITCODE" } }
finally { Pop-Location }

$buildSource = Join-Path $work 'SetupSource'
New-Item -ItemType Directory -Path $buildSource -Force | Out-Null
Get-ChildItem -LiteralPath $source -File | Where-Object Extension -In '.cs','.csproj' | Copy-Item -Destination $buildSource -Force
foreach ($rid in 'win-x64','linux-x64') {
    $publish = Join-Path $work "publish-$rid"
    $buildProject = Join-Path $buildSource 'Setup.csproj'
    & dotnet restore $buildProject "-p:RuntimeIdentifier=$rid" "-p:ReleaseInputs=$inputs"
    if ($LASTEXITCODE) { throw "dotnet restore $rid exited $LASTEXITCODE" }
    $runtimeZipPath = Join-Path $inputs "RuntimeNotices-$rid.zip"
    if (Test-Path -LiteralPath $runtimeZipPath) { Remove-Item -LiteralPath $runtimeZipPath }
    $runtimeNotices = [IO.Compression.ZipFile]::Open($runtimeZipPath, [IO.Compression.ZipArchiveMode]::Create)
    try {
        $libraries = if ($rid -eq 'win-x64') { 'microsoft.netcore.app.runtime.win-x64','microsoft.windowsdesktop.app.runtime.win-x64' }
                     else { 'microsoft.netcore.app.runtime.linux-x64' }
        $restoreData = Get-Content -LiteralPath (Join-Path $buildSource 'obj/project.assets.json') -Raw | ConvertFrom-Json
        $packages = @($restoreData.packageFolders.PSObject.Properties.Name)
        foreach ($library in $libraries) {
            $reference = @($restoreData.project.frameworks.PSObject.Properties.Value.downloadDependencies | Where-Object name -eq $library)[0]
            $version = ($reference.version.Trim('[',']') -split ',')[0].Trim()
            $pack = $packages | ForEach-Object {Join-Path $_ "$library/$version"} | Where-Object {Test-Path -LiteralPath $_} | Select-Object -First 1
            foreach ($file in Get-ChildItem -LiteralPath $pack -File | Where-Object Name -Match '^(LICENSE|THIRD.?PARTY.?NOTICES)') {
                [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($runtimeNotices, $file.FullName, "$library-$($file.Name)")
            }
        }
    } finally { $runtimeNotices.Dispose() }
    & dotnet publish $buildProject -c Release -r $rid -o $publish --no-restore "-p:ReleaseInputs=$inputs"
    if ($LASTEXITCODE) { throw "dotnet publish $rid exited $LASTEXITCODE" }
}
Copy-Item -LiteralPath (Join-Path $work 'publish-win-x64/MultiVoid-Experimental-Setup.exe') `
    -Destination (Join-Path $out "$package-windows-x64-setup.exe") -Force

$linux = Join-Path $work 'linux-archive'
New-Item -ItemType Directory -Path $linux -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $work 'publish-linux-x64/MultiVoid-Experimental-Setup') -Destination "$linux/multivoid-installer" -Force
Copy-Item -LiteralPath (Join-Path $source 'README.md') -Destination "$linux/README.md" -Force
$linuxArchive = Join-Path $out "$package-linux-x64.tar.gz"
Add-Type -AssemblyName System.Formats.Tar
$compressed = [IO.Compression.GZipStream]::new([IO.File]::Create($linuxArchive), [IO.Compression.CompressionLevel]::Optimal)
$writer = [System.Formats.Tar.TarWriter]::new($compressed, [System.Formats.Tar.TarEntryFormat]::Ustar, $false)
try {
    foreach ($name in 'multivoid-installer','README.md') {
        $entry = [System.Formats.Tar.UstarTarEntry]::new([System.Formats.Tar.TarEntryType]::RegularFile, $name)
        $entry.Mode = if ($name -eq 'multivoid-installer') { [IO.UnixFileMode]493 } else { [IO.UnixFileMode]420 }
        $entry.DataStream = [IO.File]::OpenRead((Join-Path $linux $name))
        try { $writer.WriteEntry($entry) } finally { $entry.DataStream.Dispose() }
    }
} finally { $writer.Dispose() }

$checksums = foreach ($file in $packageZip, "$out/$package-windows-x64-setup.exe", $linuxArchive) {
    '{0}  {1}' -f (Get-FileHash -LiteralPath $file).Hash.ToLowerInvariant(), (Split-Path -Leaf $file)
}
[IO.File]::WriteAllLines((Join-Path $out 'SHA256SUMS.txt'), [string[]]$checksums)
$checksums
