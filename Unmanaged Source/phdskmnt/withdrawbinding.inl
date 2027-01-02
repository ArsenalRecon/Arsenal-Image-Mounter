// The worker is the sole consumer of the preallocated join request.
// Unpublish under LUListLock before unlink. Only references to independent
// objects survive release of that lock.
static void
ImScsiWithdrawLunLocked(pHW_LU_EXTENSION Lu, PFILE_OBJECT& File, PKEVENT& Revoked)
{
    Lu->Binding.LunId = Lu->Binding.AttachmentId = 0;
    File = Lu->Binding.File;
    Revoked = Lu->Binding.Revoked;
    // Stop validation checks the staged join under this same lock.
    Lu->Binding.Cleanup = NULL;
    Lu->Binding.File = NULL;
    Lu->Binding.Revoked = NULL;
    if (Revoked)
        KeSetEvent(Revoked, IO_NO_INCREMENT, FALSE);
}
