
/// ioctl.cpp
/// AIM Write Filter - IOCTL dispatch.
/// 
/// Copyright (c) 2012-2025, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
/// This source code and API are available under the terms of the Affero General Public
/// License v3.
///
/// Please see LICENSE.txt for full license terms, including the availability of
/// proprietary exceptions.
/// Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
///

#include "aimwrfltr.h"

#include <scsi.h>
#include "preparation.inl"
#include "admission.inl"
#include "confirmedremove.inl"
#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
#include "ownercontrol.inl"
#endif

NTSTATUS
AIMWrFltrDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PDEVICE_EXTENSION device_extension = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;

    if (device_extension->ShutdownThread)
    {
        return AIMWrFltrHandleRemovedDevice(Irp);
    }

    PIO_STACK_LOCATION io_stack = IoGetCurrentIrpStackLocation(Irp);

#ifdef AIMWRFLTR_OVERLAY_REGISTRATION
    // Discovery stays on the disk. Older clients must never reserve a
    // preparation with an owner whose cleanup we cannot observe.
    if (device_extension->OwnerControl)
    {
        const auto& io = io_stack->Parameters.DeviceIoControl;
        if (io.IoControlCode == IOCTL_AIMWRFLTR_CONFIRMED_REMOVE ||
            io.IoControlCode == IOCTL_AIMWRFLTR_BIND_OWNER)
            return AIMWrFltrCompleteOwner(Irp, STATUS_INVALID_DEVICE_REQUEST);
        if (io.IoControlCode == IOCTL_AIMWRFLTR_PREPARATION &&
            io.InputBufferLength == sizeof(AIMWRFLTR_PREPARATION) &&
            Irp->AssociatedIrp.SystemBuffer &&
            ((PAIMWRFLTR_PREPARATION)Irp->AssociatedIrp.SystemBuffer)->Operation != AIMWRFLTR_QUERY)
            return AIMWrFltrCompleteOwner(Irp, STATUS_ACCESS_DENIED);
    }
#endif
    if (io_stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_AIMWRFLTR_PREPARATION)
    {
        return AIMWrFltrDispatchPreparation(device_extension, Irp);
    }
    if (io_stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_AIMWRFLTR_CONFIRMED_REMOVE)
    {
        return AIMWrFltrDispatchConfirmedRemove(device_extension, Irp);
    }

    if (device_extension->Statistics.IsProtected &&
        !device_extension->Statistics.Initialized)
    {
        (void)AIMWrFltrInitializeDiffDevice(device_extension);
    }

    KdPrint((__FUNCTION__ ": IOCTL %#x CTL_CODE(%s, %s, %s, %s)\n",
        io_stack->Parameters.DeviceIoControl.IoControlCode,
        AIMWrFltrGetIoctlDeviceTypeName(io_stack->Parameters.DeviceIoControl.IoControlCode),
        AIMWrFltrGetIoctlFunctionName(io_stack->Parameters.DeviceIoControl.IoControlCode),
        AIMWrFltrGetIoctlMethodName(io_stack->Parameters.DeviceIoControl.IoControlCode),
        AIMWrFltrGetIoctlAccessName(io_stack->Parameters.DeviceIoControl.IoControlCode)));

    NTSTATUS status;

    Irp->IoStatus.Information = 0;

    switch (io_stack->Parameters.DeviceIoControl.IoControlCode)
    {
    case IOCTL_AIMWRFLTR_GET_DEVICE_DATA:
    {
        if (io_stack->Parameters.DeviceIoControl.OutputBufferLength <
            sizeof(AIMWRFLTR_DEVICE_STATISTICS))
        {
            status = STATUS_BUFFER_TOO_SMALL;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer,
            &device_extension->Statistics,
            sizeof(AIMWRFLTR_DEVICE_STATISTICS));

        status = STATUS_SUCCESS;

        Irp->IoStatus.Status = status;
        Irp->IoStatus.Information = sizeof(AIMWRFLTR_DEVICE_STATISTICS);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    case IOCTL_AIMWRFLTR_READ_PRIVATE_DATA:
    {
        if (!device_extension->Statistics.IsProtected)
        {
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }

        if (!device_extension->Statistics.Initialized)
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((io_stack->Parameters.DeviceIoControl.InputBufferLength <
            sizeof(LONGLONG)) ||
            (io_stack->Parameters.DeviceIoControl.OutputBufferLength == 0))
        {
            status = STATUS_INVALID_PARAMETER;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if (device_extension->DiffFileObject == NULL)
        {
            status = STATUS_DEVICE_NOT_CONNECTED;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((device_extension->Statistics.DiffDeviceVbr.Fields.Head.
            OffsetToPrivateData == 0) || (device_extension->Statistics.
                DiffDeviceVbr.Fields.Head.SizeOfPrivateData == 0))
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PLARGE_INTEGER offset = (PLARGE_INTEGER)Irp->AssociatedIrp.SystemBuffer;

        if ((offset->QuadPart < 0) || (offset->QuadPart >=
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfPrivateData << SECTOR_BITS)))
        {
            status = STATUS_END_OF_FILE;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        LARGE_INTEGER lower_offset = { 0 };
        lower_offset.QuadPart = (device_extension->Statistics.DiffDeviceVbr.
            Fields.Head.OffsetToPrivateData << SECTOR_BITS) +
            offset->QuadPart;

        ULONG lower_length = (ULONG)min(
            io_stack->Parameters.DeviceIoControl.OutputBufferLength,
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfPrivateData << SECTOR_BITS) - offset->QuadPart);

        PSCATTERED_IRP scatter;
        status = SCATTERED_IRP::Create(
            &scatter,
            DeviceObject,
            Irp,
            &device_extension->RemoveLock,
            NULL);

        if (!NT_SUCCESS(status))
        {
            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PIRP lower_irp = scatter->BuildIrp(
            IRP_MJ_READ,
            device_extension->DiffDeviceObject,
            device_extension->DiffFileObject,
            0,
            lower_length,
            &lower_offset);

        if (lower_irp != NULL)
        {
            IoCallDriver(device_extension->DiffDeviceObject, lower_irp);
        }

        scatter->Complete();

        return STATUS_PENDING;
    }

    case IOCTL_AIMWRFLTR_WRITE_PRIVATE_DATA:
    {
        if (!device_extension->Statistics.IsProtected)
        {
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }

        if (!device_extension->Statistics.Initialized)
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((io_stack->Parameters.DeviceIoControl.InputBufferLength <
            sizeof(LONGLONG)) ||
            (io_stack->Parameters.DeviceIoControl.OutputBufferLength == 0))
        {
            status = STATUS_INVALID_PARAMETER;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if (device_extension->DiffFileObject == NULL)
        {
            status = STATUS_DEVICE_NOT_CONNECTED;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((device_extension->Statistics.DiffDeviceVbr.Fields.Head.
            OffsetToPrivateData == 0) || (device_extension->Statistics.
                DiffDeviceVbr.Fields.Head.SizeOfPrivateData == 0))
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PLARGE_INTEGER offset = (PLARGE_INTEGER)Irp->AssociatedIrp.SystemBuffer;

        if ((offset->QuadPart < 0) || (offset->QuadPart >=
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfPrivateData << SECTOR_BITS)))
        {
            status = STATUS_END_OF_FILE;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        LARGE_INTEGER lower_offset = { 0 };
        lower_offset.QuadPart = (device_extension->Statistics.DiffDeviceVbr.
            Fields.Head.OffsetToPrivateData << SECTOR_BITS) +
            offset->QuadPart;

        ULONG lower_length = (ULONG)min(
            io_stack->Parameters.DeviceIoControl.OutputBufferLength,
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfPrivateData << SECTOR_BITS) - offset->QuadPart);

        PSCATTERED_IRP scatter;
        status = SCATTERED_IRP::Create(
            &scatter,
            DeviceObject,
            Irp,
            &device_extension->RemoveLock,
            NULL, device_extension);

        if (!NT_SUCCESS(status))
        {
            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PIRP lower_irp = scatter->BuildIrp(
            IRP_MJ_WRITE,
            device_extension->DiffDeviceObject,
            device_extension->DiffFileObject,
            0,
            lower_length,
            &lower_offset);

        if (lower_irp != NULL)
        {
            IoCallDriver(device_extension->DiffDeviceObject, lower_irp);
        }
        
        scatter->Complete();

        return STATUS_PENDING;
    }

    case IOCTL_AIMWRFLTR_READ_LOG_DATA:
    {
        if (!device_extension->Statistics.IsProtected)
        {
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }

        if (!device_extension->Statistics.Initialized)
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((io_stack->Parameters.DeviceIoControl.InputBufferLength <
            sizeof(LONGLONG)) ||
            (io_stack->Parameters.DeviceIoControl.OutputBufferLength == 0))
        {
            status = STATUS_INVALID_PARAMETER;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((device_extension->Statistics.DiffDeviceVbr.Fields.Head.
            OffsetToLogData == 0) || (device_extension->Statistics.
                DiffDeviceVbr.Fields.Head.SizeOfLogData == 0))
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PLARGE_INTEGER offset = (PLARGE_INTEGER)Irp->AssociatedIrp.SystemBuffer;

        if ((offset->QuadPart < 0) || (offset->QuadPart >=
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfLogData << SECTOR_BITS)))
        {
            status = STATUS_END_OF_FILE;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        LARGE_INTEGER lower_offset = { 0 };
        lower_offset.QuadPart = (device_extension->Statistics.DiffDeviceVbr.
            Fields.Head.OffsetToLogData << SECTOR_BITS) +
            offset->QuadPart;

        ULONG lower_length = (ULONG)min(
            io_stack->Parameters.DeviceIoControl.OutputBufferLength,
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfLogData << SECTOR_BITS) - offset->QuadPart);

        PSCATTERED_IRP scatter;
        status = SCATTERED_IRP::Create(
            &scatter,
            DeviceObject,
            Irp,
            &device_extension->RemoveLock,
            NULL);

        if (!NT_SUCCESS(status))
        {
            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PIRP lower_irp = scatter->BuildIrp(
            IRP_MJ_READ,
            device_extension->DiffDeviceObject,
            device_extension->DiffFileObject,
            0,
            lower_length,
            &lower_offset);

        if (lower_irp != NULL)
        {
            IoCallDriver(device_extension->DiffDeviceObject, lower_irp);
        }

        scatter->Complete();

        return STATUS_PENDING;
    }

    case IOCTL_AIMWRFLTR_WRITE_LOG_DATA:
    {
        if (!device_extension->Statistics.IsProtected)
        {
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }

        if (!device_extension->Statistics.Initialized)
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((io_stack->Parameters.DeviceIoControl.InputBufferLength <
            sizeof(LONGLONG)) ||
            (io_stack->Parameters.DeviceIoControl.OutputBufferLength == 0))
        {
            status = STATUS_INVALID_PARAMETER;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if ((device_extension->Statistics.DiffDeviceVbr.Fields.Head.
            OffsetToLogData == 0) || (device_extension->Statistics.
                DiffDeviceVbr.Fields.Head.SizeOfLogData == 0))
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PLARGE_INTEGER offset = (PLARGE_INTEGER)Irp->AssociatedIrp.SystemBuffer;

        if ((offset->QuadPart < 0) || (offset->QuadPart >=
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfLogData << SECTOR_BITS)))
        {
            status = STATUS_END_OF_FILE;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        LARGE_INTEGER lower_offset = { 0 };
        
        lower_offset.QuadPart = (device_extension->Statistics.DiffDeviceVbr.
            Fields.Head.OffsetToLogData << SECTOR_BITS) +
            offset->QuadPart;

        ULONG lower_length = (ULONG)min(
            io_stack->Parameters.DeviceIoControl.OutputBufferLength,
            (device_extension->Statistics.DiffDeviceVbr.Fields.Head.
                SizeOfLogData << SECTOR_BITS) - offset->QuadPart);

        PSCATTERED_IRP scatter;
        status = SCATTERED_IRP::Create(
            &scatter,
            DeviceObject,
            Irp,
            &device_extension->RemoveLock,
            NULL, device_extension);

        if (!NT_SUCCESS(status))
        {
            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PIRP lower_irp = scatter->BuildIrp(
            IRP_MJ_WRITE,
            device_extension->DiffDeviceObject,
            device_extension->DiffFileObject,
            0,
            lower_length,
            &lower_offset);

        if (lower_irp != NULL)
        {
            IoCallDriver(device_extension->DiffDeviceObject, lower_irp);
        }

        scatter->Complete();

        return STATUS_PENDING;
    }

    case IOCTL_AIMWRFLTR_DELETE_ON_CLOSE:
    {
        if (!NT_SUCCESS(device_extension->DiffInitializationError))
        {
            status = device_extension->DiffInitializationError;
            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        status = IoAcquireRemoveLock(&device_extension->RemoveLock, Irp);
        bool acquired = NT_SUCCESS(status);
        if (acquired)
        {
            status = AIMWrFltrBeginDirectMutation(device_extension);
            if (NT_SUCCESS(status))
            {
                FILE_DISPOSITION_INFORMATION file_dispose = { TRUE };
                status = ZwSetInformationFile(device_extension->DiffDeviceHandle,
                    &Irp->IoStatus, &file_dispose, sizeof(file_dispose),
                    FileDispositionInformation);
                AIMWrFltrEndDirectMutation(device_extension, NT_SUCCESS(status));
            }
        }
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        if (acquired)
        {
            IoReleaseRemoveLock(&device_extension->RemoveLock, Irp);
        }
        return status;
    }

    case IOCTL_DISK_COPY_DATA:
    {
        if (device_extension->Statistics.IsProtected)
        {
            KdPrint((__FUNCTION__ ": IOCTL_DISK_COPY_DATA blocked for protected devices.\n"));

            status = STATUS_INVALID_DEVICE_REQUEST;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
    }

#ifdef FSCTL_FILE_LEVEL_TRIM
    case IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES:
    {
        if (!device_extension->Statistics.IsProtected)
        {
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }

        if (!device_extension->Statistics.Initialized)
        {
            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if (io_stack->Parameters.DeviceIoControl.InputBufferLength <
            sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES))
        {
            status = STATUS_INVALID_PARAMETER;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        PDEVICE_MANAGE_DATA_SET_ATTRIBUTES attrs =
            (PDEVICE_MANAGE_DATA_SET_ATTRIBUTES)
            Irp->AssociatedIrp.SystemBuffer;

        if (io_stack->Parameters.DeviceIoControl.InputBufferLength <
            (attrs->DataSetRangesOffset +
                attrs->DataSetRangesLength))
        {
            status = STATUS_INVALID_PARAMETER;
            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        ULONG items = attrs->DataSetRangesLength /
            sizeof(DEVICE_DATA_SET_RANGE);

        PDEVICE_DATA_SET_RANGE range = (PDEVICE_DATA_SET_RANGE)
            ((PUCHAR)attrs + attrs->DataSetRangesOffset);

        if (attrs->Action == DeviceDsmAction_Trim)
        {
            // Check even the no-op path for an unallocated range. A real
            // trim must pass the gate again when it enters the FIFO.
            status = AIMWrFltrMutationStatus(device_extension);
            if (!NT_SUCCESS(status))
            {
                Irp->IoStatus.Status = status;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return status;
            }

            if (!device_extension->TrimNotSupported)
            {
                status = STATUS_INVALID_DEVICE_REQUEST;
                Irp->IoStatus.Status = status;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return status;
            }

            InterlockedIncrement64(
                &device_extension->Statistics.TrimRequests);

            bool allocated = false;

            for (ULONG i = 0; (!allocated) && (i < items); i++)
            {
                if (range[i].LengthInBytes == 0)
                    continue;

                LONG first = (LONG)
                    DIFF_GET_BLOCK_NUMBER(range[i].StartingOffset);
                LONG last = (LONG)
                    DIFF_GET_BLOCK_NUMBER(range[i].StartingOffset +
                        range[i].LengthInBytes - 1);

                ULONGLONG length_done = 0;

                for (
                    LONG b = first;
                    (!allocated) && (b <= last);
                    b++)
                {
                    LONGLONG abs_offset_this_iter =
                        range[i].StartingOffset + length_done;
                    ULONG page_offset_this_iter =
                        DIFF_GET_BLOCK_OFFSET(abs_offset_this_iter);
                    ULONGLONG bytes_this_iter =
                        range[i].LengthInBytes - length_done;

                    if ((page_offset_this_iter + bytes_this_iter) >
                        DIFF_BLOCK_SIZE)
                    {
                        bytes_this_iter = DIFF_BLOCK_SIZE -
                            page_offset_this_iter;
                    }

                    length_done += bytes_this_iter;

                    if (device_extension->AllocationTable[b] !=
                        DIFF_BLOCK_UNALLOCATED)
                    {
                        allocated = true;
                    }
                }

                if (!allocated)
                {
                    //KdPrint((
                    //    __FUNCTION__ ": Trim request 0x%I64X bytes at 0x%I64X (not yet allocated)\n",
                    //    range[i].LengthInBytes, range[i].StartingOffset));
                }
            }

            if (!allocated)
            {
                //KdPrint((
                //    __FUNCTION__ ": None of trim blocks are yet allocated.\n"));

                status = STATUS_SUCCESS;

                Irp->IoStatus.Status = status;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);

                return status;
            }

            // Publish before acknowledging the trim. Until it is on the
            // queue, a racing prepare can still refuse it.
            status = AIMWrFltrQueueMutation(device_extension,
                CACHED_IRP::CreateFromWriteIrp(DeviceObject, Irp));
            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
    }
#endif

    case IOCTL_DISK_IS_WRITABLE:
    {
        if (device_extension->Statistics.DelayWriteFailed ||
            (device_extension->Statistics.IsProtected && !NT_SUCCESS(AIMWrFltrMutationStatus(device_extension))))
        {
            status = STATUS_MEDIA_WRITE_PROTECTED;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_DISK_INCREMENT);

            return status;
        }
        else if (device_extension->Statistics.Initialized)
        {
            status = STATUS_SUCCESS;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_DISK_INCREMENT);

            return status;
        }
        else if (device_extension->Statistics.IsProtected)
        {
            KdPrint((__FUNCTION__ ": IOCTL_DISK_IS_WRITABLE for protected but not yet initialized device\n"));

            status = STATUS_DEVICE_NOT_READY;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);

            return status;
        }
        else
        {
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }
    }

    case IOCTL_SCSI_MINIPORT:
    case IOCTL_ATA_MINIPORT:
#ifdef IOCTL_DISK_VOLUMES_ARE_READY
    case IOCTL_DISK_VOLUMES_ARE_READY:
#endif
    {
        return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
    }

    case IOCTL_SCSI_PASS_THROUGH_DIRECT:
    {
        if (!device_extension->Statistics.IsProtected)
        {
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }

        if (io_stack->Parameters.DeviceIoControl.InputBufferLength >= sizeof(SCSI_PASS_THROUGH_DIRECT))
        {
            PSCSI_PASS_THROUGH_DIRECT pSrb = (PSCSI_PASS_THROUGH_DIRECT)Irp->AssociatedIrp.SystemBuffer;
            PCDB pCdb = (PCDB)pSrb->Cdb;

            switch (pCdb->CDB6GENERIC.OperationCode)
            {
            case SCSIOP_INQUIRY:
            case SCSIOP_TEST_UNIT_READY:
            case SCSIOP_READ_CAPACITY:
            case SCSIOP_READ_CAPACITY16:
                return AIMWrFltrSendToNextDriver(DeviceObject, Irp);

#ifdef SCSIOP_UNMAP
            case SCSIOP_UNMAP:
                // ToDo: Make a SCSIOP_UNMAP implementation for allocated blocks for cases like
                // VMs that send IOCTL_SCSI_PASS_THROUGH_DIRECT commands

                KdPrint((__FUNCTION__ ": SCSIOP_UNMAP not supported\n"));

                break;
#endif

            default:
                KdPrint((__FUNCTION__ ": Attempt IOCTL_SCSI_PASS_THROUGH_DIRECT. Operation %#.2x\n",
                    (int)pCdb->CDB6GENERIC.OperationCode));
            }

#if DBG
            static bool break_here = true;

            if (break_here && !KD_REFRESH_DEBUGGER_NOT_PRESENT)
            {
                DbgBreakPoint();
            }
#endif
        }
        else
        {
            KdPrint((__FUNCTION__ ": Bad formatted IOCTL_SCSI_PASS_THROUGH_DIRECT sent to protected disk.\n"));
        }

        status = STATUS_INVALID_DEVICE_REQUEST;

        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    default:
    {
        if (device_extension->Statistics.IsProtected &&
            (ACCESS_FROM_CTL_CODE(io_stack->Parameters.DeviceIoControl.IoControlCode) &
                FILE_WRITE_ACCESS) != 0 &&
            (DEVICE_TYPE_FROM_CTL_CODE(
                io_stack->Parameters.DeviceIoControl.IoControlCode) ==
                IOCTL_SCSI_BASE || DEVICE_TYPE_FROM_CTL_CODE(
                    io_stack->Parameters.DeviceIoControl.IoControlCode) ==
                IOCTL_DISK_BASE || DEVICE_TYPE_FROM_CTL_CODE(
                    io_stack->Parameters.DeviceIoControl.IoControlCode) ==
                IOCTL_STORAGE_BASE))
        {
            KdPrint((__FUNCTION__ ": Destructive direct IOCTL %#x CTL_CODE(%s, %s, %s, %s) access to disk with protected disk\n",
                io_stack->Parameters.DeviceIoControl.IoControlCode,
                AIMWrFltrGetIoctlDeviceTypeName(io_stack->Parameters.DeviceIoControl.IoControlCode),
                AIMWrFltrGetIoctlFunctionName(io_stack->Parameters.DeviceIoControl.IoControlCode),
                AIMWrFltrGetIoctlMethodName(io_stack->Parameters.DeviceIoControl.IoControlCode),
                AIMWrFltrGetIoctlAccessName(io_stack->Parameters.DeviceIoControl.IoControlCode)));

            status = STATUS_INVALID_DEVICE_REQUEST;

            Irp->IoStatus.Status = status;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return status;
        }

        if (device_extension->Statistics.FakeNonRemovable &&
            io_stack->Parameters.DeviceIoControl.IoControlCode == IOCTL_STORAGE_QUERY_PROPERTY &&
            io_stack->Parameters.DeviceIoControl.InputBufferLength >= sizeof(STORAGE_PROPERTY_QUERY))
        {
            PSTORAGE_PROPERTY_QUERY query = (PSTORAGE_PROPERTY_QUERY)
                Irp->AssociatedIrp.SystemBuffer;

            KdPrint((__FUNCTION__ ": IOCTL_STORAGE_QUERY_PROPERTY QueryType=%i, PropertyId=%i.\n",
                query->QueryType, query->PropertyId));

            if (query->PropertyId == StorageDeviceProperty)
            {
                KdPrint((__FUNCTION__ ": StorageDeviceProperty, requesting physical properties.\n"));
                
                status = AIMWrFltrForwardIrpSynchronous(DeviceObject, Irp);

                if (!NT_SUCCESS(status))
                {
                    KdPrint((__FUNCTION__ ": StorageDeviceProperty, physical properties request failed: 0x%X.\n", status));

                    IoCompleteRequest(Irp, IO_NO_INCREMENT);
                    return status;
                }

                if (Irp->IoStatus.Information > FIELD_OFFSET(STORAGE_DEVICE_DESCRIPTOR, RemovableMedia))
                {
                    PSTORAGE_DEVICE_DESCRIPTOR descriptor = (PSTORAGE_DEVICE_DESCRIPTOR)Irp->AssociatedIrp.SystemBuffer;

                    if (descriptor->RemovableMedia)
                    {
                        KdPrint((__FUNCTION__ ": StorageDeviceProperty, reporting non-removable.\n"));
                        descriptor->RemovableMedia = FALSE;
                    }
                }

                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return status;
            }
            return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
        }

        KdPrint((__FUNCTION__ ": Forwarding down read-only IOCTL %#x CTL_CODE(%s, %s, %s, %s).\n",
            io_stack->Parameters.DeviceIoControl.IoControlCode,
            AIMWrFltrGetIoctlDeviceTypeName(io_stack->Parameters.DeviceIoControl.IoControlCode),
            AIMWrFltrGetIoctlFunctionName(io_stack->Parameters.DeviceIoControl.IoControlCode),
            AIMWrFltrGetIoctlMethodName(io_stack->Parameters.DeviceIoControl.IoControlCode),
            AIMWrFltrGetIoctlAccessName(io_stack->Parameters.DeviceIoControl.IoControlCode)));

        return AIMWrFltrSendToNextDriver(DeviceObject, Irp);
    }
    break;
    }
}				// end AIMWrFltrDeviceControl()

