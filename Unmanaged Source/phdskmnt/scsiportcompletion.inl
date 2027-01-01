// SCSIport responses are delivered from StartIo or the timer, not the worker.
LONG
ImScsiCompletePendingSrbs(
__in pHW_HBA_EXT pHBAExt,  // Adapter device-object extension from port driver.
__inout __deref PKIRQL LowestAssumedIrql
)
{
    pMP_WorkRtnParms pWkRtnParms;
    LONG done = 0;

    KdPrint2(("PhDskMnt::ImScsiCompletePendingSrbs start. pHBAExt = 0x%p\n", pHBAExt));

    for (;;)
    {
        KLOCK_QUEUE_HANDLE lock_handle;
        PLIST_ENTRY request;

        ImScsiAcquireLock(&pMPDrvInfoGlobal->ResponseListLock,
            &lock_handle, *LowestAssumedIrql);

        request = RemoveHeadList(&pMPDrvInfoGlobal->ResponseList);
        if (request == &pMPDrvInfoGlobal->ResponseList)
        {
            request = NULL;
        }

        ImScsiReleaseLock(&lock_handle, LowestAssumedIrql);

        if (request == NULL)
        {
            LONG was_pending = InterlockedExchangeAdd((volatile LONG*)&pHBAExt->WorkItems, -done);
            KdPrint2(("PhDskMnt::ImScsiCompletePendingSrbs finished.\n"));
            return was_pending - done;
        }

        ++done;

        pWkRtnParms = (pMP_WorkRtnParms)CONTAINING_RECORD(request, MP_WorkRtnParms, ResponseListEntry);

        KdPrint2((__FUNCTION__ ": Completing pWkRtnParms = 0x%p, pSrb = 0x%p\n", pWkRtnParms, pWkRtnParms->pSrb));

        // SCSIport queues worker responses for a port callback. Announce a
        // successful create here, outside ResponseListLock and before giving
        // the SRB back. Transport success alone does not mean creation succeeded.
        PSCSI_REQUEST_BLOCK srb = pWkRtnParms->pSrb;
        if (srb->Function == SRB_FUNCTION_IO_CONTROL && srb->SrbStatus == SRB_STATUS_SUCCESS)
        {
            PSRB_IMSCSI_CREATE_DATA create = (PSRB_IMSCSI_CREATE_DATA)srb->DataBuffer;
            if (create->SrbIoControl.ControlCode == SMP_IMSCSI_CREATE_DEVICE &&
                create->SrbIoControl.ReturnCode == STATUS_SUCCESS)
            {
                ScsiPortNotification(BusChangeDetected, pWkRtnParms->pHBAExt, create->Fields.DeviceNumber.PathId);
            }
        }

        ScsiPortNotification(RequestComplete, pWkRtnParms->pHBAExt, srb);
        ScsiPortNotification(NextRequest, pWkRtnParms->pHBAExt);

        ExFreePoolWithTag(pWkRtnParms, MP_TAG_GENERAL);      // Free parm list.
    }
}
