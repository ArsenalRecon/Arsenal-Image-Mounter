#ifndef VHD_TEST_SPARSE_WRITER_MATRIX_H
#define VHD_TEST_SPARSE_WRITER_MATRIX_H

static void extra_resources(void)
{
    /* All write budget boundaries, including the copied trailer charge. */
    for(int which=0;which<6;++which)for(int delta=-1;delta<=1;++delta){
        sw_fixture *f=sw_new(3,8192,4096,0);uint64_t charge=(f->image.stride+512)*2;
        if(which==0)f->options.max_request_append_bytes=charge+(uint64_t)(delta+1)-1;
        if(which==1)f->options.max_session_append_bytes=charge+(uint64_t)(delta+1)-1;
        if(which==2)f->options.max_physical_length=f->image.size+charge+(uint64_t)(delta+1)-1;
        if(which==3)f->options.max_allocated_extents=(uint32_t)(2+delta);
        if(which==4)f->options.max_request_blocks=(size_t)(2+delta);
        if(which==5)f->options.max_request_bytes=(uint64_t)(8192+delta);
        sw_open(f);unsigned char *p=calloc(1,8192);WT_CHECK(p!=NULL);
        vhd_io_result r=vhd_sparse_writer_write_at(f->writer,0,p,8192);
        WT_CHECK(r.status==(delta<0?VHD_OUT_OF_RANGE:VHD_OK));
        if(delta<0){WT_CHECK(r.transferred==0 && f->trace.calls[WT_WRITE]==0 && f->trace.calls[WT_FLUSH]==0);WT_CHECK(sw_diag(f).last_operation.check==SW(CHECK_RESOURCE_LIMIT));}
        free(p);sw_destroy(f);
    }
    for(int delta=-1;delta<=1;++delta){
        test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,2,32768,3,4096,8192,16384));
        sw_fixture *f=sw_new(4,32768,4096,0);attach(f,t);f->options.max_parent_links=(size_t)(3+delta);
        vhd_sparse_writer_record r=sw_open_result(f);WT_CHECK(r.status==(delta<0?VHD_OUT_OF_RANGE:VHD_OK));
        if(delta<0)WT_CHECK(f->allocator.calls==0 && r.field==SW(FIELD_MAX_PARENT_LINKS));
        else {vhd_sparse_writer_diagnostics d=sw_diag(f);WT_CHECK(d.accounting.aggregate_retained==f->allocator.used+t->pa.used);}
        sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
    }
    test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,2,32768,2,4096,8192,16384));
    sw_fixture *f=sw_new(4,32768,4096,0);attach(f,t);sw_open(f);vhd_sparse_writer_diagnostics d=sw_diag(f);
    size_t allocations=f->allocator.calls;uint64_t peak=d.accounting.aggregate_peak;sw_close(f);
    for(int delta=-1;delta<=1;++delta){
        sw_reset(&f->trace);f->options.max_total_bytes=peak+(uint64_t)(delta+1)-1;
        vhd_sparse_writer_record r=sw_open_result(f);WT_CHECK(r.status==(delta<0?VHD_OUT_OF_RANGE:VHD_OK));
        if(delta<0) WT_CHECK(r.check==SW(CHECK_RESOURCE_LIMIT) && r.field==SW(FIELD_MAX_TOTAL_BYTES));
        sw_close(f);
    }
    f->options.max_total_bytes=UINT64_MAX;
    for(size_t cut=1;cut<=allocations;++cut){
        sw_reset(&f->trace);f->allocator.fail_at=f->allocator.calls+cut;
        vhd_sparse_writer_record r=sw_open_result(f);WT_CHECK(r.status==VHD_NO_MEMORY && r.check==SW(CHECK_ALLOCATION) && f->allocator.used==0);
    }
    f->allocator.fail_at=0;f->options.ancestors.max_total_bat_entries=0;sw_reset(&f->trace);
    vhd_sparse_writer_record r=sw_open_result(f);WT_CHECK(r.status==VHD_OUT_OF_RANGE && r.check==SW(CHECK_ANCESTOR_ADMISSION));
    WT_CHECK(r.ancestor_result.check==VHD_CHAIN_CHECK_MEMBER && r.ancestor_result.member_check==VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT);
    sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
    f=sw_new(3,4096,4096,0);f->options.max_writer_bytes=1;
    r=sw_open_result(f);WT_CHECK(r.check==SW(CHECK_RESOURCE_LIMIT) && f->allocator.calls==0);sw_destroy(f);
    f=sw_new(3,4096,4096,0);sw_open(f);f->trace.selected=WT_WRITE;f->trace.fail_at=1;f->trace.failure=VHD_NO_MEMORY;
    unsigned char x=0;WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_NO_MEMORY);
    WT_CHECK(sw_diag(f).last_operation.check==SW(CHECK_WRITE) && sw_diag(f).state==SW(FAILED));sw_destroy(f);
}
static void extra_children(void)
{
    /* Same public request can finish an ordinary prefix before a later parent
     * assembly failure. A Dirty session alone does not make an early source
     * failure terminal. Valid partial parent errors never invent zero suffixes. */
    for(int earlier=0;earlier<2;++earlier){
        test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,0,8192,2,4096,4096,4096));t->images[0].f.data_phase=1;
        sw_fixture *f=sw_new(4,8192,4096,0);attach(f,t);
        size_t pos=diff_block_start(&f->image,0);test_be32(f->crash.working_bytes+f->image.table,(uint32_t)(pos/512));
        f->crash.working_bytes[pos]=1; /* sector 7 present */
        sw_open(f);unsigned char input[3]={7,8,9};
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,4095,input,1).status==VHD_OK && sw_diag(f).state==SW(DIRTY));
        t->images[0].f.fail_at=t->images[0].f.reads+1;t->images[0].f.failure=VHD_IO_ERROR;t->images[0].f.fail_prefix=3;
        vhd_io_result r=vhd_sparse_writer_write_at(f->writer,earlier?4095:4097,input,3);
        WT_CHECK(r.status==VHD_IO_ERROR && r.transferred==(earlier?1u:0u));
        WT_CHECK(sw_diag(f).state==(earlier?SW(FAILED):SW(DIRTY)));
        WT_CHECK(sw_diag(f).last_operation.check==SW(CHECK_SOURCE_READ) && sw_diag(f).last_operation.member_index==0);
        WT_CHECK(sw_diag(f).last_operation.underlying.transferred==3);
        sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
    }
    /* F03 every target callback cut for a partial newly-present child sector. */
    test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,1,8192,2,4096,4096,4096));
    for(size_t i=0;i<=1;++i)t->images[i].f.data_phase=1;
    sw_fixture *f=sw_new(4,8192,4096,1);attach(f,t);sw_open(f);unsigned char x=7;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OK);size_t count=f->trace.count;sw_destroy(f);
    for(size_t cut=1;cut<=count;++cut){
        f=sw_new(4,8192,4096,1);attach(f,t);sw_open(f);f->trace.fail_global=cut;
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_INJECTED_FAILURE);
        vhd_sparse_writer_diagnostics d=sw_diag(f);WT_CHECK(d.last_operation.logical_transferred==0);
        if(!d.last_operation.publication_issued){
            WT_CHECK(memcmp(f->crash.working_bytes+f->image.table,f->image.bytes+f->image.table,512)==0);
            WT_CHECK(memcmp(f->crash.working_bytes+f->image.blocks,f->image.bytes+f->image.blocks,f->image.size-f->image.blocks)==0);
        }
        sw_destroy(f);WT_CHECK(chain_preserved(t));
    }
    /* A physical ancestor error identifies the actual level and failing range. */
    f=sw_new(4,8192,4096,0);attach(f,t);sw_open(f);t->images[1].f.fail_at=t->images[1].f.reads+1;
    t->images[1].f.failure=VHD_IO_ERROR;unsigned char out;
    WT_CHECK(vhd_sparse_writer_read_at(f->writer,0,&out,1).status==VHD_IO_ERROR);
    WT_CHECK(sw_diag(f).last_operation.member_index==1 && sw_diag(f).last_operation.ancestor_bitmap==1);
    sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
}
/* Sparse address translator for deterministic addressability tests only. It
 * maps the original block region and appended tail above a large physical gap;
 * no huge host allocation, new engine backend or production qualification. */
typedef struct shifted {vhd_storage storage;const vhd_storage *inner;uint64_t shift,low;} shifted;
static vhd_io_result shifted_read(void *ctx,uint64_t off,void *buf,size_t n)
{
    shifted *s=ctx;
    if(off>=s->low+s->shift)off-=s->shift;
    return vhd_storage_read_at(s->inner,off,buf,n);
}
static vhd_io_result shifted_write(void *ctx,uint64_t off,const void *buf,size_t n)
{
    shifted *s=ctx;if(off>=s->low+s->shift)off-=s->shift;return vhd_storage_write_at(s->inner,off,buf,n);
}
static vhd_status shifted_length(void *ctx,uint64_t *n)
{shifted *s=ctx;vhd_status st=vhd_storage_get_length(s->inner,n);if(st==VHD_OK)*n+=s->shift;return st;}
static vhd_status shifted_flush(void *ctx){return vhd_storage_flush(((shifted*)ctx)->inner);}
static void extra_addresses(void)
{
    /* Virtual offset >4 GiB with a full rounded 1025-entry BAT and absent disk. */
    sw_fixture *f=sw_new(3,512,512,0);const uint64_t high=UINT64_C(1)<<32;
    test_be64(f->crash.working_bytes+40,high+512);test_be64(f->crash.working_bytes+48,high+512);
    test_be32(f->crash.working_bytes+540,1025);test_be32(f->crash.working_bytes+544,4194304);
    memset(f->crash.working_bytes+4096,0xff,4608);test_seal_header(f->crash.working_bytes+512);test_seal_footer(f->crash.working_bytes);
    memcpy(f->crash.working_bytes+f->image.tail,f->crash.working_bytes,512);
    /* Recreate this test backend with enough storage for the full 4 MiB append. */
    unsigned char *initial=malloc(f->image.size);WT_CHECK(initial!=NULL);memcpy(initial,f->crash.working_bytes,f->image.size);
    vhd_crash_storage_destroy(&f->crash);WT_CHECK(vhd_crash_storage_init(&f->crash,8*1024*1024,initial,f->image.size)==VHD_OK);free(initial);
    sw_open(f);unsigned char x=0x33,got=0;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,high+511,&x,1).status==VHD_OK);
    WT_CHECK(vhd_sparse_writer_read_at(f->writer,high+511,&got,1).status==VHD_OK && got==x);sw_destroy(f);
    for(int boundary=0;boundary<3;++boundary){
        f=sw_new(3,4096,4096,0);shifted map={0};map.storage=f->crash.storage;map.inner=&f->crash.storage;
        map.low=f->image.blocks;
        uint64_t eof=boundary==0?high+512:(uint64_t)(UINT32_MAX-(boundary==1?1u:0u))*512;
        map.shift=eof-f->image.size;map.storage.context=&map;map.storage.read_at=shifted_read;map.storage.write_at=shifted_write;
        map.storage.get_length=shifted_length;map.storage.flush=shifted_flush;map.storage.set_length=NULL;map.storage.flags&=~VHD_STORAGE_RESIZABLE;
        f->trace.inner=&map.storage;sw_open(f);vhd_io_result r=vhd_sparse_writer_write_at(f->writer,1,&x,1);
        if(boundary==2)WT_CHECK(r.status==VHD_OUT_OF_RANGE && sw_diag(f).last_operation.check==SW(CHECK_ADDRESSABILITY) && f->trace.calls[WT_WRITE]==0 && f->trace.calls[WT_FLUSH]==0);
        else {WT_CHECK(r.status==VHD_OK);WT_CHECK(vhd_sparse_writer_read_at(f->writer,1,&got,1).status==VHD_OK && got==x);}
        sw_destroy(f);
    }
}
static void extra_persistence(void)
{
    /* Stop before publication after preparation completed. Reorder selected
     * unpublished bytes and persist length independently. Old BAT is retained;
     * incomplete trailer/length may make strict fresh admission reject. */
    for(int schedule=0;schedule<4;++schedule){
        sw_fixture *f=sw_new(3,4096,4096,0);sw_open(f);unsigned char x=7;
        f->trace.selected=WT_FLUSH;f->trace.fail_at=2;
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_INJECTED_FAILURE);
        size_t start=f->image.size,new_length=f->crash.working_length;
        if(schedule!=0){
            WT_CHECK(vhd_crash_storage_persist_range(&f->crash,start+512+512,17)==VHD_OK);
            WT_CHECK(vhd_crash_storage_persist_range(&f->crash,start+512+19,23)==VHD_OK);
            WT_CHECK(vhd_crash_storage_persist_range(&f->crash,start,1)==VHD_OK);
        }
        if(schedule>=2)WT_CHECK(vhd_crash_storage_persist_length(&f->crash)==VHD_OK);
        if(schedule==3)WT_CHECK(vhd_crash_storage_persist_range(&f->crash,new_length-512,512)==VHD_OK);
        sw_close(f);WT_CHECK(vhd_crash_storage_crash(&f->crash)==VHD_OK);
        dynamic_allocator a={0};vhd_dynamic_options opts=dynamic_options(&a);vhd_dynamic_reader *dr=NULL;
        vhd_dynamic_open_result opened=vhd_dynamic_reader_open(&f->crash.storage,&opts,&dr);
        if(schedule==2)WT_CHECK(opened.status!=VHD_OK);
        else {WT_CHECK(opened.status==VHD_OK);unsigned char got=1;WT_CHECK(vhd_dynamic_reader_read_at(dr,513,&got,1).status==VHD_OK && got==0);}
        WT_CHECK(vhd_dynamic_reader_close(&dr)==VHD_OK);sw_destroy(f);
    }
}
static void extra_admission_cuts(void)
{
    sw_fixture *good=sw_new(3,4096,4096,1);vhd_sparse_writer_record r=sw_open_result(good);WT_CHECK(r.status==VHD_OK);
    size_t calls=good->trace.count;sw_destroy(good);
    for(size_t cut=1;cut<=calls;++cut){
        sw_fixture *f=sw_new(3,4096,4096,1);f->trace.fail_global=cut;
        r=sw_open_result(f);WT_CHECK(r.status==VHD_INJECTED_FAILURE && f->writer==NULL && f->allocator.used==0);
        WT_CHECK(f->trace.calls[WT_WRITE]==0 && f->trace.calls[WT_FLUSH]==0 && f->trace.calls[WT_RESIZE]==0);sw_destroy(f);
    }
    /* Complete short reads/writes are supported at all ordinary phases. */
    sw_fixture *f=sw_new(3,4096,4096,0);f->trace.short_limit=7;sw_open(f);f->trace.short_limit=7;
    unsigned char x=5;WT_CHECK(vhd_sparse_writer_write_at(f->writer,511,&x,1).status==VHD_OK);sw_destroy(f);
}

static void revoke_during_write(sw_trace *trace, const sw_event *event)
{
    if (event->op == WT_WRITE) {
        vhd_sparse_writer_binding *binding = trace->observer;
        binding->state = VHD_BINDING_REVOKED;
    }
}
static void extra_binding_states(void)
{
    test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,2,32768,3,4096,8192,16384));
    for(size_t i=0;i<=2;++i)t->images[i].f.data_phase=1;
    sw_fixture *a=sw_new(4,32768,4096,0),*b=sw_new(4,32768,4096,0);attach(a,t);attach(b,t);sw_open(a);sw_open(b);
    unsigned char x=9,y=0;WT_CHECK(vhd_sparse_writer_write_at(a->writer,513,&x,1).status==VHD_OK);
    WT_CHECK(vhd_sparse_writer_read_at(b->writer,513,&y,1).status==VHD_OK && y==chain_expected(t,513));
    WT_CHECK(vhd_sparse_writer_write_at(b->writer,513,&x,1).status==VHD_OK);sw_destroy(a);sw_destroy(b);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
    for(int state=0;state<2;++state)for(int op=0;op<4;++op){
        sw_fixture *f=sw_new(3,4096,4096,2);sw_open(f);if(state)WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_OK);
        ++f->trace.storage.max_transfer;vhd_status status;
        vhd_sparse_writer_info info, before;memset(&info,0xa7,sizeof(info));before=info;
        if(op==0)status=vhd_sparse_writer_get_info(f->writer,&info);
        else if(op==1)status=vhd_sparse_writer_read_at(f->writer,0,NULL,0).status;
        else if(op==2)status=vhd_sparse_writer_write_at(f->writer,UINT64_MAX,NULL,0).status;
        else status=vhd_sparse_writer_flush(f->writer);
        WT_CHECK(status==VHD_INVALID_BACKEND && sw_diag(f).last_operation.reason==SW(REASON_DESCRIPTOR));
        WT_CHECK(memcmp(&info,&before,sizeof(info))==0);failed_session(f);sw_destroy(f);
    }
    sw_fixture *f=sw_new(3,4096,4096,2);sw_open(f);f->trace.observe=revoke_during_write;f->trace.observer=&f->binding;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_INVALID_BINDING);failed_session(f);sw_destroy(f);
    f=sw_new(3,4096,4096,2);sw_open(f);f->trace.selected=WT_WRITE;f->trace.fail_at=1;
    f->trace.effect=1;f->trace.reported=1;f->trace.failure=VHD_INVALID_BACKEND;
    vhd_io_result io=vhd_sparse_writer_write_at(f->writer,0,&x,1);
    WT_CHECK(io.status==VHD_INVALID_BACKEND && io.transferred==0);sw_destroy(f);
}

/* Preserve present physical tail sectors and consume a shuffled old inventory. */
static void extra_layouts(void)
{
    sw_fixture *f=sw_new(3,1024,4096,1);
    size_t start=(size_t)sw_u32(f->image.bytes+f->image.table)*512;
    f->image.bytes[start]|=1; /* Physical sector 7, beyond the virtual end. */
    memset(f->image.bytes+start+f->image.bitmap+7*512,0xb7,512);
    WT_CHECK(vhd_storage_write_exact(&f->crash.storage,0,f->image.bytes,f->image.size).status==VHD_OK);sw_open(f);unsigned char x=0x49;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OK);
    size_t replacement=(size_t)sw_u32(f->crash.working_bytes+f->image.table)*512;
    WT_CHECK(f->crash.working_bytes[replacement]&1);
    for(size_t i=0;i<512;++i)WT_CHECK(f->crash.working_bytes[replacement+f->image.bitmap+7*512+i]==0xb7);
    sw_verify(f,NULL);sw_destroy(f);
    f=sw_new(3,12288,4096,1);
    unsigned char first[4];memcpy(first,f->image.bytes+f->image.table,4);
    memcpy(f->image.bytes+f->image.table,f->image.bytes+f->image.table+8,4);
    memcpy(f->image.bytes+f->image.table+8,first,4);
    WT_CHECK(vhd_storage_write_exact(&f->crash.storage,0,f->image.bytes,f->image.size).status==VHD_OK);unsigned char *expected=initial_logical(f);sw_open(f);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OK);expected[513]=x;
    sw_verify(f,expected);free(expected);sw_destroy(f);
}

/* A prior replacement leaves Ready, but its effects still make a later
 * source failure in the SAME public request terminal. */
static void extra_barrier_then_source_failure(void)
{
    test_chain *t=calloc(1,sizeof(*t));
    WT_CHECK(t!=NULL && chain_init(t,0,8192,2,4096,4096,4096));
    t->images[0].f.data_phase=1;
    sw_fixture *f=sw_new(4,8192,4096,0);attach(f,t);sw_open(f);
    unsigned char input[4097];memset(input,0x39,sizeof(input));
    t->images[0].f.fail_at=t->images[0].f.reads+1;
    t->images[0].f.failure=VHD_IO_ERROR;
    vhd_io_result result=vhd_sparse_writer_write_at(f->writer,0,input,sizeof(input));
    vhd_sparse_writer_diagnostics d=sw_diag(f);
    WT_CHECK(result.status==VHD_IO_ERROR && result.transferred==4096);
    WT_CHECK(d.state==SW(FAILED) && d.last_operation.completed_units==1);
    WT_CHECK(d.last_operation.check==SW(CHECK_SOURCE_READ));
    WT_CHECK(d.last_operation.prior_barriers==7 && d.last_operation.prior_barrier_block==0);
    WT_CHECK(!d.last_operation.unit_write_issued && !d.last_operation.unit_flush_issued);
    WT_CHECK(d.last_operation.request_effect_attempted && d.accounting.live_mappings==1);
    WT_CHECK(f->trace.calls[WT_WRITE]==4 && f->trace.calls[WT_FLUSH]==3);
    WT_CHECK(sw_u32(f->crash.working_bytes+f->image.table)==f->image.size/512);
    WT_CHECK(sw_u32(f->crash.working_bytes+f->image.table+4)==UINT32_MAX);
    WT_CHECK(memcmp(f->crash.working_bytes+f->image.size+f->image.bitmap,input,4096)==0);
    failed_session(f);sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
}
#endif
