# Building Arsenal Image Mounter

The repository contains separate native and managed solutions. The project files, imported property sheets and selected configurations determine actual toolchain and target requirements; historical instructions are not a guarantee of modern build compatibility.

## Native source (Windows)

Open [ArsenalImageMounter.sln](Unmanaged%20Source/ArsenalImageMounter.sln) under Visual Studio with C++ tools, the required Windows SDK and WDK integration. The native projects retain configurations targeting older Windows versions, including WDK 8.1 and WDK 10 driver toolsets. For example, the [miniport project](Unmanaged%20Source/phdskmnt/phdskmnt.vcxproj) specifies Windows SDK 10.0.22621.0 and toolsets that vary by configuration. Choose a matching toolchain and platform, not a blanket retarget of the solution.

From a matching Visual Studio Developer Command Prompt, an example configuration is:

```bat
msbuild "Unmanaged Source\ArsenalImageMounter.sln" /m /p:Configuration="Win8.1 Release" /p:Platform=x64
```

The solution also lists Win32, ARM and ARM64 configurations; check project mappings and required SDKs before selecting them. For only user-mode components, build the relevant project instead of requiring a driver build.

The earlier [How-to-build.md](How-to-build.md) documented Visual Studio 2017–2022 and WDK 7.0 build.exe support. WDK 7 source/build files remain relevant to some historical configurations; do not assume the old build instructions work unchanged with current SDKs, architectures or distribution tooling.

### VhdAccess

The [VhdAccess project](Unmanaged%20Source/VhdAccess/README.md) builds an unsigned native driver with v143 and matching SDK and WDK 10.0.26100.0 headers and libraries. Select `Release|x64` or `Release|ARM64` for this project. `msbld.cmd` builds both through the `Win8.1 Release` configuration, and the project's `bldfre.cmd` and `bldchk.cmd` sign and stage the results. The project directory contains the separate build, host-test and binary verification instructions.

## Managed source

Use the .NET 11 SDK (and .NET 10 SDK/runtime where required), with Visual Studio/MSBuild support for Windows desktop and the .NET Framework 4.8 targeting pack. The [managed shared properties](Managed%20Source/Directory.Build.props) define defaults of net48, netstandard2.1, net10.0 and net11.0; individual projects may override them. Open [ArsenalImageMounter.slnx](Managed%20Source/ArsenalImageMounter.slnx) using a toolchain that understands SLNX. Documentation-generation projects may require additional tools.

For a focused managed API build from the root:

```bat
dotnet restore "Managed Source\Arsenal.ImageMounter\Arsenal.ImageMounter.csproj"
dotnet build "Managed Source\Arsenal.ImageMounter\Arsenal.ImageMounter.csproj" -c Release --no-restore
```

The API project restores DiscUtils and native support packages from NuGet. Ensure local native binaries/packages match the source being tested when changing interop. The solution includes setup tools, Windows GUI/service components and TestProject; use a Windows build host for these. Portable managed compilation does not imply driver or mount support on other platforms.

The managed solution excludes the retired [MountTool sample](Managed%20Source/ArsenalImageMounterMountTool). [GUI Setup](Managed%20Source/ArsenalImageMounterGUISetup) embeds its own `EULA.txt` and the driver archive from `DriverSetup`. To check the setup project independently, run the following from the repository root.

```bat
dotnet build "Managed Source\ArsenalImageMounterGUISetup\ArsenalImageMounterGUISetup.vbproj" -c Release
```

## Verification and release

Exercise affected components using disposable images and isolated Windows test VMs; record OS, architecture, toolchain, driver version and actual scenario results. Include relevant read-only, writable, error/cleanup and lifecycle cases. A build does not verify installed driver behavior or production signing. Use Driver Verifier where appropriate in a dedicated test VM.

Release builds and packaged driver distributions are distinct from local development builds. The [historical driver distribution notes](Unmanaged%20Source/phdskmnt/readme.txt) describe the separate signing, packaging and distribution steps; they are not instructions to publish a development build. Do not run release/upload scripts or alter signing policy as part of ordinary development. Follow maintainer-approved procedures for signed releases. See [directory structure](Directory_structure.md) and [third-party dependencies](Third-party-dependencies.txt).

### Validation evidence and code quality

For each change, identify the tested source revision and build configuration, relevant toolchain versions, architecture and installed driver/package identity. Where applicable, record the exact mount route, provider, mode, backing medium, Windows build/edition and workload. A passing test for one route or OS does not qualify others.

Use focused regression tests with relevant positive and negative cases; for correctness fixes, demonstrate that the test detects the original defect where practical. Exercise relevant partial failures, cancellation, cleanup, flush/order and lifecycle behavior. For performance claims, compare representative workloads and configurations while preserving correctness. Do not substitute generic file read/write tests for a workload that depends on file-system metadata operations or cache pressure.

Distinguish source review, modeled/mock tests, managed/native user-mode tests, WDK compile/link, isolated runtime tests, Driver Verifier runs and signed release qualification. Record actual commands/results, skipped tests, pre-existing failures and outstanding runtime work. Verify that tested binaries correspond to the intended source and symbols when applicable.

Respect [.editorconfig](.editorconfig) and the selected project settings. Review compiler/analyzer output for new warnings, including XML documentation and nullable-reference diagnostics in code and tests. Do not retarget projects, remove supported configurations or suppress diagnostics simply to make a local build pass. See [design rationale](docs/DESIGN-RATIONALE.md) for examples of route- and version-specific validation.
