// Separate named endpoint per negotiated attachment. No disk handle or
// remove lock lives for the lifetime of an idle control open.
static const GUID AIMWrFltrOwnerClass =
    { 0x09bb487a, 0x0e43, 0x4afc, { 0x96, 0x4c, 0x68, 0x60, 0x96, 0x31, 0x76, 0xcb } };

static NTSTATUS
AIMWrFltrCreateOwnerDevice(PDRIVER_OBJECT Driver, PDEVICE_EXTENSION Device)
{
    WCHAR path[64];
    NTSTATUS status = RtlStringCchPrintfW(path, RTL_NUMBER_OF(path),
        L"\\Device\\" AIMWRFLTR_OWNER_NAME L"%016I64X", Device->Binding.AttachmentId);
    if (!NT_SUCCESS(status))
        return status;

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, path);
    PDEVICE_OBJECT endpoint;
    status = IoCreateDeviceSecure(Driver, sizeof(AIMWRFLTR_OWNER_DEVICE), &name,
        IOCTL_AIMWRFLTR_BASE, FILE_DEVICE_SECURE_OPEN, FALSE,
        &SDDL_DEVOBJ_SYS_ALL_ADM_ALL, &AIMWrFltrOwnerClass, &endpoint);
    if (!NT_SUCCESS(status))
        return status;

    // A class override must not change dispatch or namespace protection.
    if (endpoint->DeviceType != IOCTL_AIMWRFLTR_BASE ||
        !(endpoint->Characteristics & FILE_DEVICE_SECURE_OPEN))
    {
        IoDeleteDevice(endpoint);
        return STATUS_INVALID_DEVICE_STATE;
    }

    AIMWRFLTR_OWNER_DEVICE* control = (AIMWRFLTR_OWNER_DEVICE*)endpoint->DeviceExtension;
    KeInitializeSpinLock(&control->Gate);
    control->Disk = Device;
    Device->OwnerControl = endpoint;
    endpoint->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static void
AIMWrFltrPublishOwnerDevice(PDRIVER_OBJECT Driver, PDEVICE_EXTENSION Device)
{
    // Ordinary overlay I/O remains available without confirmed removal.
    if (Device->Binding.AttachmentId && !NT_SUCCESS(AIMWrFltrCreateOwnerDevice(Driver, Device)))
        Device->Binding.Withdraw();
}

// After revocation and disk remove lock rundown, even the last queued
// cancellation has finished. Late cleanup and close use only the endpoint.
static void
AIMWrFltrDeleteOwnerDevice(PDEVICE_EXTENSION Device)
{
    PDEVICE_OBJECT endpoint = Device->OwnerControl;
    if (endpoint)
    {
        AIMWRFLTR_OWNER_DEVICE* control = (AIMWRFLTR_OWNER_DEVICE*)endpoint->DeviceExtension;
        ASSERT(control->Revoked);
        control->Disk = NULL;
        Device->OwnerControl = NULL;
        IoDeleteDevice(endpoint);
    }
}

// Never dispatch an endpoint IRP (including an unsupported major code)
// through a disk handler or forward it to a lower driver.
static PDRIVER_DISPATCH AIMWrFltrDiskDispatch[IRP_MJ_MAXIMUM_FUNCTION + 1];

static DRIVER_DISPATCH AIMWrFltrDispatch;
static NTSTATUS
AIMWrFltrDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    if (DeviceObject->DeviceType == IOCTL_AIMWRFLTR_BASE)
        return AIMWrFltrOwnerDispatch(DeviceObject, Irp);

    return AIMWrFltrDiskDispatch[IoGetCurrentIrpStackLocation(Irp)->MajorFunction](DeviceObject, Irp);
}
