# Building MultiVoid Experimental Sync b60318

The Windows x64 build produces `main.dll` for Voices of the Void 0.9.0n. The game target is in `src/votv-coop/CMakeLists.txt` and the network protocol is in `src/votv-coop/include/coop/net/protocol.h`.

## Toolchain

The release build used MSVC 14.51.36231, the Windows SDK 10.0.26100.0, CMake 4.2.3, Ninja, and vcpkg at commit `9b965a116838c6cdcd36bca60d1b81b030c8ab8d`. Install Visual Studio's x64 C++ desktop tools with the Windows SDK. Run the following in an x64 Developer PowerShell with Git, CMake, Ninja, and Python on PATH.

## Get the source and build dependencies

```powershell
git clone --recurse-submodules https://github.com/XaxXax228/MultiVoid-Experimental.git
cd MultiVoid-Experimental
git clone https://github.com/microsoft/vcpkg.git ../vcpkg
git -C ../vcpkg checkout 9b965a116838c6cdcd36bca60d1b81b030c8ab8d
& ../vcpkg/bootstrap-vcpkg.bat -disableMetrics
```

For an existing checkout, run `git submodule update --init --recursive` from the repository root. GameNetworkingSockets uses nested submodules for WebRTC and its dependencies.

## Compile the DLL

```powershell
$toolchain = (Resolve-Path ../vcpkg/scripts/buildsystems/vcpkg.cmake).Path
$triplets = (Resolve-Path cmake/triplets).Path
cmake -S src/votv-coop -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain" "-DVCPKG_OVERLAY_TRIPLETS=$triplets" `
    -DVCPKG_TARGET_TRIPLET=x64-windows-static -DVCPKG_HOST_TRIPLET=x64-windows-static `
    -DVCPKG_MANIFEST_MODE=ON
cmake --build build --target votv-coop
(Get-Item build/main.dll).VersionInfo.ProductVersion
```

The version should read `0.9.0n b60318`. Installation instructions and the checksum of the distributed DLL are on the [release page](https://github.com/XaxXax228/MultiVoid-Experimental/releases/tag/v0.9.60318).

## Package the release

The release script builds the Thunderstore ZIP and embeds that ZIP in the Windows and Linux x64 installers. Run it in PowerShell 7 with the .NET 10 SDK, MSVC x64 tools, and the 0.9.0n game directory available.

```powershell
./packaging/Build-Release.ps1 -Game $Game -BuildDirectory $Work -Dll $ReleaseDll
```

Artifacts and SHA-256 checksums are written under `$Work/Artifacts`. For an offline build, pass the published 0.9.60317 Thunderstore ZIP to `-ReferencePackage`. The builder verifies its SHA-256 before copying the icon and notices. Set `ReleaseInfo.ModHash` to the verified release DLL hash when preparing a new release.