#include "vhd/fixed_writer.h"
#include "fixed_admission.h"

_Static_assert(sizeof(size_t) <= sizeof(uint64_t), "size_t must fit uint64_t");

struct vhd_fixed_writer {
    const vhd_storage *storage;
    vhd_storage admitted_storage;
    vhd_fixed_writer_options options;
    vhd_fixed_info info;
    vhd_fixed_writer_diagnostics diagnostics;
};

static void record(vhd_fixed_writer_record *r, vhd_fixed_writer_operation op,
                   vhd_fixed_writer_stage stage)
{
    const vhd_fixed_writer_record empty = { 0 };
    *r = empty;
    r->operation = op;
    r->stage = stage;
}

static void reject(vhd_fixed_writer_record *r, vhd_status status,
    vhd_fixed_writer_check check, vhd_fixed_writer_field field)
{
    r->status = status; r->check = check; r->field = field;
}

static void violation(vhd_fixed_writer_record *r, vhd_fixed_writer_reason reason)
{
    r->status = VHD_INVALID_BACKEND;
    r->check = VHD_FIXED_WRITER_CHECK_BACKEND_CONTRACT;
    r->reason = reason;
    r->content_effect = VHD_FIXED_WRITER_CONTENT_CONTRACT_UNTRUSTED;
    r->persistence = VHD_FIXED_WRITER_PERSISTENCE_INDETERMINATE;
}

vhd_fixed_writer_record vhd_fixed_writer_open(const vhd_storage *s,
    const vhd_fixed_writer_options *o, vhd_fixed_writer **output)
{
    vhd_fixed_writer_record r;
    vhd_fixed_info info = { 0 };
    vhd_fixed_open_result fr;
    vhd_status status;
    vhd_fixed_writer *w;
    vhd_fixed_writer_field missing = VHD_FIXED_WRITER_FIELD_NONE;
    record(&r, VHD_FIXED_WRITER_OPEN, VHD_FIXED_WRITER_STAGE_ARGUMENT);
    if (s == NULL) missing = VHD_FIXED_WRITER_FIELD_STORAGE;
    else if (o == NULL) missing = VHD_FIXED_WRITER_FIELD_OPTIONS;
    else if (output == NULL) missing = VHD_FIXED_WRITER_FIELD_OUTPUT;
    else if (*output != NULL) missing = VHD_FIXED_WRITER_FIELD_OUTPUT;
    else if (o->allocator.allocate == NULL || o->allocator.deallocate == NULL)
        missing = VHD_FIXED_WRITER_FIELD_ALLOCATOR;
    if (missing != VHD_FIXED_WRITER_FIELD_NONE) {
        reject(&r, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_ARGUMENT, missing);
        return r;
    }
    r.accepted_flush_scope = o->accepted_flush_scope;
    if (o->max_virtual_size == 0) missing = VHD_FIXED_WRITER_FIELD_MAX_VIRTUAL_SIZE;
    else if (o->max_writer_bytes == 0) missing = VHD_FIXED_WRITER_FIELD_MAX_WRITER_BYTES;
    else if (o->max_request_bytes == 0) missing = VHD_FIXED_WRITER_FIELD_MAX_REQUEST_BYTES;
    else if (o->accepted_flush_scope != VHD_FLUSH_VOLATILE &&
             o->accepted_flush_scope != VHD_FLUSH_HOST) missing = VHD_FIXED_WRITER_FIELD_FLUSH_SCOPE;
    if (missing != VHD_FIXED_WRITER_FIELD_NONE) {
        reject(&r, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_ARGUMENT, missing);
        return r;
    }
    if (o->mutation_authorized != 1 || o->relationships_safe != 1) {
        reject(&r, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_OWNER_AUTHORIZATION,
            o->mutation_authorized != 1 ? VHD_FIXED_WRITER_FIELD_MUTATION_AUTHORIZED :
                                         VHD_FIXED_WRITER_FIELD_RELATIONSHIPS_SAFE);
        return r;
    }
    r.stage = VHD_FIXED_WRITER_STAGE_STORAGE;
    status = vhd_storage_validate(s);
    if (status != VHD_OK) {
        reject(&r, status, VHD_FIXED_WRITER_CHECK_STORAGE, VHD_FIXED_WRITER_FIELD_NONE);
        return r;
    }
    r.advertised_flush_scope = s->flush_scope;
    if ((s->flags & VHD_STORAGE_WRITABLE) == 0) {
        reject(&r, VHD_READ_ONLY, VHD_FIXED_WRITER_CHECK_STORAGE, VHD_FIXED_WRITER_FIELD_NONE);
        return r;
    }
    if (o->storage_contract != VHD_FIXED_WRITER_IN_PLACE_V1) {
        reject(&r, VHD_NOT_SUPPORTED, VHD_FIXED_WRITER_CHECK_STORAGE_CONTRACT,
               VHD_FIXED_WRITER_FIELD_STORAGE_CONTRACT);
        return r;
    }
    if (s->flush == NULL || s->flush_scope != o->accepted_flush_scope) {
        reject(&r, VHD_NOT_SUPPORTED, VHD_FIXED_WRITER_CHECK_FLUSH_SCOPE,
               VHD_FIXED_WRITER_FIELD_FLUSH_SCOPE);
        return r;
    }
    r.stage = VHD_FIXED_WRITER_STAGE_FIXED_ADMISSION;
    fr = vhd_fixed_admit(s, o->max_virtual_size, &info);
    r.fixed_check = fr.check;
    if (fr.status != VHD_OK) {
        if (fr.status == VHD_INVALID_BACKEND) {
            r.underlying.status = fr.status;
            violation(&r, VHD_FIXED_WRITER_REASON_CALLBACK_RESULT);
            return r;
        }
        if (fr.check == VHD_FIXED_CHECK_CAPACITY_LIMIT) {
            r.limit = o->max_virtual_size; r.requirement = info.virtual_size;
            reject(&r, VHD_OUT_OF_RANGE, VHD_FIXED_WRITER_CHECK_RESOURCE_LIMIT,
                             VHD_FIXED_WRITER_FIELD_MAX_VIRTUAL_SIZE);
            return r;
        }
        reject(&r, fr.status, VHD_FIXED_WRITER_CHECK_FIXED_ADMISSION,
                         VHD_FIXED_WRITER_FIELD_NONE);
        return r;
    }
    if (info.saved_state != 0) {
        r.observed_saved_state = info.saved_state;
        reject(&r, VHD_NOT_SUPPORTED, VHD_FIXED_WRITER_CHECK_SAVED_STATE,
                         VHD_FIXED_WRITER_FIELD_NONE);
        return r;
    }
    r.stage = VHD_FIXED_WRITER_STAGE_ALLOCATION;
    /* No caller-controlled allocation arithmetic: exactly one sizeof object.
     * sizeof fits size_t and the assertion above proves the uint64_t conversion. */
    if ((uint64_t)sizeof(*w) > o->max_writer_bytes) {
        r.limit = o->max_writer_bytes; r.requirement = sizeof(*w);
        reject(&r, VHD_OUT_OF_RANGE, VHD_FIXED_WRITER_CHECK_RESOURCE_LIMIT,
                         VHD_FIXED_WRITER_FIELD_MAX_WRITER_BYTES);
        return r;
    }
    w = (vhd_fixed_writer *)o->allocator.allocate(o->allocator.context, sizeof(*w));
    if (w == NULL) {
        r.requirement = sizeof(*w);
        reject(&r, VHD_NO_MEMORY, VHD_FIXED_WRITER_CHECK_ALLOCATION,
                         VHD_FIXED_WRITER_FIELD_NONE);
        return r;
    }
    {
        const vhd_fixed_writer_diagnostics empty = { 0 };
        w->diagnostics = empty;
    }
    w->storage = s; w->admitted_storage = *s; w->options = *o; w->info = info;
    w->diagnostics.state = VHD_FIXED_WRITER_READY;
    w->diagnostics.retained_bytes = sizeof(*w);
    w->diagnostics.peak_bytes = sizeof(*w);
    r.stage = VHD_FIXED_WRITER_STAGE_NONE;
    r.state_after = VHD_FIXED_WRITER_READY;
    w->diagnostics.last_operation = r;
    *output = w;
    return r;
}

static void begin(const vhd_fixed_writer *w, vhd_fixed_writer_record *r,
                  vhd_fixed_writer_operation op)
{
    record(r, op, VHD_FIXED_WRITER_STAGE_REQUEST);
    r->state_before = w->diagnostics.state; r->state_after = r->state_before;
    r->accepted_flush_scope = w->options.accepted_flush_scope;
    r->advertised_flush_scope = w->admitted_storage.flush_scope;
}

static vhd_status finish(vhd_fixed_writer *w, vhd_fixed_writer_record *r, int terminal)
{
    if (terminal) {
        r->state_after = VHD_FIXED_WRITER_FAILED;
        if (!w->diagnostics.terminal_present) {
            w->diagnostics.terminal_cause = *r;
            w->diagnostics.terminal_present = 1;
        }
    }
    w->diagnostics.state = r->state_after;
    w->diagnostics.last_operation = *r;
    return r->status;
}

static int failed_gate(vhd_fixed_writer *w, vhd_fixed_writer_record *r)
{
    if (w->diagnostics.state != VHD_FIXED_WRITER_FAILED) return 0;
    reject(r, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_SESSION_FAILED,
                  VHD_FIXED_WRITER_FIELD_NONE);
    (void)finish(w, r, 0);
    return 1;
}

static int storage_unchanged(const vhd_fixed_writer *w)
{
    const vhd_storage *a = w->storage, *b = &w->admitted_storage;
    return vhd_storage_validate(a) == VHD_OK &&
        a->struct_size == b->struct_size && a->abi_version == b->abi_version &&
        a->flags == b->flags && a->flush_scope == b->flush_scope &&
        a->max_transfer == b->max_transfer && a->context == b->context &&
        a->read_at == b->read_at && a->write_at == b->write_at &&
        a->flush == b->flush && a->get_length == b->get_length &&
        a->set_length == b->set_length;
}


vhd_status vhd_fixed_writer_get_info(vhd_fixed_writer *w, vhd_fixed_info *output)
{
    vhd_fixed_writer_record r;
    if (w == NULL) return VHD_INVALID_ARGUMENT;
    begin(w, &r, VHD_FIXED_WRITER_INFO);
    if (failed_gate(w, &r)) return r.status;
    if (output == NULL) {
        reject(&r, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_ARGUMENT,
               VHD_FIXED_WRITER_FIELD_OUTPUT);
        return finish(w, &r, 0);
    }
    *output = w->info;
    return finish(w, &r, 0);
}

static vhd_io_result transfer(vhd_fixed_writer *w, uint64_t offset,
    void *read_buffer, const void *write_buffer, size_t length, int writing)
{
    vhd_io_result out = { VHD_INVALID_ARGUMENT, 0 };
    vhd_fixed_writer_record r;
    size_t remaining = length;
    int terminal = 0;
    if (w == NULL) return out;
    begin(w, &r, writing ? VHD_FIXED_WRITER_WRITE : VHD_FIXED_WRITER_READ);
    r.offset = offset; r.length = length;
    if (failed_gate(w, &r)) return out;
    if (length != 0 && (writing ? write_buffer == NULL : read_buffer == NULL))
        reject(&r, VHD_INVALID_ARGUMENT, VHD_FIXED_WRITER_CHECK_ARGUMENT,
                     VHD_FIXED_WRITER_FIELD_BUFFER);
    else if ((uint64_t)length > UINT64_MAX - offset) {
        reject(&r, VHD_OUT_OF_RANGE, VHD_FIXED_WRITER_CHECK_RANGE, VHD_FIXED_WRITER_FIELD_NONE);
        r.reason = VHD_FIXED_WRITER_REASON_OVERFLOW;
    } else if (writing && (offset > w->info.virtual_size ||
                           (uint64_t)length > w->info.virtual_size - offset)) {
        reject(&r, VHD_OUT_OF_RANGE, VHD_FIXED_WRITER_CHECK_RANGE, VHD_FIXED_WRITER_FIELD_NONE);
        r.reason = VHD_FIXED_WRITER_REASON_EOF;
    } else if ((uint64_t)length > w->options.max_request_bytes) {
        reject(&r, VHD_OUT_OF_RANGE, VHD_FIXED_WRITER_CHECK_RESOURCE_LIMIT,
                     VHD_FIXED_WRITER_FIELD_MAX_REQUEST_BYTES);
        r.limit = w->options.max_request_bytes; r.requirement = length;
    }
    if (r.status != VHD_OK) { out.status = finish(w, &r, 0); return out; }
    if (!storage_unchanged(w)) {
        violation(&r, VHD_FIXED_WRITER_REASON_DESCRIPTOR);
        out.status = finish(w, &r, 1); return out;
    }
    if (!writing) {
        if (offset >= w->info.virtual_size) remaining = 0;
        else if ((uint64_t)remaining > w->info.virtual_size - offset)
            remaining = (size_t)(w->info.virtual_size - offset);
    }
    while (remaining != 0) {
        size_t chunk = remaining;
        vhd_io_result step;
        if (!storage_unchanged(w)) {
            violation(&r, VHD_FIXED_WRITER_REASON_DESCRIPTOR); terminal = 1; break;
        }
        if (chunk > w->admitted_storage.max_transfer) chunk = w->admitted_storage.max_transfer;
        r.stage = VHD_FIXED_WRITER_STAGE_IO;
        r.callback_issued = 1; r.callback_offset = offset + (uint64_t)r.transferred;
        r.callback_length = chunk;
        if (writing) step = vhd_storage_write_at(w->storage, r.callback_offset,
            (const unsigned char *)write_buffer + r.transferred, chunk);
        else step = vhd_storage_read_at(w->storage, r.callback_offset,
            (unsigned char *)read_buffer + r.transferred, chunk);
        r.underlying = step;
        r.transferred += step.transferred;
        remaining -= step.transferred;
        if (step.status == VHD_INVALID_BACKEND) {
            violation(&r, VHD_FIXED_WRITER_REASON_CALLBACK_RESULT); terminal = 1; break;
        }
        if (!storage_unchanged(w)) {
            violation(&r, VHD_FIXED_WRITER_REASON_DESCRIPTOR); terminal = 1; break;
        }
        if (!writing && (step.status == VHD_END_OF_FILE ||
                          (step.status == VHD_OK && step.transferred == 0))) {
            r.underlying.status = VHD_END_OF_FILE;
            violation(&r, VHD_FIXED_WRITER_REASON_PREMATURE_EOF); terminal = 1; break;
        }
        if (step.status != VHD_OK || step.transferred == 0) {
            r.status = step.status == VHD_OK ? VHD_NO_PROGRESS : step.status;
            r.check = writing ? VHD_FIXED_WRITER_CHECK_WRITE : VHD_FIXED_WRITER_CHECK_READ;
            if (writing) {
                terminal = 1;
                r.content_effect = VHD_FIXED_WRITER_CONTENT_IN_RANGE_UNCERTAIN;
                r.persistence = VHD_FIXED_WRITER_PERSISTENCE_INDETERMINATE;
            }
            break;
        }
    }
    if (r.status == VHD_OK && writing && length != 0) {
        r.state_after = VHD_FIXED_WRITER_DIRTY;
        r.content_effect = VHD_FIXED_WRITER_CONTENT_CONFIRMED_PREFIX;
        r.persistence = VHD_FIXED_WRITER_PERSISTENCE_PENDING_FLUSH;
    }
    /* Callback range/result fields describe the failing callback only. */
    if (r.status == VHD_OK) {
        const vhd_io_result empty = { VHD_OK, 0 };
        r.callback_offset = 0; r.callback_length = 0; r.underlying = empty;
    }
    out.transferred = r.transferred;
    out.status = finish(w, &r, terminal);
    return out;
}

vhd_io_result vhd_fixed_writer_read_at(vhd_fixed_writer *w, uint64_t offset,
                                      void *buffer, size_t length)
{ return transfer(w, offset, buffer, NULL, length, 0); }

vhd_io_result vhd_fixed_writer_write_at(vhd_fixed_writer *w, uint64_t offset,
                                       const void *buffer, size_t length)
{ return transfer(w, offset, NULL, buffer, length, 1); }

vhd_status vhd_fixed_writer_flush(vhd_fixed_writer *w)
{
    vhd_fixed_writer_record r;
    if (w == NULL) return VHD_INVALID_ARGUMENT;
    begin(w, &r, VHD_FIXED_WRITER_FLUSH);
    if (failed_gate(w, &r)) return r.status;
    if (!storage_unchanged(w)) {
        violation(&r, VHD_FIXED_WRITER_REASON_DESCRIPTOR);
        return finish(w, &r, 1);
    }
    r.stage = VHD_FIXED_WRITER_STAGE_IO; r.callback_issued = 1;
    r.status = vhd_storage_flush(w->storage); r.underlying.status = r.status;
    if (r.status == VHD_INVALID_BACKEND || !storage_unchanged(w)) {
        violation(&r, r.status == VHD_INVALID_BACKEND ? VHD_FIXED_WRITER_REASON_CALLBACK_RESULT :
                                                       VHD_FIXED_WRITER_REASON_DESCRIPTOR);
        return finish(w, &r, 1);
    }
    if (r.status != VHD_OK) {
        r.check = VHD_FIXED_WRITER_CHECK_FLUSH;
        r.persistence = VHD_FIXED_WRITER_PERSISTENCE_INDETERMINATE;
        return finish(w, &r, 1);
    }
    r.state_after = VHD_FIXED_WRITER_READY;
    r.persistence = VHD_FIXED_WRITER_PERSISTENCE_SELECTED_SCOPE;
    return finish(w, &r, 0);
}

vhd_status vhd_fixed_writer_get_diagnostics(const vhd_fixed_writer *w,
                                           vhd_fixed_writer_diagnostics *output)
{
    if (w == NULL || output == NULL) return VHD_INVALID_ARGUMENT;
    *output = w->diagnostics;
    return VHD_OK;
}

vhd_status vhd_fixed_writer_close(vhd_fixed_writer **owner)
{
    vhd_fixed_writer *w;
    vhd_allocator allocator;
    if (owner == NULL) return VHD_INVALID_ARGUMENT;
    w = *owner;
    if (w == NULL) return VHD_OK;
    allocator = w->options.allocator;
    *owner = NULL;
    allocator.deallocate(allocator.context, w);
    return VHD_OK;
}
