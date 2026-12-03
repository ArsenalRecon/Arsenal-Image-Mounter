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

## Managed source

Use the .NET 11 SDK (and .NET 10 SDK/runtime where required), with Visual Studio/MSBuild support for Windows desktop and the .NET Framework 4.8 targeting pack. The [managed shared properties](Managed%20Source/Directory.Build.props) define defaults of net48, netstandard2.1, net10.0 and net11.0; individual projects may override them. Open [ArsenalImageMounter.slnx](Managed%20Source/ArsenalImageMounter.slnx) using a toolchain that understands SLNX. Documentation-generation projects may require additional tools.

For a focused managed API build from the root:

```bat
dotnet restore "Managed Source\Arsenal.ImageMounter\Arsenal.ImageMounter.csproj"
dotnet build "Managed Source\Arsenal.ImageMounter\Arsenal.ImageMounter.csproj" -c Release --no-restore
```

The API project restores DiscUtils and native support packages from NuGet. Ensure local native binaries/packages match the source being tested when changing interop. The solution includes setup tools, Windows GUI/service components and TestProject; use a Windows build host for these. Portable managed compilation does not imply driver or mount support on other platforms.

## Verification and release

Exercise affected components using disposable images and isolated Windows test VMs; record OS, architecture, toolchain, driver version and actual scenario results. Include relevant read-only, writable, error/cleanup and lifecycle cases. A build does not verify installed driver behavior or production signing. Use Driver Verifier where appropriate in a dedicated test VM.

Release builds and packaged driver distributions are distinct from local development builds. The [historical driver distribution notes](Unmanaged%20Source/phdskmnt/readme.txt) describe the separate signing, packaging and distribution steps; they are not instructions to publish a development build. Do not run release/upload scripts or alter signing policy as part of ordinary development. Follow maintainer-approved procedures for signed releases. See [directory structure](Directory_structure.md) and [third-party dependencies](Third-party-dependencies.txt).
