/* Dense CPU tensors: the MIZT layout, its validators, and the SHM_VEC
   stager. DLPack supplies the numeric vocabulary only; no DLPack object
   crosses the binding seam. */

#include <stdint.h>
#include <string.h>

#include "internal.h"

#define MIZT_NDIM_MAX 64u
#define MIZT_CODE_OFF 4u
#define MIZT_BITS_OFF 5u
#define MIZT_LANES_OFF 6u
#define MIZT_DEVICE_TYPE_OFF 8u
#define MIZT_DEVICE_ID_OFF 12u
#define MIZT_NDIM_OFF 16u
#define MIZT_FLAGS_OFF 20u
#define MIZT_DATA_BYTES_OFF 32u
#define MIZT_HOME_OFF 40u
#define MIZT_RESERVED_OFF 41u
#define MIZT_SHAPE_OFF 64u

MIZU_STATIC_ASSERT(MIZT_NDIM_MAX ==
                     sizeof ((mizu_mizt_geom *) 0)->shape /
                       sizeof ((mizu_mizt_geom *) 0)->shape[0] &&
                   MIZT_NDIM_MAX ==
                     sizeof ((mizu_mizt_geom *) 0)->strides /
                       sizeof ((mizu_mizt_geom *) 0)->strides[0],
                   "MIZT geometry holds the maximum dimension count");

typedef struct mizt_calc_s {
  size_t data_offset;
  size_t total;
  int64_t numel;
  int64_t span;
  int contig;
  int64_t contiguous[MIZT_NDIM_MAX];
} mizt_calc;

static int mizt_item_size(uint8_t code, uint8_t bits, size_t *item_size) {
  switch (code) {
  case MIZU_DL_INT:
  case MIZU_DL_UINT:
    if (bits != 8 && bits != 16 && bits != 32 && bits != 64) return 0;
    break;
  case MIZU_DL_FLOAT:
    if (bits != 16 && bits != 32 && bits != 64) return 0;
    break;
  case MIZU_DL_BFLOAT:
    if (bits != 16) return 0;
    break;
  case MIZU_DL_COMPLEX:
    if (bits != 64 && bits != 128) return 0;
    break;
  case MIZU_DL_BOOL:
    if (bits != 8) return 0;
    break;
  default:
    return 0;
  }
  *item_size = bits / 8u;
  return 1;
}

static size_t mizt_desc_size(const mizu_tensor_desc *desc, mizt_calc *calc) {
  size_t item_size;
  if (desc == NULL || desc->lanes != 1 || desc->ndim > MIZT_NDIM_MAX ||
      desc->device_type != MIZU_DL_CPU || desc->device_id != 0 ||
      desc->flags != 0 || desc->home > 2 ||
      (desc->ndim != 0 && desc->shape == NULL) ||
      !mizt_item_size(desc->code, desc->bits, &item_size))
    return 0;

  uint64_t numel = 1;
  calc->contig = 1;
  for (size_t i = desc->ndim; i-- > 0;) {
    const int64_t dim = desc->shape[i];
    if (dim < 0 || (desc->strides != NULL && desc->strides[i] < 0)) return 0;
    calc->contiguous[i] = (int64_t) numel;
    if (desc->strides != NULL && desc->strides[i] != calc->contiguous[i])
      calc->contig = 0;
    if (numel != 0 && (uint64_t) dim > (uint64_t) INT64_MAX / numel) return 0;
    numel *= (uint64_t) dim;
  }
  if (numel > (uint64_t) INT64_MAX / item_size) return 0;

  uint64_t span = 0;
  if (numel != 0) {
    span = 1;
    for (size_t i = 0; i < desc->ndim; i++) {
      const uint64_t extent = (uint64_t) desc->shape[i] - 1;
      const uint64_t stride = (uint64_t) (desc->strides != NULL
                                            ? desc->strides[i]
                                            : calc->contiguous[i]);
      if (extent != 0 && stride > (UINT64_MAX - span) / extent) return 0;
      span += extent * stride;
    }
    if (span > (uint64_t) INT64_MAX / item_size) return 0;
    span *= item_size;
  }
  const size_t array_end = MIZT_SHAPE_OFF + 16u * (size_t) desc->ndim;
  calc->data_offset = (array_end + 63u) & ~(size_t) 63u;
  if (span > SIZE_MAX - calc->data_offset) return 0;
  calc->total = calc->data_offset + (size_t) span;
  calc->numel = (int64_t) numel;
  calc->span = (int64_t) span;
  return calc->total;
}

size_t mizu_mizt_size(const mizu_tensor_desc *desc, int64_t *data_bytes) {
  mizt_calc calc;
  const size_t total = mizt_desc_size(desc, &calc);
  if (total != 0 && data_bytes != NULL) *data_bytes = calc.span;
  return total;
}

static void *mizt_write(unsigned char *base, const mizu_tensor_desc *desc,
                        const mizt_calc *calc) {
  memset(base, 0, calc->data_offset);

  const uint32_t magic = MIZU_MAGIC_TENSOR;
  const uint32_t ndim = desc->ndim;
  memcpy(base, &magic, sizeof magic);
  base[MIZT_CODE_OFF] = desc->code;
  base[MIZT_BITS_OFF] = desc->bits;
  memcpy(base + MIZT_LANES_OFF, &desc->lanes, sizeof desc->lanes);
  memcpy(base + MIZT_DEVICE_TYPE_OFF, &desc->device_type,
         sizeof desc->device_type);
  memcpy(base + MIZT_DEVICE_ID_OFF, &desc->device_id, sizeof desc->device_id);
  memcpy(base + MIZT_NDIM_OFF, &ndim, sizeof ndim);
  memcpy(base + MIZT_FLAGS_OFF, &desc->flags, sizeof desc->flags);
  memcpy(base + MIZT_DATA_BYTES_OFF, &calc->span, sizeof calc->span);
  base[MIZT_HOME_OFF] = desc->home;
  for (uint32_t i = 0; i < desc->ndim; i++) {
    const int64_t stride = desc->strides != NULL ? desc->strides[i]
                                                 : calc->contiguous[i];
    memcpy(base + MIZT_SHAPE_OFF + 8u * (size_t) i, &desc->shape[i], 8);
    memcpy(base + MIZT_SHAPE_OFF + 8u * ((size_t) desc->ndim + i), &stride, 8);
  }
  return base + calc->data_offset;
}

void *mizu_mizt_write(void *dst, const mizu_tensor_desc *desc) {
  mizt_calc calc;
  if (dst == NULL || mizt_desc_size(desc, &calc) == 0) return NULL;
  return mizt_write(dst, desc, &calc);
}

int mizu_mizt_check(const void *base, size_t size, mizu_mizt_geom *out) {
  if (base == NULL || out == NULL || size < MIZU_HEADER_SIZE) return -1;
  const unsigned char *wire = base;
  uint32_t magic;
  memcpy(&magic, wire, sizeof magic);
  if (magic != MIZU_MAGIC_TENSOR) return -1;
  for (size_t i = MIZT_RESERVED_OFF; i < MIZU_HEADER_SIZE; i++)
    if (wire[i] != 0) return -1;

  mizu_mizt_geom geom;
  memset(&geom, 0, sizeof geom);
  mizu_tensor_desc desc;
  memset(&desc, 0, sizeof desc);
  desc.code = wire[MIZT_CODE_OFF];
  desc.bits = wire[MIZT_BITS_OFF];
  memcpy(&desc.lanes, wire + MIZT_LANES_OFF, sizeof desc.lanes);
  memcpy(&desc.device_type, wire + MIZT_DEVICE_TYPE_OFF,
         sizeof desc.device_type);
  memcpy(&desc.device_id, wire + MIZT_DEVICE_ID_OFF, sizeof desc.device_id);
  memcpy(&desc.ndim, wire + MIZT_NDIM_OFF, sizeof desc.ndim);
  memcpy(&desc.flags, wire + MIZT_FLAGS_OFF, sizeof desc.flags);
  int64_t data_bytes;
  memcpy(&data_bytes, wire + MIZT_DATA_BYTES_OFF, sizeof data_bytes);
  desc.home = wire[MIZT_HOME_OFF];
  if (desc.ndim > MIZT_NDIM_MAX) return -1;
  const size_t array_end = MIZT_SHAPE_OFF + 16u * (size_t) desc.ndim;
  if (array_end > size) return -1;
  for (uint32_t i = 0; i < desc.ndim; i++) {
    memcpy(&geom.shape[i], wire + MIZT_SHAPE_OFF + 8u * (size_t) i, 8);
    memcpy(&geom.strides[i], wire + MIZT_SHAPE_OFF + 8u * ((size_t) desc.ndim + i),
           8);
  }
  desc.shape = geom.shape;
  desc.strides = geom.strides;

  mizt_calc calc;
  if (mizt_desc_size(&desc, &calc) == 0 || calc.span != data_bytes ||
      calc.total > size)
    return -1;
  geom.code = desc.code;
  geom.bits = desc.bits;
  geom.lanes = desc.lanes;
  geom.device_type = desc.device_type;
  geom.device_id = desc.device_id;
  geom.ndim = desc.ndim;
  geom.flags = desc.flags;
  geom.home = desc.home;
  geom.contig = (uint8_t) calc.contig;
  geom.data = wire + calc.data_offset;
  geom.numel = calc.numel;
  geom.data_bytes = calc.span;
  geom.total = calc.total;
  *out = geom;
  return 0;
}

int mizu_mizl_tensor(const void *base, size_t size, const mizu_mizl_entry *e,
                     mizu_mizt_geom *out) {
  if (base == NULL || e == NULL || out == NULL ||
      e->sexptype != MIZU_TYPE_TENSOR || e->attrs_size != 0 ||
      e->data_offset < 0 || (e->data_offset & 63) != 0 || e->data_size < 0 ||
      (uint64_t) e->data_offset > (uint64_t) size ||
      (uint64_t) e->data_size > (uint64_t) size - (uint64_t) e->data_offset)
    return -1;
  mizu_mizt_geom geom;
  if (mizu_mizt_check((const unsigned char *) base + e->data_offset,
                      (size_t) e->data_size, &geom) != 0 ||
      geom.total != (size_t) e->data_size || geom.numel != e->length)
    return -1;
  *out = geom;
  return 0;
}

mizu_status mizu_tensor_begin(mizu_handle *h, const mizu_tensor_desc *desc,
                              uint32_t peer_caps, mizu_slot_hdr *hdr,
                              unsigned char *payload, mizu_shm **shm,
                              void **data) {
  *shm = NULL;
  *data = NULL;
  if ((peer_caps & MIZU_CAP_MIZT) == 0) {
    mizu_err_record(h, MIZU_ERRCAT_OTHER, "the peer lacks the tensor capability");
    return MIZU_ERR;
  }
  if (mizu_handle_churn(h)) {
    mizu_err_record(h, MIZU_ERRCAT_OTHER, "the spill churn signal is raised");
    return MIZU_ERR;
  }
  mizt_calc calc;
  if (mizt_desc_size(desc, &calc) == 0) {
    mizu_err_record(h, MIZU_ERRCAT_OTHER, "invalid tensor descriptor");
    return MIZU_ERR;
  }
  mizu_stage_reap(h);
  mizu_shm *region;
  if (mizu_stage_spill_get_zc(h, calc.total, &region) != MIZU_OK)
    return MIZU_ERR;
  *data = mizt_write(region->addr, desc, &calc);
  hdr->kind = MIZU_KIND_SHM_VEC;
  hdr->len = (uint32_t) region->name_len;
  hdr->aux = mizu_aux_shm_vec(MIZU_TYPE_TENSOR, (uint64_t) calc.total);
  memcpy(payload, region->name, region->name_len);
  *shm = region;
  return MIZU_OK;
}
