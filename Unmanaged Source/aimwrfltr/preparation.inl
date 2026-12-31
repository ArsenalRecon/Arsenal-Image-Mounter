// Validate the buffered exchange before lazy initialization. A successful
// check with Result still zero admits a mutation, it does not complete it.
// The caller must serialize this check with reservation of the owner and
// hold a reference to that FILE_OBJECT for the lifetime of the reservation.
static NTSTATUS
AIMWrFltrCheckPreparation(PAIMWRFLTR_PREPARATION Request,
    ULONG InputLength, ULONG OutputLength, PFILE_OBJECT FileObject,
    const AIMWRFLTR_PREPARATION_STATE& State, bool Disposable, bool Cancelled)
{
    if (InputLength < sizeof(*Request) || OutputLength < sizeof(*Request))
    {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (InputLength != sizeof(*Request) || OutputLength != sizeof(*Request) ||
        Request == NULL || Request->Size != sizeof(*Request))
    {
        return STATUS_INVALID_PARAMETER;
    }
    if (Request->Version != AIMWRFLTR_PREPARATION_VERSION)
    {
        return STATUS_REVISION_MISMATCH;
    }
    if (Request->Result != 0 || Request->FailedOperation != 0 ||
        Request->Status != 0)
    {
        return STATUS_INVALID_PARAMETER;
    }
    if (FileObject == NULL || !FileObject->ReadAccess || !FileObject->WriteAccess)
    {
        return STATUS_ACCESS_DENIED;
    }
    if (Cancelled)
    {
        return STATUS_CANCELLED;
    }

    switch (Request->Operation)
    {
    case AIMWRFLTR_QUERY:
        if (Request->AttachmentId != 0 || Request->PreparationId != 0)
        {
            return STATUS_INVALID_PARAMETER;
        }
        if (State.AttachmentId == 0)
        {
            Request->Result = AIMWRFLTR_RESULT_UNAVAILABLE;
        }
        else if (Disposable)
        {
            Request->Result = AIMWRFLTR_RESULT_DISPOSABLE;
        }
        else if (State.Reserved())
        {
            Request->Result = AIMWRFLTR_RESULT_BUSY;
        }
        else
        {
            Request->AttachmentId = State.AttachmentId;
            Request->Result = AIMWRFLTR_RESULT_READY;
        }
        return STATUS_SUCCESS;

    case AIMWRFLTR_PREPARE:
    case AIMWRFLTR_ABORT:
        if (Request->AttachmentId == 0 ||
            (Request->Operation == AIMWRFLTR_ABORT) != (Request->PreparationId != 0))
        {
            return STATUS_INVALID_PARAMETER;
        }
        if (Request->AttachmentId != State.AttachmentId)
        {
            return STATUS_INVALID_DEVICE_STATE;
        }
        if (Request->Operation == AIMWRFLTR_ABORT)
        {
            if (State.Owner != FileObject)
            {
                return STATUS_ACCESS_DENIED;
            }
            if (Request->PreparationId != State.PreparationId)
            {
                return STATUS_INVALID_DEVICE_STATE;
            }
        }
        else if (State.Reserved())
        {
            Request->Result = AIMWRFLTR_RESULT_BUSY;
        }
        else if (Disposable)
        {
            Request->Result = AIMWRFLTR_RESULT_DISPOSABLE;
        }
        return STATUS_SUCCESS;

    default:
        return STATUS_INVALID_PARAMETER;
    }
}
