
/// diffmetadata.inl
/// AIM Write Filter - Differencing file metadata and cleanup.
///
/// Copyright (c) 2012-2025, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
/// This source code and API are available under the terms of the Affero General Public
/// License v3.
///
/// Please see LICENSE.txt for full license terms, including the availability of
/// proprietary exceptions.
/// Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
///

const UCHAR diff_file_magic[FIELD_SIZE(AIMWRFLTR_VBR_HEAD_FIELDS, Magic)] =
{ 0xF4, 0xEB, 0xFD, 0x00, 0x00, 0x00, 0x00, 'A', 'I', 'M', 'W', 'r', 'F', 'l', 't', 'r' };

const USHORT vbr_signature = 0xAA55;

const ULONG major_version = 1UL;

const ULONG minor_version = 0UL;

// Only open, initialization, a drained save and terminal rundown use
// this buffer. Payload requests use separate scratch space.
static NTSTATUS
AIMWrFltrReadHeaderSector(PDEVICE_EXTENSION DeviceExtension, bool Opening)
{
    LARGE_INTEGER offset = { 0 };
    IO_STATUS_BLOCK io_status = { 0 };
    ULONG length = DeviceExtension->DiffDeviceSectorSize;
    PUCHAR buffer = DeviceExtension->DiffHeaderBuffer;

    NTSTATUS status = AIMWrFltrSynchronousReadWrite(
        DeviceExtension->DiffDeviceObject, DeviceExtension->DiffFileObject,
        IRP_MJ_READ, buffer, length, &offset, NULL, &io_status);

    if (status == STATUS_END_OF_FILE && Opening && io_status.Information == 0)
    {
        // At offset zero this is an empty backing file.
        RtlZeroMemory(buffer, length);
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    if (io_status.Information == length)
    {
        return STATUS_SUCCESS;
    }

    // Only the open path can extend a short file. Verify EOF before
    // padding so a short completion cannot erase neighboring data.
    if (!Opening || io_status.Information > length ||
        (io_status.Information != 0 && io_status.Information < sizeof(AIMWRFLTR_VBR)))
    {
        return STATUS_DISK_CORRUPT_ERROR;
    }

    ULONG bytes = (ULONG)io_status.Information;
    FILE_STANDARD_INFORMATION info = { 0 };
    status = ZwQueryInformationFile(DeviceExtension->DiffDeviceHandle,
        &io_status, &info, sizeof info, FileStandardInformation);
    if (!NT_SUCCESS(status))
    {
        return status;
    }
    if (io_status.Information != sizeof info || info.EndOfFile.QuadPart != bytes)
    {
        return STATUS_DATA_ERROR;
    }

    RtlZeroMemory(buffer + bytes, length - bytes);
    return STATUS_SUCCESS;
}

static NTSTATUS
AIMWrFltrWriteHeaderSector(PDEVICE_EXTENSION DeviceExtension, PULONG Step = NULL)
{
    ULONG length = DeviceExtension->DiffDeviceSectorSize;
    PUCHAR buffer = DeviceExtension->DiffHeaderBuffer;

    // Initialization owns the sector read at open. After live I/O,
    // refresh the suffix (which can include private data) before saving.
    if (length > sizeof(AIMWRFLTR_VBR) && DeviceExtension->Statistics.Initialized)
    {
        if (Step != NULL)
        {
            *Step = AIMWRFLTR_STEP_READ_HEADER;
        }
        NTSTATUS status = AIMWrFltrReadHeaderSector(DeviceExtension, false);
        if (!NT_SUCCESS(status))
        {
            return status;
        }
    }

    if (Step != NULL)
    {
        *Step = AIMWRFLTR_STEP_WRITE_HEADER;
    }
    RtlCopyMemory(buffer, DeviceExtension->Statistics.DiffDeviceVbr.Raw.Bytes,
        sizeof(AIMWRFLTR_VBR));

    LARGE_INTEGER offset = { 0 };
    IO_STATUS_BLOCK io_status = { 0 };
    NTSTATUS status = AIMWrFltrSynchronousReadWrite(
        DeviceExtension->DiffDeviceObject, DeviceExtension->DiffFileObject,
        IRP_MJ_WRITE, buffer, length, &offset, NULL, &io_status);
    if (NT_SUCCESS(status) && io_status.Information != length)
    {
        return STATUS_DEVICE_DATA_ERROR;
    }

    return status;
}

// The same aligned transfers serve live preparation and terminal cleanup.
// Callers select terminal fallback unless a confirmed preparation
// remained closed to all mutations through normal removal.
static NTSTATUS
AIMWrFltrWriteDiffMetadata(PDEVICE_EXTENSION DeviceExtension, bool Terminal,
    ULONG& Step)
{
    if (!Terminal && !DeviceExtension->DiffMetadataDirty)
    {
        return STATUS_SUCCESS;
    }

    NTSTATUS status = AIMWrFltrWriteHeaderSector(DeviceExtension, &Step);
    if (!NT_SUCCESS(status))
    {
        DbgPrint(__FUNCTION__ ": Error saving diff file header: %#x\n", status);
        return status;
    }

    Step = AIMWRFLTR_STEP_WRITE_TABLE;
    LARGE_INTEGER offset = { 0 };
    IO_STATUS_BLOCK io_status = { 0 };
    const AIMWRFLTR_VBR_HEAD_FIELDS& head = DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head;
    offset.QuadPart = head.OffsetToAllocationTable;
    ULONG bytes = (ULONG)head.AllocationTableBlocks << DIFF_BLOCK_BITS;
    status = AIMWrFltrSynchronousReadWrite(
        DeviceExtension->DiffDeviceObject, DeviceExtension->DiffFileObject,
        IRP_MJ_WRITE, (PVOID)DeviceExtension->AllocationTable, bytes,
        &offset, NULL, &io_status);

    if (NT_SUCCESS(status) && io_status.Information != bytes)
    {
        status = STATUS_DEVICE_DATA_ERROR;
    }
    if (!NT_SUCCESS(status))
    {
        DbgPrint(__FUNCTION__ ": Error writing diff allocation table: %#x\n", status);
    }
    return status;
}

// Both live save and terminal cleanup use the synchronous backing handle.
// Require an exact success from the call and its completion status.
static NTSTATUS
AIMWrFltrFlushDiffFile(HANDLE File)
{
    IO_STATUS_BLOCK io_status = { 0 };
    NTSTATUS status = ZwFlushBuffersFile(File, &io_status);
    if (status == STATUS_SUCCESS)
    {
        status = io_status.Status;
    }
    return NT_SUCCESS(status) && status != STATUS_SUCCESS ? STATUS_DEVICE_DATA_ERROR : status;
}

// Worker only, after draining all earlier mutations and excluding new
// ones. Run at PASSIVE_LEVEL with special kernel APCs enabled and no
// spin lock held. The result covers this attempt only. Never infer a
// saved overlay from clean metadata or a previous statistics snapshot.
NTSTATUS
AIMWrFltrSaveDiffDevice(PDEVICE_EXTENSION DeviceExtension, PULONG FailedOperation)
{
    AIMWRFLTR_DEVICE_STATISTICS& stats = DeviceExtension->Statistics;
    *FailedOperation = AIMWRFLTR_STEP_INITIALIZE;
    if (!NT_SUCCESS(DeviceExtension->DiffInitializationError))
    {
        return DeviceExtension->DiffInitializationError;
    }
    if (stats.DelayWriteFailed)
    {
        *FailedOperation = AIMWRFLTR_STEP_DELAYED_WRITE;
        return NT_SUCCESS(stats.LastErrorCode) ? STATUS_DEVICE_DATA_ERROR : stats.LastErrorCode;
    }
    if (!stats.Initialized && !NT_SUCCESS(stats.LastErrorCode))
    {
        // Length discovery can fail before the target starts, without
        // latching a permanent DiffInitializationError.
        return stats.LastErrorCode;
    }
    if (!stats.IsProtected || !stats.Initialized || !DeviceExtension->AllocationTable ||
        !DeviceExtension->DiffHeaderBuffer || !DeviceExtension->DiffDeviceHandle ||
        !DeviceExtension->DiffDeviceObject || !DeviceExtension->DiffFileObject)
    {
        return STATUS_DEVICE_NOT_READY;
    }
    if (stats.IgnoreFlushBuffers || (DeviceExtension->DiffFileObject->Flags & FO_DELETE_ON_CLOSE))
    {
        return STATUS_INVALID_DEVICE_STATE;
    }

    NTSTATUS status = AIMWrFltrWriteDiffMetadata(DeviceExtension, false, *FailedOperation);
    if (NT_SUCCESS(status))
    {
        // An existing block can have new payload without a mapping change.
        *FailedOperation = AIMWRFLTR_STEP_FLUSH;
        status = AIMWrFltrFlushDiffFile(DeviceExtension->DiffDeviceHandle);
    }

    // Clear the dirty flag only after the backing flush. A retry must
    // be able to replay even a short table write.
    if (status == STATUS_SUCCESS)
    {
        DeviceExtension->DiffMetadataDirty = false;
        *FailedOperation = AIMWRFLTR_STEP_NONE;
    }
    else if (NT_SUCCESS(status))
    {
        status = STATUS_DEVICE_DATA_ERROR;
    }
    stats.LastErrorCode = status;
    return status;
}

NTSTATUS
AIMWrFltrCleanupDevice(IN PDEVICE_EXTENSION DeviceExtension)
{
#ifndef DBG
    PAGED_CODE();
#endif

    if (DeviceExtension->WorkerThread != NULL)
    {
#if DBG

        KIRQL current_irql = PASSIVE_LEVEL;
        KLOCK_QUEUE_HANDLE lock_handle = { 0 };
        ULONG items_in_queue = 0;

        AIMWrFltrAcquireLock(&DeviceExtension->ListLock, &lock_handle,
            current_irql);

        for (PLIST_ENTRY entry = DeviceExtension->ListHead.Flink;
            entry != &DeviceExtension->ListHead;
            entry = entry->Flink)
        {
            items_in_queue++;
        }

        AIMWrFltrReleaseLock(&lock_handle, &current_irql);

        DbgPrint(__FUNCTION__ ": Shutting down worker thread with %i items in queue\n",
            items_in_queue);

#endif

        DeviceExtension->ShutdownThread = true;
        DeviceExtension->StopWorker = true;
        KeSetEvent(&DeviceExtension->ListEvent, 0, FALSE);
        ZwWaitForSingleObject(DeviceExtension->WorkerThread, FALSE, NULL);
        ZwClose(DeviceExtension->WorkerThread);
        DeviceExtension->WorkerThread = NULL;
    }

    // Only the adapter handoff leaves a confirmed ID without an owner.
    // Legacy, abandoned and surprise removals always use the fallback.
    AIMWRFLTR_PREPARATION_STATE& state = DeviceExtension->Preparation;
    ASSERT(!state.Queued && !state.DirectMutations);
    bool confirmed = DeviceExtension->ShutdownThread &&
        !DeviceExtension->SurpriseRemoveDeviceSent && state.AttachmentId &&
        state.PreparationId && !state.Owner && !DeviceExtension->DiffMetadataDirty &&
        !DeviceExtension->Statistics.DelayWriteFailed &&
        NT_SUCCESS(DeviceExtension->DiffInitializationError);
    if (state.Owner)
    {
        ASSERT(state.PreparationId);
        ObDereferenceObject(state.Owner);
    }
    RtlZeroMemory(&state, sizeof(state));

    NTSTATUS status = DeviceExtension->DiffInitializationError;
    if (DeviceExtension->DiffDeviceHandle == NULL && NT_SUCCESS(status))
    {
        // Cleanup can run again at removal after an early open failure.
        status = DeviceExtension->Statistics.LastErrorCode;
    }
    if (DeviceExtension->Statistics.Initialized)
    {
        if (DeviceExtension->Statistics.DelayWriteFailed)
        {
            status = DeviceExtension->Statistics.LastErrorCode;
            if (NT_SUCCESS(status))
            {
                status = STATUS_DEVICE_DATA_ERROR;
            }
        }

        // All retained writes have drained. A live save attempt never
        // relinquishes the mappings. Only terminal cleanup releases them.
        if (!confirmed)
        {
            ULONG step = AIMWRFLTR_STEP_NONE;
            NTSTATUS save_status = AIMWrFltrWriteDiffMetadata(DeviceExtension, true, step);
            if (NT_SUCCESS(status))
            {
                status = save_status;
            }
        }
        DeviceExtension->Statistics.Initialized = FALSE;
    }

    if (DeviceExtension->AllocationTable != NULL)
    {
        ExFreePool((PVOID)DeviceExtension->AllocationTable);
        DeviceExtension->AllocationTable = NULL;
    }

    if (DeviceExtension->WorkerBuffer != NULL)
    {
        ExFreePool(DeviceExtension->WorkerBuffer);
        DeviceExtension->WorkerBuffer = NULL;
    }

    if (DeviceExtension->DiffHeaderBuffer != NULL)
    {
        ExFreePool(DeviceExtension->DiffHeaderBuffer);
        DeviceExtension->DiffHeaderBuffer = NULL;
        DeviceExtension->DiffDeviceSectorSize = 0;
    }

    if (DeviceExtension->DiffFileObject != NULL)
    {
        ObDereferenceObject(DeviceExtension->DiffFileObject);
        DeviceExtension->DiffDeviceObject = NULL;
        DeviceExtension->DiffFileObject = NULL;
    }

    if (DeviceExtension->DiffDeviceHandle != NULL)
    {
        NTSTATUS flush_status = AIMWrFltrFlushDiffFile(DeviceExtension->DiffDeviceHandle);
        NTSTATUS close_status = ZwClose(DeviceExtension->DiffDeviceHandle);
        if (!NT_SUCCESS(flush_status) || !NT_SUCCESS(close_status))
        {
            DbgPrint(__FUNCTION__ ": Final overlay flush %#x, close %#x\n", flush_status, close_status);
        }
        DeviceExtension->DiffDeviceHandle = NULL;
        if (NT_SUCCESS(status))
        {
            status = NT_SUCCESS(flush_status) ? close_status : flush_status;
        }
    }

    DeviceExtension->Statistics.LastErrorCode = status;
    return status;
}

// Do not let a later statistics query silently retry failed metadata
// initialization. A not-yet-started target can still retry length discovery.
static NTSTATUS
AIMWrFltrFailInitialization(PDEVICE_EXTENSION DeviceExtension, NTSTATUS Status)
{
    DeviceExtension->DiffInitializationError = Status;
    DeviceExtension->Statistics.LastErrorCode = Status;
    return Status;
}
// Called from both AddDevice paths at PASSIVE_LEVEL, after obtaining the
// backing object and before the first VBR read. Never use guest geometry.
static NTSTATUS
AIMWrFltrPrepareDiffIo(PDEVICE_EXTENSION DeviceExtension)
{
    if (DeviceExtension->DiffHeaderBuffer != NULL)
    {
        return STATUS_SUCCESS;
    }

    PDEVICE_OBJECT backing = DeviceExtension->DiffDeviceObject;
    ULONG alignment = backing->AlignmentRequirement;

    // Pool allocations of at least one page are page aligned. This also
    // covers the allocation table and the worker's block buffer.
    if (alignment >= PAGE_SIZE || (alignment & (alignment + 1)) != 0)
    {
        return STATUS_NOT_SUPPORTED;
    }

    ULONG sector = backing->SectorSize;
    if (sector < SECTOR_SIZE)
    {
        // A byte-addressable device or redirector may use a placeholder.
        sector = 0;
    }
    if ((sector & (sector - 1)) != 0)
    {
        return STATUS_NOT_SUPPORTED;
    }

    // AWEAlloc is a byte-addressable FILE_DEVICE_NULL device. Do not
    // require filesystem queries for it or for buffered backing objects.
    if (backing->DeviceType == FILE_DEVICE_NULL ||
        (DeviceExtension->DiffFileObject->Flags & FO_NO_INTERMEDIATE_BUFFERING) == 0)
    {
        sector = max(sector, (ULONG)SECTOR_SIZE);
    }
    else
    {
#if NTDDI_VERSION >= NTDDI_WIN7 && !defined(_M_IA64)
        IO_STATUS_BLOCK io_status = { 0 };
        FILE_FS_SECTOR_SIZE_INFORMATION ssi = { 0 };
        NTSTATUS status = ZwQueryVolumeInformationFile(
            DeviceExtension->DiffDeviceHandle, &io_status, &ssi,
            sizeof ssi, FileFsSectorSizeInformation);

        if (NT_SUCCESS(status) && io_status.Information == sizeof ssi)
        {
            // Atomicity is not a logical transfer constraint. Retain the
            // old redirector hint only when neither logical size is known.
            ULONG logical = ssi.LogicalBytesPerSector;
            if (logical == 0 && sector == 0)
            {
                logical = ssi.FileSystemEffectivePhysicalBytesPerSectorForAtomicity;
            }

            if (logical != 0 && (logical < SECTOR_SIZE ||
                (logical & (logical - 1)) != 0))
            {
                return STATUS_NOT_SUPPORTED;
            }

            sector = max(sector, logical);
        }
#endif
        // Some redirectors expose neither size. A 4 KiB transfer covers
        // both supported Windows disk geometries in that case.
        if (sector == 0 && (backing->DeviceType == FILE_DEVICE_NETWORK_FILE_SYSTEM ||
            (backing->Characteristics & FILE_REMOTE_DEVICE) != 0))
        {
            sector = 4096;
        }
    }

    if (sector == 0 || sector > DIFF_BLOCK_SIZE)
    {
        return STATUS_NOT_SUPPORTED;
    }

    // Reserve the scratch space now so teardown need not allocate it.
    DeviceExtension->DiffHeaderBuffer = (PUCHAR)ExAllocateNonPagedPool(
        max(sector, (ULONG)PAGE_SIZE));
    if (DeviceExtension->DiffHeaderBuffer == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    DeviceExtension->DiffDeviceSectorSize = sector;
    return STATUS_SUCCESS;
}

NTSTATUS
AIMWrFltrReadDiffDeviceVbr(IN PDEVICE_EXTENSION DeviceExtension)
{
    NTSTATUS prepare_status = AIMWrFltrPrepareDiffIo(DeviceExtension);
    if (!NT_SUCCESS(prepare_status))
    {
        return AIMWrFltrFailInitialization(DeviceExtension, prepare_status);
    }

    // Read diff volume VBR
    if (*(PULONGLONG)DeviceExtension->Statistics.DiffDeviceVbr.Raw.Bytes == 0)
    {
        NTSTATUS status = AIMWrFltrReadHeaderSector(DeviceExtension, true);
        if (!NT_SUCCESS(status))
        {
            return AIMWrFltrFailInitialization(DeviceExtension, status);
        }

        RtlCopyMemory(DeviceExtension->Statistics.DiffDeviceVbr.Raw.Bytes,
            DeviceExtension->DiffHeaderBuffer, sizeof(AIMWRFLTR_VBR));

        // If this is the wrong file type = VBR magic mismatch
        if (RtlCompareMemoryUlong(
            DeviceExtension->Statistics.DiffDeviceVbr.Raw.Bytes,
            sizeof(DeviceExtension->Statistics.DiffDeviceVbr), 0) !=
            sizeof(DeviceExtension->Statistics.DiffDeviceVbr) &&
            ((DeviceExtension->Statistics.DiffDeviceVbr.Fields.Foot.
                VbrSignature != vbr_signature) ||
                !RtlEqualMemory(diff_file_magic,
                    DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                    Magic, sizeof(diff_file_magic)) ||
                DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                DiffBlockBits != DIFF_BLOCK_BITS))
        {
            DbgPrint(__FUNCTION__ ": Diff device VBR for %p is invalid.\n",
                DeviceExtension->DeviceObject);

#if DBG
            if (!KD_REFRESH_DEBUGGER_NOT_PRESENT)
                DbgBreakPoint();
#endif

            return AIMWrFltrFailInitialization(DeviceExtension, STATUS_WRONG_VOLUME);
        }

        if (DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
            MajorVersion != major_version)
        {
            DbgPrint(__FUNCTION__ ": Overwriting incompatible version. Found in VBR %i:%i, expected %i:%i.\n",
                DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                MajorVersion,
                DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                MinorVersion,
                major_version,
                minor_version);

            RtlZeroMemory(DeviceExtension->Statistics.DiffDeviceVbr.Raw.Bytes,
                sizeof(DeviceExtension->Statistics.DiffDeviceVbr));
        }
        else if (DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
            MinorVersion != minor_version)
        {
            DbgPrint(__FUNCTION__ ": Minor version mismatch. Found in VBR %i:%i, expected %i:%i.\n",
                DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                MajorVersion,
                DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                MinorVersion,
                major_version,
                minor_version);
        }

        RtlCopyMemory(DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
            Magic, diff_file_magic, sizeof(diff_file_magic));

        DeviceExtension->Statistics.DiffDeviceVbr.Fields.Foot.VbrSignature =
            vbr_signature;

        DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.MajorVersion =
            major_version;

        DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.DiffBlockBits =
            DIFF_BLOCK_BITS;

        if (DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
            OffsetToAllocationTable == 0)
        {
            DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                OffsetToAllocationTable = DIFF_BLOCK_SIZE;
        }
    }

    return STATUS_SUCCESS;
}


NTSTATUS
AIMWrFltrInitializeDiffDeviceUnsafe(IN PDEVICE_EXTENSION DeviceExtension)
{
    NTSTATUS status;

    if (!DeviceExtension->Statistics.IsProtected)
    {
        DbgPrint(__FUNCTION__ ": Diff init called for not-protected volume. Previous calls may have failed.\n");
        return STATUS_SUCCESS;
    }

    if (!NT_SUCCESS(DeviceExtension->DiffInitializationError))
    {
        return DeviceExtension->DiffInitializationError;
    }
    if (DeviceExtension->Statistics.Initialized)
    {
        return STATUS_SUCCESS;
    }

    // Query volume size
    if (DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.Size.QuadPart ==
        0)
    {
        GET_LENGTH_INFORMATION length = { 0 };

        status = AIMWrFltrSynchronousDeviceControl(
            DeviceExtension->TargetDeviceObject,
            NULL,
            IRP_MJ_DEVICE_CONTROL,
            IOCTL_DISK_GET_LENGTH_INFO,
            &length,
            0,
            sizeof length);

        if (!NT_SUCCESS(status))
        {
            KdPrint((__FUNCTION__ ": Error querying volume size: %#x.\n",
                status));

            DeviceExtension->Statistics.LastErrorCode = status;

            // No point doing more work here right now. Continue next time this
            // function is called, when underlying device is started and ready.
            return status;
        }

        DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.Size =
            length.Length;
    }

    LONGLONG size = DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.Size.QuadPart;
    if (size <= 0)
    {
        return AIMWrFltrFailInitialization(DeviceExtension, STATUS_INVALID_PARAMETER);
    }
    ULONGLONG number_of_blocks = DIFF_GET_NUMBER_OF_BLOCKS((ULONGLONG)size);
    ULONGLONG alloc_table_blocks =
        DIFF_GET_NUMBER_OF_BLOCKS(sizeof(LONG) * number_of_blocks) + 1;
    if (number_of_blocks + alloc_table_blocks >= MAXLONG ||
        alloc_table_blocks > (MAXULONG >> DIFF_BLOCK_BITS))
    {
        return AIMWrFltrFailInitialization(DeviceExtension, STATUS_NOT_SUPPORTED);
    }

    DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.AllocationTableBlocks =
        (LONG)alloc_table_blocks;
    DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
        SizeOfAllocationTable = (LONGLONG)DeviceExtension->Statistics.
        DiffDeviceVbr.Fields.Head.AllocationTableBlocks <<
        (DIFF_BLOCK_BITS - SECTOR_BITS);

    const AIMWRFLTR_VBR_HEAD_FIELDS& head = DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head;
    const LONGLONG max_offset = (MAXLONGLONG - DIFF_BLOCK_OFFSET_MASK) >> SECTOR_BITS;
    if (head.OffsetToLogData < 0 || head.SizeOfLogData < 0 ||
        head.OffsetToLogData > max_offset - head.SizeOfLogData ||
        head.OffsetToPrivateData < 0 || head.SizeOfPrivateData < 0 ||
        head.OffsetToPrivateData > max_offset - head.SizeOfPrivateData)
    {
        return AIMWrFltrFailInitialization(DeviceExtension, STATUS_DISK_CORRUPT_ERROR);
    }

    LONGLONG free_offset = DIFF_BLOCK_SIZE;

    if (DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
        OffsetToLogData > free_offset)
    {
        free_offset = DeviceExtension->Statistics.DiffDeviceVbr.Fields.
            Head.OffsetToLogData + DeviceExtension->Statistics.
            DiffDeviceVbr.Fields.Head.SizeOfLogData;
    }

    if (DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
        OffsetToPrivateData > free_offset)
    {
        free_offset = DeviceExtension->Statistics.DiffDeviceVbr.Fields.
            Head.OffsetToPrivateData + DeviceExtension->Statistics.
            DiffDeviceVbr.Fields.Head.SizeOfPrivateData;
    }

    free_offset <<= SECTOR_BITS;

    free_offset = (free_offset + DIFF_BLOCK_OFFSET_MASK) &
        DIFF_BLOCK_BASE_MASK;

    free_offset >>= SECTOR_BITS;

    DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
        OffsetToAllocationTable = free_offset;

    DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
        OffsetToFirstAllocatedBlock = DeviceExtension->Statistics.
        DiffDeviceVbr.Fields.Head.OffsetToAllocationTable +
        DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
        SizeOfAllocationTable;

    LONGLONG initial_block = head.OffsetToFirstAllocatedBlock >> (DIFF_BLOCK_BITS - SECTOR_BITS);
    if (initial_block >= MAXLONG || head.LastAllocatedBlock < 0)
    {
        return AIMWrFltrFailInitialization(DeviceExtension, STATUS_DISK_CORRUPT_ERROR);
    }
    if (head.LastAllocatedBlock == 0)
    {
        DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
            LastAllocatedBlock = (LONG)
            (DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.
                OffsetToFirstAllocatedBlock >>
                (DIFF_BLOCK_BITS - SECTOR_BITS));
    }

    LARGE_INTEGER lower_offset = { 0 };
    lower_offset.QuadPart =
        DeviceExtension->Statistics.DiffDeviceVbr.Fields.Head.OffsetToAllocationTable;

    // Keep the existing on-disk offset convention. Never round a table
    // write into adjacent data or truncate its byte count to ULONG.
    if (lower_offset.QuadPart < (LONGLONG)DIFF_BLOCK_SIZE ||
        (lower_offset.QuadPart & (DeviceExtension->DiffDeviceSectorSize - 1)) != 0)
    {
        return AIMWrFltrFailInitialization(DeviceExtension, STATUS_DISK_CORRUPT_ERROR);
    }

    ULONG bytes = (ULONG)alloc_table_blocks << DIFF_BLOCK_BITS;
    PLONG table = (PLONG)ExAllocateNonPagedPool(bytes);
    if (table == NULL)
    {
        return AIMWrFltrFailInitialization(DeviceExtension, STATUS_INSUFFICIENT_RESOURCES);
    }

    // Do not publish a partially read table or modify the header if
    // allocation or table loading fails.
    IO_STATUS_BLOCK io_status = { 0 };
    status = AIMWrFltrSynchronousReadWrite(
        DeviceExtension->DiffDeviceObject, DeviceExtension->DiffFileObject,
        IRP_MJ_READ, table, bytes, &lower_offset, NULL, &io_status);

    if (status == STATUS_END_OF_FILE && io_status.Information == 0)
    {
        status = STATUS_SUCCESS;
    }
    // A new file has no table yet. Once the header references payload
    // blocks we must be able to read every live slot, even on a short read.
    if (NT_SUCCESS(status) && (io_status.Information > bytes ||
        (head.LastAllocatedBlock > initial_block &&
            io_status.Information < number_of_blocks * sizeof(LONG))))
    {
        status = STATUS_DATA_ERROR;
    }
    if (NT_SUCCESS(status))
    {
        RtlZeroMemory((PUCHAR)table + io_status.Information, bytes - io_status.Information);
        status = AIMWrFltrWriteHeaderSector(DeviceExtension);
    }
    if (!NT_SUCCESS(status))
    {
        ExFreePool(table);
        return AIMWrFltrFailInitialization(DeviceExtension, status);
    }

    DeviceExtension->AllocationTable = table;
    DeviceExtension->Statistics.LastErrorCode = STATUS_SUCCESS;
    DeviceExtension->Statistics.Initialized = TRUE;
    return STATUS_SUCCESS;
}
