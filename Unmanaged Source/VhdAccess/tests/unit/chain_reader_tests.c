#include "../test_check.h"
#include "../support/chain_fixture.h"

static int reject(test_chain *t, vhd_status status, vhd_chain_check check,
                  size_t member, vhd_differencing_check df)
{
    void *marker = malloc(1); CHECK(marker != NULL);
    vhd_chain_reader *r = marker;
    chain_capture(t);
    size_t base_reads = t->images[0].f.reads, base_bytes = t->pa.used;
    vhd_chain_open_result result = chain_open(t, &r);
    if (result.status != status || result.check != check || result.member_index != member || result.member_check != df)
        fprintf(stderr, "expected %d/%d/%zu/%d got %d/%d/%zu/%d\n", status, check, member, df,
                result.status, result.check, result.member_index, result.member_check);
    CHECK(result.status == status && result.check == check && result.member_index == member && result.member_check == df);
    CHECK(r == marker); free(marker);
    CHECK(chain_preserved(t) && t->pa.used == base_bytes && t->images[0].f.reads == base_reads);
    vhd_parent_info pi; CHECK(vhd_parent_view_get_info(t->base, &pi) == VHD_OK);
    return 0;
}
static int read_case(test_chain *t, vhd_chain_reader *r, uint64_t off, size_t n)
{
    unsigned char *b = malloc(n + 2); CHECK(b != NULL); memset(b, 0xa9, n + 2);
    size_t expected = off >= t->capacity ? 0 : n;
    if (off < t->capacity && expected > t->capacity - off) expected = (size_t)(t->capacity - off);
    size_t allocations = t->ca.calls + t->pa.calls;
    CHECK_IO(vhd_chain_reader_read_at(r, off, b + 1, n), VHD_OK, expected);
    CHECK(t->ca.calls + t->pa.calls == allocations);
    for (size_t i = 0; i < expected; ++i) CHECK(b[i + 1] == chain_expected(t, off + i));
    CHECK(b[0] == 0xa9);
    for (size_t i = expected + 1; i < n + 2; ++i) CHECK(b[i] == 0xa9);
    free(b); return 0;
}
static void data_phase(test_chain *t)
{ for (size_t i = 0; i <= t->depth; ++i) t->images[i].f.data_phase = 1; }
static int admit(test_chain *t, vhd_chain_info *out)
{
    vhd_chain_reader *r = NULL;
    t->ca.peak = 0; size_t before = t->images[0].f.reads;
    CHECK(chain_open(t, &r).status == VHD_OK);
    vhd_chain_info info; CHECK(vhd_chain_reader_get_info(r, &info) == VHD_OK);
    CHECK(t->images[0].f.reads == before);
    CHECK(info.parent_links == t->depth && info.members == t->depth + 1);
    CHECK(info.base_metadata_bytes == t->pa.used && info.chain_metadata_bytes == t->ca.used);
    CHECK(info.retained_metadata_bytes == t->pa.used + t->ca.used);
    CHECK(info.peak_metadata_bytes == t->pa.used + t->ca.peak);
    CHECK(info.base.disk_type == t->images[0].f.type && info.leaf.disk_type == 4);
    CHECK(info.leaf.virtual_size == t->capacity && info.base.virtual_size == t->capacity);
    if (out != NULL) *out = info;
    CHECK(vhd_chain_reader_close(&r) == VHD_OK && r == NULL);
    CHECK(vhd_chain_reader_close(&r) == VHD_OK && chain_preserved(t));
    return 0;
}

static int reads(void)
{
    const uint32_t geometry[][3] = { {0,32768,4096}, {4096,32768,4096},
        {32768,4096,32768}, {32768,32768,32768}, {524288,2097152,524288},
        {2097152,524288,2097152}, {4194304,4194304,4194304}, {512,512,512} };
    for (size_t v = 0; v < sizeof(geometry)/sizeof(geometry[0]); ++v) {
        uint32_t pb = geometry[v][0], a = geometry[v][1], b = geometry[v][2];
        uint64_t capacity = (uint64_t)(a > b ? a : b) * 2 + 512;
        test_chain t; CHECK(chain_init(&t, 3, capacity, pb == 0 ? 2u : 3u, pb, a, b));
        vhd_chain_reader *r = NULL; CHECK(chain_open(&t, &r).status == VHD_OK); data_phase(&t);
        const uint64_t offsets[] = { 0,1,511,512,7*512-1,8*512-1,31*512-1,32*512-1,
            a-1,b-1,(uint64_t)a+7*512,(uint64_t)b+7*512,capacity-513,capacity-1,capacity,capacity+1 };
        const size_t lengths[] = { 0,1,511,512,513,4097 };
        for (size_t i = 0; i < sizeof(offsets)/sizeof(offsets[0]); ++i)
            for (size_t j = 0; j < sizeof(lengths)/sizeof(lengths[0]); ++j)
                CHECK(read_case(&t,r,offsets[i],lengths[j]) == 0);
        CHECK(read_case(&t,r,0,(size_t)capacity+1) == 0);
        size_t calls = chain_calls(&t); unsigned char byte = 0xc1;
        CHECK_IO(vhd_chain_reader_read_at(r,UINT64_MAX,&byte,2),VHD_OUT_OF_RANGE,0);
        CHECK_IO(vhd_chain_reader_read_at(r,0,NULL,1),VHD_INVALID_ARGUMENT,0);
        CHECK_IO(vhd_chain_reader_read_at(r,0,NULL,0),VHD_OK,0);
        CHECK_IO(vhd_chain_reader_read_at(r,capacity,&byte,1),VHD_OK,0);
        CHECK(chain_calls(&t) == calls && byte == 0xc1);
        CHECK(vhd_chain_reader_close(&r) == VHD_OK && chain_preserved(&t)); chain_dispose(&t);
    }
    /* D=2 makes both explicit zero masks and intermediate-only data decisive. */
    test_chain t; CHECK(chain_init(&t,2,32768,2,0,32768,32768));
    vhd_chain_reader *r=NULL; CHECK(chain_open(&t,&r).status==VHD_OK); data_phase(&t);
    CHECK(chain_expected(&t,8*512)==0 && chain_expected(&t,31*512)==0);
    CHECK(chain_expected(&t,0)==chain_value(1,0,0));
    CHECK(read_case(&t,r,0,32768)==0);
    CHECK(vhd_chain_reader_close(&r)==VHD_OK && chain_preserved(&t)); chain_dispose(&t);
    return 0;
}
static int depth(void)
{
    const size_t depths[] = {1,2,3,17,96};
    for (size_t i=0;i<5;++i) {
        test_chain t; CHECK(chain_init(&t,depths[i],512,2,0,512,512));
        t.options.max_parent_links=t.depth; CHECK(admit(&t,NULL)==0);
        vhd_chain_reader *r=NULL; CHECK(chain_open(&t,&r).status==VHD_OK); data_phase(&t);
        CHECK(read_case(&t,r,0,513)==0);
        CHECK(vhd_chain_reader_close(&r)==VHD_OK);
        /* Force actual traversal through every allocated overlay to the base. */
        for(size_t m=1;m<=t.depth;++m)
            memset(t.images[m].f.bytes+diff_block_start(&t.images[m].f,0),0,t.images[m].f.bitmap);
        chain_capture(&t); CHECK(chain_open(&t,&r).status==VHD_OK);
        size_t bitmap_calls[128];
        for(size_t m=1;m<=t.depth;++m) bitmap_calls[m-1]=t.images[m].f.reads;
        unsigned char bytes[512]; size_t allocated=t.ca.calls;
        CHECK_IO(vhd_chain_reader_read_at(r,0,bytes,512),VHD_OK,512);
        for(size_t j=0;j<512;++j) CHECK(bytes[j]==diff_parent_byte(j));
        for(size_t m=1;m<=t.depth;++m) CHECK(t.images[m].f.reads==bitmap_calls[m-1]+1);
        CHECK(t.ca.calls==allocated && vhd_chain_reader_close(&r)==VHD_OK);
        size_t calls=chain_calls(&t); t.options.max_parent_links=t.depth-1;
        CHECK(reject(&t,VHD_OUT_OF_RANGE,VHD_CHAIN_CHECK_DEPTH,SIZE_MAX,VHD_DIFFERENCING_CHECK_NONE)==0);
        CHECK(chain_calls(&t)==calls); chain_dispose(&t);
    }
    test_chain t; CHECK(chain_init(&t,1,512,2,0,512,512));
    vhd_chain_reader *r=NULL; size_t calls=chain_calls(&t), allocations=t.ca.calls;
    vhd_chain_open_result q=vhd_chain_reader_open(t.base,t.overlays,0,&t.binding,&t.options,&r);
    CHECK(q.status==VHD_INVALID_ARGUMENT && q.check==VHD_CHAIN_CHECK_ARGUMENT);
    t.options.max_parent_links=SIZE_MAX;
    q=vhd_chain_reader_open(t.base,t.overlays,SIZE_MAX,&t.binding,&t.options,&r);
    CHECK(q.status==VHD_OUT_OF_RANGE && q.check==VHD_CHAIN_CHECK_DEPTH);
    q=vhd_chain_reader_open(t.base,t.overlays,SIZE_MAX/2,&t.binding,&t.options,&r);
    CHECK(q.status==VHD_OUT_OF_RANGE && q.check==VHD_CHAIN_CHECK_RESOURCE_LIMIT);
    CHECK(r==NULL && chain_calls(&t)==calls && t.ca.calls==allocations);
    CHECK(chain_preserved(&t)); chain_dispose(&t); return 0;
}

static int admission(void)
{
    test_chain timestamps;
    CHECK(chain_init(&timestamps,3,32768,3,4096,32768,32768));
    const uint32_t ts[]={631249445,631249446,UINT32_MAX};
    for (size_t member=1;member<=timestamps.depth;++member) {
        diff_image *f=&timestamps.images[member].f;
        test_be32(f->bytes+568,ts[member-1]); diff_seal(f);
    }
    chain_capture(&timestamps);
    CHECK(admit(&timestamps,NULL)==0);
    chain_dispose(&timestamps);
    for (size_t member=1;member<=3;++member) for (size_t v=0;v<=16;++v) {
        test_chain t; CHECK(chain_init(&t,3,32768,3,4096,32768,32768));
        diff_image *f=&t.images[member].f;
        vhd_differencing_check ck=VHD_DIFFERENCING_CHECK_PARENT_UUID;
        test_be32(f->bytes+568,ts[member-1]);
        if (v<16) f->bytes[552+v]^=1;
        else { test_be64(f->bytes+48,32256); ck=VHD_DIFFERENCING_CHECK_PARENT_CAPACITY; }
        diff_seal(f);
        CHECK(reject(&t,VHD_PARENT_MISMATCH,VHD_CHAIN_CHECK_MEMBER,member,ck)==0); chain_dispose(&t);
    }
    for (size_t member=1;member<=3;++member) for (int v=0;v<15;++v) {
        test_chain t; CHECK(chain_init(&t,3,32768,2,0,32768,32768));
        diff_image *f=&t.images[member].f;
        vhd_status st=VHD_NOT_SUPPORTED; vhd_differencing_check ck=VHD_DIFFERENCING_CHECK_FOOTER_FIELDS;
        switch(v) {
        case 0: f->bytes[64]^=1; ck=VHD_DIFFERENCING_CHECK_RECOVERY; break;
        case 1: f->bytes[f->tail+64]^=1; ck=VHD_DIFFERENCING_CHECK_RECOVERY; break;
        case 2: f->bytes[64]^=1; f->bytes[f->tail+64]^=1; st=VHD_INVALID_METADATA; ck=VHD_DIFFERENCING_CHECK_FOOTERS; break;
        case 3: f->bytes[28]^=1; test_seal_footer(f->bytes); ck=VHD_DIFFERENCING_CHECK_DISAGREEMENT; break;
        case 4: test_be32(f->bytes+60,3); diff_seal(f); ck=VHD_DIFFERENCING_CHECK_TYPE; break;
        case 5: test_be32(f->bytes+8,6); diff_seal(f); break;
        case 6: f->bytes[84]=2; diff_seal(f); break;
        case 7: f->bytes[85]=1; diff_seal(f); break;
        case 8: test_be64(f->bytes+520,0xffffffff); diff_seal(f); ck=VHD_DIFFERENCING_CHECK_SENTINEL; break;
        case 9: f->bytes[572]=1; diff_seal(f); ck=VHD_DIFFERENCING_CHECK_RESERVED; break;
        case 10: test_be32(f->bytes+544,0); diff_seal(f); st=VHD_INVALID_METADATA; ck=VHD_DIFFERENCING_CHECK_BLOCK_SIZE; break;
        case 11: test_be32(f->bytes+540,2); diff_seal(f); ck=VHD_DIFFERENCING_CHECK_BAT_COVERAGE; break;
        case 12: test_be32(f->bytes+540,0); diff_seal(f); st=VHD_INVALID_METADATA; ck=VHD_DIFFERENCING_CHECK_BAT_COVERAGE; break;
        case 13: test_be32(f->bytes+f->table,0); st=VHD_INVALID_METADATA; ck=VHD_DIFFERENCING_CHECK_BLOCK_EXTENTS; break;
        case 14: f->size=512; st=VHD_TRUNCATED_METADATA; ck=VHD_DIFFERENCING_CHECK_LENGTH; break;
        }
        /* Fully present leaf does not exempt any earlier member from open validation. */
        if(member<3) memset(t.images[3].f.bytes+diff_block_start(&t.images[3].f,0),0xff,t.images[3].f.bitmap);
        CHECK(reject(&t,st,VHD_CHAIN_CHECK_MEMBER,member,ck)==0); chain_dispose(&t);
    }
    return 0;
}
static int locators(void)
{
    for(size_t member=1;member<=3;++member) for(int v=0;v<22;++v) {
        test_chain t; CHECK(chain_init(&t,3,4096,2,0,4096,4096));
        diff_image *f=&t.images[member].f; unsigned char *loc=diff_locator(f,0);
        vhd_status st=VHD_INVALID_METADATA; vhd_differencing_check ck=VHD_DIFFERENCING_CHECK_LOCATOR;
        switch(v) {
        case 0: memcpy(loc,"W2xx",4); st=VHD_NOT_SUPPORTED; break;
        case 1: memset(loc,0,4); st=VHD_NOT_SUPPORTED; break;
        case 2: test_be32(loc+12,1); break;
        case 3: test_be32(loc+4,0); break;
        case 4: test_be32(loc+4,1); break;
        case 5: test_be32(loc+4,511); break;
        case 6: test_be32(loc+4,513); break;
        case 7: test_be32(loc+4,UINT32_MAX); break;
        case 8: test_be32(loc+8,13); break;
        case 9: test_be32(loc+8,1026); break;
        case 10: test_be64(loc+16,UINT64_MAX); break;
        case 11: test_be64(loc+16,UINT64_MAX-511); break;
        case 12: test_be64(loc+16,f->size); break;
        case 13: test_be64(loc+16,0); ck=VHD_DIFFERENCING_CHECK_METADATA_EXTENTS; break;
        case 14: test_be64(loc+16,512); ck=VHD_DIFFERENCING_CHECK_METADATA_EXTENTS; break;
        case 15: test_be64(loc+16,f->table); ck=VHD_DIFFERENCING_CHECK_METADATA_EXTENTS; break;
        case 16: test_be64(loc+16,f->tail-512); ck=VHD_DIFFERENCING_CHECK_METADATA_EXTENTS; break;
        case 17: test_be64(loc+16,8192); ck=VHD_DIFFERENCING_CHECK_METADATA_EXTENTS; break;
        case 18: test_be32(loc+4,4096); ck=VHD_DIFFERENCING_CHECK_METADATA_EXTENTS; break;
        case 19: test_be64(loc+16,f->blocks); ck=VHD_DIFFERENCING_CHECK_BLOCK_EXTENTS; break;
        case 20: test_be32(diff_locator(f,1)+4,12288); ck=VHD_DIFFERENCING_CHECK_BLOCK_EXTENTS; break;
        case 21: test_be64(loc+16,f->size-512); break;
        }
        diff_seal(f); CHECK(reject(&t,st,VHD_CHAIN_CHECK_MEMBER,member,ck)==0); chain_dispose(&t);
    }
    test_chain t; CHECK(chain_init(&t,3,4096,3,4096,4096,4096));
    for(size_t i=1;i<=3;++i) {
        diff_image *f=&t.images[i].f;
        for(size_t l=1;l<8;++l) diff_set_locator(f,l,l%2?"W2ru":"W2ku",8192+(l-1)*1024,1024,0);
        test_be64(diff_locator(f,0)+16,1537); /* No extra alignment or text policy. */
        memset(f->bytes+1537,0xd8,12); diff_seal(f);
    }
    chain_capture(&t); CHECK(admit(&t,NULL)==0); chain_dispose(&t); return 0;
}

static int identity(void)
{
    for(int v=0;v<12;++v) {
        test_chain t; CHECK(chain_init(&t,3,4096,2,0,4096,4096));
        vhd_chain_check ck=VHD_CHAIN_CHECK_BINDING; size_t member=SIZE_MAX;
        vhd_storage alias=t.images[1].f.storage;
        switch(v) {
        case 0: t.binding.identity_domain=NULL; break;
        case 1: t.binding.base_identity=NULL; break;
        case 2: t.binding.state=VHD_BINDING_UNCONFIRMED; break;
        case 3: t.binding.state=VHD_BINDING_REVOKED; break;
        case 4: t.binding.parent_links=2; break;
        case 5: t.binding.overlays=t.overlays+1; break;
        case 6: t.overlays[1].storage=NULL; member=2; break;
        case 7: t.overlays[1].object_identity=NULL; member=2; break;
        case 8: t.overlays[1].object_identity=t.overlays[0].object_identity; member=2; ck=VHD_CHAIN_CHECK_IDENTITY; break;
        case 9: t.overlays[2].object_identity=t.binding.base_identity; member=3; ck=VHD_CHAIN_CHECK_IDENTITY; break;
        case 10: t.overlays[2].storage=&alias; t.overlays[2].object_identity=t.overlays[0].object_identity; member=3; ck=VHD_CHAIN_CHECK_IDENTITY; break;
        case 11: t.overlays[2].storage=&t.images[0].f.storage; member=3; ck=VHD_CHAIN_CHECK_IDENTITY; break;
        }
        size_t calls=chain_calls(&t);
        CHECK(reject(&t,VHD_INVALID_BINDING,ck,member,VHD_DIFFERENCING_CHECK_NONE)==0);
        CHECK(chain_calls(&t)==calls); chain_dispose(&t);
    }
    test_chain t; CHECK(chain_init(&t,3,4096,2,0,4096,4096));
    /* Equal UUIDs on adjacent and nonadjacent distinct objects remain legal. */
    const unsigned char *uuid=t.images[0].f.bytes+t.images[0].f.tail+68;
    for(size_t i=1;i<=3;++i) {
        memcpy(t.images[i].f.bytes+68,uuid,16); memcpy(t.images[i].f.bytes+552,uuid,16); diff_seal(&t.images[i].f);
    }
    chain_capture(&t); CHECK(admit(&t,NULL)==0);
    vhd_chain_reader *r=NULL; size_t calls=chain_calls(&t);
    CHECK(vhd_chain_reader_open(t.base,t.overlays,3,NULL,&t.options,&r).status==VHD_INVALID_BINDING);
    CHECK(chain_calls(&t)==calls && r==NULL); chain_dispose(&t); return 0;
}
static int binding(void)
{
    for(int kind=1;kind<=9;++kind) for(size_t target=1;target<=3;++target) {
        test_chain t; CHECK(chain_init(&t,3,4096,2,0,4096,4096));
        vhd_chain_reader *r=NULL; CHECK(chain_open(&t,&r).status==VHD_OK);
        size_t calls=chain_calls(&t); chain_edit_binding(&t,kind,target);
        vhd_chain_info info,before; memset(&info,0xc3,sizeof(info)); before=info;
        unsigned char b[2]={0xa9,0xa9};
        CHECK(vhd_chain_reader_get_info(r,&info)==VHD_INVALID_BINDING && memcmp(&info,&before,sizeof(info))==0);
        CHECK_IO(vhd_chain_reader_read_at(r,0,b,1),VHD_INVALID_BINDING,0); /* Leaf-present sector. */
        CHECK_IO(vhd_chain_reader_read_at(r,0,NULL,0),VHD_INVALID_BINDING,0);
        CHECK_IO(vhd_chain_reader_read_at(r,t.capacity,b,1),VHD_INVALID_BINDING,0);
        CHECK(b[0]==0xa9 && b[1]==0xa9 && chain_calls(&t)==calls);
        CHECK(vhd_chain_reader_close(&r)==VHD_OK && chain_preserved(&t)); chain_dispose(&t);
    }
    for(int kind=1;kind<=9;++kind) {
        test_chain t; CHECK(chain_init(&t,3,4096,2,0,4096,4096));
        t.edit_member=3; t.edit_target=1; t.edit_kind=kind;
        CHECK(reject(&t,VHD_INVALID_BINDING,VHD_CHAIN_CHECK_BINDING,
            kind==5||kind==6?1:SIZE_MAX,VHD_DIFFERENCING_CHECK_NONE)==0);
        chain_dispose(&t);
    }
    CHECK(vhd_chain_reader_close(NULL)==VHD_INVALID_ARGUMENT); return 0;
}

static int limits(void)
{
    for(uint32_t type=2;type<=3;++type) {
        test_chain t; CHECK(chain_init(&t,3,12288,type,4096,4096,4096));
        vhd_chain_info info; CHECK(admit(&t,&info)==0);
        CHECK(info.total_bat_entries==9 && info.total_allocated_extents==6 && info.total_locator_payload_bytes==42);
        size_t cuts=t.ca.calls;
        t.options.max_metadata_bytes=info.peak_metadata_bytes-1;
        CHECK(reject(&t,VHD_OUT_OF_RANGE,VHD_CHAIN_CHECK_MEMBER,3,VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT)==0);
        t.options.max_metadata_bytes=info.peak_metadata_bytes; CHECK(admit(&t,NULL)==0);
        for(size_t cut=1;cut<=cuts;++cut) {
            t.ca.fail_at=t.ca.calls+cut;
            vhd_chain_reader *r=NULL; vhd_chain_open_result q=chain_open(&t,&r);
            CHECK(q.status==VHD_NO_MEMORY && r==NULL && chain_preserved(&t)); t.ca.fail_at=0;
        }
        t.options=chain_options(&t.ca);
        for(int v=0;v<9;++v) {
            vhd_chain_options old=t.options;
            switch(v) {
            case 0: t.options.max_virtual_size=12287; break;
            case 1: t.options.max_block_size=4095; break;
            case 2: t.options.max_bat_entries=2; break;
            case 3: t.options.max_allocated_extents=1; break;
            case 4: t.options.max_locator_payload_bytes=13; break;
            case 5: t.options.max_total_bat_entries=8; break;
            case 6: t.options.max_total_allocated_extents=5; break;
            case 7: t.options.max_total_locator_payload_bytes=41; break;
            case 8: t.options.max_total_bat_entries=0; break;
            }
            CHECK(reject(&t,VHD_OUT_OF_RANGE,VHD_CHAIN_CHECK_MEMBER,
                v>=5&&v<=7?3:1,VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT)==0); t.options=old;
        }
        t.options.max_total_bat_entries=9; t.options.max_total_allocated_extents=6;
        t.options.max_total_locator_payload_bytes=42; CHECK(admit(&t,NULL)==0);
        for(size_t i=1;i<=3;++i) {
            diff_image *f=&t.images[i].f;
            for(size_t b=0;b<f->count;++b) test_be32(f->bytes+f->table+4*b,UINT32_MAX);
            for(size_t l=0;l<2;++l) test_be32(diff_locator(f,l)+8,0);
            diff_seal(f);
        }
        t.options.max_allocated_extents=0; t.options.max_total_allocated_extents=0;
        t.options.max_locator_payload_bytes=t.options.max_total_locator_payload_bytes=0;
        chain_capture(&t); CHECK(admit(&t,NULL)==0);
        t.options.max_metadata_bytes=0; size_t calls=chain_calls(&t);
        CHECK(reject(&t,VHD_OUT_OF_RANGE,VHD_CHAIN_CHECK_RESOURCE_LIMIT,SIZE_MAX,VHD_DIFFERENCING_CHECK_NONE)==0);
        CHECK(chain_calls(&t)==calls); chain_dispose(&t);
    }
    /* Largest transient inventory can occur before the final member. */
    test_chain mixed; CHECK(chain_init(&mixed,2,129*512,2,0,512,131072));
    vhd_chain_info mixed_info; CHECK(admit(&mixed,&mixed_info)==0);
    mixed.options.max_metadata_bytes=mixed_info.peak_metadata_bytes-1;
    CHECK(reject(&mixed,VHD_OUT_OF_RANGE,VHD_CHAIN_CHECK_MEMBER,1,VHD_DIFFERENCING_CHECK_RESOURCE_LIMIT)==0);
    chain_dispose(&mixed);
    return 0;
}

static int failures(void)
{
    test_chain t; CHECK(chain_init(&t,3,24576,3,32768,4096,32768));
    vhd_chain_reader *r=NULL; CHECK(chain_open(&t,&r).status==VHD_OK);
    size_t metadata_calls[4]; for(size_t i=1;i<=3;++i) metadata_calls[i]=t.images[i].f.reads;
    CHECK(vhd_chain_reader_close(&r)==VHD_OK);
    for(size_t member=1;member<=3;++member) {
        diff_image *f=&t.images[member].f;
        for(size_t cut=1;cut<=metadata_calls[member];++cut) {
            for(size_t i=1;i<=3;++i) t.images[i].f.reads=0;
            f->fail_at=cut; f->fail_prefix=7;
            vhd_chain_open_result q=chain_open(&t,&r);
            CHECK(q.status==VHD_IO_ERROR && q.check==VHD_CHAIN_CHECK_MEMBER && q.member_index==member);
            CHECK(r==NULL && chain_preserved(&t)); f->fail_at=0;
        }
        f->fail_length=1;
        CHECK(reject(&t,VHD_IO_ERROR,VHD_CHAIN_CHECK_MEMBER,member,VHD_DIFFERENCING_CHECK_LENGTH)==0);
        f->fail_length=0;
    }
    chain_dispose(&t);
    for(uint32_t type=2;type<=3;++type) {
        CHECK(chain_init(&t,3,24576,type,32768,4096,32768));
        CHECK(chain_open(&t,&r).status==VHD_OK); data_phase(&t);
        unsigned char *data=malloc(24576); CHECK(data!=NULL);
        size_t total[4];
        for(size_t i=0;i<=3;++i) t.images[i].f.reads=t.images[i].f.payload_reads=0;
        CHECK(read_case(&t,r,0,24576)==0);
        for(size_t i=0;i<=3;++i) { total[i]=t.images[i].f.reads; CHECK(total[i]>0 && t.images[i].f.payload_reads>0); }
        const size_t prefixes[]={0,7,SIZE_MAX};
        for(size_t member=0;member<=3;++member) for(size_t cut=1;cut<=total[member];++cut)
            for(size_t variant=0;variant<3;++variant) {
                for(size_t i=0;i<=3;++i) t.images[i].f.reads=0;
                diff_image *f=&t.images[member].f; f->fail_at=cut; f->fail_prefix=prefixes[variant];
                memset(data,0xc9,24576); size_t allocations=t.ca.calls+t.pa.calls;
                vhd_io_result io=vhd_chain_reader_read_at(r,0,data,24576);
                CHECK(io.status==VHD_IO_ERROR && io.transferred<=24576);
                for(size_t j=0;j<io.transferred;++j) CHECK(data[j]==chain_expected(&t,j));
                for(size_t j=io.transferred;j<24576;++j) CHECK(data[j]==0xc9);
                CHECK(t.ca.calls+t.pa.calls==allocations); f->fail_at=0;
            }
        for(size_t member=0;member<=3;++member) for(int v=0;v<4;++v) {
            diff_image *f=&t.images[member].f;
            for(size_t i=0;i<=3;++i) t.images[i].f.reads=0;
            f->fail_at=1; f->fail_prefix=0;
            if(v==0) f->failure=VHD_OK;
            if(v==1) f->failure=VHD_END_OF_FILE;
            if(v==2) f->bad_count=1;
            if(v==3) { f->fail_at=0; f->short_limit=17; }
            memset(data,0xc9,24576); vhd_io_result io=vhd_chain_reader_read_at(r,0,data,24576);
            CHECK(v==3?io.status==VHD_OK:io.status!=VHD_OK);
            for(size_t j=0;j<io.transferred;++j) CHECK(data[j]==chain_expected(&t,j));
            for(size_t j=io.transferred;j<24576;++j) CHECK(data[j]==0xc9);
            f->fail_at=0; f->bad_count=0; f->short_limit=SIZE_MAX; f->failure=VHD_IO_ERROR;
        }
        CHECK(read_case(&t,r,0,24576)==0); free(data);
        CHECK(vhd_chain_reader_close(&r)==VHD_OK && chain_preserved(&t)); chain_dispose(&t);
    }
    return 0;
}
static int sharing(void)
{
    for(int order=0;order<2;++order) {
        test_chain t; CHECK(chain_init(&t,2,32768,3,4096,32768,4096));
        chain_allocator *second=calloc(1,sizeof(*second)); CHECK(second!=NULL);
        vhd_chain_reader *r[2]={NULL,NULL};
        CHECK(chain_open(&t,&r[0]).status==VHD_OK);
        vhd_chain_options o=t.options; o.allocator.context=second;
        CHECK(vhd_chain_reader_open(t.base,t.overlays,t.depth,&t.binding,&o,&r[1]).status==VHD_OK);
        vhd_chain_info a,b; CHECK(vhd_chain_reader_get_info(r[0],&a)==VHD_OK && vhd_chain_reader_get_info(r[1],&b)==VHD_OK);
        CHECK(a.base_metadata_bytes==t.pa.used && b.base_metadata_bytes==t.pa.used);
        CHECK(a.chain_metadata_bytes==t.ca.used && b.chain_metadata_bytes==second->used);
        data_phase(&t); CHECK(vhd_chain_reader_close(&r[order])==VHD_OK);
        CHECK(read_case(&t,r[1-order],0,32768)==0);
        CHECK(vhd_chain_reader_close(&r[1-order])==VHD_OK && second->used==0 && !second->bad);
        CHECK(chain_preserved(&t)); vhd_parent_info info; CHECK(vhd_parent_view_get_info(t.base,&info)==VHD_OK);
        unsigned char data[512]; CHECK_IO(vhd_dynamic_reader_read_at(t.dynamic,0,data,512),VHD_OK,512);
        free(second); chain_dispose(&t);
    }
    return 0;
}

static int layouts(void)
{
    const uint32_t counts[]={1,2,3,7,31,127,128,129};
    for(size_t n=0;n<8;++n) {
        test_chain t; CHECK(chain_init(&t,3,(uint64_t)counts[n]*512,3,512,512,512));
        CHECK(admit(&t,NULL)==0); chain_dispose(&t);
    }
    for(size_t member=1;member<=3;++member) for(int v=0;v<9;++v) {
        test_chain t; CHECK(chain_init(&t,3,12288,2,0,4096,4096));
        diff_image *f=&t.images[member].f;
        uint32_t sector=0;
        switch(v) {
        case 0: sector=0; break;
        case 1: sector=1; break;
        case 2: sector=(uint32_t)(f->table/512); break;
        case 3: sector=3; break;
        case 4: sector=(uint32_t)(f->blocks/512); break;
        case 5: sector=(uint32_t)(f->blocks/512+1); break;
        case 6: sector=UINT32_MAX-1; break;
        case 7: sector=(uint32_t)(f->tail/512); break;
        case 8: sector=(uint32_t)(f->tail/512-1); break;
        }
        test_be32(f->bytes+f->table,sector);
        CHECK(reject(&t,VHD_INVALID_METADATA,VHD_CHAIN_CHECK_MEMBER,member,VHD_DIFFERENCING_CHECK_BLOCK_EXTENTS)==0);
        chain_dispose(&t);
    }
    return 0;
}

typedef struct chain_large_base { uint64_t capacity; unsigned char footer[512]; size_t reads; } chain_large_base;
static vhd_status large_length(void *ctx,uint64_t *out)
{ *out=((chain_large_base *)ctx)->capacity+512; return VHD_OK; }
static vhd_io_result large_read(void *ctx,uint64_t off,void *buffer,size_t n)
{
    chain_large_base *p=ctx; unsigned char *b=buffer; ++p->reads;
    if(off>p->capacity+512 || n>p->capacity+512-off) return (vhd_io_result){VHD_END_OF_FILE,0};
    for(size_t i=0;i<n;++i) {
        uint64_t pos=off+i;
        b[i]=pos<p->capacity?diff_parent_byte(pos):p->footer[(size_t)(pos-p->capacity)];
    }
    return (vhd_io_result){VHD_OK,n};
}
static int boundaries(void)
{
    /* Complete 1024-byte bitmap required even for an early set bit, at every
     * overlay and the dynamic base. Failure in its second transfer gives zero. */
    for(size_t member=0;member<=3;++member) {
        test_chain t; CHECK(chain_init(&t,3,512,3,4194304,4194304,4194304));
        for(size_t i=member+1;i<=3;++i) test_be32(t.images[i].f.bytes+t.images[i].f.table,UINT32_MAX);
        chain_capture(&t); vhd_chain_reader *r=NULL; CHECK(chain_open(&t,&r).status==VHD_OK);
        data_phase(&t);
        for(size_t i=0;i<=3;++i) t.images[i].f.reads=0;
        t.images[member].f.fail_at=2; t.images[member].f.fail_prefix=0;
        unsigned char bytes[512]; memset(bytes,0xc9,sizeof(bytes));
        CHECK_IO(vhd_chain_reader_read_at(r,0,bytes,sizeof(bytes)),VHD_IO_ERROR,0);
        for(size_t i=0;i<sizeof(bytes);++i) CHECK(bytes[i]==0xc9);
        CHECK(vhd_chain_reader_close(&r)==VHD_OK && chain_preserved(&t)); chain_dispose(&t);
    }
    test_chain t; CHECK(chain_init(&t,3,12288,2,0,4096,4096));
    for(size_t i=1;i<=3;++i) {
        diff_image *f=&t.images[i].f; f->shift=UINT64_C(0x100000000);
        for(size_t b=0;b<f->count;++b) if(b%3!=1)
            test_be32(f->bytes+f->table+4*b,(uint32_t)((diff_block_start(f,b)+f->shift)/512));
    }
    chain_capture(&t); vhd_chain_reader *r=NULL; CHECK(chain_open(&t,&r).status==VHD_OK);
    data_phase(&t); CHECK(read_case(&t,r,0,12288)==0);
    CHECK(vhd_chain_reader_close(&r)==VHD_OK && chain_preserved(&t)); chain_dispose(&t);
    const uint64_t capacities[]={UINT64_C(0x100000200),UINT64_C(2040000000000)};
    for(size_t c=0;c<2;++c) {
        chain_large_base parent={0}; parent.capacity=capacities[c]; test_fixed_footer(parent.footer,parent.capacity);
        vhd_storage ps={0}; ps.struct_size=sizeof(ps); ps.abi_version=VHD_STORAGE_ABI_VERSION;
        ps.context=&parent; ps.read_at=large_read; ps.get_length=large_length; ps.max_transfer=1009;
        dynamic_allocator pa={0}; chain_allocator ca={0}; vhd_fixed_reader *base=NULL;
        vhd_fixed_options po={parent.capacity,{&pa,dynamic_allocate,dynamic_deallocate}};
        CHECK(vhd_fixed_reader_open(&ps,&po,&base).status==VHD_OK);
        const vhd_parent_view *view=NULL; CHECK(vhd_parent_view_from_fixed(base,&view)==VHD_OK);
        diff_image images[3]; memset(images,0,sizeof(images)); vhd_chain_overlay overlays[3];
        for(size_t i=0;i<3;++i) {
            diff_image *f=&images[i]; f->type=4; f->capacity=parent.capacity; f->block=4194304;
            f->count=(size_t)((f->capacity+f->block-1)/f->block); f->table=1536;
            size_t bat_bytes=(f->count*4+511)/512*512;
            f->tail=f->table+bat_bytes; f->size=f->tail+512; f->blocks=f->tail; f->stride=512;
            f->bytes=calloc(1,f->size); CHECK(f->bytes!=NULL);
            test_fixed_footer(f->bytes,f->capacity); test_be32(f->bytes+60,4); test_be64(f->bytes+16,512);
            memcpy(f->bytes+512,"cxsparse",8); test_be64(f->bytes+520,UINT64_MAX);
            test_be64(f->bytes+528,f->table); test_be32(f->bytes+536,0x10000);
            test_be32(f->bytes+540,(uint32_t)f->count); test_be32(f->bytes+544,f->block);
            memcpy(f->bytes+552,i==0?parent.footer+68:images[i-1].bytes+68,16);
            test_be64(f->bytes+68,i+1); memset(f->bytes+f->table,0xff,bat_bytes);
            diff_seal(f); diff_storage(f); overlays[i]=(vhd_chain_overlay){&f->storage,f};
        }
        vhd_chain_binding binding={view,overlays,3,&binding,&parent,1,VHD_BINDING_STABLE};
        vhd_chain_options o=chain_options(&ca); o.max_allocated_extents=0; o.max_total_allocated_extents=0;
        size_t before=parent.reads;
        CHECK(vhd_chain_reader_open(view,overlays,3,&binding,&o,&r).status==VHD_OK);
        CHECK(parent.reads==before && ca.peak<7*1024*1024);
        const uint64_t offsets[]={UINT64_C(0xffffffff),UINT64_C(0x100000001),parent.capacity-513};
        unsigned char bytes[1031];
        for(size_t i=0;i<3;++i) {
            memset(bytes,0xc9,sizeof(bytes)); size_t n=sizeof(bytes);
            if(n>parent.capacity-offsets[i]) n=(size_t)(parent.capacity-offsets[i]);
            CHECK_IO(vhd_chain_reader_read_at(r,offsets[i],bytes,sizeof(bytes)),VHD_OK,n);
            for(size_t j=0;j<n;++j) CHECK(bytes[j]==diff_parent_byte(offsets[i]+j));
            for(size_t j=n;j<sizeof(bytes);++j) CHECK(bytes[j]==0xc9);
        }
        CHECK(vhd_chain_reader_close(&r)==VHD_OK && ca.used==0 && !ca.bad);
        CHECK(vhd_fixed_reader_close(&base)==VHD_OK && pa.used==0 && !pa.bad);
        for(size_t i=0;i<3;++i) { CHECK(images[i].mutations==0 && !images[i].unexpected); free(images[i].bytes); }
    }
    return 0;
}

int main(int argc,char **argv)
{
    if(argc!=2) return 2;
    if(strcmp(argv[1],"layouts")==0) return layouts();
    if(strcmp(argv[1],"boundaries")==0) return boundaries();
    if(strcmp(argv[1],"reads")==0) return reads();
    if(strcmp(argv[1],"depth")==0) return depth();
    if(strcmp(argv[1],"admission")==0) return admission();
    if(strcmp(argv[1],"locators")==0) return locators();
    if(strcmp(argv[1],"identity")==0) return identity();
    if(strcmp(argv[1],"binding")==0) return binding();
    if(strcmp(argv[1],"limits")==0) return limits();
    if(strcmp(argv[1],"failures")==0) return failures();
    if(strcmp(argv[1],"sharing")==0) return sharing();
    return 2;
}
