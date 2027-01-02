/* Independent NTFS experiment: no VHD parsing, driver, or existing fixtures.
 * Each case owns a fresh directory and two distinguishable 4096-byte files.
 * Observations are not permission to weaken the driver qualification gate. */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <wchar.h>

#define SHARE (FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"EXPERIMENT ERROR line %d error %lu\n",__LINE__,GetLastError()); exit(1); } } while(0)
static BYTE original[4096], foreign_bytes[4096];
static WCHAR root[MAX_PATH];
static unsigned cases, path_changes;
typedef NTSTATUS (NTAPI *set_info_fn)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
typedef struct { DWORD flags; HANDLE directory; DWORD length; WCHAR name[MAX_PATH+8]; } name_info;
static set_info_fn ntset;

static HANDLE open_file(const WCHAR *p, DWORD access) {
    return CreateFileW(p, access, SHARE, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}
static FILE_ID_INFO identity(HANDLE h) {
    FILE_ID_INFO i; REQUIRE(GetFileInformationByHandleEx(h, FileIdInfo, &i, sizeof i)); return i;
}
static int same(FILE_ID_INFO a, FILE_ID_INFO b) {
    return a.VolumeSerialNumber==b.VolumeSerialNumber && !memcmp(a.FileId.Identifier,b.FileId.Identifier,16);
}
static void print_id(const char *label,HANDLE h) {
    FILE_ID_INFO i=identity(h); unsigned n;
    printf("%s volume=%llu id=",label,(unsigned long long)i.VolumeSerialNumber);
    for(n=0;n<16;n++) printf("%02x",i.FileId.Identifier[n]); puts("");
}
static void verify(HANDLE h, const BYTE *bytes) {
    BYTE actual[4096]; DWORD n; LARGE_INTEGER zero, length; zero.QuadPart=0;
    REQUIRE(GetFileSizeEx(h,&length) && length.QuadPart==4096);
    REQUIRE(SetFilePointerEx(h,zero,NULL,FILE_BEGIN));
    REQUIRE(ReadFile(h,actual,sizeof actual,&n,NULL) && n==sizeof actual && !memcmp(actual,bytes,sizeof actual));
}
static void create(const WCHAR *p,const BYTE *bytes) {
    DWORD n; HANDLE h=CreateFileW(p,GENERIC_READ|GENERIC_WRITE,0,NULL,CREATE_NEW,0,NULL);
    REQUIRE(h!=INVALID_HANDLE_VALUE); REQUIRE(WriteFile(h,bytes,4096,&n,NULL)&&n==4096); REQUIRE(FlushFileBuffers(h)); CloseHandle(h);
}
static void path(WCHAR *p,const WCHAR *dir,const WCHAR *leaf) {
    REQUIRE(swprintf_s(p,MAX_PATH,L"%s\\%s",dir,leaf)>0);
}
static DWORD links(HANDLE h) {
    FILE_STANDARD_INFO s; REQUIRE(GetFileInformationByHandleEx(h,FileStandardInfo,&s,sizeof s)); return s.NumberOfLinks;
}
static void denied_write(const WCHAR *p) {
    HANDLE h; DWORD e;
    h=open_file(p,GENERIC_WRITE); e=h==INVALID_HANDLE_VALUE?GetLastError():0;
    wprintf(L"write-open path=%s success=%d error=%lu expected=sharing-violation\n",p,h!=INVALID_HANDLE_VALUE,e);
    if(h!=INVALID_HANDLE_VALUE) CloseHandle(h);
    REQUIRE(h==INVALID_HANDLE_VALUE && e==ERROR_SHARING_VIOLATION);
}
static BOOL rename_handle(HANDLE h,const WCHAR *dest,DWORD flags,int extended) {
    name_info n; memset(&n,0,sizeof n); n.flags=flags; n.length=(DWORD)(wcslen(dest)*sizeof(WCHAR));
    memcpy(n.name,dest,n.length);
    return SetFileInformationByHandle(h,(FILE_INFO_BY_HANDLE_CLASS)(extended?22:3),&n,(DWORD)(offsetof(name_info,name)+n.length));
}
static BOOL link_handle(HANDLE h,const WCHAR *dest,DWORD flags,int extended,NTSTATUS *status) {
    name_info n; IO_STATUS_BLOCK io; memset(&n,0,sizeof n);
    REQUIRE(swprintf_s(n.name,MAX_PATH+8,L"\\??\\%s",dest)>0);
    n.flags=flags; n.length=(DWORD)(wcslen(n.name)*sizeof(WCHAR));
    *status=ntset(h,&io,&n,(ULONG)(offsetof(name_info,name)+n.length),(FILE_INFORMATION_CLASS)(extended?72:11));
    return *status>=0;
}
static BOOL operation(unsigned which,HANDLE held,HANDLE a,HANDLE o,const WCHAR *parent,const WCHAR *alias,const WCHAR *other,const WCHAR *moved,NTSTATUS *out) {
    BOOL ok=FALSE; NTSTATUS status=0;
    FILE_DISPOSITION_INFO disposition={TRUE}; DWORD disposition_ex=3;
    switch(which) {
    case 0: ok=SetFileInformationByHandle(a,FileDispositionInfo,&disposition,sizeof disposition); break;
    case 1: ok=rename_handle(a,moved,0,0); break;
    case 2: ok=rename_handle(o,alias,1,0); break;
    case 3: ok=rename_handle(o,parent,1,0); break;
    case 4: ok=rename_handle(o,parent,3,1); break;
    case 5: ok=link_handle(o,parent,1,0,&status); break;
    case 6: ok=link_handle(o,parent,3,1,&status); break;
    case 7: ok=rename_handle(a,parent,1,0); break;
    case 8: ok=rename_handle(a,parent,3,1); break;
    case 9: ok=SetFileInformationByHandle(a,(FILE_INFO_BY_HANDLE_CLASS)21,&disposition_ex,sizeof disposition_ex); break;
    case 10: ok=DeleteFileW(parent); break;
    case 11: ok=MoveFileExW(parent,moved,0); break;
    case 12: ok=ReplaceFileW(parent,other,NULL,0,NULL,NULL); break;
    case 13: ok=link_handle(held,moved,0,0,&status); break;
    case 14: ok=rename_handle(o,alias,3,1); break;
    case 15: ok=link_handle(o,alias,3,1,&status); break;
    case 16: ok=link_handle(a,parent,1,0,&status); break;
    case 17: ok=link_handle(a,parent,3,1,&status); break;
    default: REQUIRE(0);
    }
    *out=status; return ok;
}
/* Probe every operation in isolation. Success/failure is an observation; all
 * object/content assertions remain mandatory even when a name changes. */
static void experiment(unsigned which,const char *label) {
    WCHAR dir[MAX_PATH], parent[MAX_PATH], alias[MAX_PATH], other[MAX_PATH], moved[MAX_PATH];
    HANDLE held, a, o, c; FILE_ID_INFO pinned; BOOL ok=FALSE; DWORD error=0; NTSTATUS status=0;
    DWORD n; BOOL initial_ok;
    REQUIRE(swprintf_s(dir,MAX_PATH,L"%s\\case-%02u",root,which)>0); REQUIRE(CreateDirectoryW(dir,NULL));
    path(parent,dir,L"parent.bin"); path(alias,dir,L"alias.bin"); path(other,dir,L"foreign.bin"); path(moved,dir,L"moved.bin");
    create(parent,original); create(other,foreign_bytes);
    c=open_file(parent,GENERIC_WRITE|DELETE); REQUIRE(c!=INVALID_HANDLE_VALUE); CloseHandle(c);
    held=CreateFileW(parent,FILE_READ_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,NULL);
    REQUIRE(held!=INVALID_HANDLE_VALUE); pinned=identity(held);
    printf("CASE %u %s initial-links=%lu\n",which,label,links(held)); print_id("held",held);
    /* The one-link count is sampled while protection is already active. */
    REQUIRE(links(held)==1);
    REQUIRE(CreateHardLinkW(alias,parent,NULL)); REQUIRE(links(held)==2);
    a=open_file(alias,DELETE|SYNCHRONIZE); REQUIRE(a!=INVALID_HANDLE_VALUE); REQUIRE(same(identity(a),pinned));
    o=open_file(other,DELETE|SYNCHRONIZE); REQUIRE(o!=INVALID_HANDLE_VALUE);
    denied_write(parent); denied_write(alias);
    /* A DELETE-only alias handle must not gain content mutation rights. */
    SetLastError(0); ok=WriteFile(a,foreign_bytes,1,&n,NULL); error=ok?0:GetLastError();
    printf("DELETE-handle WriteFile success=%d error=%lu\n",ok,error); REQUIRE(!ok && error==ERROR_ACCESS_DENIED);
    SetLastError(0); ok=SetEndOfFile(a); error=ok?0:GetLastError();
    printf("DELETE-handle SetEndOfFile success=%d error=%lu\n",ok,error); REQUIRE(!ok && error==ERROR_ACCESS_DENIED);
    /* For replacement probes the source is foreign. Do not leave an extra
     * test-owned target alias handle open: legacy rename rejects that even
     * after the production-model protection handle has been released. */
    if(which==2 || which==3 || which==4 || which==5 || which==6 ||
       which==10 || which==11 || which==12 || which==14 || which==15) {
        CloseHandle(a); a=INVALID_HANDLE_VALUE;
    }
    if(which==12) { CloseHandle(o); o=INVALID_HANDLE_VALUE; }
    SetLastError(0);
    ok=operation(which,held,a,o,parent,alias,other,moved,&status);
    error=ok?0:GetLastError();
    if (!ok && (which==5 || which==6 || which==13 || which==15 || which==16 || which==17)) error=((ULONG (WINAPI *)(NTSTATUS))(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"RtlNtStatusToDosError"))(status);
    printf("operation success=%d win32=%lu ntstatus=0x%08lx\n",ok,error,(unsigned long)status);
    initial_ok=ok;
    if(which<2 || which==13) REQUIRE(ok);
    if(a!=INVALID_HANDLE_VALUE) CloseHandle(a); if(o!=INVALID_HANDLE_VALUE) CloseHandle(o);
    verify(held,original); REQUIRE(same(identity(held),pinned));
    if((which==2 || which==14 || which==15) && initial_ok) {
        c=open_file(alias,GENERIC_READ); REQUIRE(c!=INVALID_HANDLE_VALUE);
        REQUIRE(!same(identity(c),pinned)); verify(c,foreign_bytes); print_id("replaced-alias",c); CloseHandle(c);
        /* Write access to a replacement alias belongs to the foreign object. */
        c=open_file(alias,GENERIC_WRITE); REQUIRE(c!=INVALID_HANDLE_VALUE);
        REQUIRE(WriteFile(c,foreign_bytes,sizeof foreign_bytes,&n,NULL) && n==sizeof foreign_bytes);
        CloseHandle(c); verify(held,original);
    }
    if(which==0 || which==9) REQUIRE(GetFileAttributesW(alias)==INVALID_FILE_ATTRIBUTES);
    if(which==1) {
        REQUIRE(GetFileAttributesW(alias)==INVALID_FILE_ATTRIBUTES);
        c=open_file(moved,GENERIC_READ); REQUIRE(c!=INVALID_HANDLE_VALUE);
        REQUIRE(same(identity(c),pinned)); verify(c,original); CloseHandle(c);
    }
    /* Especially after a same-object alias-over-canonical rename, verify the
     * canonical name still cannot acquire DELETE. If it can, exercise actual
     * unlink, then record the canonical effect instead of declaring safety. */
    c=open_file(parent,DELETE); error=c==INVALID_HANDLE_VALUE?GetLastError():0;
    printf("post-operation canonical DELETE success=%d error=%lu\n",c!=INVALID_HANDLE_VALUE,error);
    if(c!=INVALID_HANDLE_VALUE) {
        FILE_DISPOSITION_INFO d={TRUE};
        BOOL removed=SetFileInformationByHandle(c,FileDispositionInfo,&d,sizeof d);
        printf("post-operation canonical unlink success=%d error=%lu\n",removed,removed?0:GetLastError());
        CloseHandle(c);
    }
    verify(held,original);
    c=open_file(parent,GENERIC_READ);
    if(c==INVALID_HANDLE_VALUE) {
        printf("CANONICAL PATH LOST error=%lu (held object intact)\n",GetLastError()); path_changes++;
    } else {
        int unchanged=same(identity(c),pinned); print_id("canonical-reopen",c);
        verify(c,unchanged?original:foreign_bytes);
        printf("canonical-same-object=%d held-bytes-intact=1 links=%lu\n",unchanged,links(held));
        if(!unchanged) path_changes++; CloseHandle(c);
    }
    /* A newly created alias still cannot obtain write access to pinned data. */
    if(GetFileAttributesW(moved)!=INVALID_FILE_ATTRIBUTES) {
        c=open_file(moved,FILE_READ_ATTRIBUTES); REQUIRE(c!=INVALID_HANDLE_VALUE);
        if(same(identity(c),pinned)) denied_write(moved); CloseHandle(c);
    }
    CloseHandle(held);
    c=open_file(parent,GENERIC_READ);
    if(c!=INVALID_HANDLE_VALUE) {
        int unchanged=same(identity(c),pinned); print_id("after-release-canonical",c);
        verify(c,unchanged?original:foreign_bytes); CloseHandle(c);
        c=open_file(parent,GENERIC_WRITE|DELETE); REQUIRE(c!=INVALID_HANDLE_VALUE); CloseHandle(c);
    }
    /* Failed operations must work after releasing protection, proving that
     * rejection was not just an invalid request or missing source rights. */
    if(!initial_ok) {
        a=INVALID_HANDLE_VALUE;
        if(which==16 || which==17) { a=open_file(alias,DELETE|SYNCHRONIZE); REQUIRE(a!=INVALID_HANDLE_VALUE); }
        o=open_file(other,DELETE|SYNCHRONIZE); REQUIRE(o!=INVALID_HANDLE_VALUE);
        if(which==12) { CloseHandle(o); o=INVALID_HANDLE_VALUE; }
        ok=operation(which,INVALID_HANDLE_VALUE,a,o,parent,alias,other,moved,&status);
        printf("unheld operation control success=%d win32=%lu ntstatus=0x%08lx\n",ok,ok?0:GetLastError(),(unsigned long)status);
        REQUIRE(ok); if(a!=INVALID_HANDLE_VALUE) CloseHandle(a); if(o!=INVALID_HANDLE_VALUE) CloseHandle(o);
    }
    /* Cleanup only exact names created under this exclusively created case. */
    DeleteFileW(alias); DeleteFileW(moved); DeleteFileW(parent); DeleteFileW(other);
    REQUIRE(RemoveDirectoryW(dir)); cases++;
}
int wmain(void) {
    WCHAR temp[MAX_PATH], volume[MAX_PATH], fs[MAX_PATH]; unsigned i;
    const char *labels[]={"alias-unlink","alias-rename","foreign-replaces-alias","foreign-rename-replaces-canonical","POSIX-rename-replaces-canonical","foreign-link-replaces-canonical","POSIX-link-replaces-canonical","alias-rename-over-canonical","POSIX-alias-rename-over-canonical","POSIX-alias-unlink","canonical-delete","canonical-rename","ReplaceFile-canonical","new-link-from-readonly-handle","POSIX-foreign-rename-replaces-alias","POSIX-foreign-link-replaces-alias","same-object-link-over-canonical","POSIX-same-object-link-over-canonical"};
    REQUIRE(GetTempPathW(MAX_PATH,temp));
    for(i=0;i<100;i++) {
        REQUIRE(swprintf_s(root,MAX_PATH,L"%sVhdAccess-NTFS-%lu-%llu-%u",temp,GetCurrentProcessId(),(unsigned long long)GetTickCount64(),i)>0);
        if(CreateDirectoryW(root,NULL)) break; REQUIRE(GetLastError()==ERROR_ALREADY_EXISTS);
    }
    REQUIRE(i<100); REQUIRE(GetVolumePathNameW(root,volume,MAX_PATH));
    REQUIRE(GetVolumeInformationW(volume,NULL,0,NULL,NULL,NULL,fs,MAX_PATH)); REQUIRE(!_wcsicmp(fs,L"NTFS"));
    wprintf(L"Disposable experiment root=%s filesystem=%s\n",root,fs);
    ntset=(set_info_fn)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtSetInformationFile"); REQUIRE(ntset!=NULL);
    for(i=0;i<4096;i++) { original[i]=(BYTE)(i*37+11); foreign_bytes[i]=(BYTE)(i*19+77); }
    for(i=0;i<sizeof labels/sizeof labels[0];i++) experiment(i,labels[i]);
    REQUIRE(RemoveDirectoryW(root));
    printf("COMPLETE cases=%u canonical-path-changes=%u. Observation only; strict driver qualification unchanged.\n",cases,path_changes);
    return 0;
}
