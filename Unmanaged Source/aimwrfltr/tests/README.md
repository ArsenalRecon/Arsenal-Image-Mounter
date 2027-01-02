# Write filter metadata and preparation regressions

Run from the public repository root in an x64 Visual Studio developer
PowerShell with the Windows 10 WDK installed. Use a disposable output
directory. The example uses SDK and WDK 10.0.26100.0.

```powershell
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10\Include\10.0.26100.0"
$out = New-Item -ItemType Directory -Force "$env:TEMP\aimwrfltr-tests"
cl /nologo /W4 /WX /O2 /Zc:inline /D_AMD64_ /D_NT_TARGET_VERSION=0xA00 /DNTDDI_VERSION=0x0A000000 `
    "/I$kit\km" "/I$kit\km\crt" "/IUnmanaged Source\phdskmnt\inc" `
    "Unmanaged Source\aimwrfltr\tests\metadata.cpp" "/Fo$out\metadata.obj" "/Fe:$out\metadata.exe"
if ($LASTEXITCODE) { throw 'Compilation failed' }
& "$out\metadata.exe"
if ($LASTEXITCODE) { throw 'Metadata test failed' }

cl /nologo /W4 /WX /O2 /Zc:inline /Zc:throwingNew- "/external:I$kit\shared" /external:W3 `
    /D_AMD64_ /D_NT_TARGET_VERSION=0xA00 /DNTDDI_VERSION=0x0A000000 `
    "/I$kit\km" "/I$kit\km\crt" "/IUnmanaged Source\phdskmnt\inc" `
    "Unmanaged Source\aimwrfltr\tests\admission.cpp" "/Fo$out\admission.obj" "/Fe:$out\admission.exe"
if ($LASTEXITCODE) { throw 'Compilation failed' }
& "$out\admission.exe"
if ($LASTEXITCODE) { throw 'Admission test failed' }
```

`metadata.cpp` compiles the driver's metadata routines against WDK types
in user mode. It substitutes synchronous backing I/O and kernel services.
It checks the buffered preparation contract, models a strict caller,
and runs deferred writes and ordinary flushes against the mock. The
live save tests inject short transfers and I/O failures, check retries
and reopen before terminal cleanup can rewrite the metadata. They
validate the save routine after a simulated drain.

`admission.cpp` uses the real write and control dispatch routines with a
synthetic attachment ID. It steps the FIFO manually and simulates lower
I/O, the save and kernel services. It checks ordering across ordinary
flushes, direct completions and delete-on-close, competing preparations,
late mutations, reads, cancellation, failure recovery and remove locks.
It sets `TrimNotSupported` to reach the existing queued trim path.
The allocation test uses the driver's convention of returning null
on allocation failure.

Keep assertions enabled. No driver installation or test media is required.

## Removal handoff and remaining adapter work

**Preparation stays unavailable on real attachments.** The filter leaves
`AttachmentId` zero. The combined fixture supplies a synthetic identity and
runs the miniport's stop decision. It cannot verify kernel scheduling, delivery of
cleanup on a particular disk stack, or an installed driver's persistence.

The existing [remove request](../../phdskmnt/inc/common.h) carries only
a device number after the SRB header. In
[`ImScsiRemoveDevice`](../../phdskmnt/srbioctl.cpp) the miniport signals
the LUN's stop event under its list lock and reports a bus change. The
filter has no synchronous indication of that decision.
[BusChangeDetected](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/nf-storport-storportnotification)
requests rediscovery. It gives the filter no ordering guarantee against
[last-handle cleanup](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/irp-mj-cleanup).

Consider a prepared owner that exits just before submitting removal and
one that exits just after the miniport accepts it, before PnP reaches
the filter. The filter observes identical state at cleanup. Reopening
writes loses the guarantee in the second case. Keeping them blocked
strands the first disk. A timeout, a device-number lookup, or a second
user-mode call after acceptance leaves the same race. Holding the disk
open until final removal can also delay removal.

### Confirmed removal contract

A whole-disk open can send controls through the write filter while RAW
handles cleanup above it. The opt-in filter creates a separate
[control device](../ownerdevice.inl) per registered attachment. Its
default access is limited to SYSTEM and administrators. An open holds
no disk handle or persistent disk remove lock. Duplicates share one file
object. A second open gets an independent session.

The [buffered exchanges](../inc/fltstats.h) use version 1 and exact
input and output lengths. Binding takes 24 bytes, preparation takes 40
and confirmed removal takes 48. Keep independent copies of the inputs
for receipt validation.

1. Query preparation on the read/write physical disk. Only `READY`
   supplies an attachment ID. Open `AIMWRFLTR_OWNER_PATH` followed by
   that ID as 16 uppercase hex digits with read/write access. Send
   `BIND_OWNER` once with the ID and disk handle. Require
   `AIMWrFltrOwnerBound`. On uncertainty close the control. Release the
   disk handle after binding. The filter requires the volume open on
   the exact lower disk object observed under the filter. Other stack
   arrangements are unsupported.
2. Keep the same bound control and read/write adapter opens through the
   decision. On the control, query confirmed removal with the attachment
   ID, single device number, adapter handle and a zero preparation ID.
   Only `SUPPORTED` permits proceeding.
3. Prepare on that control. Only a matching `PREPARED` receipt with a
   fresh nonzero preparation ID confirms the save.
4. Submit `COMMIT` once with both IDs. Only a complete matching
   `ACCEPTED` reply confirms the stop decision. PnP can finish later.
   A matching `REFUSED` carries a failing NTSTATUS for this submission.
   A lost, short or inconsistent reply leaves the decision indeterminate.
   Never retry by device number or infer acceptance from a missing device.
5. After refusal or an indeterminate completion, send `ABORT` on the same
   control with the original attachment and preparation IDs. Leave the
   result, status and failed operation zero on input. Check the complete
   receipt with [`AIMWrFltrAbortConfirmed`](../inc/fltstats.h) against the
   saved `COMMIT` input. A match proves that this reservation was released
   before acceptance. A missing or invalid receipt leaves the outcome
   uncertain. Neither a later `READY` nor a second failed abort resolves it.
6. Before restoring volumes, also verify that the original disk is still
   running and owns those volumes. Even a successful abort can release a
   reservation on a revoked attachment. Leave volumes offline if either
   check fails. After acceptance, close the owner without waiting for PnP.

An old filter can reject the initial probe or lack an owner endpoint.
A new filter without a cooperating miniport leaves preparation unavailable.
A registered endpoint rejects direct disk preparation and submission.
Never fall back automatically. Existing callers still use the original
single-device or Remove All SRB unchanged.

[Owner tests](owner.inl) exercise successful and failed association,
access checks, cancellation, copied IDs, stop and late cleanup after
disk reuse with simulated kernel services. [Control cleanup](../ownercontrol.inl)
marks the open closed and pins the original disk for preparation rundown.
It releases the endpoint gate before taking the disk list lock. The
reservation path checks the marker again under that lock so an in-flight
request cannot create a reservation after cleanup missed it. PnP revokes
the endpoint before draining the disk remove locks.

[The dispatcher](../confirmedremove.inl) verifies the issuing thread
and process and [references the adapter handle](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-obreferenceobjectbyhandle)
as a user file handle with read and write access. It compares the
control file object with the reserved owner under the filter list lock.
A file handle alone cannot establish which adapter owns the disk.
Without the private binding even a synthetic matching owner gets a
refusal and can still abort.
[The tests](confirmedremove.inl) simulate handle lookup and replies,
check the legacy SRB bytes and exercise the real filter dispatch.

### Private attachment registration

Only paired development builds with `AIM_TEST_OVERLAY_BINDING=1` targeting
Windows 8 or later include the private exchange. The adapter must use
virtual Storport. Even these builds leave public preparation unavailable.
Only the host fixture publishes an attachment ID to the preparation path.

* The [miniport](../../phdskmnt/overlaybinding.inl) retains the overlay
  file object and preallocates the worker join request. It publishes a
  fresh LU identity after worker startup. IDs are unique within the
  loaded miniport and exhaust without wrapping.
* The [filter](../overlaybinding.inl) probes the disk PDO before the
  legacy overlay query and registers after overlay and worker setup.
  The private exchange requires an explicit acknowledgement of both
  capabilities, a single HBA, a matching disk parent and adapter instance,
  the [system port](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/nf-storport-storportgetsystemportnumber),
  path/target/LUN, LU identity and the same open overlay file object.
  The [adapter PDO](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/nf-storport-storportgetdeviceobjects)
  is referenced across its property lookup. Ambiguity, a missing property
  or a mixed pair leaves the legacy path in place.
* Each registration gets a new attachment ID and its own unnamed
  notification event. Either side can signal withdrawal. Neither driver
  dereferences the other driver's private state. The filter checks the registration
  before and after the save on its worker. Under the list lock it checks
  revocation before issuing the receipt for the owning open and attempt.
  Abort remains possible for that owner after withdrawal.
* Adapter lookup takes rundown protection under the driver lock, releases
  the lock, then inspects the LU only under the adapter LU list lock.
  No property query, backing I/O, wait or release of an object reference
  occurs under either lock. [Adapter stop](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/nc-storport-hw_adapter_control)
  closes the gate without waiting at DIRQL. Restart leaves it closed for
  that adapter instance. Final adapter cleanup drains lookups. The LU
  revokes before unlink. The filter revokes on surprise or final removal
  and releases its reference after the remove locks drain.

Build the combined x64 host fixture in the same developer PowerShell as
above. Use the miniport project's WDK 10.0.22621.0 headers and standard
WDK warning policy. The 26100 standalone compiler invocation encounters
conflicting legacy declarations in `storport.h` and `ntddstor.h`.

```powershell
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10\Include\10.0.22621.0"
$tests = 'Unmanaged Source\aimwrfltr\tests'
cl /nologo /W4 /WX "/FI$kit\shared\warning.h" /O2 /Zc:inline /Zc:throwingNew- `
    "/external:I$kit\shared" /external:W3 /DAIM_TEST_OVERLAY_BINDING=1 `
    /D_MSC_PLATFORM_TOOLSET=143 /D_AMD64_ /D_NT_TARGET_VERSION=0xA00 /DNTDDI_VERSION=0x0A000000 `
    "/external:I$kit\km" "/I$kit\km\crt" "/IUnmanaged Source\phdskmnt\inc" `
    "$tests\binding.cpp" "$tests\admission.cpp" "$tests\metadata.cpp" `
    "/Fo$out\" "/Fe:$out\binding.exe"
if ($LASTEXITCODE) { throw 'Compilation failed' }
& "$out\binding.exe"
if ($LASTEXITCODE) { throw 'Binding test failed' }
```

The fixture substitutes kernel services, PnP properties and transport.
It exercises registration faults, copied or stale IDs, reuse across
adapters, concurrent probes, withdrawal during save and repeated cleanup.

### Confirmed stop in the combined fixture

* Version 2 of the [private exchange](../../phdskmnt/inc/overlaybinding.h)
  adds the controller identity. The [filter](../confirmedstop.inl) compares
  it with the referenced top device of the adapter open. A different
  controller or an intervening adapter filter is unsupported.
* The filter submits one nonpaged decision packet per preparation using
  a synchronous [service IRP](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntddscsi/ni-ntddscsi-ioctl_miniport_process_service_irp).
  Abort, cleanup, removal and cancellation can withdraw an open decision.
  The filter retains the packet until completion and disarms the cancel
  routine before releasing it. Only a matching pending packet may change
  the current preparation.
* The [miniport](../../phdskmnt/confirmedstop.inl) rechecks the running LU
  and registration under the LU list lock. If it wins the atomic decision,
  it signals the stop immediately under that lock. It notifies the port
  after unlocking and [completes the service IRP](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/storport/nf-storport-storportcompleteserviceirp)
  inline. Acceptance survives a missing or invalid receipt.
* [The fixture](confirmedstop.inl) pauses around acceptance, races competing
  submissions and withdrawal, models a raw stop and LU replacement, and
  checks completion counts and blocked mutations with delayed PnP. A lost
  reply here means the transport completes without a usable receipt.

### Recovery and rundown

[The rundown fixture](rundown.inl) sends requests through the bound
control endpoint. It models two handles to one file object. Only the
[last handle closing](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/irp-mj-cleanup)
delivers cleanup. The fixture closes the owner before reservation, during
parked, queued and active saves, after preparation, and on both sides of
the miniport decision. It checks cancellation, failed saves, refusal,
abort receipts, lost replies, raw stop and surprise removal. It verifies
that an independent bound open can write and save again on a running
attachment after recovery. After acceptance it checks that mutations
remain blocked through delayed PnP. A stopped or replaced LU fails the
private binding check. Verification of volume ownership belongs to the
caller. Windows cleanup delivery and process exit still need live tests.

The combined build also runs the [metadata fixture](metadata.cpp) through
the filter worker's preparation routine, the miniport stop decision and
terminal cleanup on the same device extension. It checks both orders of
LU withdrawal and filter teardown. The LU clears its staged join request
with the registration under the LU list lock. The filter releases its
event after [remove lock rundown](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/using-remove-locks).
The host counts references and models joins, kernel handles and PnP.
Before enabling readiness, verify real PDO routing, controller identity,
cleanup delivery, service callback context, shared buffer identity,
completion and port rundown on the installed stack.

### Filter invariants exercised here

[`AIMWrFltrAcceptPreparationLocked`](../admission.inl) detaches the owner
while retaining the accepted preparation ID. Before acceptance,
only the owning open and matching IDs can abort. Cleanup cancels queued
work or lets an active save finish before resuming writes. A second abort
fails and cannot affect a later attempt. After acceptance the ID keeps
mutations blocked without retaining the file object. Cleanup and abort
cannot reopen admission while PnP is delayed.

Normal teardown may skip the metadata rewrite only after that handoff
with unchanged metadata and no delayed write failure. Legacy, abandoned
and [surprise removal](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/handling-an-irp-mn-surprise-removal-request)
paths keep the fallback. The final backing flush and close still run.
The fixtures check both sector sizes, final flush completion failures,
close failures, repeated cleanup and release counts.
