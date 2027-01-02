#include "sparse_writer_test.h"

static unsigned char *initial_logical(sw_fixture *f)
{
    unsigned char *p = calloc(1, (size_t)f->image.capacity); WT_CHECK(p != NULL);
    for (uint64_t off = 0; off < f->image.capacity; ++off) {
        size_t b = (size_t)(off / f->image.block), s = (size_t)(off % f->image.block / 512);
        uint32_t e = sw_u32(f->image.bytes + f->image.table + b * 4);
        if (e != UINT32_MAX && (f->image.bytes[(size_t)e * 512 + s / 8] & (128u >> (s % 8))))
            p[off] = f->image.bytes[(size_t)e * 512 + f->image.bitmap + (size_t)(off % f->image.block)];
    }
    return p;
}
static void admission(void)
{
    for (int bad = 0; bad < 15; ++bad) {
        sw_fixture *f = sw_new(3, 8192, 4096, 1);
        vhd_sparse_writer_record r;
        if (bad == 0) f->options.mutation_authorized = 0;
        if (bad == 1) f->options.relationships_safe = 0;
        if (bad == 2) f->options.storage_contract = 0;
        if (bad == 3) f->options.barrier_contract = 0;
        if (bad == 4) f->trace.storage.max_transfer = 3;
        if (bad == 5) f->options.accepted_flush_scope = VHD_FLUSH_HOST;
        if (bad == 6) f->options.max_target_scan_bytes = 0;
        if (bad == 7) f->crash.working_bytes[diff_block_start(&f->image, 0) + f->image.bitmap + 512] = 1;
        if (bad == 8) { f->crash.working_bytes[84] = 1; test_seal_footer(f->crash.working_bytes); memcpy(f->crash.working_bytes + f->image.tail, f->crash.working_bytes, 512); }
        if (bad == 9) { f->trace.storage.flags &= ~(VHD_STORAGE_WRITABLE | VHD_STORAGE_RESIZABLE); f->trace.storage.write_at = NULL; f->trace.storage.set_length = NULL; }
        if (bad == 10) f->binding.state = VHD_BINDING_REVOKED;
        if (bad == 11) f->options.max_virtual_size = 4096;
        if (bad == 12) { f->trace.selected = WT_READ; f->trace.fail_at = 1; f->trace.failure = VHD_IO_ERROR; }
        if (bad == 13) f->options.max_block_size = 0;
        if (bad == 14) { f->trace.storage.flush = NULL; f->trace.storage.flags &= ~VHD_STORAGE_FLUSHABLE; f->trace.storage.flush_scope = VHD_FLUSH_NONE; }
        r = sw_open_result(f); WT_CHECK(r.status != VHD_OK && f->writer == NULL);
        if (bad == 7) WT_CHECK(r.check == SW(CHECK_CLEAR_SECTOR_NONZERO) && r.sector_index == 1);
        if (bad == 8) WT_CHECK(r.check == SW(CHECK_SAVED_STATE) && r.observed_saved_state == 1);
        if (bad == 6) WT_CHECK(r.check == SW(CHECK_RESOURCE_LIMIT) && r.field == SW(FIELD_MAX_TARGET_SCAN_BYTES));
        WT_CHECK(f->allocator.used == 0 && !f->allocator.bad);
        WT_CHECK(f->trace.calls[WT_WRITE] == 0 && f->trace.calls[WT_FLUSH] == 0 && f->trace.calls[WT_RESIZE] == 0);
        sw_destroy(f);
    }
    sw_fixture *f = sw_new(3, 512, 4096, 1);
    vhd_sparse_writer *occupied = (vhd_sparse_writer *)&f->options;
    vhd_sparse_writer_record r = vhd_sparse_writer_open(NULL, NULL, NULL, &occupied);
    WT_CHECK(r.status == VHD_INVALID_ARGUMENT && r.field == SW(FIELD_OUTPUT) && occupied == (vhd_sparse_writer *)&f->options);
    WT_CHECK(f->allocator.calls == 0 && f->trace.count == 0);
    /* Clear physical tail beyond virtual EOF is still qualified. */
    f->crash.working_bytes[diff_block_start(&f->image,0)+f->image.bitmap+4095] = 1;
    r = sw_open_result(f); WT_CHECK(r.check == SW(CHECK_CLEAR_SECTOR_NONZERO));
    f->crash.working_bytes[diff_block_start(&f->image,0)+f->image.bitmap+4095] = 0;
    sw_open(f); occupied = f->writer;
    size_t calls = f->allocator.calls;
    r = sw_open_result(f); WT_CHECK(r.field == SW(FIELD_OUTPUT) && f->writer == occupied && f->allocator.calls == calls && f->trace.count == 0);
    sw_destroy(f);
}
static void present_writes(void)
{
    sw_fixture *f = sw_new(3, 12288, 4096, 2); sw_open(f);
    unsigned char *expected = initial_logical(f), input[513];
    const size_t lengths[] = {1,511,512,513}, offsets[] = {0,1,511,512,4095,11775};
    size_t allocations = f->allocator.calls;
    for (size_t i = 0; i < 4; ++i) for (size_t j = 0; j < 6; ++j) {
        memset(input, (int)(i * 11 + j), sizeof(input));
        vhd_io_result r = vhd_sparse_writer_write_at(f->writer, offsets[j], input, lengths[i]);
        WT_CHECK(r.status == VHD_OK && r.transferred == lengths[i]); memcpy(expected+offsets[j],input,lengths[i]);
    }
    WT_CHECK(f->trace.calls[WT_FLUSH] == 0 && f->crash.working_length == f->image.size);
    WT_CHECK(memcmp(f->crash.working_bytes, f->image.bytes, f->image.blocks) == 0);
    sw_verify(f, expected); WT_CHECK(sw_diag(f).state == SW(DIRTY) && f->allocator.calls == allocations);
    free(expected); sw_destroy(f);
    for (size_t prefix = 0; prefix <= 8; ++prefix) for (int error = 0; error < 2; ++error) {
        f=sw_new(3,4096,4096,2); sw_open(f); f->trace.selected=WT_WRITE; f->trace.fail_at=1;
        f->trace.effect=prefix; f->trace.reported=prefix; f->trace.failure=error?VHD_IO_ERROR:VHD_OK;
        vhd_io_result r=vhd_sparse_writer_write_at(f->writer,7,input,8);
        WT_CHECK(r.transferred == ((error || prefix==0)?prefix:8));
        WT_CHECK(r.status == (error?VHD_IO_ERROR:prefix==0?VHD_NO_PROGRESS:VHD_OK));
        WT_CHECK(sw_diag(f).state == (r.status==VHD_OK?SW(DIRTY):SW(FAILED))); sw_destroy(f);
    }
}
static void first_allocation(void)
{
    sw_fixture *f=sw_new(3,8192,4096,0); sw_open(f);
    unsigned char *expected=initial_logical(f), input[513]; memset(input,0x39,sizeof(input));
    vhd_io_result r=vhd_sparse_writer_write_at(f->writer,511,input,sizeof(input));
    WT_CHECK(r.status==VHD_OK && r.transferred==513); memcpy(expected+511,input,513);
    WT_CHECK(sw_u32(f->crash.working_bytes+f->image.table)==f->image.size/512);
    WT_CHECK(f->crash.working_length==f->image.size+f->image.stride+512);
    WT_CHECK(memcmp(f->crash.working_bytes+f->image.tail,f->image.bytes+f->image.tail,512)==0);
    WT_CHECK(f->trace.calls[WT_FLUSH]==3 && f->trace.calls[WT_RESIZE]==0);
    sw_verify(f,expected); WT_CHECK(sw_diag(f).state==SW(READY)); free(expected); sw_destroy(f);
}
static void replacements(void)
{
    sw_fixture *f=sw_new(3,4608,4096,1); sw_open(f); unsigned char x=0, *expected=initial_logical(f);
    size_t old=f->image.size;
    for(size_t s=1;s<5;++s){
        vhd_io_result r=vhd_sparse_writer_write_at(f->writer,s*512+3,&x,1);WT_CHECK(r.status==VHD_OK && r.transferred==1);
        expected[s*512+3]=x;
        WT_CHECK(sw_u32(f->crash.working_bytes+f->image.table)*UINT64_C(512)==old);
        old+=f->image.stride+512;WT_CHECK(f->crash.working_length==old);
        WT_CHECK(memcmp(f->crash.working_bytes+f->image.blocks,f->image.bytes+f->image.blocks,f->image.size-f->image.blocks)==0);
    }
    sw_verify(f,expected);WT_CHECK(sw_diag(f).accounting.retired_units==4);free(expected);sw_destroy(f);
}
static void attach(sw_fixture *f,test_chain *t)
{
    f->binding.identity_domain=t; f->binding.ancestors=&t->binding;
    const diff_image *p=&t->images[t->depth].f;
    memcpy(f->crash.working_bytes+552,p->bytes+(p->type==2?p->tail:0)+68,16);
    test_seal_header(f->crash.working_bytes+512);
    memcpy(f->image.bytes,f->crash.working_bytes,f->image.size);
}
static void argument_rejection(sw_fixture *f, vhd_sparse_writer_record r,
                               vhd_sparse_writer_field field)
{
    WT_CHECK(r.status==VHD_INVALID_ARGUMENT && r.check==SW(CHECK_ARGUMENT) && r.field==field);
    WT_CHECK(r.phase==SW(ARGUMENT) && f->writer==NULL);
    WT_CHECK(f->allocator.calls==0 && f->allocator.used==0 && f->trace.count==0);
    for(size_t i=0;i<WT_OPS;++i)WT_CHECK(f->trace.calls[i]==0);
}
static void admission_arguments(void)
{
    /* Missing binding precedes options, owner affirmations and descriptor checks. */
    for(uint32_t type=3;type<=4;++type)for(int bad=0;bad<5;++bad){
        sw_fixture *f=sw_new(type,4096,4096,0);
        if(bad==1)f->options.mutation_authorized=0;
        if(bad==2)f->options.relationships_safe=0;
        if(bad==3){f->options.max_request_bytes=0;f->options.max_parent_links=0;}
        if(bad==4)f->trace.storage.struct_size=0;
        vhd_sparse_writer_record r=vhd_sparse_writer_open(&f->trace.storage,NULL,&f->options,&f->writer);
        argument_rejection(f,r,SW(FIELD_BINDING));sw_destroy(f);
    }
    /* Owning-output validation still precedes both new argument checks. */
    sw_fixture *f=sw_new(4,4096,4096,0);f->options.max_parent_links=0;
    for(int null_binding=0;null_binding<2;++null_binding){
        const vhd_sparse_writer_binding *binding=null_binding?NULL:&f->binding;
        vhd_sparse_writer *occupied=(vhd_sparse_writer *)&f->options;
        vhd_sparse_writer_record r=vhd_sparse_writer_open(&f->trace.storage,binding,&f->options,&occupied);
        argument_rejection(f,r,SW(FIELD_OUTPUT));
        WT_CHECK(occupied==(vhd_sparse_writer *)&f->options);
        r=vhd_sparse_writer_open(&f->trace.storage,binding,&f->options,NULL);
        argument_rejection(f,r,SW(FIELD_OUTPUT));
    }
    sw_destroy(f);
    test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,0,4096,2,4096,4096,4096));
    size_t parent_calls=chain_calls(t);
    for(int bad=0;bad<6;++bad){
        f=sw_new(4,4096,4096,0);attach(f,t);f->options.max_parent_links=0;
        if(bad==1)f->options.mutation_authorized=0;
        if(bad==2)f->options.relationships_safe=0;
        if(bad==3)f->binding.state=VHD_BINDING_REVOKED;
        if(bad==4)f->binding.ancestors=NULL;
        if(bad==5)f->trace.storage.struct_size=0;
        argument_rejection(f,sw_open_result(f),SW(FIELD_MAX_PARENT_LINKS));
        WT_CHECK(chain_calls(t)==parent_calls && chain_preserved(t));sw_destroy(f);
    }
    /* Base-only type 4 has exactly one target-to-base link. */
    f=sw_new(4,4096,4096,0);attach(f,t);f->options.max_parent_links=1;sw_open(f);
    vhd_sparse_writer_info info;WT_CHECK(vhd_sparse_writer_get_info(f->writer,&info)==VHD_OK && info.parent_links==1);
    sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
    /* Standalone type 3 continues to admit a zero parent-link cap. */
    f=sw_new(3,4096,4096,0);f->options.max_parent_links=0;sw_open(f);
    WT_CHECK(vhd_sparse_writer_get_info(f->writer,&info)==VHD_OK && info.parent_links==0);sw_destroy(f);
}
static void children(void)
{
    for(size_t depth=0;depth<3;++depth) for(uint32_t base=2;base<=3;++base){
        test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,depth,32768,base,4096,8192,16384));
        for(size_t i=0;i<=depth;++i)t->images[i].f.data_phase=1;
        sw_fixture *f=sw_new(4,32768,4096,0);attach(f,t);sw_open(f);
        unsigned char *expected=malloc(32768),input[513];WT_CHECK(expected!=NULL);
        for(uint64_t i=0;i<32768;++i)expected[i]=chain_expected(t,i);
        memset(input,0,sizeof(input));
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,511,input,513).status==VHD_OK);memcpy(expected+511,input,513);
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,8191,input,513).status==VHD_OK);memcpy(expected+8191,input,513);
        sw_verify(f,expected);sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);free(expected);
    }
    test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,0,4096,2,4096,4096,4096));t->images[0].f.data_phase=1;
    sw_fixture *f=sw_new(4,4096,4096,0);attach(f,t);sw_open(f);size_t reads=t->images[0].f.reads;
    unsigned char full[512]={0};WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,full,512).status==VHD_OK);
    WT_CHECK(t->images[0].f.reads==reads);sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
}
static void compound(void)
{
    sw_fixture *f=sw_new(3,12288,4096,2);
    /* Present block, absent block, present block. */
    test_be32(f->crash.working_bytes+f->image.table+4,UINT32_MAX);
    memcpy(f->image.bytes,f->crash.working_bytes,f->image.size);sw_open(f);
    unsigned char *input=malloc(12288);WT_CHECK(input!=NULL);memset(input,0x75,12288);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,input,12288).status==VHD_OK);
    WT_CHECK(sw_diag(f).state==SW(DIRTY) && sw_diag(f).last_operation.logical_transferred==12288);
    sw_verify(f,input);sw_destroy(f);free(input);
    /* Earlier in-place unit then later replacement assembly read error. */
    f=sw_new(3,8192,4096,1);sw_open(f);unsigned char bytes[4097]={0};
    /* First block's affected sector 7 must already be present. */
    sw_close(f);size_t start=diff_block_start(&f->image,0);f->crash.working_bytes[start]|=1;
    sw_reset(&f->trace);sw_open(f);
    f->trace.selected=WT_READ;f->trace.fail_at=3;f->trace.failure=VHD_IO_ERROR;
    vhd_io_result r=vhd_sparse_writer_write_at(f->writer,4095,bytes,514);
    WT_CHECK(r.status==VHD_IO_ERROR && r.transferred==1 && sw_diag(f).state==SW(FAILED));
    WT_CHECK(sw_diag(f).last_operation.request_effect_attempted && sw_diag(f).last_operation.completed_units==1);
    sw_destroy(f);
}
static void failed_session(sw_fixture *f)
{
    vhd_sparse_writer_diagnostics before=sw_diag(f);size_t count=f->trace.count;
    WT_CHECK(before.state==SW(FAILED) && before.terminal_present);
    WT_CHECK(vhd_sparse_writer_read_at(f->writer,UINT64_MAX,NULL,1).status==VHD_INVALID_ARGUMENT);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,NULL,0).status==VHD_INVALID_ARGUMENT);
    WT_CHECK(vhd_sparse_writer_get_info(f->writer,NULL)==VHD_INVALID_ARGUMENT);
    WT_CHECK(vhd_sparse_writer_flush(f->writer)==VHD_INVALID_ARGUMENT);
    vhd_sparse_writer_diagnostics after=sw_diag(f);
    WT_CHECK(memcmp(&before.terminal_cause,&after.terminal_cause,sizeof(before.terminal_cause))==0);
    WT_CHECK(after.last_operation.check==SW(CHECK_SESSION_FAILED) && f->trace.count==count);
}
static void all_cuts(void)
{
    sw_fixture *good=sw_new(3,4096,4096,1);sw_open(good);unsigned char value=0x45;
    WT_CHECK(vhd_sparse_writer_write_at(good->writer,513,&value,1).status==VHD_OK);
    size_t count=good->trace.count;sw_event *events=malloc(count*sizeof(*events));WT_CHECK(events!=NULL);memcpy(events,good->trace.events,count*sizeof(*events));sw_destroy(good);
    for(size_t cut=1;cut<=count;++cut)for(int post=0;post<2;++post){
        sw_fixture *f=sw_new(3,4096,4096,1);sw_open(f);f->trace.fail_global=cut;
        f->trace.effect=post?SIZE_MAX:0;f->trace.reported=0;
        vhd_io_result r=vhd_sparse_writer_write_at(f->writer,513,&value,1);
        WT_CHECK(r.status==VHD_INJECTED_FAILURE && r.transferred==0 && f->trace.count==cut);
        vhd_sparse_writer_diagnostics d=sw_diag(f);
        WT_CHECK(d.last_operation.member_index==0);
        if(d.last_operation.request_effect_attempted)failed_session(f);
        else WT_CHECK(d.state==SW(READY));
        if(!d.last_operation.publication_issued){
            WT_CHECK(memcmp(f->crash.working_bytes+f->image.table,f->image.bytes+f->image.table,512)==0);
            WT_CHECK(memcmp(f->crash.working_bytes+f->image.blocks,f->image.bytes+f->image.blocks,f->image.size-f->image.blocks)==0);
        }
        WT_CHECK(f->trace.calls[WT_RESIZE]==0);sw_destroy(f);
    }
    free(events);
    sw_fixture *f=sw_new(3,4096,4096,0);sw_open(f);f->trace.length_mismatch=1;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&value,1).status==VHD_INVALID_BACKEND);
    WT_CHECK(sw_diag(f).last_operation.reason==SW(REASON_LENGTH_MISMATCH));failed_session(f);sw_destroy(f);
}
static void barriers(void)
{
    for(size_t phase=1;phase<=3;++phase)for(int persistence=0;persistence<=2;++persistence){
        sw_fixture *f=sw_new(3,4096,4096,1);sw_open(f);unsigned char x=9, prior[8]={9,9,9,9,9,9,9,9};
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,prior,sizeof(prior)).status==VHD_OK);
        sw_reset(&f->trace);f->trace.selected=WT_FLUSH;f->trace.fail_at=phase;f->trace.persist_failure=persistence;
        vhd_io_result r=vhd_sparse_writer_write_at(f->writer,513,&x,1);
        WT_CHECK(r.status==VHD_INJECTED_FAILURE && r.transferred==0);
        WT_CHECK(f->trace.calls[WT_FLUSH]==phase && sw_diag(f).last_operation.check==SW(CHECK_FLUSH));
        WT_CHECK(sw_diag(f).last_operation.member_index==0);
        WT_CHECK(sw_diag(f).last_operation.barriers==((1u<<(phase-1))-1u));failed_session(f);sw_destroy(f);
    }
    for(int scope=0;scope<2;++scope){
        sw_fixture *f=sw_new(3,4096,4096,1);vhd_flush_scope contract=scope?VHD_FLUSH_HOST:VHD_FLUSH_VOLATILE;
        f->trace.storage.flush_scope=contract;f->options.accepted_flush_scope=scope?VHD_FLUSH_VOLATILE:VHD_FLUSH_HOST;
        WT_CHECK(sw_open_result(f).check==SW(CHECK_FLUSH_SCOPE));f->options.accepted_flush_scope=contract;sw_open(f);
        WT_CHECK(vhd_sparse_writer_flush(f->writer)==VHD_OK && f->trace.calls[WT_FLUSH]==1);
        unsigned char x=0;WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_OK && sw_diag(f).state==SW(DIRTY));
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OK && sw_diag(f).state==SW(READY));
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_OK && sw_diag(f).state==SW(DIRTY));sw_destroy(f);
    }
}
static void publication(void)
{
    for(size_t prefix=0;prefix<=5;++prefix)for(int status=VHD_OK;status<=VHD_INJECTED_FAILURE+1;++status){
        sw_fixture *f=sw_new(3,4096,4096,0);sw_open(f);
        f->trace.selected=WT_WRITE;f->trace.fail_at=4;f->trace.effect=prefix<=4?prefix:4;f->trace.reported=prefix;
        f->trace.failure=(vhd_status)status;unsigned char x=1;
        vhd_io_result r=vhd_sparse_writer_write_at(f->writer,513,&x,1);
        int invalid=prefix>4 || status>VHD_INJECTED_FAILURE;
        vhd_status expected=invalid?VHD_INVALID_BACKEND:status!=VHD_OK?(vhd_status)status:prefix==0?VHD_NO_PROGRESS:prefix<4?VHD_IO_ERROR:VHD_OK;
        WT_CHECK(r.status==expected && r.transferred==(expected==VHD_OK?1u:0u));
        WT_CHECK(f->trace.calls[WT_WRITE]==4 && f->trace.calls[WT_FLUSH]==(expected==VHD_OK?3u:2u));
        if(expected!=VHD_OK){
            WT_CHECK(sw_diag(f).last_operation.member_index==0);
            WT_CHECK(sw_diag(f).last_operation.physical_prefix==(expected==VHD_INVALID_BACKEND?0:prefix));
            WT_CHECK(sw_diag(f).accounting.live_mappings==0);
            WT_CHECK(sw_diag(f).accounting.established_length==f->image.size);failed_session(f);
        }
        sw_destroy(f);
    }
}
/* Model-only observation: take an independently allocated crash image at each
 * callback boundary, then use fresh DR admission. No reentry into the writer. */
typedef struct crash_observer { sw_fixture *f; size_t cuts; int coherent_new; } crash_observer;
static void observe_crash(sw_trace *trace,const sw_event *e)
{
    crash_observer *o=trace->observer;sw_fixture *f=o->f;
    unsigned char *p=malloc(f->crash.capacity);WT_CHECK(p!=NULL);memcpy(p,f->crash.durable_bytes,f->crash.capacity);
    size_t length=f->crash.durable_length;
    if(e->op==WT_WRITE && e->offset==f->image.table && o->coherent_new){
        memcpy(p+e->offset,f->crash.working_bytes+e->offset,4);
    }
    vhd_crash_storage copy;WT_CHECK(vhd_crash_storage_init(&copy,f->crash.capacity,p,length)==VHD_OK);
    dynamic_allocator a={0};vhd_dynamic_options opts=dynamic_options(&a);vhd_dynamic_reader *dr=NULL;
    WT_CHECK(vhd_dynamic_reader_open(&copy.storage,&opts,&dr).status==VHD_OK);
    unsigned char got=0;WT_CHECK(vhd_dynamic_reader_read_at(dr,513,&got,1).status==VHD_OK);
    WT_CHECK(got==0 || got==0x79);
    WT_CHECK(vhd_dynamic_reader_close(&dr)==VHD_OK && a.used==0);vhd_crash_storage_destroy(&copy);free(p);++o->cuts;
}
static void crashes(void)
{
    for(int chosen=0;chosen<2;++chosen){
        sw_fixture *f=sw_new(3,4096,4096,0);sw_open(f);crash_observer o={f,0,chosen};
        f->trace.observe=observe_crash;f->trace.observer=&o;unsigned char x=0x79;
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OK && o.cuts==f->trace.count);
        f->trace.observe=NULL;sw_destroy(f);
    }
    /* F15: torn bytes of old 0xffffffff/new 0x000001xx can encode a third,
     * plausible extent. Place independent unrelated initialized data there.
     * Fresh admission succeeds but gives the wrong logical selection. */
    sw_fixture *f=sw_new(3,4096,4096,0);sw_open(f);unsigned char x=0x79;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OK);sw_close(f);
    size_t wrong=512u*255u, length=wrong+f->image.stride+512;
    WT_CHECK(length<f->crash.capacity);
    memset(f->crash.working_bytes+wrong,0,f->image.stride);f->crash.working_bytes[wrong]=0x40;
    memset(f->crash.working_bytes+wrong+512+512,0x26,512);
    memcpy(f->crash.working_bytes+length-512,f->image.bytes,512);f->crash.working_length=length;
    /* High three new zero bytes + old final 0xff. */
    test_be32(f->crash.working_bytes+f->image.table,255);
    dynamic_allocator a={0};vhd_dynamic_options opts=dynamic_options(&a);vhd_dynamic_reader *dr=NULL;
    WT_CHECK(vhd_dynamic_reader_open(&f->crash.storage,&opts,&dr).status==VHD_OK);
    unsigned char got=0;WT_CHECK(vhd_dynamic_reader_read_at(dr,513,&got,1).status==VHD_OK && got==0x26 && got!=x);
    WT_CHECK(vhd_dynamic_reader_close(&dr)==VHD_OK);
    puts("F15 limitation: structurally valid torn BAT selects unrelated data; no recovery/universal detection claim");sw_destroy(f);
}
static void orphans(void)
{
    sw_fixture *f=sw_new(3,4096,4096,0);sw_open(f);unsigned char x=1;
    f->trace.selected=WT_WRITE;f->trace.fail_at=1;f->trace.effect=1;f->trace.reported=0;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_INJECTED_FAILURE);
    WT_CHECK(f->crash.working_length==f->image.size+1);sw_close(f);
    dynamic_allocator a={0};vhd_dynamic_options opts=dynamic_options(&a);vhd_dynamic_reader *dr=NULL;
    WT_CHECK(vhd_dynamic_reader_open(&f->crash.storage,&opts,&dr).status!=VHD_OK && dr==NULL);
    WT_CHECK(f->crash.working_length==f->image.size+1);sw_destroy(f);
    f=sw_new(3,4096,4096,0);f->options.max_session_append_bytes=f->image.stride+512;sw_open(f);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_OK);size_t length=f->crash.working_length;sw_reset(&f->trace);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OUT_OF_RANGE);
    WT_CHECK(f->crash.working_length==length && f->trace.calls[WT_WRITE]==0 && f->trace.calls[WT_FLUSH]==0);sw_destroy(f);
}
static void resources_states(void)
{
    sw_fixture *f=sw_new(3,4096,4096,1);sw_open(f);
    vhd_sparse_writer_diagnostics d=sw_diag(f);size_t calls=f->allocator.calls;
    WT_CHECK(d.accounting.owned_retained==f->allocator.used && d.accounting.owned_peak==f->allocator.peak);
    uint64_t peak=d.accounting.owned_peak,scan=d.accounting.scan_reserved;sw_destroy(f);
    for(int delta=-1;delta<=1;++delta)for(int which=0;which<3;++which){
        f=sw_new(3,4096,4096,1);uint64_t value=which==2?scan:peak;
        if(delta<0)--value;else if(delta>0)++value;
        if(which==0)f->options.max_writer_bytes=value;
        if(which==1)f->options.max_total_bytes=value;
        if(which==2)f->options.max_target_scan_bytes=value;
        vhd_sparse_writer_record r=sw_open_result(f);
        WT_CHECK(r.status==(delta<0?VHD_OUT_OF_RANGE:VHD_OK));
        if(delta<0) WT_CHECK(r.check==SW(CHECK_RESOURCE_LIMIT));
        sw_destroy(f);
    }
    for(size_t cut=1;cut<=calls;++cut){
        f=sw_new(3,4096,4096,1);f->allocator.fail_at=cut;vhd_sparse_writer_record r=sw_open_result(f);
        WT_CHECK(r.status==VHD_NO_MEMORY && r.check==SW(CHECK_ALLOCATION) && f->allocator.used==0);sw_destroy(f);
    }
    f=sw_new(3,4096,4096,2);sw_open(f);unsigned char x=3;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_OK);
    d=sw_diag(f);WT_CHECK(vhd_sparse_writer_get_info(f->writer,NULL)==VHD_INVALID_ARGUMENT);
    WT_CHECK(vhd_sparse_writer_get_diagnostics(f->writer,NULL)==VHD_INVALID_ARGUMENT);
    vhd_sparse_writer_diagnostics unchanged=sw_diag(f);WT_CHECK(memcmp(&d,&unchanged,sizeof(d))==0);
    sw_reset(&f->trace);f->trace.selected=WT_READ;f->trace.fail_at=1;f->trace.failure=VHD_IO_ERROR;
    WT_CHECK(vhd_sparse_writer_read_at(f->writer,0,&x,1).status==VHD_IO_ERROR && sw_diag(f).state==SW(DIRTY));
    sw_reset(&f->trace);WT_CHECK(vhd_sparse_writer_write_at(f->writer,4095,&x,2).status==VHD_OUT_OF_RANGE && f->trace.count==0);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,UINT64_MAX,&x,2).status==VHD_OUT_OF_RANGE);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,4096,NULL,0).status==VHD_OK);
    WT_CHECK(vhd_sparse_writer_read_at(f->writer,4096,&x,1).status==VHD_OK);
    f->trace.selected=WT_READ;f->trace.fail_at=1;f->trace.failure=VHD_OK;
    WT_CHECK(vhd_sparse_writer_read_at(f->writer,0,&x,1).status==VHD_INVALID_BACKEND);failed_session(f);sw_destroy(f);
}
static void bindings(void)
{
    for(int kind=1;kind<=9;++kind){
        test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,2,32768,2,4096,8192,16384));
        for(size_t i=0;i<=2;++i)t->images[i].f.data_phase=1;
        sw_fixture *f=sw_new(4,32768,4096,2);attach(f,t);sw_open(f);
        chain_edit_binding(t,kind,1);
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,NULL,0).status==VHD_INVALID_BINDING);
        failed_session(f);sw_destroy(f);WT_CHECK(chain_preserved(t));chain_dispose(t);free(t);
    }
    test_chain *t=calloc(1,sizeof(*t));WT_CHECK(t!=NULL && chain_init(t,1,4096,2,4096,4096,4096));
    sw_fixture *f=sw_new(4,4096,4096,0);attach(f,t);f->binding.target_identity=t->binding.base_identity;
    WT_CHECK(sw_open_result(f).check==SW(CHECK_BINDING) && f->allocator.calls==0);
    sw_destroy(f);chain_dispose(t);free(t);
}
static void layouts(void)
{
    const size_t counts[]={1,127,128,129};
    for(size_t i=0;i<4;++i){
        sw_fixture *f=sw_new(3,counts[i]*512,512,0);sw_open(f);unsigned char x=7;
        WT_CHECK(vhd_sparse_writer_write_at(f->writer,(counts[i]-1)*512+511,&x,1).status==VHD_OK);
        sw_verify(f,NULL);sw_destroy(f);
    }
    const uint32_t sizes[]={512,4096,524288,2097152,4194304};
    const size_t sectors[]={0,7,8,31,32};
    for(size_t i=0;i<5;++i){
        sw_fixture *f=sw_new(3,sizes[i],sizes[i],0);sw_open(f);unsigned char x=0x55;
        for(size_t j=0;j<5;++j)if(sectors[j]<sizes[i]/512){
            WT_CHECK(vhd_sparse_writer_write_at(f->writer,sectors[j]*512,&x,1).status==VHD_OK);
            uint32_t e=sw_u32(f->crash.working_bytes+f->image.table);
            WT_CHECK(f->crash.working_bytes[(size_t)e*512+sectors[j]/8]&(128u>>(sectors[j]%8)));
        }
        sw_verify(f,NULL);sw_destroy(f);
    }
}
static void qualification(void)
{
    /* Actual memory + original fault wrapper + P6 trace composition. */
    sw_fixture *f=sw_new(3,4096,4096,0);vhd_memory_storage memory;vhd_fault_storage fault;
    WT_CHECK(vhd_memory_storage_init(&memory,1024*1024)==VHD_OK);
    WT_CHECK(vhd_storage_write_exact(&memory.storage,0,f->image.bytes,f->image.size).status==VHD_OK);
    WT_CHECK(vhd_fault_storage_init(&fault,&memory.storage)==VHD_OK);
    f->trace.inner=&fault.storage;sw_open(f);unsigned char x=0x8a,got=0;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_OK);
    WT_CHECK(vhd_sparse_writer_read_at(f->writer,513,&got,1).status==VHD_OK && got==x);
    WT_CHECK(memory.length==f->image.size+f->image.stride+512 && fault.calls[VHD_FAULT_RESIZE]==0);
    WT_CHECK(vhd_fault_storage_arm(&fault,VHD_FAULT_WRITE,1)==VHD_OK);
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,513,&x,1).status==VHD_INJECTED_FAILURE);failed_session(f);
    sw_destroy(f);vhd_memory_storage_destroy(&memory);
    /* Qualification must detect promises a malicious callback can violate but
     * the production writer cannot generally discover without extra I/O. */
    f=sw_new(3,4096,4096,2);sw_open(f);f->trace.hide_reads=1;
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,0,&x,1).status==VHD_OK);
    WT_CHECK(vhd_storage_read_exact(&f->trace.storage,(uint64_t)sw_u32(f->image.bytes+f->image.table)*512+512,&got,1).status==VHD_OK && got!=x);
    f->trace.hide_reads=0;f->trace.collateral=1;
    size_t physical=(size_t)sw_u32(f->image.bytes+f->image.table)*512+512+4;
    unsigned char guard=f->crash.working_bytes[physical-1];
    WT_CHECK(vhd_sparse_writer_write_at(f->writer,4,&x,1).status==VHD_OK && f->crash.working_bytes[physical-1]!=guard);
    f->trace.capacity=f->trace.count;WT_CHECK(!sw_log(&f->trace,(sw_event){0}));sw_destroy(f);
}
#include "sparse_writer_matrix.h"
int main(int argc,char **argv)
{
    const char *names[]={"SW-T01","SW-T02","SW-T03","SW-T04","SW-T05","SW-T06","SW-T07","SW-T08","SW-T09","SW-T10","SW-T11","SW-T12","SW-T13","SW-T14","SW-T15"};
    void (*const tests[])(void)={admission,present_writes,first_allocation,replacements,children,compound,all_cuts,barriers,publication,crashes,orphans,resources_states,bindings,layouts,qualification};
    if(argc!=2)return 2;
    for(size_t i=0;i<15;++i)if(strcmp(argv[1],names[i])==0){tests[i]();
        if(i==0){extra_admission_cuts();admission_arguments();}
        if(i==4 || i==5 || i==6)extra_children();
        if(i==9)extra_persistence();
        if(i==11)extra_resources();
        if(i==5 || i==11)extra_barrier_then_source_failure();
        if(i==12)extra_binding_states();
        if(i==13){extra_addresses();extra_layouts();}
        printf("%s passed\n",names[i]);return 0;}
    if(strcmp(argv[1],"F01")==0 || strcmp(argv[1],"F02")==0 || strcmp(argv[1],"F03")==0){all_cuts();extra_children();return 0;}
    if(strcmp(argv[1],"F14")==0){publication();return 0;}
    if(strcmp(argv[1],"F15")==0){crashes();return 0;}
    return 2;
}
