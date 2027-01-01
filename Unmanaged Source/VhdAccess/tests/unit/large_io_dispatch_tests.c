/* Actual production dispatch, enqueue, worker, chunking and completion.
 * OS scheduling/MDLs/rundown and lower faults are controlled here. The fixed,
 * dynamic and differencing mappings below use the REAL common/profile code.
 * This does not load a Windows or AWEAlloc driver. */
#include "../test_check.h"
#include "chain_fixture.h"
#include "memory_storage.h"
#include "fixed_image.h"
#include "dynamic_image.h"
#include "differencing_image.h"
#include "readonly_image.h"
#include "readonly_chain.h"
#include "ram_budget.h"
#include <stddef.h>
#include <limits.h>

typedef int32_t NTSTATUS;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef int64_t LONGLONG;
typedef uintptr_t ULONG_PTR;
typedef unsigned char UCHAR, BOOLEAN;
typedef struct { int64_t QuadPart; } LARGE_INTEGER;
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(s) ((NTSTATUS)(s)>=0)
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_CANCELLED ((NTSTATUS)UINT32_C(0xc0000120))
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)UINT32_C(0xc0000010))
#define STATUS_INVALID_PARAMETER ((NTSTATUS)UINT32_C(0xc000000d))
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)UINT32_C(0xc0000206))
#define STATUS_INVALID_USER_BUFFER ((NTSTATUS)UINT32_C(0xc00000e8))
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)UINT32_C(0xc000009a))
#define STATUS_FILE_TOO_LARGE ((NTSTATUS)UINT32_C(0xc0000904))
#define STATUS_FILE_INVALID ((NTSTATUS)UINT32_C(0xc0000098))
#define STATUS_END_OF_FILE ((NTSTATUS)UINT32_C(0xc0000011))
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)UINT32_C(0xc00000a2))
#define STATUS_IO_DEVICE_ERROR ((NTSTATUS)UINT32_C(0xc0000185))
#define STATUS_FILE_CLOSED ((NTSTATUS)UINT32_C(0xc0000128))
#define STATUS_DELETE_PENDING ((NTSTATUS)UINT32_C(0xc0000056))
#define STATUS_INVALID_HANDLE ((NTSTATUS)UINT32_C(0xc0000008))
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)UINT32_C(0xc0000184))
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)UINT32_C(0xc0000004))
#define STATUS_QUOTA_EXCEEDED ((NTSTATUS)UINT32_C(0xc0000044))
#define IRP_MJ_CREATE 0u
#define IRP_MJ_CLOSE 2u
#define IRP_MJ_READ 3u
#define IRP_MJ_WRITE 4u
#define IRP_MJ_QUERY_INFORMATION 5u
#define IRP_MJ_SET_INFORMATION 6u
#define IRP_MJ_FLUSH_BUFFERS 9u
#define IRP_MJ_FILE_SYSTEM_CONTROL 13u
#define IRP_MJ_DEVICE_CONTROL 14u
#define IRP_MJ_CLEANUP 18u
#define IRP_MN_USER_FS_REQUEST 0u
#define FSCTL_SET_ZERO_DATA UINT32_C(0x980c8)
#define VHD_RAM_QUERY_CODE UINT32_C(0x223004)
#define VHD_MAX_REQUEST (1024u*1024u)
#define VHD_ZERO_CONTROL_MAX_REQUEST VHD_FIXED_IMAGE_MAX_REQUEST
#define VHD_MAX_QUEUED 64
#define VHD_POOL_TAG 1u
#define FO_SYNCHRONOUS_IO 2u
#define FILE_USE_FILE_POINTER_POSITION UINT32_C(0xfffffffe)
#define FILE_OPENED 1u
#define FilePositionInformation 14u
#define PASSIVE_LEVEL 0
#define NormalPagePriority 0u
#define MdlMappingNoExecute 1u
#define MdlMappingNoWrite 2u
#define IO_NO_INCREMENT 0
#define Executive 0
#define KernelMode 0
#define CONTAINING_RECORD(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
typedef struct { LONG refs; int closed; } rundown;
typedef struct { ULONG bytes; UCHAR *buffer; int fail; } mdl;
typedef struct { void *handle; NTSTATUS last_status; } vhd_kernel_storage;
typedef struct fixture fixture;
typedef struct vhd_kernel_writable { fixture *owner; } vhd_kernel_writable;
typedef struct vhd_kernel_chain { vhd_ro_chain *reader; } vhd_kernel_chain;
typedef struct vhd_ram_instance { fixture *owner; } vhd_ram_instance;
typedef struct vhd_open {
    rundown requests;
    LONG closing;
    vhd_kernel_storage backing;
    vhd_ro_image image;
    vhd_kernel_chain *chain;
    vhd_kernel_writable *writable;
    vhd_ram_instance *ram;
    struct { void *Buffer; } name;
} vhd_open;
typedef struct file_object { vhd_open *FsContext; ULONG Flags; LARGE_INTEGER CurrentByteOffset; } *PFILE_OBJECT;
typedef struct stack_location {
    unsigned MajorFunction, MinorFunction;
    PFILE_OBJECT FileObject;
    struct {
        struct { ULONG Length; LARGE_INTEGER ByteOffset; } Read, Write;
        struct { ULONG Length, FileInformationClass; } QueryFile, SetFile;
        struct { ULONG IoControlCode, InputBufferLength, OutputBufferLength; } DeviceIoControl;
        struct { ULONG FsControlCode, InputBufferLength, OutputBufferLength; } FileSystemControl;
        struct { struct { void *AccessState; } *SecurityContext; } Create;
    } Parameters;
} *PIO_STACK_LOCATION;
typedef struct request {
    struct { NTSTATUS Status; ULONG_PTR Information; } IoStatus;
    struct { struct { void *DriverContext[4]; } Overlay; } Tail;
    struct { void *SystemBuffer; } AssociatedIrp;
    mdl *MdlAddress;
    UCHAR Cancel;
    struct stack_location stack;
    unsigned pending, completed;
} *PIRP;
typedef struct csq { PIRP items[64]; size_t used; } *PIO_CSQ;
typedef struct vhd_device {
    struct csq csq;
    rundown requests;
    void *worker_thread;
    LONG stopping, queued, opens;
    int ready, qualification_ready, ram;
} vhd_device;
typedef struct device_object { void *DeviceExtension; } *PDEVICE_OBJECT;
typedef struct { int unused; } vhd_ram_report;
typedef struct { int64_t start,end; } FILE_ZERO_DATA_INFORMATION;
typedef struct { LARGE_INTEGER CurrentByteOffset; } FILE_POSITION_INFORMATION;

static int caller_thread, worker_thread, use_worker, unsafe, inline_cancel;
static unsigned completions, maps;
static vhd_device model_device;
static PIRP active;
static void *KeGetCurrentThread(void) { return use_worker ? &worker_thread : &caller_thread; }
static int KeGetCurrentIrql(void) { return PASSIVE_LEVEL; }
static int KeAreAllApcsDisabled(void) { return 0; }
static LONG InterlockedIncrement(LONG *p) { return ++*p; }
static LONG InterlockedDecrement(LONG *p) { return --*p; }
static LONG InterlockedCompareExchange(LONG *p,LONG n,LONG expected)
{ LONG old=*p;if(old==expected)*p=n;return old; }
static int ExAcquireRundownProtection(rundown *r) { if(r->closed)return 0;++r->refs;return 1; }
static void ExReleaseRundownProtection(rundown *r) { if(r->refs<=0)++unsafe;else --r->refs; }
static void IoCompleteRequest(PIRP irp,int boost)
{ (void)boost;if(irp->completed || model_device.requests.refs!=(inline_cancel?1:0))++unsafe;++irp->completed;++completions; }
static PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP irp)
{ if(irp->completed)++unsafe;return &irp->stack; }
static ULONG MmGetMdlByteCount(mdl *m) { return m->bytes; }
static void *MmGetSystemAddressForMdlSafe(mdl *m,unsigned flags)
{ (void)flags;++maps;return m->fail?NULL:m->buffer; }
static void IoMarkIrpPending(PIRP irp) { if(irp->completed)++unsafe;++irp->pending; }
static int KeSetEvent(int *event,int boost,int wait) { (void)boost;(void)wait;*event=1;return 0; }
static int KeWaitForSingleObject(void *event,int a,int b,int c,void *d)
{ (void)event;(void)a;(void)b;(void)c;(void)d;return 0; }
static void PsTerminateSystemThread(NTSTATUS status) { (void)status; }
static void csq_cancel(PIO_CSQ,PIRP);
static void IoCsqInsertIrp(PIO_CSQ q,PIRP irp,void *ctx)
{ (void)ctx;if(inline_cancel){irp->Cancel=1;csq_cancel(q,irp);}else q->items[q->used++]=irp; }
static PIRP IoCsqRemoveNextIrp(PIO_CSQ q,void *ctx)
{ (void)ctx;if(!q->used)return NULL;PIRP r=q->items[0];--q->used;memmove(q->items,q->items+1,q->used*sizeof(q->items[0]));return r; }
static NTSTATUS guarded_create(vhd_device *d,PIO_STACK_LOCATION s)
{ (void)d;(void)s;return STATUS_INVALID_DEVICE_REQUEST; }
static void cleanup(vhd_device *d,PFILE_OBJECT o,vhd_open *f)
{ (void)d;(void)o;if(f->requests.refs)++unsafe;f->closing=1;f->requests.closed=1; }
static void ExFreePoolWithTag(void *p,unsigned tag) { (void)p;(void)tag; }
static void vhd_kernel_writable_close(vhd_kernel_writable **p) { *p=NULL; }
static void vhd_kernel_chain_close(vhd_kernel_chain **p) { *p=NULL; }
static void vhd_ram_close(vhd_ram_instance **p) { *p=NULL; }
static void vhd_kernel_storage_close(vhd_kernel_storage *p) { p->handle=NULL; }
static NTSTATUS copy_result(PIRP r,const void *p,ULONG n,ULONG cap)
{ (void)r;(void)p;(void)n;(void)cap;return STATUS_INVALID_DEVICE_REQUEST; }
static NTSTATUS query(vhd_open *f,PIRP r,PIO_STACK_LOCATION s)
{ (void)f;(void)r;(void)s;return STATUS_SUCCESS; }
static NTSTATUS vhd_ram_query(int *m,vhd_ram_instance *s,vhd_ram_report *r)
{ (void)m;(void)s;(void)r;return STATUS_SUCCESS; }

#if VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE
#define CAPACITY (5u*1024u*1024u) /* Whole-block geometry for the selected profile. */
#else
#define CAPACITY (4u*1024u*1024u+512u) /* Original short-tail regression fixture. */
#endif
struct fixture {
    vhd_open open;
    struct file_object object;
    vhd_kernel_writable writable;
    vhd_ram_instance ram;
    vhd_fixed_image fixed;
    vhd_dynamic_image dynamic;
    vhd_differencing_image diff;
    vhd_memory_storage memory;
    vhd_storage storage;
    diff_image parent,child;
    unsigned char *source,*parent_copy;
    size_t source_size;
    chain_allocator allocations;
    vhd_allocator allocator;
    int kind,volatile_profile;
    unsigned calls, fail_at, cancel_at, close_at, short_at, over_at;
    size_t prefix;
    unsigned begin,end,deny_at,end_fail_at;
    unsigned backing_flushes,fail_backing_flush,backing_writes,fail_backing_write;
    size_t backing_prefix;
    uint64_t charge;
    vhd_ram_budget budget;
    unsigned acquired,released;
    unsigned zero_calls, tail_calls;
    BOOLEAN zero_retires;
    vhd_status zero_status;
    NTSTATUS tail_status;
    int parent_live;
    uint64_t offsets[16]; size_t lengths[16];
};
static NTSTATUS native_status(vhd_status s)
{ return s==VHD_OK?STATUS_SUCCESS:s==VHD_OUT_OF_RANGE?STATUS_FILE_TOO_LARGE:s==VHD_INVALID_ARGUMENT?STATUS_FILE_INVALID:STATUS_IO_DEVICE_ERROR; }
static NTSTATUS vhd_kernel_status(vhd_status s,const vhd_kernel_storage *f) { (void)f;return native_status(s); }
static NTSTATUS vhd_kernel_writable_status(vhd_kernel_writable *s,vhd_status st) { (void)s;return native_status(st); }
static NTSTATUS vhd_kernel_chain_status(vhd_kernel_chain *s,vhd_status st) { (void)s;return native_status(st); }
static vhd_io_result vhd_kernel_chain_read(vhd_kernel_chain *s,uint64_t off,void *p,size_t n)
{ return vhd_ro_chain_read(s->reader,off,p,n); }
static int vhd_kernel_writable_sparse(vhd_kernel_writable *s) { return s->owner->kind!=0; }
static int vhd_ram_failed(vhd_ram_instance *s) { return s->owner->open.backing.last_status==STATUS_FILE_INVALID; }
static uint64_t rounded(size_t n) { return ((uint64_t)n+2097151u)/2097152u*2097152u; }
static NTSTATUS vhd_ram_begin(vhd_ram_instance *s,uint64_t append)
{
    fixture *f=s->owner;++f->begin;
    if(append!=(f->kind?VHD_DYNAMIC_IMAGE_MAX_APPEND:0))++unsafe;
    if(f->begin==f->deny_at || !vhd_ram_reserve(&f->budget,&f->charge,f->charge+append))return STATUS_QUOTA_EXCEEDED;
    return STATUS_SUCCESS;
}
static NTSTATUS vhd_ram_end(vhd_ram_instance *s,BOOLEAN succeeded)
{
    fixture *f=s->owner;++f->end;
    if(!succeeded || f->end==f->end_fail_at){f->open.backing.last_status=STATUS_FILE_INVALID;return STATUS_IO_DEVICE_ERROR;}
    if(!vhd_ram_reserve(&f->budget,&f->charge,rounded(f->memory.length)))++unsafe;
    return STATUS_SUCCESS;
}
static vhd_io_result engine_io(fixture *f,uint64_t off,void *p,size_t n,int writing)
{
    ++f->calls;
    if(active==NULL || active->completed || f->open.requests.refs!=1 || model_device.requests.refs!=1 || n>VHD_MAX_REQUEST)++unsafe;
    if(f->calls<=16){f->offsets[f->calls-1]=off;f->lengths[f->calls-1]=n;}
    if(f->calls==f->cancel_at)active->Cancel=1;
    if(f->calls==f->close_at)f->open.closing=1;
    if(f->calls==f->over_at)return (vhd_io_result){VHD_OK,n+1};
    int fail=f->calls==f->fail_at,shorten=f->calls==f->short_at;
    size_t amount=(fail||shorten)?(f->prefix<n?f->prefix:n):n;
    vhd_io_result r;
    if(f->kind==0)r=writing?vhd_fixed_image_write(&f->fixed,off,p,amount):vhd_fixed_writer_read_at(f->fixed.writer,off,p,amount);
    else if(f->kind==1)r=writing?vhd_dynamic_image_write(&f->dynamic,off,p,amount):vhd_sparse_writer_read_at(f->dynamic.writer,off,p,amount);
    else r=writing?vhd_dynamic_image_write(&f->diff.target,off,p,amount):vhd_sparse_writer_read_at(f->diff.target.writer,off,p,amount);
    if(fail)r.status=VHD_IO_ERROR;
    return r;
}
static vhd_io_result vhd_kernel_writable_read(vhd_kernel_writable *s,uint64_t off,void *p,size_t n)
{ return engine_io(s->owner,off,p,n,0); }
static vhd_io_result vhd_kernel_writable_write(vhd_kernel_writable *s,uint64_t off,const void *p,size_t n,
                                               BOOLEAN *mapping_retired)
{
    if (mapping_retired) *mapping_retired = FALSE;
    return engine_io(s->owner,off,(void *)p,n,1);
}
static NTSTATUS vhd_kernel_writable_flush(vhd_kernel_writable *s) { (void)s;return STATUS_SUCCESS; }
static NTSTATUS enqueue(vhd_device *,vhd_open *,PIRP);
/* The buffer decoder and native writable owner have separate model tests.
 * Here their controlled completions isolate the real worker's handoff. */
static vhd_status vhd_zero_control_decode(const void *input, size_t in, size_t out,
                                         size_t max_length, uint64_t *offset, size_t *length)
{
    if (input == NULL || in != sizeof(FILE_ZERO_DATA_INFORMATION) || out != 0)
        return VHD_INVALID_ARGUMENT;
    CHECK(max_length == VHD_ZERO_CONTROL_MAX_REQUEST);
    const FILE_ZERO_DATA_INFORMATION *range = input;
    if (range->start != VHD_MAX_REQUEST || range->end != 2 * VHD_MAX_REQUEST)
        return VHD_INVALID_ARGUMENT;
    *offset = VHD_MAX_REQUEST;
    *length = VHD_MAX_REQUEST;
    return VHD_OK;
}
static vhd_io_result vhd_kernel_writable_zero(vhd_kernel_writable *s, uint64_t offset, size_t length,
                                             BOOLEAN *mapping_removed)
{
    fixture *f = s->owner;
    ++f->zero_calls;
    if (active == NULL || active->completed || f->open.requests.refs != 1 ||
        model_device.requests.refs != 1 || offset != VHD_MAX_REQUEST || length != VHD_MAX_REQUEST)
        ++unsafe;
    if (f->cancel_at == 1) active->Cancel = TRUE;
    if (f->close_at == 1) f->open.closing = TRUE;
    *mapping_removed = f->zero_retires;
    return (vhd_io_result){f->zero_status, f->zero_status == VHD_OK ? length : 512};
}
static NTSTATUS vhd_kernel_writable_trim_after_zero(vhd_kernel_writable *s)
{
    fixture *f = s->owner;
    ++f->tail_calls;
    if (active == NULL || active->completed || f->open.requests.refs != 1 ||
        model_device.requests.refs != 1 || !use_worker || f->zero_calls != 1)
        ++unsafe;
    return f->tail_status;
}
/* Exercise ordinary ZERO dispatch in the extracted model. The separately
 * linked writer keeps its own compile-time profile, including the legacy
 * zero-aware adapter variant, in its own translation unit. */
#undef VHD_KERNEL_ORDINARY_NTFS_TAIL
#define VHD_KERNEL_ORDINARY_NTFS_TAIL 1
#include "large_io_body.inc"

static vhd_io_result backing_read(void *p,uint64_t off,void *data,size_t n)
{ return vhd_storage_read_at(&((fixture *)p)->memory.storage,off,data,n); }
static vhd_io_result backing_write(void *p,uint64_t off,const void *data,size_t n)
{
    fixture *f=p; ++f->backing_writes;
    int fail=f->fail_backing_write!=0 && f->backing_writes==f->fail_backing_write;
    size_t amount=fail && f->backing_prefix<n?f->backing_prefix:n;
    vhd_io_result result=vhd_storage_write_at(&f->memory.storage,off,data,amount);
    if(fail)result.status=VHD_INJECTED_FAILURE;
    return result;
}
static vhd_status backing_length(void *p,uint64_t *n) { *n=((fixture *)p)->memory.length;return VHD_OK; }
static vhd_status backing_flush(void *p) {
    fixture *f=p; ++f->backing_flushes;
    return f->fail_backing_flush!=0 && f->backing_flushes==f->fail_backing_flush ?
        VHD_INJECTED_FAILURE:VHD_OK; /* simulated HOST or VOLATILE */
}
static vhd_status parent_open(void *p,const vhd_ro_member *referrer,int absolute,const uint16_t *path,size_t n,vhd_ro_member *out)
{
    fixture *f=p;const char *expected="parent.vhd";
    if(referrer->handle || absolute || n!=strlen(expected))return VHD_NOT_SUPPORTED;
    for(size_t i=0;i<n;++i)if(path[i]!=(uint16_t)expected[i])return VHD_NOT_SUPPORTED;
    *out=(vhd_ro_member){&f->parent.storage,&f->parent,f};++f->parent_live;++f->acquired;return VHD_OK;
}
static void parent_close(void *p,vhd_ro_member *m)
{ fixture *f=p;(void)m;--f->parent_live;++f->released; }
static int start(fixture *f,int kind,int vol)
{
    memset(f,0,sizeof(*f));f->kind=kind;f->volatile_profile=vol;
    CHECK(diff_init(&f->child,kind==0?2u:kind==1?3u:4u,CAPACITY,1048576u));
    f->child.data_phase=1;
    f->child.bytes[(kind==0?f->child.tail:0)+84]=0;diff_seal(&f->child);
    if(kind!=0){
        for(size_t b=0;b<f->child.count;++b){
            size_t at=diff_block_start(&f->child,b);
            for(size_t sector=0;sector<f->child.block/512;++sector)
                if(!(f->child.bytes[at+sector/8]&(128u>>(sector%8))))
                    memset(f->child.bytes+at+f->child.bitmap+sector*512,0,512);
        }
    }
    if(kind>=2){
        CHECK(diff_init(&f->parent,kind==2?2u:3u,CAPACITY,2097152u));f->parent.data_phase=1;
        f->parent_copy=malloc(f->parent.size);CHECK(f->parent_copy!=NULL);
        memcpy(f->parent_copy,f->parent.bytes,f->parent.size);
        memset(diff_locator(&f->child,0),0,24);
        const char *name="parent.vhd";diff_set_locator(&f->child,1,"W2ru",8192,4096,(uint32_t)strlen(name)*2);
        for(size_t i=0;i<strlen(name);++i){f->child.bytes[8192+i*2]=(unsigned char)name[i];f->child.bytes[8193+i*2]=0;}
        f->child.bytes[84]=0;diff_seal(&f->child);
    }
    f->source_size=f->child.size;f->source=malloc(f->source_size);CHECK(f->source!=NULL);
    memcpy(f->source,f->child.bytes,f->source_size);
    CHECK(vhd_memory_storage_init(&f->memory,128u*1024u*1024u)==VHD_OK);
    CHECK_IO(vhd_storage_write_exact(&f->memory.storage,0,f->source,f->source_size),VHD_OK,f->source_size);
    f->storage=f->memory.storage;f->storage.context=f;f->storage.max_transfer=VHD_MAX_REQUEST;
    f->storage.flags=VHD_STORAGE_WRITABLE|VHD_STORAGE_FLUSHABLE;
    f->storage.flush_scope=vol?VHD_FLUSH_VOLATILE:VHD_FLUSH_HOST;
    f->storage.read_at=backing_read;f->storage.write_at=backing_write;
    f->storage.get_length=backing_length;f->storage.flush=backing_flush;f->storage.set_length=NULL;
    f->allocator=(vhd_allocator){&f->allocations,chain_allocate,chain_deallocate};
    if(kind==0){
        CHECK((vol?vhd_fixed_image_open_volatile(&f->fixed,&f->storage,&f->allocator,CAPACITY):
                   vhd_fixed_image_open(&f->fixed,&f->storage,&f->allocator,CAPACITY))==VHD_OK);
        f->open.image.info=f->fixed.info;
    }else if(kind==1){
        CHECK((vol?vhd_dynamic_image_open_volatile(&f->dynamic,&f->storage,&f->allocator,CAPACITY,f,&f->memory,128u*1024u*1024u):
                   vhd_dynamic_image_open(&f->dynamic,&f->storage,&f->allocator,CAPACITY,f,&f->memory))==VHD_OK);
        f->open.image.info=f->dynamic.info;
    }else{
        vhd_ro_member leaf={&f->storage,&f->child,NULL};vhd_ro_chain_host host={f,parent_open,parent_close,NULL,NULL};
        CHECK((vol?vhd_differencing_image_open_volatile(&f->diff,&leaf,&host,&f->allocator,CAPACITY,f,&f->memory,128u*1024u*1024u):
                   vhd_differencing_image_open(&f->diff,&leaf,&host,&f->allocator,CAPACITY,f))==VHD_OK);
        f->open.image.info=f->diff.target.info;
    }
    f->open.backing.handle=f;f->writable.owner=f;f->open.writable=&f->writable;
    f->object.FsContext=&f->open;f->object.Flags=FO_SYNCHRONOUS_IO;
    if(vol){f->ram.owner=f;f->open.ram=&f->ram;f->budget.limit=256u*1024u*1024u;CHECK(vhd_ram_reserve(&f->budget,&f->charge,rounded(f->memory.length)));}
    return 0;
}
static int stop(fixture *f)
{
    CHECK(f->open.requests.refs==0 && model_device.requests.refs==0 && model_device.queued==0);
    vhd_fixed_image_close(&f->fixed);vhd_dynamic_image_close(&f->dynamic);vhd_differencing_image_close(&f->diff);
    CHECK(f->allocations.used==0 && !f->allocations.bad && f->parent_live==0 && f->acquired==f->released);
    CHECK(memcmp(f->child.bytes,f->source,f->source_size)==0);
    if(f->parent.bytes)CHECK(memcmp(f->parent.bytes,f->parent_copy,f->parent.size)==0 && f->parent.mutations==0);
    vhd_memory_storage_destroy(&f->memory); /* normal release before returning charge */
    if(f->volatile_profile){CHECK(vhd_ram_reserve(&f->budget,&f->charge,0));CHECK(f->budget.used==0);}
    free(f->source);free(f->child.bytes);free(f->parent.bytes);free(f->parent_copy);return 0;
}
static void reset_request(fixture *f,struct request *r,mdl *m,unsigned major,int64_t off,ULONG n)
{
    memset(&model_device,0,sizeof(model_device));model_device.stopping=1;model_device.worker_thread=&worker_thread;
    memset(r,0,sizeof(*r));r->MdlAddress=m;r->stack.FileObject=&f->object;r->stack.MajorFunction=major;
    r->stack.Parameters.Read.Length=n;r->stack.Parameters.Read.ByteOffset.QuadPart=off;
    r->stack.Parameters.Write.Length=n;r->stack.Parameters.Write.ByteOffset.QuadPart=off;
    f->calls=0;maps=completions=0;use_worker=inline_cancel=0;active=r;
}
static NTSTATUS submit(struct request *r)
{ struct device_object object={&model_device};return dispatch(&object,r); }
static void drain(void) { use_worker=1;worker(&model_device);use_worker=0;active=NULL; }
static int execute(fixture *f,unsigned major,int64_t off,UCHAR *p,ULONG n,NTSTATUS expected,ULONG done,unsigned calls)
{
    int64_t resolved=off==-2?f->object.CurrentByteOffset.QuadPart:off;
    mdl m={n,p,0};struct request r;reset_request(f,&r,&m,major,off,n);
    CHECK(submit(&r)==STATUS_PENDING && r.pending==1 && r.completed==0);
    CHECK(model_device.queued==1 && f->open.requests.refs==1 && model_device.requests.refs==1);
    drain();
    CHECK(r.completed==1 && completions==1 && r.IoStatus.Status==expected && r.IoStatus.Information==done);
    for(unsigned i=0;i<calls;++i){
        CHECK(f->offsets[i]==(uint64_t)resolved+(uint64_t)i*VHD_MAX_REQUEST);
        ULONG remain=n-i*VHD_MAX_REQUEST;CHECK(f->lengths[i]==(remain>VHD_MAX_REQUEST?VHD_MAX_REQUEST:remain));
    }
    CHECK(f->calls==calls && !model_device.queued && !f->open.requests.refs && !model_device.requests.refs && unsafe==0);
    return 0;
}
static unsigned char original_byte(const fixture *f,uint64_t off)
{
    if(f->kind==0)return diff_parent_byte(off);
    if(f->kind==1)return diff_parent_present((size_t)(off/1048576u),(size_t)(off%1048576u/512))?diff_parent_byte(off):0;
    return diff_expected(off,f->kind==2?2u:3u,2097152u,1048576u);
}
static int readonly_profile(fixture *f,UCHAR *actual)
{
    vhd_kernel_writable *saved=f->open.writable;f->open.writable=NULL;
    vhd_kernel_chain chain={0};
    if(f->kind<2){CHECK(vhd_ro_image_open(&f->open.image,&f->child.storage,&f->allocator,CAPACITY)==VHD_OK);}
    else{
        vhd_ro_member leaf={&f->child.storage,&f->child,NULL};vhd_ro_chain_host host={f,parent_open,parent_close,NULL,NULL};
        CHECK(vhd_ro_chain_open(&leaf,&host,&f->allocator,CAPACITY,&chain.reader,&f->open.image.info)==VHD_OK);
        f->open.chain=&chain;
    }
    CHECK(execute(f,IRP_MJ_READ,512,actual,3u*VHD_MAX_REQUEST+512u,STATUS_SUCCESS,3u*VHD_MAX_REQUEST+512u,0)==0);
    for(size_t i=0;i<3u*VHD_MAX_REQUEST+512u;++i)CHECK(actual[i]==original_byte(f,i+512));
    mdl m={512,actual,0};struct request r;reset_request(f,&r,&m,IRP_MJ_WRITE,0,512);
    CHECK(submit(&r)==STATUS_MEDIA_WRITE_PROTECTED && r.completed==1 && !r.pending && !maps);
    if(f->kind<2)vhd_ro_image_close(&f->open.image);else{vhd_ro_chain_close(&chain.reader);f->open.chain=NULL;}
    f->open.image.info.virtual_size=CAPACITY;f->open.writable=saved;active=NULL;
    return 0;
}
static int profiles(void)
{
    UCHAR *data=malloc(CAPACITY),*actual=malloc(CAPACITY),*model=malloc(CAPACITY);CHECK(data&&actual&&model);
    const ULONG sizes[]={1048064u,1048576u,1049088u,0x130000u,3u*1048576u+512u};
    for(int kind=0;kind<4;++kind)for(int vol=0;vol<2;++vol){
        fixture f;CHECK(start(&f,kind,vol)==0);
        CHECK(f.dynamic.zero_aware_write==(VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE && kind==1 && !vol?1u:0u));
        CHECK(!f.diff.target.zero_aware_write);
        CHECK(readonly_profile(&f,actual)==0);
        CHECK(execute(&f,IRP_MJ_READ,0,model,CAPACITY,STATUS_SUCCESS,CAPACITY,5)==0);
        for(size_t i=0;i<CAPACITY;++i)CHECK(model[i]==original_byte(&f,i));
        for(size_t i=0;i<sizeof(sizes)/sizeof(sizes[0]);++i){
            ULONG n=sizes[i],off=512;unsigned calls=(n+VHD_MAX_REQUEST-1)/VHD_MAX_REQUEST;
            for(ULONG k=0;k<n;++k)data[k]=(UCHAR)((k*17u+(ULONG)i*13u)%251u+1u);
            CHECK(execute(&f,IRP_MJ_WRITE,off,data,n,STATUS_SUCCESS,n,calls)==0);memcpy(model+off,data,n);
            CHECK(f.object.CurrentByteOffset.QuadPart==(int64_t)off+n);
            CHECK(f.offsets[0]==off && f.lengths[0]==(n<VHD_MAX_REQUEST?n:VHD_MAX_REQUEST));
            CHECK(execute(&f,IRP_MJ_READ,0,actual,CAPACITY,STATUS_SUCCESS,CAPACITY,5)==0);
            CHECK(memcmp(model,actual,CAPACITY)==0);
        }
        memset(data,0,0x130000u);
        CHECK(execute(&f,IRP_MJ_WRITE,1048064,data,0x130000u,STATUS_SUCCESS,0x130000u,2)==0);
        memset(model+1048064,0,0x130000u);
        CHECK(execute(&f,IRP_MJ_READ,0,actual,CAPACITY,STATUS_SUCCESS,CAPACITY,5)==0 && memcmp(model,actual,CAPACITY)==0);
        /* Preserve BYTE-aligned file I/O; sector-aligned requests still split
         * only at sector boundaries. Do not add a new alignment restriction. */
        memset(data,0x6b,1048593u);
        CHECK(execute(&f,IRP_MJ_WRITE,1,data,1048593u,STATUS_SUCCESS,1048593u,2)==0);
        memcpy(model+1,data,1048593u);
        CHECK(execute(&f,IRP_MJ_READ,1,actual,1048593u,STATUS_SUCCESS,1048593u,2)==0 && memcmp(model+1,actual,1048593u)==0);
        CHECK(execute(&f,IRP_MJ_WRITE,CAPACITY-512,data,1049088u,STATUS_FILE_TOO_LARGE,0,0)==0);
        CHECK(execute(&f,IRP_MJ_READ,CAPACITY-512,actual,1049088u,STATUS_SUCCESS,512,1)==0 && memcmp(actual,model+CAPACITY-512,512)==0);
        CHECK(execute(&f,IRP_MJ_READ,CAPACITY,actual,0x130000u,STATUS_END_OF_FILE,0,1)==0);
        CHECK(execute(&f,IRP_MJ_READ,CAPACITY,actual,UINT32_MAX,STATUS_END_OF_FILE,0,1)==0);
        CHECK(execute(&f,IRP_MJ_WRITE,0,data,UINT32_MAX,STATUS_FILE_TOO_LARGE,0,0)==0);
        CHECK(execute(&f,IRP_MJ_WRITE,INT64_MAX-511,data,1048576u,STATUS_FILE_TOO_LARGE,0,0)==0);
        CHECK(execute(&f,IRP_MJ_READ,-1,actual,512,STATUS_INVALID_PARAMETER,0,0)==0);
        CHECK(execute(&f,IRP_MJ_WRITE,0,NULL,0,STATUS_SUCCESS,0,1)==0);
        f.object.CurrentByteOffset.QuadPart=1024;
        CHECK(execute(&f,IRP_MJ_READ,-2,actual,0x130000u,STATUS_SUCCESS,0x130000u,2)==0 && memcmp(actual,model+1024,0x130000u)==0);
        CHECK(stop(&f)==0);
    }
    free(data);free(actual);free(model);
    puts("PASS: actual request path + real common fixed/dynamic/one-parent differencing mappings, HOST-simulated and VOLATILE-memory profiles; chunk/data/EOF/byte/sector invariants");return 0;
}
static int faults(void)
{
    UCHAR *data=malloc(3u*VHD_MAX_REQUEST);CHECK(data!=NULL);memset(data,0x42,3u*VHD_MAX_REQUEST);
    for(int writing=0;writing<2;++writing){
        fixture f;memset(data,0x42,3u*VHD_MAX_REQUEST);CHECK(start(&f,0,0)==0);f.fail_at=2;f.prefix=512;
        CHECK(execute(&f,writing?IRP_MJ_WRITE:IRP_MJ_READ,0,data,3u*VHD_MAX_REQUEST,STATUS_IO_DEVICE_ERROR,VHD_MAX_REQUEST+512,2)==0);
        CHECK(f.object.CurrentByteOffset.QuadPart==VHD_MAX_REQUEST+512);
        if(writing)for(size_t i=0;i<CAPACITY;++i)CHECK(f.memory.data[i]==(i<VHD_MAX_REQUEST+512?data[i]:original_byte(&f,i)));
        CHECK(stop(&f)==0);
        CHECK(start(&f,0,0)==0);f.cancel_at=1;
        CHECK(execute(&f,writing?IRP_MJ_WRITE:IRP_MJ_READ,0,data,3u*VHD_MAX_REQUEST,STATUS_CANCELLED,VHD_MAX_REQUEST,1)==0);CHECK(stop(&f)==0);
        CHECK(start(&f,0,0)==0);f.cancel_at=2;
        CHECK(execute(&f,writing?IRP_MJ_WRITE:IRP_MJ_READ,0,data,0x130000u,STATUS_SUCCESS,0x130000u,2)==0);CHECK(stop(&f)==0);
        CHECK(start(&f,0,0)==0);f.close_at=1;
        CHECK(execute(&f,writing?IRP_MJ_WRITE:IRP_MJ_READ,0,data,3u*VHD_MAX_REQUEST,STATUS_CANCELLED,VHD_MAX_REQUEST,1)==0);CHECK(stop(&f)==0);
        CHECK(start(&f,0,0)==0);f.short_at=2;f.prefix=512;
        CHECK(execute(&f,writing?IRP_MJ_WRITE:IRP_MJ_READ,0,data,3u*VHD_MAX_REQUEST,writing?STATUS_IO_DEVICE_ERROR:STATUS_SUCCESS,VHD_MAX_REQUEST+512,2)==0);CHECK(stop(&f)==0);
        CHECK(start(&f,0,0)==0);f.over_at=2;
        CHECK(execute(&f,writing?IRP_MJ_WRITE:IRP_MJ_READ,0,data,3u*VHD_MAX_REQUEST,STATUS_IO_DEVICE_ERROR,VHD_MAX_REQUEST,2)==0);CHECK(stop(&f)==0);
    }
    fixture f;CHECK(start(&f,1,1)==0);f.deny_at=2;
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,3u*VHD_MAX_REQUEST,STATUS_QUOTA_EXCEEDED,VHD_MAX_REQUEST,1)==0);
    CHECK(f.begin==2 && f.end==1);CHECK(stop(&f)==0);
    CHECK(start(&f,1,1)==0);f.short_at=2;f.prefix=512;
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,3u*VHD_MAX_REQUEST,STATUS_IO_DEVICE_ERROR,VHD_MAX_REQUEST+512u,2)==0);
    CHECK(f.begin==2 && f.end==2 && f.charge>=rounded(f.memory.length));
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,512,STATUS_FILE_INVALID,0,0)==0);CHECK(stop(&f)==0);
    CHECK(start(&f,1,1)==0);f.end_fail_at=2;
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,3u*VHD_MAX_REQUEST,STATUS_IO_DEVICE_ERROR,2u*VHD_MAX_REQUEST,2)==0);
    CHECK(f.begin==2 && f.end==2 && f.charge>=rounded(f.memory.length));
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,512,STATUS_FILE_INVALID,0,0)==0);CHECK(stop(&f)==0);
    CHECK(start(&f,0,0)==0);
    mdl m={0,data,0};struct request r;
    reset_request(&f,&r,&m,IRP_MJ_READ,0,0x130000u);CHECK(submit(&r)==STATUS_PENDING);drain();
    CHECK(r.IoStatus.Status==STATUS_INVALID_USER_BUFFER && !maps && !f.calls && r.completed==1);
    m.bytes=0x130000u;m.fail=1;reset_request(&f,&r,&m,IRP_MJ_WRITE,0,0x130000u);
    CHECK(submit(&r)==STATUS_PENDING);drain();CHECK(r.IoStatus.Status==STATUS_INSUFFICIENT_RESOURCES && maps==1 && !f.calls);
    m.fail=0;reset_request(&f,&r,&m,IRP_MJ_READ,0,0x130000u);inline_cancel=1;
    CHECK(submit(&r)==STATUS_PENDING && r.completed==1 && r.IoStatus.Status==STATUS_CANCELLED && !f.calls && !model_device.queued);
    reset_request(&f,&r,&m,IRP_MJ_READ,0,0x130000u);CHECK(submit(&r)==STATUS_PENDING);r.Cancel=1;drain();
    CHECK(r.completed==1 && r.IoStatus.Status==STATUS_CANCELLED && !maps && !f.calls);
    reset_request(&f,&r,&m,IRP_MJ_READ,0,0x130000u);CHECK(submit(&r)==STATUS_PENDING);
    CHECK(IoCsqRemoveNextIrp(&model_device.csq,NULL)==&r);csq_cancel(&model_device.csq,&r);
    CHECK(r.completed==1 && !model_device.queued && !f.open.requests.refs && !model_device.requests.refs && !f.calls);
    reset_request(&f,&r,&m,IRP_MJ_READ,0,0x130000u);model_device.queued=64;
    CHECK(submit(&r)==STATUS_INSUFFICIENT_RESOURCES && r.completed==1 && !r.pending && !f.open.requests.refs && !model_device.requests.refs);
    model_device.queued=0;
    reset_request(&f,&r,&m,IRP_MJ_READ,0,0x130000u);f.object.Flags=0;
    CHECK(submit(&r)==STATUS_PENDING);drain();CHECK(r.IoStatus.Status==STATUS_SUCCESS && f.object.CurrentByteOffset.QuadPart==0);
    reset_request(&f,&r,&m,IRP_MJ_READ,0,512);f.open.closing=1;
    CHECK(submit(&r)==STATUS_FILE_CLOSED && r.completed==1 && !r.pending);f.open.closing=0;
    reset_request(&f,&r,&m,IRP_MJ_READ,0,512);use_worker=1;
    CHECK(submit(&r)==STATUS_INVALID_DEVICE_STATE && r.completed==1 && !r.pending);use_worker=0;
    reset_request(&f,&r,&m,IRP_MJ_READ,0,512);CHECK(submit(&r)==STATUS_PENDING);f.open.closing=1;drain();
    CHECK(r.IoStatus.Status==STATUS_CANCELLED && !maps && !f.calls);
    CHECK(stop(&f)==0 && unsafe==0);free(data);
    puts("PASS: later faults/partial progress, cancellation/closing between chunks, inline/queued cancellation, MDL/map/quota/queue failures and single completion/rundown ownership");return 0;
}
static int ordinary_zero_dispatch(void)
{
    for (unsigned mode = 0; mode < 7; ++mode) {
        fixture f;
        CHECK(start(&f,1,0)==0);
        f.zero_retires = (BOOLEAN)(mode != 1);
        if (mode == 2) f.cancel_at = 1;
        if (mode == 3) f.close_at = 1;
        if (mode == 4) f.zero_status = VHD_IO_ERROR;
        if (mode == 5) f.tail_status = STATUS_IO_DEVICE_ERROR;

        struct request r;
        FILE_ZERO_DATA_INFORMATION range = {VHD_MAX_REQUEST, 2 * VHD_MAX_REQUEST};
        reset_request(&f, &r, NULL, IRP_MJ_FILE_SYSTEM_CONTROL, 0, 0);
        r.AssociatedIrp.SystemBuffer = &range;
        r.stack.Parameters.FileSystemControl.FsControlCode = FSCTL_SET_ZERO_DATA;
        r.stack.Parameters.FileSystemControl.InputBufferLength = sizeof(range);
        CHECK(submit(&r) == STATUS_PENDING && r.pending == 1 && !r.completed);
        if (mode == 6) r.Cancel = TRUE; /* Cancel before worker starts logical ZERO. */
        drain();

        NTSTATUS expected = mode == 6 ? STATUS_CANCELLED :
            (mode == 4 || mode == 5 ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS);
        CHECK(r.IoStatus.Status == expected && !r.IoStatus.Information && r.completed == 1);
        CHECK(f.zero_calls == (mode != 6 ? 1u : 0u));
        CHECK(f.tail_calls == (mode == 0 || mode == 5 ? 1u : 0u));
        CHECK(completions == 1 && !model_device.queued && !f.open.requests.refs &&
              !model_device.requests.refs && !unsafe);
        CHECK(stop(&f) == 0);
    }
    puts("PASS: actual ZERO worker dispatch preserves rundown and gates tail maintenance");
    return 0;
}
#if VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE
static int zero_aware_irps(void)
{
    const ULONG length_bytes=2u*VHD_MAX_REQUEST;
    UCHAR *data=calloc(1,length_bytes),*actual=malloc(length_bytes);CHECK(data&&actual);
    fixture f;CHECK(start(&f,1,0)==0 && f.dynamic.zero_aware_write==1);
    size_t old_eof=f.memory.length;
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,length_bytes,STATUS_SUCCESS,length_bytes,2)==0);
    CHECK(f.memory.length==old_eof);
    CHECK(f.memory.data[f.child.table]==0xff && f.memory.data[f.child.table+3]==0xff);
    unsigned writes=f.backing_writes;
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,length_bytes,STATUS_SUCCESS,length_bytes,2)==0);
    CHECK(f.backing_writes==writes && f.memory.length==old_eof);
    data[511]=0x41;data[VHD_MAX_REQUEST+777]=0x52;
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,length_bytes,STATUS_SUCCESS,length_bytes,2)==0);
    CHECK(f.memory.length>old_eof);
    CHECK(execute(&f,IRP_MJ_READ,0,actual,length_bytes,STATUS_SUCCESS,length_bytes,2)==0);
    CHECK(!memcmp(data,actual,length_bytes) && stop(&f)==0);
    memset(data,0,length_bytes);
    /* A partial payload failure reports exactly its confirmed guest prefix. */
    CHECK(start(&f,1,0)==0);f.fail_backing_write=1;f.backing_prefix=512;
    CHECK(execute(&f,IRP_MJ_WRITE,0,data,length_bytes,STATUS_IO_DEVICE_ERROR,512,1)==0);
    CHECK(f.object.CurrentByteOffset.QuadPart==512 && !f.backing_flushes);
    vhd_sparse_writer_diagnostics d;
    CHECK(vhd_sparse_writer_get_diagnostics(f.dynamic.writer,&d)==VHD_OK && d.state==VHD_SPARSE_WRITER_FAILED);
    CHECK(stop(&f)==0);
    /* Retirement publication and a later no-op completion barrier can fail
     * after a whole chunk; neither failure erases confirmed guest progress. */
    for(unsigned cut=4;cut<=6;cut+=2){
        CHECK(start(&f,1,0)==0);f.fail_backing_flush=cut;
        ULONG done=cut==4?VHD_MAX_REQUEST:length_bytes;unsigned calls_expected=cut==4?1u:2u;
        CHECK(execute(&f,IRP_MJ_WRITE,0,data,length_bytes,STATUS_IO_DEVICE_ERROR,done,calls_expected)==0);
        CHECK(f.object.CurrentByteOffset.QuadPart==done);
        CHECK(vhd_sparse_writer_get_diagnostics(f.dynamic.writer,&d)==VHD_OK && d.state==VHD_SPARSE_WRITER_FAILED);
        CHECK(stop(&f)==0);
    }
    free(data);free(actual);puts("PASS: selected zero-aware IRPs, retirement/repopulation and exact failed prefixes");return 0;
}
#endif
int main(void)
{
    CHECK(profiles()==0);CHECK(faults()==0);CHECK(ordinary_zero_dispatch()==0);
#if VHD_DYNAMIC_IMAGE_ZERO_AWARE_FILE_WRITE
    CHECK(zero_aware_irps()==0);
#endif
    return 0;
}
