/* ext.c — the exported (extern) half of mizu_ext.h's dual-form accessors.

   The bodies are the same offset math over the same macros — the macros,
   not the bodies, are the one definition.

   The amalgamation excludes this file: folding it into the single mizu.c
   TU would redefine the inlines it already carries. FFI consumers of
   the shared library get these symbols; C consumers of the amalgamation
   get the inlines from mizu_ext.h. */

#define MIZU_EXT_NO_INLINES
#include "mizu_ext.h"

uint32_t mizu_parker_snapshot(const mizu_parker *pk) {
  return atomic_load_explicit(pk->epoch, memory_order_acquire);
}

MIZU_ATOMIC(uint32_t) *mizu_zc_rc(void *base) {
  return (MIZU_ATOMIC(uint32_t) *) ((unsigned char *) base +
                                   MIZU_ZC_REFCOUNT_OFF);
}

MIZU_ATOMIC(uint32_t) *mizu_zc_flags_(void *base) {
  return (MIZU_ATOMIC(uint32_t) *) ((unsigned char *) base +
                                   MIZU_ZC_FLAGS_OFF);
}

double mizu_timeout_ms(double seconds) {
  return mizu_ext_timeout_ms_impl(seconds);
}

void *mizu_stage_bytes(mizu_handle *h, size_t n, mizu_slot_hdr *hdr,
                      uint8_t *payload, uint32_t inline_max) {
  if (n != 0 && n <= (size_t) inline_max) {
    hdr->kind = MIZU_KIND_INLINE;
    hdr->len = (uint32_t) n;
    hdr->aux = 0;
    return payload;
  }
  return mizu_stage_bytes_spill(h, n, hdr, payload, inline_max);
}

void *mizu_stage_raw(mizu_handle *h, uint64_t n, int wire_type,
                    mizu_slot_hdr *hdr, uint8_t *payload,
                    uint32_t inline_max) {
  if (n <= (uint64_t) inline_max) {
    hdr->kind = MIZU_KIND_RAWVEC;
    hdr->len = (uint32_t) n;
    hdr->aux = (uint64_t) (uint32_t) wire_type;
    return payload;
  }
  return mizu_stage_raw_spill(h, n, wire_type, hdr, payload, inline_max);
}

void mizu_store_na_real(void *dst) {
  const uint64_t bits = MIZU_NA_REAL_BITS;
  memcpy(dst, &bits, 8);
}

uint64_t mizu_aux_rawspill_pool(int type, uint32_t name_len) {
  return MIZU_AUX_PACK(type, name_len);
}

uint64_t mizu_aux_shm_vec(int type, uint64_t total) {
  return MIZU_AUX_PACK(type, total);
}

int mizu_aux_type(uint64_t aux) {
  return (int) (aux & MIZU_AUX_TYPE_MASK);
}

uint64_t mizu_aux_hi(uint64_t aux) {
  return aux >> MIZU_AUX_HI_SHIFT;
}

void mizu_mizh_write(void *base, int wire_type, int64_t n_elems) {
  const uint32_t magic = MIZU_MAGIC_VEC;
  const int32_t t32 = wire_type;
  const int64_t zero64 = 0;
  memcpy(base, &magic, 4);
  memcpy((unsigned char *) base + 4, &t32, 4);
  memcpy((unsigned char *) base + 8, &n_elems, 8);
  memcpy((unsigned char *) base + 16, &zero64, 8);
  memset((unsigned char *) base + MIZU_ZC_REFCOUNT_OFF, 0,
         MIZU_HEADER_SIZE - MIZU_ZC_REFCOUNT_OFF);
}

int mizu_mizh_check(const void *base, size_t size,
                   int *wire_type, int64_t *n_elems, int64_t valid[2]) {
  return mizu_ext_mizh_check_impl(base, size, wire_type, n_elems, valid);
}

void mizu_mizh_validity_set(void *base, int64_t off, int64_t count) {
  memcpy((unsigned char *) base + MIZU_HDR_VALID_OFF, &off, 8);
  memcpy((unsigned char *) base + MIZU_HDR_VALID_COUNT, &count, 8);
}

mizu_mizs_geom mizu_mizs_geometry(int64_t n) {
  return mizu_ext_mizs_geometry_impl(n);
}

int mizu_mizs_check(const void *base, size_t size, int64_t *n,
                   int64_t *str_size, int64_t *attrs_size) {
  return mizu_ext_mizs_check_impl(base, size, n, str_size, attrs_size);
}

int mizu_mizl_check(const void *base, size_t size, int64_t *n,
                   int64_t *attrs_off, int64_t *attrs_size,
                   int64_t valid[2]) {
  return mizu_ext_mizl_check_impl(base, size, n, attrs_off, attrs_size,
                                 valid);
}

int mizu_mizl_elem(const void *base, size_t size, int64_t i,
                  mizu_mizl_entry *elem) {
  return mizu_ext_mizl_elem_impl(base, size, i, elem);
}

uint64_t mizu_na_build(int type, uint8_t *bitmap, const void *src,
                      uint64_t n, uint64_t bit_off) {
  return mizu_ext_na_build_impl(type, bitmap, src, n, bit_off);
}

uint64_t mizu_na_apply(int type, void *dst, const void *src,
                      const uint8_t *bitmap, uint64_t n) {
  return mizu_ext_na_apply_impl(type, dst, src, bitmap, n);
}

int mizu_ix_utf8_valid(const void *s, size_t n) {
  return mizu_ext_ix_utf8_valid_impl(s, n);
}

int mizu_ix_tag_of(int wire_type) {
  return mizu_ext_ix_tag_of_impl(wire_type);
}

int mizu_ix_attr_reserved(const char *key, size_t len) {
  return mizu_ext_ix_attr_reserved_impl(key, len);
}

size_t mizu_ix_put_header(unsigned char *dst) {
  return mizu_ext_ix_put_header_impl(dst);
}

size_t mizu_ix_put_nil(unsigned char *dst) {
  return mizu_ext_ix_put_nil_impl(dst);
}

size_t mizu_ix_put_lgl(unsigned char *dst, int value) {
  return mizu_ext_ix_put_lgl_impl(dst, value);
}

size_t mizu_ix_put_int(unsigned char *dst, int64_t value) {
  return mizu_ext_ix_put_int_impl(dst, value);
}

size_t mizu_ix_put_real(unsigned char *dst, double value) {
  return mizu_ext_ix_put_real_impl(dst, value);
}

size_t mizu_ix_put_cplx(unsigned char *dst, double re, double im) {
  return mizu_ext_ix_put_cplx_impl(dst, re, im);
}

size_t mizu_ix_put_str(unsigned char *dst, const void *s, int32_t len) {
  return mizu_ext_ix_put_str_impl(dst, s, len);
}

size_t mizu_ix_put_bytes(unsigned char *dst, const void *data,
                        uint64_t count) {
  return mizu_ext_ix_put_bytes_impl(dst, data, count);
}

size_t mizu_ix_put_vec(unsigned char *dst, int wire_type, const void *data,
                      uint64_t count) {
  return mizu_ext_ix_put_vec_impl(dst, wire_type, data, count);
}

size_t mizu_ix_put_strv_begin(unsigned char *dst, uint64_t count) {
  return mizu_ext_ix_put_strv_begin_impl(dst, count);
}

size_t mizu_ix_put_strelt(unsigned char *dst, const void *s, int32_t len) {
  return mizu_ext_ix_put_strelt_impl(dst, s, len);
}

size_t mizu_ix_put_list_begin(unsigned char *dst, uint64_t count) {
  return mizu_ext_ix_put_list_begin_impl(dst, count);
}

size_t mizu_ix_put_dict_begin(unsigned char *dst, uint64_t count) {
  return mizu_ext_ix_put_dict_begin_impl(dst, count);
}

size_t mizu_ix_put_key(unsigned char *dst, const void *s, uint32_t len) {
  return mizu_ext_ix_put_key_impl(dst, s, len);
}

size_t mizu_ix_put_attr(unsigned char *dst) {
  return mizu_ext_ix_put_attr_impl(dst);
}

size_t mizu_ix_put_err(unsigned char *dst, int has_index, uint64_t index,
                      const void *type, uint32_t type_len,
                      const void *message, uint32_t message_len,
                      const void *detail, uint32_t detail_len) {
  return mizu_ext_ix_put_err_impl(dst, has_index, index, type, type_len,
                                 message, message_len, detail, detail_len);
}

size_t mizu_ix_put_task(unsigned char *dst, int target, int kind,
                       uint64_t ident) {
  return mizu_ext_ix_put_task_impl(dst, target, kind, ident);
}

int64_t mizu_ix_runner_gen_pack(uint32_t ordinal, uint32_t generation) {
  return mizu_ext_ix_runner_gen_pack_impl(ordinal, generation);
}

void mizu_ix_runner_gen_unpack(int64_t word, uint32_t *ordinal,
                              uint32_t *generation) {
  mizu_ext_ix_runner_gen_unpack_impl(word, ordinal, generation);
}

size_t mizu_ix_put_ref(unsigned char *dst, const void *name,
                      uint32_t name_len) {
  return mizu_ext_ix_put_ref_impl(dst, name, name_len);
}

size_t mizu_ix_write_err(unsigned char *dst, uint32_t inline_max,
                         const void *type, size_t type_n,
                         const void *msg, size_t msg_n,
                         const void *detail, size_t detail_n,
                         int has_index, uint64_t index) {
  return mizu_ext_ix_write_err_impl(dst, inline_max, type, type_n, msg,
                                    msg_n, detail, detail_n, has_index,
                                    index);
}

int mizu_arrow_valid(const ArrowArray *arr, int64_t k) {
  return mizu_ext_arrow_valid_impl(arr, k);
}

int mizu_arrow_str_at(const ArrowArray *arr, int64_t k, int form,
                      const uint8_t **ptr, int32_t *len) {
  return mizu_ext_arrow_str_at_impl(arr, k, form, ptr, len);
}
