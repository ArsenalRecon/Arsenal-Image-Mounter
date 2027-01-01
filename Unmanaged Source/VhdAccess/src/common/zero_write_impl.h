/* Private opt-in WRITE extension. Reuses the admitted BAT, bounded plan and
 * existing I/O/assembly/publication helpers; ordinary WRITE and ZERO are unchanged. */
static int zero_write_is_zero(const unsigned char *src, size_t n)
{
    for (size_t i = 0; i < n; ++i) if (src[i] != 0) return 0;
    return 1;
}
/* The bitmap is private scratch. Only full caller-covered zero sectors qualify;
 * no untouched or partially overwritten sector is canonicalized. */
static int zero_write_clear_bits(vhd_sparse_writer *w, const plan_unit *p,
    const unsigned char *src, size_t *first, size_t *end)
{
    *first = w->bitmap_bytes; *end = 0;
    for (size_t sector = (p->within + 511) / 512;
         sector < (p->within + p->length) / 512; ++sector) {
        if (present(w, sector) && zero_write_is_zero(src + sector * 512 - p->within, 512)) {
            size_t byte = sector / 8;
            w->bitmap[byte] &= (unsigned char)~(0x80u >> (sector % 8));
            if (byte < *first) *first = byte;
            *end = byte + 1;
        }
    }
    return *end != 0;
}
static int zero_write_bitmap_empty(const vhd_sparse_writer *w)
{
    size_t sectors = w->info.block_size / 512, bytes = sectors / 8;
    for (size_t i = 0; i < bytes; ++i) if (w->bitmap[i] != 0) return 0;
    /* Ignore both unused low bits and the rest of the sector-rounded bitmap. */
    return sectors % 8 == 0 ||
        (w->bitmap[bytes] & (unsigned char)(0xffu << (8 - sectors % 8))) == 0;
}
static int zero_write_plan(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                          uint64_t off, const unsigned char *src, size_t n, size_t *count)
{
    uint64_t blocks = (off % w->info.block_size + (uint64_t)n - 1) / w->info.block_size + 1;
    uint64_t append_bytes = 0, eof = w->info.footer.backing_length;
    uint64_t mappings = w->info.allocated_extents, staged = 0, retired = 0, total;
    uint64_t charge = w->bitmap_bytes + (uint64_t)w->info.block_size + 512;
    r->phase = SW(PLAN);
    if (!limit(r, blocks, w->plan_capacity, SW(FIELD_MAX_REQUEST_BLOCKS))) return 0;
    *count = (size_t)blocks;
    for (size_t i = 0; i < *count; ++i) {
        plan_unit *p = &w->plan[i];
        int any_present = 0, clear_bitmap = 0;
        *p = (plan_unit){0};
        p->block = (uint32_t)(off / w->info.block_size); p->entry = w->bat[p->block];
        p->within = (size_t)(off % w->info.block_size); p->length = w->info.block_size - p->within;
        if (p->length > n) p->length = n;
        r->block_index = p->block;
        if (!bitmap(w, r, p->entry, SW(CHECK_PLAN_READ))) return 0;
        size_t end = p->within + p->length;
        for (size_t pos = p->within; pos < end;) {
            size_t next = (pos / 512 + 1) * 512;
            if (next > end) next = end;
            if (present(w, pos / 512)) {
                any_present = 1;
                if (pos % 512 == 0 && next - pos == 512 &&
                    zero_write_is_zero(src + pos - p->within, 512)) clear_bitmap = 1;
            }
            else {
                /* M04 already proves the untouched portion of a clear sector
                 * zero. Inspect only caller bytes that would overwrite it. */
                for (size_t j = pos; j < next; ++j) if (src[j - p->within] != 0) {
                    p->replacement = 1; break;
                }
                if (p->replacement) break;
            }
            pos = next;
        }
        p->zero_mode = p->replacement ? SW(UNIT_REPLACE) :
                       any_present ? (clear_bitmap ? SW(UNIT_CLEAR_BITMAP) : SW(UNIT_NONE)) : SW(UNIT_NO_OP);
        if (p->zero_mode == SW(UNIT_CLEAR_BITMAP)) {
            size_t first, last;
            (void)zero_write_clear_bits(w, p, src, &first, &last);
            if (zero_write_bitmap_empty(w)) {
                p->zero_mode = SW(UNIT_REMOVE);
                --mappings; ++retired;
            }
        }
        if (p->replacement) {
            p->append = eof;
            if (eof / 512 >= UINT32_MAX) {
                reject(r, VHD_OUT_OF_RANGE, SW(CHECK_ADDRESSABILITY), SW(FIELD_BAT_ADDRESS));
                r->requirement = eof / 512; r->limit = UINT32_MAX - 1; return 0;
            }
            if (!add(r, eof, charge, &eof, SW(FIELD_MAX_PHYSICAL_LENGTH)) ||
                !add(r, append_bytes, charge, &append_bytes, SW(FIELD_MAX_REQUEST_APPEND_BYTES))) return 0;
            ++staged;
            if (p->entry == UINT32_MAX) ++mappings;
            else ++retired;
        }
        if (!limit(r, mappings, w->options.max_allocated_extents, SW(FIELD_MAX_ALLOCATED_EXTENTS))) return 0;
        off += p->length; src += p->length; n -= p->length;
    }
    r->request_append = append_bytes;
    if (!limit(r, append_bytes, w->options.max_request_append_bytes, SW(FIELD_MAX_REQUEST_APPEND_BYTES)) ||
        !limit(r, eof, w->options.max_physical_length, SW(FIELD_MAX_PHYSICAL_LENGTH)) ||
        !add(r, w->diagnostics.accounting.session_append, append_bytes, &total, SW(FIELD_MAX_SESSION_APPEND_BYTES)) ||
        !limit(r, total, w->options.max_session_append_bytes, SW(FIELD_MAX_SESSION_APPEND_BYTES)) ||
        !add(r, w->diagnostics.accounting.staged_units, staged, &total, SW(FIELD_STAGED_UNITS)) ||
        !add(r, w->diagnostics.accounting.retired_units, retired, &total, SW(FIELD_RETIRED_UNITS))) return 0;
    return 1;
}
static int zero_write_publish_bitmap(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                                    const plan_unit *p, size_t first, size_t end)
{
    /* Establish every zero payload before any live presence bit can clear.
     * A torn/partial bitmap update can only clear a subset of proven-zero bits;
     * all other bits in the enclosing byte range are unchanged. */
    if (!flush(w, r, SW(BASELINE_FLUSH), 0)) return 0;
    r->phase = SW(BITMAP_CLEAR_PUBLICATION);
    if (io(w, r, (uint64_t)p->entry * 512 + first, NULL, w->bitmap + first,
           end - first, SW(CHECK_WRITE)).status != VHD_OK) return 0;
    if (!flush(w, r, SW(PUBLICATION_FLUSH), 2)) return 0;
    r->phase = SW(EXPOSE); return 1;
}
static int zero_write_replace(vhd_sparse_writer *w, vhd_sparse_writer_record *r,
                              const plan_unit *p, const unsigned char *src)
{
    /* Same replacement protocol as replace(), with canonicalization confined to
     * the new, unpublished bitmap. Keep ordinary WRITE and its qualified control
     * source unchanged. No reference to these clear bits exists before both the
     * payload and bitmap pass preparation flush and BAT publication. */
    size_t first, end;
    vhd_status st;
    r->planned_eof = p->append + r->extent_bytes + 512;
    r->new_bat = (uint32_t)(p->append / 512);
    if (!assemble(w, r, p, src)) return 0;
    (void)zero_write_clear_bits(w, p, src, &first, &end);
    if (!flush(w, r, SW(BASELINE_FLUSH), 0)) return 0;
    r->trailer = SW(APPEND_TRAILER_UNCERTAIN); r->phase = SW(STAGE_BITMAP);
    ++w->diagnostics.accounting.staged_units;
    if (io(w, r, p->append, NULL, w->bitmap, w->bitmap_bytes, SW(CHECK_WRITE)).status != VHD_OK) return 0;
    r->phase = SW(STAGE_DATA);
    if (io(w, r, p->append + w->bitmap_bytes, NULL, w->data, w->info.block_size, SW(CHECK_WRITE)).status != VHD_OK) return 0;
    r->phase = SW(STAGE_FOOTER);
    if (io(w, r, p->append + r->extent_bytes, NULL, w->footer, 512, SW(CHECK_WRITE)).status != VHD_OK) return 0;
    r->trailer = SW(NEW_TRAILER_CONFIRMED); r->phase = SW(VERIFY_LENGTH);
    r->physical_prefix = 0;
    if (!live(w, r)) return 0;
    r->member_index = w->member_count;
    st = vhd_storage_get_length(w->storage, &r->verified_eof); r->underlying = (vhd_io_result){st, 0};
    if (st == VHD_INVALID_BACKEND) { violation(r, SW(REASON_CALLBACK_RESULT)); return 0; }
    if (!live(w, r)) return 0;
    r->member_index = w->member_count;
    if (st != VHD_OK) { reject(r, st, SW(CHECK_WRITE), SW(FIELD_NONE)); return 0; }
    if (r->verified_eof != r->planned_eof) { violation(r, SW(REASON_LENGTH_MISMATCH)); return 0; }
    r->length_verified = 1;
    if (!flush(w, r, SW(PREPARATION_FLUSH), 1)) return 0;
    r->trailer = SW(NEW_TRAILER_SCOPE_ESTABLISHED);
    if (!publish(w, r)) return 0;
    w->bat[p->block] = r->new_bat; w->info.footer.backing_length = r->planned_eof;
    if (p->entry == UINT32_MAX) ++w->info.allocated_extents;
    else ++w->diagnostics.accounting.retired_units;
    r->logical_transferred += p->length; ++r->completed_units;
    return 1;
}
vhd_io_result vhd_sparse_writer_write_zero_aware_at(vhd_sparse_writer *w,
    uint64_t off, const void *buf, size_t n)
{
    vhd_sparse_writer_record r;
    size_t count = 0;
    if (w == NULL) return (vhd_io_result){VHD_INVALID_ARGUMENT, 0};
    begin(w, &r, SW(WRITE_ZERO_AWARE));
    if (gate(w, &r)) return (vhd_io_result){r.status, 0};
    if (!request(w, &r, off, buf, n, 1)) goto done;
    if (w->compaction_owner != NULL) {
        reject(&r, VHD_INVALID_ARGUMENT, SW(CHECK_ARGUMENT), SW(FIELD_BINDING)); goto done;
    }
    if (w->options.disk_type != 3) {
        reject(&r, VHD_NOT_SUPPORTED, SW(CHECK_ARGUMENT), SW(FIELD_DISK_TYPE)); goto done;
    }
    if (n == 0) goto done;
    if ((off + n - 1) / w->info.block_size >= w->info.footer.virtual_size / w->info.block_size) {
        reject(&r, VHD_NOT_SUPPORTED, SW(CHECK_RANGE), SW(FIELD_NONE));
        r.reason = SW(REASON_EOF); goto done;
    }
    if (!zero_write_plan(w, &r, off, buf, n, &count)) goto done;
    for (size_t i = 0; i < count; ++i) {
        const plan_unit *p = &w->plan[i];
        const unsigned char *src = (const unsigned char *)buf + r.logical_transferred;
        unit(w, &r, p); r.zero_mode = p->zero_mode; r.retirement = SW(RETIREMENT_NONE);
        if (p->zero_mode == SW(UNIT_NO_OP)) {
            r.phase = SW(EXPOSE); r.mapping = SW(NO_NEW_CHANGE);
            r.extent_bytes = 0; r.old_eof = 0; r.bat_offset = 0; r.old_extent = 0;
            r.trailer = SW(TRAILER_NONE);
            r.logical_transferred += p->length; ++r.completed_units;
        } else if (p->replacement) {
            if (!zero_write_replace(w, &r, p, src)) break;
        } else {
            size_t first = 0, end = 0;
            int clear_bitmap = p->zero_mode == SW(UNIT_CLEAR_BITMAP) || p->zero_mode == SW(UNIT_REMOVE);
            if (clear_bitmap) {
                r.phase = SW(ASSEMBLE);
                if (!bitmap(w, &r, p->entry, SW(CHECK_SOURCE_READ))) break;
                clear_bitmap = zero_write_clear_bits(w, p, src, &first, &end);
                if (p->zero_mode == SW(UNIT_REMOVE) &&
                    (!clear_bitmap || !zero_write_bitmap_empty(w))) {
                    violation(&r, SW(REASON_BITMAP_MISMATCH)); break;
                }
            }
            r.phase = SW(IN_PLACE);
            vhd_io_result out = io(w, &r, (uint64_t)p->entry * 512 + w->bitmap_bytes + p->within,
                                   NULL, src, p->length, SW(CHECK_WRITE));
            r.logical_transferred += out.transferred;
            if (out.status != VHD_OK) break;
            ++r.completed_units;
            if (clear_bitmap && !zero_write_publish_bitmap(w, &r, p, first, end)) break;
            if (p->zero_mode == SW(UNIT_REMOVE)) {
                uint64_t retired;
                /* Reserved for the whole request before its first effect. The
                 * ordered, established all-clear bitmap proves physical zeros;
                 * no payload reread and no nested public retirement operation. */
                if (!add(&r, w->diagnostics.accounting.retired_units, 1, &retired, SW(FIELD_RETIRED_UNITS)) ||
                    !retire_zero_mapping(w, &r, p->block, retired)) break;
            }
        }
    }
done:
    return (vhd_io_result){finish(w, &r), r.logical_transferred};
}
