// The Storport callback owns this request only until it reports the
// decision. No outstanding service IRP is queued for another caller.
static HW_PROCESS_SERVICE_REQUEST ImScsiProcessStop;
static HW_COMPLETE_SERVICE_IRP ImScsiCloseService;

static NTSTATUS
ImScsiDecideStopLocked(pHW_HBA_EXT Adapter, IMSCSI_STOP_DECISION& Packet, UCHAR& Path)
{
    pHW_LU_EXTENSION lu = ImScsiFindBindingLocked(Adapter, Packet.Number);
    if (!lu || lu->Binding.Port != Packet.Port || lu->Binding.LunId != Packet.LunId ||
        lu->Binding.AttachmentId != Packet.AttachmentId ||
        lu->Binding.Revoked != Packet.Revoked || KeReadStateEvent(lu->Binding.Revoked) ||
        !lu->Binding.Cleanup || !lu->Binding.File || (lu->Binding.File->Flags & FO_DELETE_ON_CLOSE))
        return STATUS_INVALID_DEVICE_STATE;

    // Raw stop and LU unlink serialize on LUListLock. ScsiStopAdapter
    // runs at DIRQL and cannot take it. Admit one final decision only if
    // the adapter has not closed. A concurrent close stays closed.
    const LONG deciding = 2;
    Path = lu->DeviceNumber.PathId;
    if (InterlockedCompareExchange(&Adapter->BindingClosed, deciding, FALSE) != FALSE)
        return STATUS_DEVICE_REMOVED;

    NTSTATUS status = STATUS_CANCELLED;
    if (InterlockedCompareExchange(&Packet.Decision, IMSCSI_DECISION_ACCEPTED,
        IMSCSI_DECISION_OPEN) == IMSCSI_DECISION_OPEN)
    {
        KeSetEvent(&lu->StopThread, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&lu->RequestEvent, IO_NO_INCREMENT, FALSE);
        status = STATUS_SUCCESS;
    }
    InterlockedCompareExchange(&Adapter->BindingClosed, FALSE, deciding);
    return status;
}

static bool
ImScsiValidStop(PIRP Irp, IMSCSI_STOP_DECISION* Packet)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    const auto& control = stack->Parameters.DeviceIoControl;
    return Irp->RequestorMode == KernelMode && stack->MajorFunction == IRP_MJ_DEVICE_CONTROL &&
        control.IoControlCode == IOCTL_MINIPORT_PROCESS_SERVICE_IRP &&
        control.InputBufferLength == sizeof(*Packet) && control.OutputBufferLength == sizeof(*Packet) &&
        Packet && Packet->BufferIdentity == Packet && Packet->Version == IMSCSI_BIND_VERSION &&
        Packet->Revoked && Packet->AdapterOpen && Packet->AdapterOpen == stack->FileObject &&
        Packet->Number < IMSCSI_ALL_DEVICES && Packet->LunId && Packet->AttachmentId &&
        Packet->PreparationId && !Packet->Acknowledged && !Packet->Status;
}

static VOID
ImScsiProcessStop(PVOID DeviceExtension, PVOID Request)
{
    pHW_HBA_EXT adapter = (pHW_HBA_EXT)DeviceExtension;
    PIRP irp = (PIRP)Request;
    IMSCSI_STOP_DECISION* packet = (IMSCSI_STOP_DECISION*)irp->AssociatedIrp.SystemBuffer;
    irp->IoStatus.Status = STATUS_ACCESS_DENIED;
    irp->IoStatus.Information = 0;
    if (ImScsiValidStop(irp, packet))
    {
        UCHAR path = 0;
        NTSTATUS status = STATUS_DEVICE_REMOVED;
        if (ImScsiPinBindingAdapter(adapter))
        {
            KLOCK_QUEUE_HANDLE handle;
            KIRQL irql = PASSIVE_LEVEL;
            ImScsiAcquireLock(&adapter->LUListLock, &handle, irql);
            status = ImScsiDecideStopLocked(adapter, *packet, path);
            ImScsiReleaseLock(&handle, &irql);
            if (status == STATUS_SUCCESS)
                StoragePortNotification(BusChangeDetected, adapter, path);
            ExReleaseRundownProtection(&adapter->BindingRundown);
        }
        packet->Status = status;
        packet->Acknowledged = IMSCSI_BIND_REQUIRED;
        irp->IoStatus.Status = STATUS_SUCCESS;
        irp->IoStatus.Information = sizeof(*packet);
    }
    // The port owns completion, including failure of a malformed request.
    StorPortCompleteServiceIrp(adapter, irp);
}

static VOID
ImScsiCloseService(PVOID DeviceExtension)
{
    // All service requests complete inline, each by its own callback.
    // Prevent new decisions without racing it for ownership of an IRP.
    InterlockedExchange(&((pHW_HBA_EXT)DeviceExtension)->BindingClosed, TRUE);
}
