# Design rationale and historical investigations

This document preserves context that is easy to miss in a source-only review. It records historical findings and maintainer decisions, not a blanket statement of current support or a ban on redesign. Verify current source, component versions and supported configurations before applying historical conclusions. See [architecture](../ARCHITECTURE.md), [agent instructions](../AGENTS.md) and [contribution guidance](../CONTRIBUTING.md).

## Complete disks, not standalone file systems

AIM presents virtual SCSI disks so Windows can use its native disk, volume and file-system infrastructure. A single partition image is not necessarily a complete disk image; removable-device presentation may help with certain volume-only images. Windows may require writable access for certain file-system states. Ordinary disk mounts retain Windows file-system permissions; alternative file-system emulation is a distinct product feature.

Windows Mount Manager controls automatic drive-letter assignment and directory mount points. Setting a directory mount point does not necessarily remove an existing drive letter; changing global automount policy has system-wide effects. Native BitLocker and VSS behavior depend on Windows and mount mode. The commercial GUI may independently discover shadow copies in an image, so native VSS visibility and GUI listings are different observations.

Preserve correct disk semantics and verify the actual OS and product path rather than implementing a second file system or attributing every Windows behavior to the miniport.

References: [#2](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/2), [#3](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/3), [#15](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/15), [#20](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/20), [#34](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/34), [#62](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/62).

## Nested caching and storage-stack deadlocks

The virtual disk can be backed by an image file on another Windows file system. A cache flush on the mounted disk may wait for backing-image I/O which itself requires the same cache-manager worker to make progress. In older client Windows versions, this caused system-wide deadlocks in certain write-original configurations. The #56 investigation found materially different cache-flush worker behavior beginning with Windows 11 22H2 and in Windows Server editions. It also observed that a managed FileStream position change could trigger a pending write-buffer flush. Do not treat this as an ordinary stream performance problem detached from the storage stack.

Bypassing file-system caching for lower writes in relevant native paths has a correctness rationale, not merely a throughput cost. The native write-temporary implementation is different from write-original mode in this respect. The miniport and the write filter open the overlay file without intermediate buffering and use direct full-cluster I/O, as described in #56. The experimental lazy-write option investigated in #56 introduced backpressure, memory growth, read progress and orderly shutdown concerns. It was not selected for release in that form. The issue was eventually closed as not planned for affected unsupported Windows versions, with a warning for the risky configuration.

Write-overlay mode with DiscUtils in the managed library (`VirtualDiskAccess.ReadWriteOverlay` with `ProviderType.DiscUtils`) is a third implementation, and the conclusion about native write-temporary mode does not apply to it. DiscUtils writes to a differencing image through an ordinary buffered `FileStream`, so these writes go through the file cache like those of managed write-original mode. A deadlock has not been reproduced with differencing images, and has not been ruled out. On systems where `API.IsSingleThreadFileWriteCacheOS` is true, `DevioServiceFactory.GetService` writes a trace warning but does not refuse the mount, because this is a supported use of a public API and the risk has not been established. The warning is only for DiscUtils. Other providers store changes in other ways, and their caching has not been evaluated.

Applications can avoid the question by using native write-temporary mode instead. This takes three steps: open the image read-only, set `DevioServiceBase.WriteOverlayImageName`, and include `DeviceFlags.WriteOverlay` in `AdditionalFlags` or in the flags for `StartServiceThreadAndMount`. The file name alone does not enable it, because `ScsiAdapter` ignores the name without the flag. [NewAimVirtualDisk.cs](../Managed%20Source/Arsenal.ImageMounter.PowerShell/NewAimVirtualDisk.cs), the `--writeoverlay` option in [ConsoleAppImplementation.cs](../Managed%20Source/ArsenalImageMounterService/ConsoleAppImplementation.cs) and the [API example](../Managed%20Source/Command-line-usage-examples.md) show this.

A future redesign is possible, but must establish forward progress under nested cache pressure, bounded memory, ordering/flush semantics, error reporting, and safe teardown. Test relevant OS builds/editions and actual I/O routes. Copying files into a virtual disk and repeatedly duplicating files within it are not necessarily equivalent workloads. Do not infer universal absence of deadlock from a newer OS or one successful benchmark.

References: [#56](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/56), [#64](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/64).

## Concurrency, allocation and component isolation

AWEAlloc's allocation and lifetime synchronization protects storage-management state. The historical #63 discussion explains that ordinary parallel data reads/writes do not require exclusive allocation locks simply because they are writes; changes to the logical backing-file size do require appropriate exclusive synchronization. Verify the actual implementation and protected state, not just names of parameters or variables.

Synchronous completion does not by itself prove cross-thread serialization. In the legacy VhdAccess route discussed in #63, the maintainer identified serialization of requests sent down to AWEAlloc. Do not generalize this property to other paths or newer drivers without evidence. Proxy I/O transport and backing provider parallelism are also distinct; #64 describes existing performance work involving DevioDrv and remaining opportunities in the miniport worker path.

The #63 corruption report initially proposed an AWEAlloc concurrency mechanism, later withdrawn. The affected chain included phdskmnt, legacy VhdAccess and AWEAlloc. Controlled comparisons using an aged/fragmented VHD and directory-index-heavy workload implicated legacy VhdAccess dynamic-block deallocation: an AWEAlloc stale-data fix alone did not prevent the observed failure, while disabling VhdAccess shrinking produced a clean two-hour test. This is strong evidence for the tested configuration, not proof of the complete mechanism or a universal fix. Disabling shrinking was a diagnostic experiment, not a permanent design recommendation. The rewritten VhdAccess was subsequently offered for evaluation; consult the issue for the status of the original reproduction.

Preserve allocation, zero-fill on growth, ownership, logical bounds, consistency of metadata and correct request serialization where required. Shrinking/deallocation may be an intentional feature, especially for memory-backed storage. When changing it, validate reuse, regrowth, failure behavior and relevant concurrency. Isolate components and use realistic metadata workloads rather than declaring success from unrelated random reads and writes.

References: [#63](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/63), [#64](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/64), [VhdAccess rewrite](https://github.com/LTRData/VhdAccess-Rewrite).

## Mounting mode, source integrity and lifecycle

A RAM copy or write overlay is not the original backing image. A virtual disk can be writable while the original is protected. Conversely, a read-only label or Windows policy display is not sufficient proof of actual write protection. Validate I/O results and unchanged original contents using disposable fixtures.

Choose the provider for the actual format and ensure the underlying source is in a consistent state. Simultaneous external modification of a backing physical disk or image can invalidate assumptions made by the mounted virtual disk. A file marked for deletion may not be reopenable to query its live size; a cached directory listing is not necessarily a reliable allocation measurement.

A differencing image only has the changes, so every image in the chain below it must stay unchanged for as long as it is needed. Before the managed library reuses a differencing image, it verifies that the immediate parent is the requested image and that the identifiers match. This shows that the images belong together, not that the contents are unchanged. Writing to a VHD or VHDX parent can leave its identifier as it was, and is then not detected. A changed immediate VMDK parent with a new content identifier is rejected, but changes further down in a VMDK chain are not reliably detected. The verification opens the file read-only, and the file is then opened again for writing, so another program could replace it in between.

Orderly shutdown must coordinate the file system, virtual disk, backing service/process and pending writes as applicable. Dismount initiation alone does not establish that all pending data has reached the backing store. Distinguish successful lower I/O, logical zeroing, physical reclamation and durable completion; propagate errors according to the actual storage protocol. Verify error paths and partial progress rather than silently reporting success.

References: [#32](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/32), [#45](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/45), [#47](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/47), [#56](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/56), [PR #69](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/pull/69) (proposed file-backed UNMAP error propagation; see PR status and scope).

## API and build compatibility

Issue #35 began with AI-generated native APIs and PowerShell commands that did not exist. Use the actual [native API declarations](../Unmanaged%20Source/aimapi/aimapi.h), [shared definitions](../Unmanaged%20Source/phdskmnt/inc/common.h), [working native client](../Unmanaged%20Source/aim_ll/aimcmd.cpp), managed sources and CLI parsers. Check dependencies, signatures, calling convention, native path conventions and error handling; compile examples when practical.

Issue #48 explains the historical use of a small .NET Framework bootstrap application to find and start an architecture-appropriate modern .NET runtime. An apparently redundant dependency may be required by distribution or bootstrap behavior. Issue #50 distinguishes optional API-documentation tooling from necessary build dependencies and illustrates dependency-version mismatches. Follow the actual project configurations and [build instructions](../BUILD.md), not historical framework-version references alone.

Issue #11 also demonstrates that even when adapter identification is expected to work, interoperability evidence can reveal a needed improvement. Verify the contract and actual device behavior rather than dismissing the report based on intended behavior.

References: [#11](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/11), [#35](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/35), [#48](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/48), [#50](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/50).

## Public repository, external components and distribution

The public source tree is not the entire commercial product. Issue #66 clarified that binaries built from the public repository sources were not obfuscated, while certain closed-source product binaries were. Identify the exact artifact and relevant release rather than attributing properties of one binary to another. Code signing, reproducibility, source availability and antivirus classification are distinct questions. A signature alone does not prove correctness, and an antivirus detection alone does not establish a source defect. False-positive investigations belong with the detecting vendor, with technical cooperation as appropriate.

Licensing and third-party distribution obligations remain important. Issue #19 resulted in improved third-party notices and distribution documentation. Do not reinterpret licensing, change signing or distribution policy, or commit the organization to a new policy without authorization. Direct commercial questions to Arsenal Recon, while keeping concrete technical evidence and interoperability issues welcome.

References: [#9](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/9), [#19](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/19), [#66](https://github.com/ArsenalRecon/Arsenal-Image-Mounter/issues/66), [README](../README.md), [third-party licenses](../Third-Party-Licenses).

## Evidence before conclusions

Issues #63 and #64 demonstrate that valid observations can be accompanied by incorrect mechanisms or unsafe recommendations. The #64 maintainer follow-up describes a staged assessment against source and Windows documentation, independent challenge, and subsequent reconciliation with historical rationale. It explicitly distinguishes static analysis from runtime verification. Agreement across AI-generated reports is not proof.

Classify findings, identify the real execution path and invariant, and design tests that can disprove the hypothesis. For driver changes, separate modeled tests and compilation from native runtime results. Preserve evidence limits rather than converting plausible explanations into confirmed diagnoses. See the [technical report format](../CONTRIBUTING.md#technical-reports-and-ai-assisted-contributions).
