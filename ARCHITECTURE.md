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
| [awealloc](Unmanaged%20Source/awealloc) | Auxiliary physical-memory backing driver. |
| [deviodrv](Unmanaged%20Source/deviodrv), [deviosvc](Unmanaged%20Source/deviosvc) | Auxiliary proxy I/O components. |
| [Arsenal.ImageMounter](Managed%20Source/Arsenal.ImageMounter) | Managed API, image and provider integration. |
| [Arsenal.ImageMounter.Native](Managed%20Source/Arsenal.ImageMounter.Native) | Native support package. |
| [Managed Source](Managed%20Source) | GUI, service, PowerShell, setup and test consumers alongside the managed libraries. |
| [DriverSetup](DriverSetup), [API](API) | Distribution artifacts and API information, not replacements for source. |

DiscUtils and other format libraries supply image access; keep format-specific interpretation separate from Windows storage emulation. The managed library also depends on LTRData utility packages. Match shared native headers and managed interop layouts across architectures and maintain explicit resource ownership, cancellation and cleanup across layers.

Forensic source integrity is a central requirement: read-only access and write filtering must not silently mutate original images. Backing storage and virtual disk geometry are distinct; report actual supported capabilities and completion status. Test driver behavior separately from portable image operations.

See [Directory_structure.md](Directory_structure.md) for additional historical/distribution context and [BUILD.md](BUILD.md) for current build entry points.
