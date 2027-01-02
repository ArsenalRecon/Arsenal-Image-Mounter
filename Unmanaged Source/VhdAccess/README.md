# VhdAccess

VhdAccess exposes the logical bytes of classic fixed, dynamic and differencing VHD images through `\Device\VhdAccess`. The AIM miniport presents the virtual SCSI disk. The VhdAccess driver owns the VHD format, parent relationships, backing file operations and private RAM composition. The driver has no link dependency on the miniport or AWEAlloc.

## Source and build

The independent implementation comes from Olof Lagerkvist's `LTRData/VhdAccess-Rewrite`, revision `2f7d0cc649eb6c337b636bf24ef94ebba66d4942`. The [project](VhdAccess.vcxproj) lists the 66 production files identified by the upstream migration inventory. The C sources, headers and version resource retain their upstream contents. No legacy VhdAccess implementation or prebuilt driver is an input. See the [repository licensing terms](../../LICENSE.md).

Use a Visual Studio 2022 developer PowerShell with MSVC v143, the x64 and ARM64 C++ tools and matching Windows SDK and WDK 10.0.26100.0 installed in the Windows Kits directory. Run from this directory.

```powershell
foreach ($arch in 'x64', 'ARM64') {
    msbuild .\VhdAccess.vcxproj /t:Rebuild /p:Configuration=Release "/p:Platform=$arch" /m "/bl:VhdAccess-$arch.binlog"
    if ($LASTEXITCODE) { throw "VhdAccess build failed for $arch" }
    .\Test-VhdAccessBuild.ps1 -Platform $arch
    dumpbin /headers /imports /loadconfig ".\build\$arch\Release\VhdAccess.sys"
    if ($LASTEXITCODE) { throw "VhdAccess inspection failed for $arch" }
}
```

The solution configurations `Release` and `Win8.1 Release` select the project for x64 and ARM64. Outputs stay under `build\<platform>\Release`. The project uses the v143 compile and link targets with explicit kernel headers, libraries and native driver flags. The generic project type keeps driver packaging and deployment out of this build. Preserve plain `/DRIVER` for the non-PnP service and its SCM stop path. Keep the kernel CRT first among toolchain headers, the security-cookie entry point and the load configuration. ARM64 also needs the SDK's `arm64rt.lib`.

`msbld.cmd` builds both architectures in its `Win8.1 Release` passes. Afterwards run `bldfre.cmd` and `bldchk.cmd` in this directory, as for the other drivers, to sign both drivers and copy the SYS and PDB to the staging directories. The x64 files go to `Win8` and `Win8.1` and the ARM64 files to `Win8.1`. There is no Debug build, so `bldchk.cmd` stages the Release driver. They sign the files in `build` with the command used by the other driver scripts and stage nothing if signing fails. Build the project directly to avoid requiring the older toolsets used by other solution projects. [VhdAccess.props](VhdAccess.props) shares the two configurations' settings. The additional forced include [BuildProfile.h](BuildProfile.h) checks the compiler, kernel mode, architecture and downlevel definitions without changing the 66 imported files.

The Windows 7 and Windows Server 2008 R2 package retains the other AIM drivers and omits VhdAccess. This packaging change does not uninstall a previously installed service. Test the signed x64 package separately on clean Windows 8 and 8.1 VMs. The solution configuration name and the presence of the files in a package do not establish runtime compatibility.

The [verification script](Test-VhdAccessBuild.ps1) runs separately on Windows with PowerShell 5.1 or later. It reads the unsigned SYS, native PDB and linker map for one build and throws on failure. Run it before `bldfre.cmd` or `bldchk.cmd`, because it rejects a signed file. Use `-OutputDirectory` for a custom output path. It checks the PE machine and flags, native subsystem version, mapped GS entry and cookie addresses, kernel import providers and known downlevel exclusions, version strings, original filename, checksum and SYS/PDB GUID and age. It reports the SYS hash. It uses Windows ImageHlp and DbgHelp locally and never loads the driver.

Review the binary log, DUMPBIN output and version resource before package integration. The project uses installed tools. It does not reproduce the standalone builder's package hashes, object symbol audits or full per-symbol import check.

- Confirm PE32+, target machine, native subsystem 10.00, a driver checksum, no WDM or uniprocessor-only flag, GS load configuration and the CodeView GUID and age against the PDB. Verify the file and product version 3.0.0.0, driver resource type and original name `VhdAccess.sys`.
- Check imports against the intended Windows versions. The upstream downlevel check used build 17763 independently of the declaration target `NTDDI_WIN10_VB`. Reject imports of `ExAllocatePool2`, `ExAllocatePool3`, `MmGetPhysicalMemoryRangesEx2` and, on x64, `KeInitializeSpinLock`. Preserve the compatibility definitions and early `ExInitializeDriverRuntime(0)`.
- Compare the actual compiler, RC and linker command lines with the project settings when changing toolchains. The upstream isolated build used MSVC 14.44.35207 and kit packages 10.0.26100.6584. Its verification predates this MSBuild integration.

## Storage contracts

- The format uses 512-byte logical sectors and a maximum virtual capacity of 2040 GiB. Validate the footer, dynamic header, BAT, bitmaps, layout and resource budgets before publishing a handle. The internal transfer limit is 1 MiB. Preserve initialized byte counts and the first error across chunks, cancellation, cleanup and rundown.
- A differencing read resolves missing sectors through the retained parent chain. Only the selected leaf is writable. Never expose parent bytes by clearing an overriding child sector that must read as zero. Bind parents by held object identity and validated metadata. Paths and timestamps alone cannot establish identity. The driver permits at most eight parent links. Compatible read-only leaves and ancestors may use UNC paths. Writable host leaves and private RAM sources must be local.
- A successful logical ZERO can leave physical storage allocated. Automatic reclamation is enabled for eligible standalone dynamic NTFS images. A nonzero service DWORD `Parameters\DisableAutomaticHostReclamation` disables the host reclamation worker at startup. Ordinary initialized writes still require stable input. Changes to retirement and compaction must preserve the ordering of data, bitmap, allocation table and footer updates through faults and reopen.
- The private RAM route uses AWEAlloc at runtime. It preloads a private copy and charges a RAM budget. Flushes on that copy do not persist changes to the original VHD. Test shrink, regrowth, zero-fill and quota failure separately from host-file reclamation.
- Two qualification headers are required by the ordinary include graph. The private control implementation, experimental builds, diagnostic binaries and campaign tooling remain outside this project.

## Regression tests

From this directory run `bash tests/run.sh` on a Unix host with a C11 compiler, Bash, ar and Python 3. The six existing Python generators extract probes directly from these driver sources in a temporary directory. They are only used by the host tests. Set `SANITIZE=1` for AddressSanitizer and UndefinedBehaviorSanitizer with a compatible compiler.

The suite covers metadata, fixed and sparse writes, chain resolution, compaction, RAM accounting, request handling and the ordinary automatic reclamation worker. The compaction test reopens through the production chain reader using one parent link. This replaces the upstream test helper's dependency on a standalone user-mode reader. The tests use modeled storage and OS calls.

The runner executes 125 cases. It runs the same 12 logical ZERO and eight private RAM compaction cases with automatic HOST reclamation off and on. The AIM profile also exercises seven HOST cases. The modeled RAM leaf must clear the NTFS properties inherited from the fixture's file opener so that writes use the private RAM path in both profiles.

The separate [Windows NTFS experiment](tests/integration/ntfs_parent_invariants.c) creates disposable files below the current temporary directory. Compile with `cl /W4 /std:c11 tests\integration\ntfs_parent_invariants.c` from a developer prompt and run on disposable local NTFS storage. It observes file identity and sharing independently of the driver.

For installed-driver verification use an isolated Windows VM, disposable images and matching symbols. Record loaded versions and hashes. Exercise service start and stop, direct and AIM mounts, read-only source preservation, writable detach and reopen, parent identity, logical ZERO, reclamation and private RAM lifetime under Driver Verifier. Keep signed package evidence separate from source and host-test results.
