# Miniport create and extend notification tests

Run from the public repository root in an x64 Visual Studio 2022 developer
PowerShell. Use SDK and WDK 10.0.22621.0 as for the overlay binding tests.
Point `TEMP` at a disposable work directory.

```powershell
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10\Include\10.0.22621.0"
$out = New-Item -ItemType Directory -Force "$env:TEMP\phdskmnt-tests"
foreach ($port in 'STORPORT','SCSIPORT') {
    cl /nologo /W4 /WX /O2 /Gy /Zc:inline /Zc:throwingNew- "/FI$kit\shared\warning.h" `
        /D_AMD64_ /D_NT_TARGET_VERSION=0xA00 /DNTDDI_VERSION=0x0A000000 /D_MSC_PLATFORM_TOOLSET=143 `
        "/external:I$kit\shared" "/external:I$kit\km" /external:W3 "/I$kit\km\crt" `
        "/IUnmanaged Source\phdskmnt\inc" "/DUSE_$port=1" "Unmanaged Source\phdskmnt\tests\create.cpp" `
        "/Fo$out\$port.obj" "/Fe:$out\$port.exe" /link /OPT:REF
    if ($LASTEXITCODE) { throw "Compilation failed for $port" }
    & "$out\$port.exe"
    if ($LASTEXITCODE) { throw "Create test failed for $port" }
}
```

The test includes the real IOCTL dispatch, worker loop and LU creation
code. It substitutes scheduling, port callbacks, LU initialization and
cleanup, and kernel services. The port invalidates the path and buffer on
request completion. On the original driver (`01758139`), the first create
case fails with `Premature BusChangeDetected path=2 allocated=0`.

These checks exercise notification ordering in user mode. They cannot
establish how Windows coalesces scans or reproduce a particular guest's
PnP timing.

## Worker model

- A create has no device yet and goes to the global request queue. An extend
  goes to the queue, lock and event of its device. The test's scheduler makes
  the same selection as `ImScsiScheduleWorkItem`, and the real
  `ImScsiWorkerThread` runs with the matching context. The test fails if an
  extend takes the global queue's lock, if its worker waits on other events
  than its own and the global stop, or if the request is on another queue.
- One schedule holds the request until submission returns, or until a caller
  below DISPATCH_LEVEL waits for it. The other runs the worker to its exit
  before the scheduler returns.
- The global worker is told to stop when its request is done and exits at the
  next empty queue. A device's worker instead continues to its idle wait. The
  first wait consumes the event set by the scheduler. At the second one the
  test signals the device's `StopThread`, as a removal does, and the worker
  cleans up and exits. Cleanup invalidates the device's path, because the
  driver frees the device after that.

Differences from the driver:

- `ImScsiScheduleWorkItem` itself is not compiled into the test. A change of
  its queue selection is not detected here.
- The driver keeps one thread for each queue, from adapter start or device
  creation. The test enters the worker once per request on the submitting
  stack. It covers these fixed orders and no real concurrency.
- Stopping the device after each extend only returns control to the test.
  The real `ImScsiCleanupLU` and the global worker's wait for the device's
  thread before it frees the device are not run.
- Locks are checked for nesting and queue selection only.

## What to verify

- Each build runs 36 create cases. Combine both schedules and explicit plain or
  automatically assigned overlay addresses with normal creation, four
  lifecycle interleavings and four failures. A successful create must cause
  a single bus change on the assigned path before completion. A failed
  create must preserve its own status even if SRB transport succeeded.
- Independent adapter enumeration may find the LU during initialization.
  The test also removes it during startup, removes it reentrantly on the
  create notification, or substitutes another occupant at the same address.
  Removal signals are counted separately. A path notification requests a
  rescan and conveys no reference to a particular LU. Check that the stop
  remains signaled and a replacement and sibling are untouched.
- The shutdown case signals the global worker to stop with the create
  queued. It must drain the request. The simulated port permits teardown
  after completion. No new lock, wait or reference is needed to carry the
  notification past that point. The test substitutes initialization and
  cleanup, including backing handles. It does not run kernel teardown.
- The Storport worker issues the notification after initialization returns
  at PASSIVE_LEVEL, outside the list lock and before returning the SRB.
  [StorPortNotification](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/nf-storport-storportnotification)
  transfers request ownership on completion. Storport drains outstanding
  requests before [ScsiStopAdapter](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/ne-storport-scsi_adapter_control_type).
  An independent scan and a simultaneous stop are still possible.
- An extend request keeps its notification in the submitting thread. On
  Storport the device's worker can complete the SRB first, both when the
  caller waits below DISPATCH_LEVEL and when it cannot wait. Four Storport
  cases combine both schedules with DISPATCH_LEVEL and PASSIVE_LEVEL. Two
  SCSIport cases combine them with DISPATCH_LEVEL. Each checks that the
  notified path is the requested one even after the port has invalidated the
  buffer and the device is gone.
- With `srbioctl.cpp` from `43fba0d8`, three of the Storport cases fail with
  `Extend BusChangeDetected path=255 completed=1` when run one at a time. The
  fourth holds the request at DISPATCH_LEVEL, so the notification precedes
  completion and the buffer is still valid. SCSIport passes with either
  version, because it completes the SRB later from StartIo or the timer.
- For [SCSIport](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/srb/nf-srb-scsiportnotification)
  the worker queues the result. The test drives the same response drain
  used by StartIo and the timer. It must notify after releasing the queue
  lock and before returning the SRB. Two extra controls check that an
  extend IOCTL and a data SRB do not issue create notifications.

The test uses WDK types on x64 for both models. Build the actual legacy
driver with the Windows XP x86 WDK configuration separately. Live PnP,
kernel scheduling and release qualification require separate verification.

## Logical block provisioning tests

Run `& '.\Unmanaged Source\phdskmnt\tests\Test-Provisioning.ps1'` from the
same developer PowerShell. The script compiles the miniport's VPD and
capacity handlers with the WDK headers for both port models. It checks
the response bytes for 512-byte and 4096-byte sectors, including short
READ CAPACITY (16) buffers and unchanged READ CAPACITY (10) geometry.

UNMAP support controls LBPU and LBPME. Neither response promises zero
reads from deallocated blocks. These tests cover capability reporting.
The separate `tools/unmap/test_unmap.py` fixture exercises UNMAP processing.
