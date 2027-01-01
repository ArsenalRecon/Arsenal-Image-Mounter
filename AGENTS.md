# Arsenal Image Mounter agent instructions

Read [ARCHITECTURE.md](ARCHITECTURE.md), [BUILD.md](BUILD.md) and [CONTRIBUTING.md](CONTRIBUTING.md). The project exposes complete virtual disks through Windows storage infrastructure, with managed and native APIs and multiple backing providers.

- Preserve boundaries between kernel drivers, native APIs, user-mode providers, managed libraries and applications. Inspect shared headers and matching managed interop definitions together; preserve ABI, packing, architecture and IOCTL contracts.
- Consult applicable WDK/Storport documentation and storage specifications for changes to protocol behavior. Record relevant requirements and review the implementation against them independently.
- Preserve read-only and write-protection guarantees, source-image integrity, sector geometry, I/O ordering and truthful status/error propagation. Verify bounds, cancellation, ownership, synchronization, teardown and resource cleanup.
- Keep supported configurations and conditional compatibility paths; do not infer runtime support from compilation. Avoid broad refactoring or dependency changes without a concrete reason.
- Use disposable images and isolated test VMs for driver work. Distinguish compilation, user-mode checks, driver runtime tests and release qualification; record actual results, skipped platforms and known limitations.
- Follow the contribution and licensing requirements in [README.md](README.md) and [LICENSE.md](LICENSE.md). Do not change production signing, packaging, versioning, licensing or release procedures, or merge PRs, without explicit authorization.

## Retired MountTool sample

Keep [MountTool](Managed%20Source/ArsenalImageMounterMountTool) as a historical API example outside the managed solution and release packages. Skip routine modernization, feature requests and compatibility work for this sample. Report serious correctness or data-preservation issues and keep any fixes narrowly scoped.

This retirement applies only to the sample. Continue reviewing the shared libraries, drivers and setup tools on their own merits. Keep [GUI Setup](Managed%20Source/ArsenalImageMounterGUISetup) buildable without the sample directory.

## Repository-specific analysis and review

Before reporting a defect, proposing an optimization, or changing established behavior:

- Read [design rationale](docs/DESIGN-RATIONALE.md) and relevant issue history. An unusual implementation may preserve a compatibility, cache, lifetime, forensic or correctness requirement; it is not automatically a defect. Historical decisions are not prohibitions on improvement, but explain the constraints that a replacement must satisfy.
- Establish the source revision, installed binary/package version, OS build and edition, architecture, mount mode, provider, backing storage, and actual driver chain relevant to the claim. Do not equate the current public source with every shipped binary.
- Trace callers, callees, locks and their protected state, request lifetime and completion, and the actual OS contracts. Distinguish synchronous completion from serialization across callers; do not infer lock semantics from parameter names.
- Distinguish direct file/device and proxy I/O, native and managed clients, and read-only, write-original, write-overlay and RAM-backed modes. Review equivalent paths for consistency where their contracts match; document intentional differences rather than imposing identical implementation.
- Verify API names, signatures, flags, command-line options and examples against declarations, actual parsers and existing working clients (for example [aimcmd.cpp](Unmanaged%20Source/aim_ll/aimcmd.cpp)). Do not invent interfaces, modules or supported combinations.
- Identify who owns the behavior before assigning responsibility. Windows, backing providers, filter drivers and closed-source product components may be involved. A failure while AIM is in use does not establish an AIM defect; a dependency boundary also does not rule out an AIM interoperability defect.

For substantive technical findings, use the evidence requirements in [CONTRIBUTING.md](CONTRIBUTING.md#technical-reports-and-ai-assisted-contributions). Agreement between AI-generated reports is not independent verification. Separate a confirmed source defect, an observed runtime symptom, a suspected mechanism, a performance hypothesis and a proposed remedy. A valid finding does not establish that its proposed remedy is safe.

## Implementation and validation

- For driver changes, verify applicable IRQL, execution context, pending/completed I/O, request and buffer ownership, lock ordering, cancellation, rundown and exactly-once completion. For SCSI changes, check applicable SPC/SBC and WDK/Storport contracts, including capability reporting, sense/status and transfer lengths.
- Preserve ordering, flush and durability contracts, source-image integrity and backing-store allocation semantics. Check partial failures, zero-length/boundary requests, resource exhaustion, concurrency and teardown where relevant. Do not enable nested cached writes or introduce unbounded queues as a generic optimization; establish deadlock freedom, backpressure and shutdown behavior.
- Add focused regression tests for changed behavior, including negative and boundary cases, and where practical show that the test detects the original failure. Use realistic storage workloads when a synthetic test does not exercise the same path.
- Follow [.editorconfig](.editorconfig) and existing conventions, including applicable XML documentation, naming and nullability requirements. Do not introduce new compiler/analyzer warnings in implementation or test code; do not suppress diagnostics merely to hide inconsistencies.
- Follow [BUILD.md](BUILD.md#verification-and-release). Do not claim runtime compatibility, performance gains, corruption resolution or release qualification from static review, successful compilation or modeled tests alone. Report the scope of actual evidence and remaining validation.
