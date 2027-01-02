# Arsenal Image Mounter architecture

Arsenal Image Mounter presents disk images as complete Windows disks through a virtual SCSI adapter implemented with a Storport miniport. Windows disk and volume infrastructure therefore sees disks rather than only standalone virtual partitions.

```text
Windows storage stack
    <-> virtual SCSI miniport
        <-> selected backing provider / proxy
            <-> disk image, memory or other backing storage
```

The managed and native APIs control virtual disk creation, configuration and removal. Not every backing mode traverses a user-mode proxy.

| Area | Responsibility |
| --- | --- |
| [phdskmnt](Unmanaged%20Source/phdskmnt) | Virtual SCSI miniport and device I/O handling. |
| [aimapi](Unmanaged%20Source/aimapi), [aim_ll](Unmanaged%20Source/aim_ll) | Native control API and command-line client. |
| [aimwrfltr](Unmanaged%20Source/aimwrfltr) | Auxiliary write-filter driver. |
| [VhdAccess](Unmanaged%20Source/VhdAccess) | Native classic VHD image access, parent chains and private RAM composition. |
| [awealloc](Unmanaged%20Source/awealloc) | Auxiliary physical-memory backing driver. |
| [deviodrv](Unmanaged%20Source/deviodrv), [deviosvc](Unmanaged%20Source/deviosvc) | Auxiliary proxy I/O components. |
| [Arsenal.ImageMounter](Managed%20Source/Arsenal.ImageMounter) | Managed API, image and provider integration. |
| [Arsenal.ImageMounter.Native](Managed%20Source/Arsenal.ImageMounter.Native) | Native support package. |
| [Managed Source](Managed%20Source) | GUI, service, PowerShell, setup and test consumers alongside the managed libraries. |
| [DriverSetup](DriverSetup), [API](API) | Distribution artifacts and API information, not replacements for source. |

DiscUtils and other format libraries supply image access; keep format-specific interpretation separate from Windows storage emulation. The managed library also depends on LTRData utility packages. Match shared native headers and managed interop layouts across architectures and maintain explicit resource ownership, cancellation and cleanup across layers.

Forensic source integrity is a central requirement: read-only access and write filtering must not silently mutate original images. Backing storage and virtual disk geometry are distinct; report actual supported capabilities and completion status. Test driver behavior separately from portable image operations.

See [Directory_structure.md](Directory_structure.md) for additional historical/distribution context and [BUILD.md](BUILD.md) for current build entry points.

## Ownership boundaries

A virtual disk is not an emulated file system. For ordinary disk mounts, Windows owns partition discovery, volume recognition, native file-system access checks, drive-letter and mount-point assignment, BitLocker and native VSS behavior. AIM must provide the appropriate disk semantics and may manage or interact with these facilities, but does not replace their implementation. Commercial alternative file-system and shadow-copy access features can follow a different path; do not generalize those features to ordinary disk mounts or the public API.

The public repository contains the open-source components, including the managed CLI implementation in [ArsenalImageMounterService](Managed%20Source/ArsenalImageMounterService) and the native CLI. The complete commercial GUI and certain Professional Mode components (including aim_pro) are not all available as source here. Example GUI applications in the source tree are not the complete commercial application. Distribution artifacts may include components maintained separately. The [VhdAccess project](Unmanaged%20Source/VhdAccess/README.md) contains the independent rewrite. Check the service binary and the package for each architecture before applying its behavior to an installed system.

## I/O routes and mounting semantics

The control path (API and CLI) is distinct from the data path. These are illustrative logical routes, not exhaustive stack diagrams:

| Route or mode | Important distinction |
| --- | --- |
| Direct native file/device I/O | Miniport requests reach native backing objects; not all requests pass through a managed image provider. |
| Proxy I/O | Devio transports requests to the selected backing service/provider. Transport concurrency and provider concurrency are separate contracts. |
| RAM-backed disk | AWEAlloc may provide backing storage; a VHD-based RAM disk can additionally traverse VhdAccess. A RAM copy is not the original file. |
| Write-original | Updates the underlying image/device subject to the selected provider and OS behavior. |
| Read-only | The actual write path must reject writes; UI or policy labels alone are not proof. |
| Write-temporary / overlay | Virtual-disk writes can succeed without modifying the original image, by updating separate backing storage. The overlay file of the driver and the differencing images of the managed library are separate implementations with [different caching](docs/DESIGN-RATIONALE.md#nested-caching-and-storage-stack-deadlocks). Verify the actual overlay route. |

AWEAlloc manages memory-backed storage and allocation lifetime; it does not interpret NTFS or VHD metadata. VhdAccess interprets VHD backing storage in the native route; the miniport presents SCSI disks rather than parsing every image format. Managed image libraries interpret the formats they support. Driver setup does not include VhdAccess on all Windows versions and architectures. Without it, the managed library opens VHD images with its own provider, and RAM disks based on a VHD image are not available. In `DevioServiceFactory`, `ProviderType.DiscUtils` gives the contents of an image and can use VhdAccess, while `ProviderType.None` gives the file itself as a raw disk. A missing driver does not move write-original access to the managed provider on systems with a known [write-cache deadlock risk](docs/DESIGN-RATIONALE.md#nested-caching-and-storage-stack-deadlocks). Requests may traverse more than one of these components, and caching, geometry, completion and durability must be assessed end to end.

When diagnosing corruption, identify the affected layer and reproduce with the same mounting configuration and workload. When practical, substitute or bypass one component at a time. When diagnosing an apparently missing Windows feature, first distinguish native OS behavior, presentation/metadata in the client, and commercial functionality outside the public source tree.

See [design rationale and historical investigations](docs/DESIGN-RATIONALE.md) for caching, synchronization, mount semantics and responsibility examples.
