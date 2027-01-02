// Private disk PDO exchange for the virtual Storport build. Both drivers
// must opt in. Never send this packet through a public SRB or to user mode.
#pragma once

#define IOCTL_IMSCSI_BIND_OVERLAY CTL_CODE(0x8844UL, 0xD08UL, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IMSCSI_BIND_VERSION 2
#define IMSCSI_BIND_PARENT_LENGTH 200
#define IMSCSI_BIND_PROBE 1
#define IMSCSI_BIND_REGISTER 2
#define IMSCSI_BIND_VERIFY 3
#define IMSCSI_BIND_PREPARATION 1
#define IMSCSI_BIND_REMOVAL 2
#define IMSCSI_BIND_REQUIRED (IMSCSI_BIND_PREPARATION | IMSCSI_BIND_REMOVAL)

typedef struct _IMSCSI_OVERLAY_BINDING
{
    ULONG Size;
    ULONG Version;
    ULONG Operation;
    ULONG Capabilities;
    ULONG Acknowledged;
    ULONG Reserved;
    ULONG Port;
    ULONG Number;
    ULONGLONG LunId;
    ULONGLONG AttachmentId;
    // Private synchronous exchange only. Never dereference a caller's
    // address. Resolve the two handles to typed objects before taking locks.
    PVOID BufferIdentity;
    HANDLE Overlay;
    HANDLE Revoked;
    PVOID ControllerIdentity;
} IMSCSI_OVERLAY_BINDING;

// One nonpaged system buffer for one synchronous service notification.
// The filter owns it through child completion and cancellation rundown.
// All object addresses below are compared for identity only.
#define IMSCSI_DECISION_OPEN      0
#define IMSCSI_DECISION_WITHDRAWN 1
#define IMSCSI_DECISION_ACCEPTED  2

typedef struct _IMSCSI_STOP_DECISION
{
    volatile LONG Decision;
    ULONG Version;
    ULONG Port;
    ULONG Number;
    ULONGLONG LunId;
    ULONGLONG AttachmentId;
    ULONGLONG PreparationId;
    PVOID BufferIdentity;
    PFILE_OBJECT AdapterOpen;
    PKEVENT Revoked;
    NTSTATUS Status;
    ULONG Acknowledged;
} IMSCSI_STOP_DECISION;

C_ASSERT(FIELD_OFFSET(IMSCSI_STOP_DECISION, Decision) == 0);
