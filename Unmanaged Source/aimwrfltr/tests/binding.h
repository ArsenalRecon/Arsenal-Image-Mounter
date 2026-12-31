// Shared by the two host fixture translation units.
#pragma once
enum Fault
{
    None, NoFile, NoPort, NoAdapter, NoName, NoMemory, NoWorker,
    NoEvent, NoEventRef, NoFileRef, NoPortEventRef, NoParent, NoRundown,
    StopDuringLookup, WrongParent, WrongPort, BadVersion, MissingCapability,
    WrongFile, OldPort, LostReply, ShortReply, NoAck,
    NoTransport, UserService, CopiedService, ShortService, WrongOpen, CloseService, WrongAdapter,
    StaleAttachment, WrongEvent, WrongReceipt
};

extern Fault fault;
extern ULONG fileRefs, eventRefs;
extern DEVICE_OBJECT diskPdo, controller;
extern ULONG stopped, woken, notified, completed;
extern void (*pauseBefore)();
extern void (*pauseAfter)();
extern void (*beforeService)();

NTSTATUS SendStop(PDEVICE_OBJECT target, PFILE_OBJECT open, UCHAR major, ULONG code,
    IMSCSI_STOP_DECISION* packet, ULONG input, ULONG output, PIO_STATUS_BLOCK result);
extern FILE_OBJECT overlay;
extern bool locked;

void MountLun(bool second = false);
void RetireLun();
void OtherAdapter(bool add);
void StopLun();
void CheckPortDrained();
NTSTATUS SendBinding(PDEVICE_OBJECT disk, IMSCSI_OVERLAY_BINDING* packet, PIO_STATUS_BLOCK result);
