#define VHD_KERNEL_TAIL_QUALIFICATION 0
#define VHD_KERNEL_EXTENDED_ZERO 1
#define VHD_MAX_REQUEST (1024u * 1024u)
/* Actual production CREATE/admission with controlled OS and format-open APIs.
 * This is not a device-DACL, NTFS, I/O-manager or installed-driver simulation. */
#include "../test_check.h"
#include "vhd/host.h"
#include "vhd/sparse_writer.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
typedef uint32_t ACCESS_MASK;
typedef uint32_t ULONG;
typedef uint16_t USHORT;
typedef wchar_t WCHAR;
typedef int BOOLEAN;
typedef int32_t NTSTATUS;
typedef void *PKTHREAD;
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_ACCESS_DENIED ((NTSTATUS)UINT32_C(0xc0000022))
#define STATUS_INVALID_PARAMETER ((NTSTATUS)UINT32_C(0xc000000d))
#define STATUS_NOT_SUPPORTED ((NTSTATUS)UINT32_C(0xc00000bb))
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)UINT32_C(0xc00000a2))
#define STATUS_OBJECT_NAME_INVALID ((NTSTATUS)UINT32_C(0xc0000033))
#define STATUS_OBJECT_PATH_SYNTAX_BAD ((NTSTATUS)UINT32_C(0xc000003b))
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)UINT32_C(0xc000009a))
#define NT_SUCCESS(s) ((s)>=0)
#define FILE_READ_DATA 1u
#define FILE_WRITE_DATA 2u
#define FILE_APPEND_DATA 4u
#define FILE_WRITE_EA 16u
#define FILE_WRITE_ATTRIBUTES 256u
#define DELETE UINT32_C(0x10000)
#define WRITE_DAC UINT32_C(0x40000)
#define WRITE_OWNER UINT32_C(0x80000)
#define MAXIMUM_ALLOWED UINT32_C(0x02000000)
#define GENERIC_ALL UINT32_C(0x10000000)
#define GENERIC_EXECUTE UINT32_C(0x20000000)
#define GENERIC_WRITE UINT32_C(0x40000000)
#define GENERIC_READ UINT32_C(0x80000000)
#define FILE_OPEN 1u
#define FILE_DIRECTORY_FILE 1u
#define FILE_DELETE_ON_CLOSE 4096u
#define FILE_OPEN_BY_FILE_ID 8192u
#define FILE_OPEN_REQUIRING_OPLOCK 65536u
#define FILE_RESERVE_OPFILTER 1048576u
typedef struct { USHORT Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
#define RTL_CONSTANT_STRING(s) {sizeof(s)-sizeof(WCHAR),sizeof(s),(WCHAR *)(s)}
typedef struct { ACCESS_MASK OriginalDesiredAccess, RemainingDesiredAccess; } ACCESS_STATE, *PACCESS_STATE;
typedef struct { ACCESS_MASK DesiredAccess; PACCESS_STATE AccessState; } security_context;
typedef struct { UNICODE_STRING FileName; } file_object;
typedef struct {
    struct { struct { security_context *SecurityContext; ULONG Options, EaLength; } Create; } Parameters;
    file_object *FileObject;
} IO_STACK_LOCATION, *PIO_STACK_LOCATION;
static int RtlPrefixUnicodeString(const UNICODE_STRING *a,const UNICODE_STRING *b,BOOLEAN ignore)
{
    if(a->Length>b->Length)return 0;
    for(size_t i=0;i<a->Length/sizeof(WCHAR);++i)
        if(ignore ? towlower((wint_t)a->Buffer[i])!=towlower((wint_t)b->Buffer[i]) : a->Buffer[i]!=b->Buffer[i])return 0;
    return 1;
}
/* Standard file mappings; the actual WDK and native handle paths are separate gates. */
static const ACCESS_MASK mapping[]={0x00120089,0x00120116,0x001200a0,0x001f01ff};
static const ACCESS_MASK *IoGetFileObjectGenericMapping(void) { return mapping; }
static void RtlMapGenericMask(ACCESS_MASK *mask,const ACCESS_MASK *map)
{
    ACCESS_MASK m=*mask;
    if(m&GENERIC_READ)*mask|=map[0];
    if(m&GENERIC_WRITE)*mask|=map[1];
    if(m&GENERIC_EXECUTE)*mask|=map[2];
    if(m&GENERIC_ALL)*mask|=map[3];
    *mask&=~(GENERIC_READ|GENERIC_WRITE|GENERIC_EXECUTE|GENERIC_ALL);
}
static BOOLEAN observed_write, observed_explicit;
static WCHAR observed_name[256];
static NTSTATUS policy(PIO_STACK_LOCATION stack)
{
#define CREATE_POLICY
#include "create_admission_body.inc"
#undef CREATE_POLICY
    observed_write=writing;observed_explicit=explicit_writable;
    (void)ram_path;
    size_t count=name.Length/sizeof(WCHAR);
    if(count>=256)return STATUS_OBJECT_NAME_INVALID;
    wmemcpy(observed_name,name.Buffer,count);observed_name[count]=0;
    return STATUS_SUCCESS;
}
static NTSTATUS request(const WCHAR *path,ACCESS_MASK desired,ACCESS_MASK original,
                        ACCESS_MASK remaining,ULONG options,ULONG ea)
{
    ACCESS_STATE access={original,remaining};
    security_context security={desired,&access};
    file_object object={{(USHORT)(wcslen(path)*sizeof(WCHAR)),0,(WCHAR *)path}};
    IO_STACK_LOCATION stack={0};
    stack.Parameters.Create.SecurityContext=&security;stack.Parameters.Create.Options=options;
    stack.Parameters.Create.EaLength=ea;stack.FileObject=&object;
    observed_write=observed_explicit=0;observed_name[0]=0;
    return policy(&stack);
}

/* Format-open doubles record whether production ever reaches parent admission. */
typedef struct { void *writer; vhd_fixed_info info; uint32_t block_size; } mock_image;
typedef struct { mock_image target; } mock_differencing;
typedef struct {
    int storage; uint64_t append_ceiling, write_limit;
    BOOLEAN plain_file;
    BOOLEAN shrink_enabled, exclusive_ntfs; void *handle, *object;
} vhd_kernel_storage;
typedef struct { int unused; } vhd_kernel_chain;
typedef struct { const void *storage, *identity; } vhd_ro_member;
typedef struct { void *context; } vhd_ro_chain_host;
typedef struct vhd_kernel_writable {
    vhd_kernel_storage *leaf;vhd_kernel_chain *backings;
    mock_image image,dynamic;mock_differencing differencing;
    PKTHREAD tail_worker; BOOLEAN mounted_discard;
} vhd_kernel_writable;
#define PagedPool 1u
#define VHD_POOL_TAG 1u
#define VHD_DYNAMIC_IMAGE_MAX_PHYSICAL (UINT64_C(1)<<40)
#define VHD_TAIL_MAX_BAT_ENTRIES 262144u
#define VHD_TAIL_MAX_ACTIVE_EXTENTS 256u
static unsigned format_type, acquire_calls, fixed_calls, dynamic_calls, parent_calls, close_calls;
static unsigned initialized_calls;
static unsigned maintenance_calls;
static unsigned source_closes;
static int allocation_fail, acquisition_fail, corrupt, parent_fail;
static void *vhd_kernel_allocate(void *c,size_t n) { (void)c;return malloc(n); }
static void vhd_kernel_deallocate(void *c,void *p) { (void)c;free(p); }
static void *ExAllocatePoolZero(unsigned pool,size_t n,unsigned tag)
{ (void)tag; return pool != PagedPool || allocation_fail ? NULL : calloc(1, n); }
static NTSTATUS vhd_kernel_chain_acquire_write(vhd_kernel_storage *leaf,PUNICODE_STRING name,
    vhd_kernel_chain **chain,vhd_ro_member *member,vhd_ro_chain_host *host)
{ (void)name;(void)host;++acquire_calls;*chain=(vhd_kernel_chain *)leaf;member->identity=leaf;return acquisition_fail?STATUS_ACCESS_DENIED:0; }
/* Ordinary CREATE must never enter the maintenance branch of the actual
 * shared constructor. The native tail harness exercises that separate profile. */
static NTSTATUS vhd_kernel_chain_acquire_tail(vhd_kernel_storage *leaf,PUNICODE_STRING name,uint64_t limit,
    vhd_kernel_chain **chain,vhd_ro_member *member,vhd_ro_chain_host *host)
{ (void)limit;++maintenance_calls;return vhd_kernel_chain_acquire_write(leaf,name,chain,member,host); }
vhd_status vhd_sparse_writer_get_info(vhd_sparse_writer *writer,vhd_sparse_writer_info *info)
{
    (void)writer;++maintenance_calls;*info=(vhd_sparse_writer_info){0};
    info->target.footer.disk_type=3;info->target.footer.virtual_size=512;info->target.block_size=512;
    return corrupt?VHD_INVALID_METADATA:VHD_OK;
}
static vhd_status vhd_fixed_image_open(mock_image *image,int *storage,const vhd_allocator *a,uint64_t limit)
{ (void)storage;(void)a;(void)limit;++fixed_calls;if(corrupt)return VHD_INVALID_METADATA;if(format_type!=2)return VHD_NOT_SUPPORTED;image->writer=image;image->info.virtual_size=42;return VHD_OK; }
static vhd_status vhd_dynamic_image_open(mock_image *image,int *storage,const vhd_allocator *a,uint64_t limit,const void *id,void *domain)
{ (void)storage;(void)a;(void)limit;(void)id;(void)domain;++dynamic_calls;if(format_type!=3)return VHD_NOT_SUPPORTED;image->writer=image;image->info.virtual_size=43u*512u;image->info.backing_length=8192;image->block_size=512;return VHD_OK; }
static vhd_status vhd_dynamic_image_open_initialized_host(mock_image *image, int *storage,
    const vhd_allocator *a, uint64_t limit, const void *id, void *domain)
{
    ++initialized_calls;
    return vhd_dynamic_image_open(image, storage, a, limit, id, domain);
}
static vhd_status vhd_differencing_image_open(mock_differencing *image,const vhd_ro_member *m,const vhd_ro_chain_host *h,
    const vhd_allocator *a,uint64_t limit,void *domain)
{ (void)m;(void)h;(void)a;(void)limit;(void)domain;++parent_calls;if(parent_fail)return VHD_NOT_SUPPORTED;image->target.writer=image;image->target.info.virtual_size=44;return VHD_OK; }
static NTSTATUS vhd_kernel_chain_status(vhd_kernel_chain *chain,vhd_status status)
{ (void)chain;return status==VHD_OK?0:status==VHD_NOT_SUPPORTED?STATUS_NOT_SUPPORTED:(NTSTATUS)UINT32_C(0xc0000102); }
static NTSTATUS vhd_kernel_writable_status(vhd_kernel_writable *owner,vhd_status status)
{ ++maintenance_calls;return vhd_kernel_chain_status(owner->backings,status); }
static void vhd_kernel_chain_close(vhd_kernel_chain **c) { if(*c!=NULL){++source_closes;*c=NULL;} }
static void vhd_fixed_image_close(mock_image *i) { i->writer=NULL; }
static void vhd_dynamic_image_close(mock_image *i) { i->writer=NULL; }
static void vhd_differencing_image_close(mock_differencing *i) { i->target.writer=NULL; }
static void ExFreePoolWithTag(void *p,unsigned tag) { (void)tag;++close_calls;free(p); }
void vhd_kernel_writable_close(vhd_kernel_writable **);
#define WRITER_CLOSE
#include "create_admission_body.inc"
#undef WRITER_CLOSE
#define WRITER_ADMISSION
#include "create_admission_body.inc"
#undef WRITER_ADMISSION
static vhd_status vhd_fixed_image_open_volatile(mock_image *i,int *s,const vhd_allocator *a,uint64_t n)
{ return vhd_fixed_image_open(i,s,a,n); }
static vhd_status vhd_dynamic_image_open_volatile(mock_image *i,int *s,const vhd_allocator *a,uint64_t n,const void *id,void *domain,uint64_t physical)
{ (void)physical;return vhd_dynamic_image_open(i,s,a,n,id,domain); }
static const void *observed_target, *observed_source;
static vhd_status vhd_differencing_image_open_volatile(mock_differencing *i,const vhd_ro_member *m,
    const vhd_ro_chain_host *h,const vhd_allocator *a,uint64_t n,void *domain,const void *id,uint64_t physical)
{
    (void)physical;observed_target=id;observed_source=m->identity;
    if(parent_fail){++parent_calls;return VHD_IO_ERROR;}
    return vhd_differencing_image_open(i,m,h,a,n,domain);
}
#define RAM_ADMISSION
#include "create_admission_body.inc"
#undef RAM_ADMISSION

/* Execute the ACTUAL upper CREATE -> NTFS writer call, after the actual access
 * policy. Exercise both namespaces with the arguments from CREATE. */
typedef struct {
    vhd_kernel_storage backing;
    UNICODE_STRING name;
    vhd_kernel_writable *writable;
    struct { vhd_fixed_info info; } image;
} dispatch_file;
#define VHD_MAX_VIRTUAL (UINT64_C(128)*1024*1024*1024)
static NTSTATUS dispatch_writer(dispatch_file *file,BOOLEAN explicit_writable)
{
    NTSTATUS status;
    PKTHREAD tail_worker = NULL;
#define CREATE_WRITER_CALL
#include "create_admission_body.inc"
#undef CREATE_WRITER_CALL
    return status;
}

int main(void)
{
    const WCHAR *ordinary=L"\\??\\C:\\images\\disk.vhd",*explicit_path=L"\\Writable\\??\\C:\\images\\disk.vhd";
    const ULONG opened=FILE_OPEN<<24;
    const ACCESS_MASK read_write=FILE_READ_DATA|FILE_WRITE_DATA;
    const ACCESS_MASK accepted[]={read_write,GENERIC_READ|GENERIC_WRITE,0x0012019f,GENERIC_ALL,0x001f01ff,read_write|DELETE,read_write|WRITE_DAC|WRITE_OWNER};
    for(size_t i=0;i<sizeof(accepted)/sizeof(accepted[0]);++i){
        CHECK(request(ordinary,accepted[i],accepted[i],0,opened|0x868,0)==0);
        CHECK(observed_write && !observed_explicit && wcscmp(observed_name,ordinary)==0);
    }
    CHECK(request(ordinary,0x80,0x80,0,opened|0x4020,0)==0 && !observed_write);
    CHECK(request(ordinary,GENERIC_READ,GENERIC_READ,0,opened,0)==0 && !observed_write);
    const ACCESS_MASK rejected[]={GENERIC_WRITE,FILE_WRITE_DATA,FILE_APPEND_DATA,FILE_WRITE_ATTRIBUTES,FILE_WRITE_EA,DELETE,WRITE_DAC,WRITE_OWNER};
    for(size_t i=0;i<sizeof(rejected)/sizeof(rejected[0]);++i)
        CHECK(request(ordinary,rejected[i],rejected[i],0,opened,0)==STATUS_MEDIA_WRITE_PROTECTED);
    CHECK(request(ordinary,MAXIMUM_ALLOWED,MAXIMUM_ALLOWED,0,opened,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(ordinary,0x001f01ff,MAXIMUM_ALLOWED,0,opened,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(ordinary,read_write,read_write,MAXIMUM_ALLOWED,opened,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(ordinary,read_write,read_write,0,0,0)==STATUS_MEDIA_WRITE_PROTECTED);
    CHECK(request(ordinary,read_write,read_write,0,opened|FILE_DELETE_ON_CLOSE,0)==STATUS_MEDIA_WRITE_PROTECTED);
    CHECK(request(ordinary,read_write,read_write,0,opened|FILE_DIRECTORY_FILE,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(ordinary,read_write,read_write,0,opened,1)==STATUS_NOT_SUPPORTED);
    const ULONG excluded[]={FILE_OPEN_BY_FILE_ID,FILE_OPEN_REQUIRING_OPLOCK,FILE_RESERVE_OPFILTER};
    for(size_t i=0;i<sizeof(excluded)/sizeof(excluded[0]);++i)
        CHECK(request(ordinary,read_write,read_write,0,opened|excluded[i],0)==STATUS_NOT_SUPPORTED);
    CHECK(request(L"\\??\\AWEAlloc\\??\\C:\\disk.vhd",read_write,read_write,0,opened,0)==0);
    CHECK(request(L"\\??\\AWEAlloc",read_write,read_write,0,opened,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(L"\\??\\AWEAllocExtra\\??\\C:\\disk.vhd",read_write,read_write,0,opened,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(explicit_path,GENERIC_READ|GENERIC_WRITE,0,0,opened,0)==0 && observed_write && observed_explicit);
    CHECK(wcscmp(observed_name,ordinary)==0);
    CHECK(request(explicit_path,GENERIC_ALL,GENERIC_ALL,0,opened,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(explicit_path,read_write|DELETE,0,0,opened,0)==STATUS_NOT_SUPPORTED);
    CHECK(request(explicit_path,GENERIC_READ,0,0,opened,0)==STATUS_ACCESS_DENIED);
    for (format_type = 2; format_type <= 4; ++format_type) {
        for (int explicit_mode = 0; explicit_mode < 2; ++explicit_mode) {
            CHECK(request(explicit_mode ? explicit_path : ordinary, read_write, read_write, 0, opened, 0) == 0);
            CHECK(observed_write && observed_explicit == explicit_mode);
            dispatch_file file = {0};
            file.name = (UNICODE_STRING){(USHORT)(wcslen(observed_name) * sizeof(WCHAR)), 0, observed_name};
            file.backing.exclusive_ntfs = TRUE;
            file.backing.plain_file = TRUE;
            file.backing.write_limit = 8192;
            acquire_calls = fixed_calls = dynamic_calls = initialized_calls = parent_calls = source_closes = close_calls = 0;
            CHECK(dispatch_writer(&file, observed_explicit) == STATUS_SUCCESS);
            CHECK(acquire_calls == 1 && fixed_calls == 1 && dynamic_calls == (format_type != 2 ? 1u : 0u));
            CHECK(initialized_calls == dynamic_calls);
            CHECK(parent_calls == (format_type == 4 ? 1u : 0u));
            CHECK(file.writable != NULL && file.image.info.virtual_size == (format_type == 3 ? 43u * 512u : 40u + format_type));
            CHECK(file.writable->mounted_discard == (format_type == 3));
            vhd_kernel_writable_close(&file.writable);
            CHECK(file.writable == NULL && source_closes == 1 && close_calls == 1);
        }
    }
    /* Each failed ordinary admission unwinds before publishing a writer. */
    format_type = 4;
    const NTSTATUS failures[] = {STATUS_INSUFFICIENT_RESOURCES, STATUS_ACCESS_DENIED,
        (NTSTATUS)UINT32_C(0xc0000102), STATUS_NOT_SUPPORTED};
    for (size_t failure = 0; failure < sizeof(failures) / sizeof(failures[0]); ++failure) {
        dispatch_file file = {0};
        fixed_calls = dynamic_calls = parent_calls = source_closes = close_calls = 0;
        allocation_fail = failure == 0;
        acquisition_fail = failure == 1;
        corrupt = failure == 2;
        parent_fail = failure == 3;
        CHECK(dispatch_writer(&file, FALSE) == failures[failure] && file.writable == NULL);
        CHECK(fixed_calls == (failure >= 2 ? 1u : 0u));
        CHECK(dynamic_calls == (failure == 3 ? 1u : 0u) && parent_calls == dynamic_calls);
        CHECK(source_closes == (failure == 0 ? 0u : 1u) && close_calls == source_closes);
    }
    allocation_fail = acquisition_fail = corrupt = parent_fail = 0;
    /* Execute actual RAM constructor/close with source owner remaining outside
     * on every failure and transferred exactly once only for a successful child. */
    initialized_calls = 0;
    vhd_kernel_storage leaf = {0};
    vhd_kernel_writable *owner = NULL;
    vhd_fixed_info info = {0};
    for(format_type=2;format_type<=4;++format_type)for(int failure=0;failure<3;++failure){
        vhd_kernel_chain context={0},*source=&context;
        vhd_ro_member member={&leaf.storage,&context};vhd_ro_chain_host host={&context};
        owner=NULL;source_closes=0;parent_calls=0;allocation_fail=failure==1;parent_fail=failure==2;
        NTSTATUS status=vhd_kernel_writable_open_ram(&leaf,128,1024,&source,&member,&host,&owner,&info);
        if(allocation_fail || (parent_fail && format_type==4)){
            CHECK(status<0 && owner==NULL && source==&context && source_closes==0);
            vhd_kernel_chain_close(&source);CHECK(source_closes==1);
        }else{
            CHECK(status==0 && owner!=NULL && source==NULL);
            CHECK(vhd_kernel_writable_sparse(owner)==(format_type!=2) && owner->mounted_discard==(format_type==3));
            CHECK(source_closes==(format_type==4?0u:1u));
            if(format_type==4){CHECK(observed_source==&context && observed_target==owner && observed_target!=observed_source);}
            vhd_kernel_writable_close(&owner);CHECK(source_closes==1 && owner==NULL);
        }
    }
    CHECK(initialized_calls == 0);
    allocation_fail=parent_fail=0;
    CHECK(request(L"\\TailQualification\\1032547698badcfe0102030405060708\\??\\D:\\run\\test.vhd",
        read_write,read_write,0,opened,0)==STATUS_OBJECT_PATH_SYNTAX_BAD);
    CHECK(maintenance_calls==0);
    puts("PASS: production ordinary/explicit CREATE access and standalone/differencing admission; OS grants and loaded driver tested separately");
    return 0;
}
