/* Execute the production case, not a rewritten admission predicate. Only the
 * surrounding WDK types/queue/thread are stubbed. No driver is loaded here. */
#include "../test_check.h"
#include <stdint.h>
#include <string.h>
typedef int32_t NTSTATUS;
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_ACCESS_DENIED ((NTSTATUS)UINT32_C(0xc0000022))
#define STATUS_INVALID_HANDLE ((NTSTATUS)UINT32_C(0xc0000008))
#define STATUS_INVALID_PARAMETER ((NTSTATUS)UINT32_C(0xc000000d))
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)UINT32_C(0xc0000010))
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)UINT32_C(0xc0000184))
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)UINT32_C(0xc00000a2))
#define IRP_MJ_FILE_SYSTEM_CONTROL 13u
#define IRP_MN_USER_FS_REQUEST 0u
#define FSCTL_SET_ZERO_DATA UINT32_C(0x000980c8)
typedef struct FILE_ZERO_DATA_INFORMATION { int64_t start, end; } FILE_ZERO_DATA_INFORMATION;
typedef struct file_object { unsigned char ReadAccess, WriteAccess, DeleteAccess; } file_object;
typedef struct stack_location {
    unsigned char MinorFunction;
    file_object *FileObject;
    struct { struct {
        uint32_t InputBufferLength, OutputBufferLength, FsControlCode;
    } FileSystemControl; } Parameters;
} stack_location;
typedef struct request { struct { void *SystemBuffer; } AssociatedIrp; } request;
typedef struct vhd_open { void *writable; } vhd_open;
typedef struct vhd_device { void *worker_thread; } vhd_device;
static int current_thread, other_thread, queue_count;
static void *KeGetCurrentThread(void) { return &current_thread; }
static NTSTATUS enqueue(vhd_device *device, vhd_open *file, request *irp)
{ (void)device; (void)file; (void)irp; ++queue_count; return STATUS_PENDING; }
static NTSTATUS dispatch_case(vhd_device *device, vhd_open *file,
                             request *irp, stack_location *stack)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    switch (IRP_MJ_FILE_SYSTEM_CONTROL) {
#include "zero_dispatch_body.inc"
    }
    return status;
}
static int expect(vhd_device *device, vhd_open *file, request *irp,
                  stack_location *stack, NTSTATUS wanted, int queued)
{
    queue_count = 0;
    NTSTATUS status = dispatch_case(device, file, irp, stack);
    if (status != wanted || queue_count != queued) {
        fprintf(stderr, "production FSCTL case: WriteAccess=%u writable=%d "
            "status=0x%08x expected=0x%08x queued=%d expected=%d\n",
            stack->FileObject->WriteAccess, file != NULL && file->writable != NULL,
            (unsigned)status, (unsigned)wanted, queue_count, queued);
        return 1;
    }
    return 0;
}
int main(void)
{
    vhd_device device = {&other_thread};
    vhd_open writer = {&device}, reader = {NULL};
    /* Same legitimate state as the owner failure: no virtual share-access
     * routines have populated these booleans. They are not handle grants. */
    file_object object = {0};
    FILE_ZERO_DATA_INFORMATION zero = {17, 531}; /* valid nonempty ZERO */
    request irp = {{&zero}};
    stack_location stack = {0};
    stack.FileObject = &object;
    stack.Parameters.FileSystemControl.InputBufferLength = 16;
    stack.Parameters.FileSystemControl.FsControlCode = FSCTL_SET_ZERO_DATA;
    CHECK(expect(&device, &writer, &irp, &stack, STATUS_PENDING, 1) == 0);
    object.WriteAccess = 1;
    CHECK(expect(&device, &writer, &irp, &stack, STATUS_PENDING, 1) == 0);
    /* Even a purported write bit cannot upgrade a read-only FsContext. */
    CHECK(expect(&device, &reader, &irp, &stack, STATUS_MEDIA_WRITE_PROTECTED, 0) == 0);
    CHECK(expect(&device, NULL, &irp, &stack, STATUS_INVALID_HANDLE, 0) == 0);
    object.WriteAccess = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t lengths[] = {0, 15, 17};
        stack.Parameters.FileSystemControl.InputBufferLength = lengths[i];
        CHECK(expect(&device, &writer, &irp, &stack, STATUS_INVALID_PARAMETER, 0) == 0);
    }
    stack.Parameters.FileSystemControl.InputBufferLength = 16;
    stack.Parameters.FileSystemControl.OutputBufferLength = 4;
    CHECK(expect(&device, &writer, &irp, &stack, STATUS_INVALID_PARAMETER, 0) == 0);
    stack.Parameters.FileSystemControl.OutputBufferLength = 0;
    irp.AssociatedIrp.SystemBuffer = NULL;
    CHECK(expect(&device, &writer, &irp, &stack, STATUS_INVALID_PARAMETER, 0) == 0);
    irp.AssociatedIrp.SystemBuffer = &zero;
    /* Changing the access bits never creates an accepted FILE_ANY_ACCESS alias.
     * Unknown method/function/device variants also reject before buffer use. */
    const uint32_t unsupported[] = {UINT32_C(0x000900c8), UINT32_C(0x000940c8),
        UINT32_C(0x000980cb), UINT32_C(0x00098208), UINT32_C(0x002d9404)};
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        stack.Parameters.FileSystemControl.FsControlCode = unsupported[i];
        CHECK(expect(&device, &writer, &irp, &stack, STATUS_INVALID_DEVICE_REQUEST, 0) == 0);
    }
    stack.Parameters.FileSystemControl.FsControlCode = FSCTL_SET_ZERO_DATA;
    stack.MinorFunction = 1;
    CHECK(expect(&device, &writer, &irp, &stack, STATUS_INVALID_DEVICE_REQUEST, 0) == 0);
    stack.MinorFunction = IRP_MN_USER_FS_REQUEST;
    device.worker_thread = &current_thread;
    CHECK(expect(&device, &writer, &irp, &stack, STATUS_INVALID_DEVICE_STATE, 0) == 0);
    puts("PASS: actual production FSCTL dispatch with unset FILE_OBJECT access flags, read-only context, forged codes and buffer/recursion guards");
    return 0;
}
