
/// fltstats.h
/// AIM Write Filter - Kernel/User mode global definitions.
/// 
/// Copyright (c) 2012-2025, Arsenal Consulting, Inc. (d/b/a Arsenal Recon) <http://www.ArsenalRecon.com>
/// This source code and API are available under the terms of the Affero General Public
/// License v3.
///
/// Please see LICENSE.txt for full license terms, including the availability of
/// proprietary exceptions.
/// Questions, comments, or requests for clarification: http://ArsenalRecon.com/contact/
///


#ifndef _NTDEF_
typedef LONG NTSTATUS, *PNTSTATUS;
#endif

//
// Basic name of diff device full event.
//

#define AIMWRFLTR_DIFF_FULL_EVENT_NAME L"AIMWrFltrDiffFullEvent"

//
// Path to diff device full event that can be used in calls to OpenEvent.
//

#define AIMWRFLTR_DIFF_FULL_EVENT_PATH L"Global\\" AIMWRFLTR_DIFF_FULL_EVENT_NAME

//
// Driver name and file path
//

#define AIMWRFLTR_SERVICE_NAME L"aimwrfltr"
#define AIMWRFLTR_SERVICE_PATH L"system32\\drivers\\" AIMWRFLTR_SERVICE_NAME L".sys"

#define IOCTL_AIMWRFLTR_BASE                    0x8844UL

//
// IOCTL_AIMWRFLTR_GET_DEVICE_DATA
//
// This IOCTL is used to request a copy of the AIMWRFLTR_DEVICE_STATISTICS object
// that the filter driver is currently using for a filtered device.
//
// Size of output buffer for this request need to be at least
// sizeof(AIMWRFLTR_DEVICE_STATISTICS).
//

#define IOCTL_AIMWRFLTR_GET_DEVICE_DATA         CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD01UL, METHOD_BUFFERED, FILE_ANY_ACCESS)

//
// IOCTL_AIMWRFLTR_DELETE_ON_CLOSE
//
// Deletes the write overlay image file after use. Also sets this filter driver to
// silently ignore flush requests to improve performance when integrity of the write
// overlay image is not needed for future sessions.
//

#define IOCTL_AIMWRFLTR_DELETE_ON_CLOSE         CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD01UL, METHOD_NEITHER, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

//
// IOCTL_AIMWRFLTR_READ_PRIVATE_DATA
//
// This IOCTL is used to request data from private data block stored
// at diff volume.
//
// Input data: LONGLONG value that specifies offset in bytes within
// private data where data read should begin.
//
// Input data length: sizeof(LONGLONG) = 8
//
// Output data: Buffer large enough to receive the read data.
//
// Output data length: Number of bytes to read.
//
// Bytes returned: Upon return, the number of bytes actually read and
// placed in output buffer.
//

#define IOCTL_AIMWRFLTR_READ_PRIVATE_DATA       CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD02UL, METHOD_OUT_DIRECT, FILE_READ_ACCESS)

//
// IOCTL_AIMWRFLTR_WRITE_PRIVATE_DATA
//
// This IOCTL is used to write data to private data block stored
// at diff volume. Note that data and length to write are passed as
// "output" to this IOCTL. "Input" buffer holds the byte offset where
// write should start.
//
// Input data: LONGLONG value that specifies offset in bytes within
// private data where data should be written.
//
// Input data length: sizeof(LONGLONG) = 8
//
// Output data: Buffer that holds data to be written.
//
// Output data length: Number of bytes to write from buffer.
//
// Bytes returned: Upon return, the number of bytes actually written.
//

#define IOCTL_AIMWRFLTR_WRITE_PRIVATE_DATA      CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD03UL, METHOD_IN_DIRECT, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

//
// IOCTL_AIMWRFLTR_READ_LOG_DATA
//
// This IOCTL is used to request data from log data block stored
// at diff volume.
//
// Input data: LONGLONG value that specifies offset in bytes within
// log data where data read should begin.
//
// Input data length: sizeof(LONGLONG) = 8
//
// Output data: Buffer large enough to receive the read data.
//
// Output data length: Number of bytes to read.
//
// Bytes returned: Upon return, the number of bytes actually read and
// placed in output buffer.
//

#define IOCTL_AIMWRFLTR_READ_LOG_DATA           CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD04UL, METHOD_OUT_DIRECT, FILE_READ_ACCESS)

//
// IOCTL_AIMWRFLTR_WRITE_LOG_DATA
//
// This IOCTL is used to write data to log data block stored
// at diff volume. Note that data and length to write are passed as
// "output" to this IOCTL. "Input" buffer holds the byte offset where
// write should start.
//
// Input data: LONGLONG value that specifies offset in bytes within
// log data where data should be written.
//
// Input data length: sizeof(LONGLONG) = 8
//
// Output data: Buffer that holds data to be written.
//
// Output data length: Number of bytes to write from buffer.
//
// Bytes returned: Upon return, the number of bytes actually written.
//

#define IOCTL_AIMWRFLTR_WRITE_LOG_DATA          CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD05UL, METHOD_IN_DIRECT, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

//
// Owner negotiation v1. After a disk QUERY returns READY, open
// AIMWRFLTR_OWNER_PATH followed by the attachment ID as 16 uppercase
// hexadecimal digits (no 0x). Use read/write access. BIND_OWNER is a
// one-time buffered exchange on this control open. Both lengths must
// equal Size. DiskHandle is a read/write physical disk handle in the
// issuing process, zero-extended from its low 32 bits. The driver takes
// no lasting reference to it. Only a complete matching reply with the
// handle cleared allows use of the control. On uncertainty close it.
// Never fall back to preparing directly on a disk.
//
#define AIMWRFLTR_OWNER_NAME                    L"AIMWrFltrOwner-"
#define AIMWRFLTR_OWNER_PATH                    L"\\\\?\\GLOBALROOT\\Device\\" AIMWRFLTR_OWNER_NAME
#define IOCTL_AIMWRFLTR_BIND_OWNER              CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD08UL, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define AIMWRFLTR_OWNER_VERSION                 1UL

typedef struct _AIMWRFLTR_OWNER_BINDING
{
    ULONG Size;
    ULONG Version;
    ULONGLONG AttachmentId;
    ULONGLONG DiskHandle;
} AIMWRFLTR_OWNER_BINDING, *PAIMWRFLTR_OWNER_BINDING;

FORCEINLINE
BOOLEAN AIMWrFltrOwnerBound(const AIMWRFLTR_OWNER_BINDING* Request,
    NTSTATUS TransportStatus, ULONG BytesReturned, const AIMWRFLTR_OWNER_BINDING* Reply)
{
    return Request && Request->Size == sizeof(*Request) &&
        Request->Version == AIMWRFLTR_OWNER_VERSION && Request->AttachmentId &&
        Request->DiskHandle && Request->DiskHandle < 0xFFFFFFFFUL &&
        TransportStatus == 0 && BytesReturned == sizeof(*Reply) && Reply &&
        Reply->Size == Request->Size && Reply->Version == Request->Version &&
        Reply->AttachmentId == Request->AttachmentId && !Reply->DiskHandle;
}

//
// One METHOD_BUFFERED request/reply. Both lengths and Size must be exactly
// sizeof(AIMWRFLTR_PREPARATION). Query the disk for discovery. Use the
// bound owner for PREPARE and ABORT. Zero Result, FailedOperation and
// Status on input. No pointers, native-sized fields, C++ enums or
// changes to the statistics ABI.
//
// QUERY takes zero IDs and never initializes or writes the overlay. READY
// returns a nonzero attachment ID. PREPARE echoes it with PreparationId=0.
// Only a full PREPARED reply with matching version, operation, attachment,
// nonzero preparation ID and STATUS_SUCCESS confirms a save. ABORT echoes
// both IDs on the same open. IDs are opaque and must not be reused across
// attachments or attempts. The IDs do not authorize a different open.
//
// Invalid requests fail the IOCTL without output (STATUS_REVISION_MISMATCH
// for an unknown version). An old stack can reject a valid QUERY with
// STATUS_INVALID_DEVICE_REQUEST or STATUS_NOT_SUPPORTED. Never interpret
// other transport errors, cancellation, short replies or an error from a
// negotiated operation as legacy support. FAILED carries the original
// NTSTATUS and failing step even when DeviceIoControl itself succeeds.
//
#define IOCTL_AIMWRFLTR_PREPARATION             CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD06UL, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define AIMWRFLTR_PREPARATION_VERSION           1UL

#define AIMWRFLTR_QUERY                         1UL
#define AIMWRFLTR_PREPARE                       2UL
#define AIMWRFLTR_ABORT                         3UL

#define AIMWRFLTR_RESULT_UNAVAILABLE            1UL
#define AIMWRFLTR_RESULT_DISPOSABLE             2UL
#define AIMWRFLTR_RESULT_READY                  3UL
#define AIMWRFLTR_RESULT_BUSY                   4UL
#define AIMWRFLTR_RESULT_PREPARED               5UL
#define AIMWRFLTR_RESULT_ABORTED                6UL
#define AIMWRFLTR_RESULT_FAILED                 7UL

#define AIMWRFLTR_STEP_NONE                     0UL
#define AIMWRFLTR_STEP_INITIALIZE               1UL
#define AIMWRFLTR_STEP_DELAYED_WRITE            2UL
#define AIMWRFLTR_STEP_READ_HEADER              3UL
#define AIMWRFLTR_STEP_WRITE_HEADER             4UL
#define AIMWRFLTR_STEP_WRITE_TABLE              5UL
#define AIMWRFLTR_STEP_FLUSH                    6UL

typedef struct _AIMWRFLTR_PREPARATION
{
    ULONG Size;
    ULONG Version;
    ULONG Operation;
    ULONG Result;
    ULONGLONG AttachmentId;
    ULONGLONG PreparationId;
    ULONG FailedOperation;
    NTSTATUS Status;
} AIMWRFLTR_PREPARATION, *PAIMWRFLTR_PREPARATION;

//
// Confirmed removal is opt-in and targets one disk. It never uses the
// legacy adapter remove command. After BIND_OWNER, use that control open
// for REMOVE_QUERY, PREPARE and REMOVE_COMMIT, in order.
// Only proceed after READY, REMOVE_SUPPORTED and PREPARED respectively.
// Keep the control and adapter opens valid through the decision.
//
// METHOD_BUFFERED, exactly sizeof(AIMWRFLTR_CONFIRMED_REMOVE) each way.
// DeviceNumber is the 24-bit path/target/LUN, never IMSCSI_ALL_DEVICES.
// AdapterHandle is the caller's read/write adapter handle, zero-extended
// from its low 32 bits on all architectures. No pointers or kernel handles.
// QUERY echoes the attachment returned by PREPARATION QUERY and sets
// PreparationId to zero. COMMIT echoes both IDs from the save receipt.
// Neither IDs nor a device number confer access. Zero Result and Status
// on input. A complete reply echoes all inputs except AdapterHandle,
// which is cleared, and returns Result and Status.
//
// Only an initial capability query can identify a legacy stack by
// STATUS_INVALID_DEVICE_REQUEST or STATUS_NOT_SUPPORTED without output.
// Never retry COMMIT by number. A matching REFUSED means this request did
// not commit and carries the original failure. It does not undo a prior
// decision. An uncertain outcome requires independent recovery checks.
//
#define IOCTL_AIMWRFLTR_CONFIRMED_REMOVE        CTL_CODE(IOCTL_AIMWRFLTR_BASE, 0xD07UL, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define AIMWRFLTR_REMOVE_VERSION                1UL

#define AIMWRFLTR_REMOVE_QUERY                  1UL
#define AIMWRFLTR_REMOVE_COMMIT                 2UL

#define AIMWRFLTR_REMOVE_UNSUPPORTED            1UL
#define AIMWRFLTR_REMOVE_SUPPORTED              2UL
#define AIMWRFLTR_REMOVE_REFUSED                3UL
#define AIMWRFLTR_REMOVE_ACCEPTED               4UL
#define AIMWRFLTR_REMOVE_INDETERMINATE          5UL

typedef struct _AIMWRFLTR_CONFIRMED_REMOVE
{
    ULONG Size;
    ULONG Version;
    ULONG Operation;
    ULONG DeviceNumber;
    ULONGLONG AttachmentId;
    ULONGLONG PreparationId;
    ULONGLONG AdapterHandle;
    ULONG Result;
    NTSTATUS Status;
} AIMWRFLTR_CONFIRMED_REMOVE, *PAIMWRFLTR_CONFIRMED_REMOVE;

FORCEINLINE
BOOLEAN AIMWrFltrValidRemoveRequest(const AIMWRFLTR_CONFIRMED_REMOVE* Request)
{
    return Request != NULL && Request->Size == sizeof(*Request) &&
        Request->Version == AIMWRFLTR_REMOVE_VERSION &&
        !Request->Result && !Request->Status && Request->AttachmentId != 0 &&
        Request->DeviceNumber < 0x00FFFFFFUL &&
        Request->AdapterHandle != 0 && Request->AdapterHandle < 0xFFFFFFFFUL &&
        ((Request->Operation == AIMWRFLTR_REMOVE_QUERY && !Request->PreparationId) ||
            (Request->Operation == AIMWRFLTR_REMOVE_COMMIT && Request->PreparationId));
}

//
// Compare against an independent copy of the input. Supply zero transport
// status only for a successful, completed call. Preserve transport errors
// separately. A short, failed or mismatched exchange proves no decision.
//
FORCEINLINE
ULONG AIMWrFltrRemoveResult(const AIMWRFLTR_CONFIRMED_REMOVE* Request,
    NTSTATUS TransportStatus, ULONG BytesReturned,
    const AIMWRFLTR_CONFIRMED_REMOVE* Reply)
{
    if (!AIMWrFltrValidRemoveRequest(Request))
    {
        return AIMWRFLTR_REMOVE_INDETERMINATE;
    }
    // STATUS_INVALID_DEVICE_REQUEST and STATUS_NOT_SUPPORTED. User-mode
    // consumers need not include ntstatus.h to use the shared header.
    if (Request->Operation == AIMWRFLTR_REMOVE_QUERY && !BytesReturned &&
        (TransportStatus == (NTSTATUS)0xC0000010L || TransportStatus == (NTSTATUS)0xC00000BBL))
    {
        return AIMWRFLTR_REMOVE_UNSUPPORTED;
    }

    if (TransportStatus != 0 || BytesReturned != sizeof(*Reply) || Reply == NULL ||
        Reply->Size != Request->Size || Reply->Version != Request->Version ||
        Reply->Operation != Request->Operation || Reply->DeviceNumber != Request->DeviceNumber ||
        Reply->AttachmentId != Request->AttachmentId || Reply->PreparationId != Request->PreparationId ||
        Reply->AdapterHandle != 0)
    {
        return AIMWRFLTR_REMOVE_INDETERMINATE;
    }

    if (Reply->Status == 0)
    {
        if (Request->Operation == AIMWRFLTR_REMOVE_QUERY &&
            (Reply->Result == AIMWRFLTR_REMOVE_SUPPORTED || Reply->Result == AIMWRFLTR_REMOVE_UNSUPPORTED))
        {
            return Reply->Result;
        }
        if (Request->Operation == AIMWRFLTR_REMOVE_COMMIT && Reply->Result == AIMWRFLTR_REMOVE_ACCEPTED)
        {
            return AIMWRFLTR_REMOVE_ACCEPTED;
        }
    }

    return Reply->Status < 0 && Reply->Result == AIMWRFLTR_REMOVE_REFUSED ?
        AIMWRFLTR_REMOVE_REFUSED : AIMWRFLTR_REMOVE_INDETERMINATE;
}

//
// After refusal or an indeterminate COMMIT, send ABORT with both IDs
// on the original bound control open. Compare its reply with a saved copy
// of the COMMIT input. A complete match proves only that this reservation
// was withdrawn before acceptance. Independently revalidate the running
// disk and volume ownership before rollback. Never restore on uncertainty,
// even if a subsequent query reports READY or the device number is free.
//
FORCEINLINE
BOOLEAN AIMWrFltrAbortConfirmed(const AIMWRFLTR_CONFIRMED_REMOVE* Attempt,
    NTSTATUS TransportStatus, ULONG BytesReturned,
    const AIMWRFLTR_PREPARATION* Reply)
{
    return AIMWrFltrValidRemoveRequest(Attempt) &&
        Attempt->Operation == AIMWRFLTR_REMOVE_COMMIT &&
        TransportStatus == 0 && BytesReturned == sizeof(*Reply) && Reply != NULL &&
        Reply->Size == sizeof(*Reply) && Reply->Version == AIMWRFLTR_PREPARATION_VERSION &&
        Reply->Operation == AIMWRFLTR_ABORT && Reply->Result == AIMWRFLTR_RESULT_ABORTED &&
        Reply->AttachmentId == Attempt->AttachmentId && Reply->PreparationId == Attempt->PreparationId &&
        Reply->FailedOperation == AIMWRFLTR_STEP_NONE && Reply->Status == 0;
}

//
// Fields at the beginning of diff volume 512 byte VBR
//

typedef struct _AIMWRFLTR_VBR_HEAD_FIELDS
{
    UCHAR Magic[16];        // Bytes 0xF4 0xEB followed by the string "AIMWriteFilter"

    ULONG MajorVersion;     // will be increased if there's significant, backward incompatible changes in the format
    ULONG MinorVersion;     // will be increased for each change that is backward compatible within the current MajorVersion

    // All sizes and offsets in 512 byte units.

    LONGLONG OffsetToPrivateData;
    LONGLONG SizeOfPrivateData;

    LONGLONG OffsetToLogData;
    LONGLONG SizeOfLogData;

    LONGLONG OffsetToAllocationTable;
    LONGLONG SizeOfAllocationTable;

    LONGLONG OffsetToFirstAllocatedBlock;

    //
    // Total size of protected volume in bytes.
    //
    LARGE_INTEGER Size;

    //
    // Number of allocation blocks reserved at the beginning of
    // diff device for future use for saving allocation table
    // between reboots.
    //
    LONG AllocationTableBlocks;

    //
    // Last allocated block at diff device.
    //
    LONG LastAllocatedBlock;

    //
    // Number of bits in block size calculations.
    //
    UCHAR DiffBlockBits;

} AIMWRFLTR_VBR_HEAD_FIELDS, *PAIMWRFLTR_VBR_HEAD_FIELDS;

//
// Fields at the end of diff volume 512 byte VBR
//

typedef union _AIMWRFLTR_VBR_FOOT_FIELDS
{
    UCHAR Bytes[2];

    USHORT VbrSignature;

} AIMWRFLTR_VBR_FOOT_FIELDS, *PAIMWRFLTR_VBR_FOOT_FIELDS;

//
// Fields at the end of diff volume 512 byte VBR
//

typedef struct _AIMWRFLTR_VBR_RAW
{
    UCHAR Bytes[512];

} AIMWRFLTR_VBR_RAW, *PAIMWRFLTR_VBR_RAW;

//
// Complete diff volume 512 byte VBR
//

typedef union _AIMWRFLTR_VBR
{
    AIMWRFLTR_VBR_RAW Raw;

    struct
    {
        AIMWRFLTR_VBR_HEAD_FIELDS Head;

        CHAR NotUsed[sizeof(AIMWRFLTR_VBR_RAW) -
            sizeof(AIMWRFLTR_VBR_HEAD_FIELDS) -
            sizeof(AIMWRFLTR_VBR_FOOT_FIELDS)];

        AIMWRFLTR_VBR_FOOT_FIELDS Foot;

    } Fields;

} AIMWRFLTR_VBR, *PAIMWRFLTR_VBR;

//
// Device statistics
//

typedef struct _AIMWRFLTR_DEVICE_STATISTICS
{
    //
    // Version of structure. Set to sizeof(AIMWRFLTR_DEVICE_STATISTICS)
    //
    ULONG Version;

    //
    // TRUE if volume is protected by filter driver, FALSE otherwise.
    //
    ULONG IsProtected : 1;

    ULONG Reserved1 : 7;

    //
    // TRUE if all initialization is complete for protection of this
    // device
    //
    ULONG Initialized : 1;

    //
    // TRUE if a delayed write operation has failed and further write
    // requests will be blocked (STATUS_DEVICE_REMOVED)
    //
    ULONG DelayWriteFailed : 1;

    ULONG Reserved2 : 6;

    //
    // TRUE if all IRP_MJ_FLUSH_BUFFERS requests are silently ignored
    // and returned as successful by this filter driver. This is useful
    // to gain performance in cases where the write overlay image is
    // temporary and contents of it does not need to be reliably
    // maintained for another session.
    //
    ULONG IgnoreFlushBuffers : 1;

    ULONG Reserved3 : 7;

    //
    // TRUE if filter driver reports non-removable storage device
    // properties even if underlying physical disk reports removable
    // media.
    //
    ULONG FakeNonRemovable : 1;

    ULONG Reserved4 : 7;

    //
    // Last NTSTATUS error code if failed to attach a diff device.
    //
    NTSTATUS LastErrorCode;

#ifdef __cplusplus
    //
    // Value of AllocationTableBlocks converted to bytes instead
    // of number of allocation blocks.
    //
    LONGLONG AllocationTableSize() const
    {
        return (LONGLONG)DiffDeviceVbr.Fields.Head.AllocationTableBlocks <<
            DiffDeviceVbr.Fields.Head.DiffBlockBits;
    }
#endif

#ifdef __cplusplus
    //
    // Value of LastAllocatedBlock converted to bytes instead of
    // number of allocation block. This gives the total number of
    // bytes currently in use at diff device.
    //
    LONGLONG UsedDiffSize() const
    {
        return (LONGLONG)DiffDeviceVbr.Fields.Head.LastAllocatedBlock <<
            DiffDeviceVbr.Fields.Head.DiffBlockBits;
    }
#endif

#ifdef __cplusplus
    //
    // Calculates allocation block size.
    //
    LONG DiffBlockSize() const
    {
        return 1L << DiffDeviceVbr.Fields.Head.DiffBlockBits;
    }
#endif

    //
    // Number of next allocation block at diff device that will
    // receive a TRIM request while the filter driver is idle.
    //
    LONG NextIdleTrimBlock;

    //
    // Number of read requests.
    //
    LONGLONG ReadRequests;

    //
    // Total number of bytes for all read requests.
    //
    LONGLONG ReadBytes;

    //
    // Largest requested read operation.
    //
    ULONG LargestReadSize;

    //
    // Number of read requests redirected to original device.
    //
    LONGLONG ReadRequestsReroutedToOriginal;

    //
    // Total number of bytes for read requests redirected to
    // original device.
    //
    LONGLONG ReadBytesReroutedToOriginal;

    //
    // Number of read requests split into smaller requests due
    // to fragmentation at diff device or to fetch data from
    // both original device and diff device to fill a complete
    // request.
    //
    LONGLONG SplitReads;

    //
    // Number of bytes read from original device in split requests.
    //
    LONGLONG ReadBytesFromOriginal;

    //
    // Number of bytes read from diff device.
    //
    LONGLONG ReadBytesFromDiff;

    //
    // Number of read requests deferred to worker thread due
    // to call at raised IRQL.
    //
    LONGLONG DeferredReadRequests;

    //
    // Total number of bytes in DeferredReadRequests.
    //
    LONGLONG DeferredReadBytes;

    //
    // Number of write requests.
    //
    LONGLONG WriteRequests;

    //
    // Total number of bytes written.
    //
    LONGLONG WrittenBytes;

    //
    // Largest requested write operation.
    //
    ULONG LargestWriteSize;

    //
    // Number of write requests split into smaller requests due
    // to fragmentation at diff device or where parts of request
    // need to allocate new allocation blocks.
    //
    LONGLONG SplitWrites;

    //
    // Number of write requests sent directly to diff device.
    // (All blocks already allocated in previous writes.)
    //
    LONGLONG DirectWriteRequests;

    //
    // Total number of bytes in DirectWriteRequests.
    //
    LONGLONG DirectWrittenBytes;

    //
    // Number of write requests deferred to worker thread due
    // to needs to allocate new blocks or called at raised
    // IRQL.
    //
    LONGLONG DeferredWriteRequests;

    //
    // Total number of bytes in DeferredWriteRequests.
    //
    LONGLONG DeferredWrittenBytes;

    //
    // Number of read requests issued to original device as
    // part of allocating new blocks at diff device. This is
    // done to fill up complete allocation blocks with both
    // data to write and padding with data from original device.
    //
    LONGLONG FillReads;

    //
    // Total number of bytes read in FillReads requests.
    //
    LONGLONG FillReadBytes;

    //
    // Number of TRIM requests sent from filesystem drivers above.
    //
    LONGLONG TrimRequests;

    //
    // Total number of bytes for TRIM requests forwarded to diff
    // device.
    //
    LONGLONG TrimBytesForwarded;

    //
    // Total number of bytes for TRIM requests ignored. This
    // happens when TRIM requests are received for areas not yet
    // allocated at diff device. That is, not yet written to.
    //
    LONGLONG TrimBytesIgnored;

    //
    // Number of TRIM requests split due to fragmentation at diff
    // device.
    //
    LONGLONG SplitTrims;

    //
    // Number of paging files, hibernation files and similar at
    // filtered device.
    //
    LONG PagingPathCount;

    //
    // Number of requests read from cache queue.
    //
    LONGLONG ReadRequestsFromCache;

    //
    // Number of bytes read from cache queue.
    //
    LONGLONG ReadBytesFromCache;

    //
    // Copy of diff device volume boot record. This structure holds
    // information about offset to private data/log data/etc.
    //
    AIMWRFLTR_VBR DiffDeviceVbr;

} AIMWRFLTR_DEVICE_STATISTICS, *PAIMWRFLTR_DEVICE_STATISTICS;

//
// Value of AllocationTableBlocks converted to bytes instead
// of number of allocation blocks.
//
FORCEINLINE
LONGLONG AIMWrFltrStatisticsAllocationTableSize(PAIMWRFLTR_DEVICE_STATISTICS DeviceStatistics)
{
    return (LONGLONG)
        DeviceStatistics->DiffDeviceVbr.Fields.Head.AllocationTableBlocks <<
        DeviceStatistics->DiffDeviceVbr.Fields.Head.DiffBlockBits;
}

//
// Value of LastAllocatedBlock converted to bytes instead of
// number of allocation block. This gives the total number of
// bytes currently in use at diff device.
//
FORCEINLINE
LONGLONG AIMWrFltrStatisticsUsedDiffSize(PAIMWRFLTR_DEVICE_STATISTICS DeviceStatistics)
{
    return (LONGLONG)
        DeviceStatistics->DiffDeviceVbr.Fields.Head.LastAllocatedBlock <<
        DeviceStatistics->DiffDeviceVbr.Fields.Head.DiffBlockBits;
}

//
// Calculates allocation block size.
//
FORCEINLINE
LONG AIMWrFltrStatisticsDiffBlockSize(PAIMWRFLTR_DEVICE_STATISTICS DeviceStatistics)
{
    return 1L << DeviceStatistics->DiffDeviceVbr.Fields.Head.DiffBlockBits;
}

