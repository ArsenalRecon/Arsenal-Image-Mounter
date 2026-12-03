# Arsenal Image Mounter agent instructions

Read [ARCHITECTURE.md](ARCHITECTURE.md), [BUILD.md](BUILD.md) and [CONTRIBUTING.md](CONTRIBUTING.md). The project exposes complete virtual disks through Windows storage infrastructure, with managed and native APIs and multiple backing providers.

- Preserve boundaries between kernel drivers, native APIs, user-mode providers, managed libraries and applications. Inspect shared headers and matching managed interop definitions together; preserve ABI, packing, architecture and IOCTL contracts.
- Consult applicable WDK/Storport documentation and storage specifications for changes to protocol behavior. Record relevant requirements and review the implementation against them independently.
- Preserve read-only and write-protection guarantees, source-image integrity, sector geometry, I/O ordering and truthful status/error propagation. Verify bounds, cancellation, ownership, synchronization, teardown and resource cleanup.
- Keep supported configurations and conditional compatibility paths; do not infer runtime support from compilation. Avoid broad refactoring or dependency changes without a concrete reason.
- Use disposable images and isolated test VMs for driver work. Distinguish compilation, user-mode checks, driver runtime tests and release qualification; record actual results, skipped platforms and known limitations.
- Follow the contribution and licensing requirements in [README.md](README.md) and [LICENSE.md](LICENSE.md). Do not change production signing, packaging, versioning, licensing or release procedures, or merge PRs, without explicit authorization.
