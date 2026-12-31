#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mizu_ext.h"

/* v0.1.0 baseline reconstruction: these aliases name literals and layout
   formulas already present in that tag; mizu_entity reconstructs its fixed
   64-byte region block from MIZU_ENTITY_* and MIZU_ENTITY_OFFSET. */
#if MIZU_VERSION_MAJOR == 0 && MIZU_VERSION_MINOR == 1
typedef struct mizu_entity_s {
  MIZU_ATOMIC(uint32_t) epoch;
  MIZU_ATOMIC(uint32_t) parked;
  MIZU_ATOMIC(uint32_t) reg;
  uint32_t pad0;
  MIZU_ATOMIC(uint64_t) ident;
  uint8_t pad1[40];
} mizu_entity;
#define MIZU_CLOSED_HOST 1u
#define MIZU_CLOSED_PEER 2u
#define MIZU_CLOSED_BOTH 3u
#define MIZU_NA_REAL_R_BITS 0x7FF00000000007A2ULL
#define MIZU_HDR_FLAGS_ALL MIZU_HDR_FLAG_S4
#define MIZU_VALID_ABSENT 0
#define MIZU_VALID_NA_FREE (-1)
#define MIZU_MIZL_TAG_REMOTE 33
#define MIZU_REF_ID_MAX 255
#define MIZU_MAX_SUBMITTERS 64
#define MIZU_RS_STATE_BITS 4
#define MIZU_RS_WK_BITS 7
#define MIZU_TASK_RS_BITS (64 - MIZU_TASK_SEQ_BITS)
#define MIZU_RS_SLOTS_MAX (UINT32_C(1) << MIZU_TASK_RS_BITS)
#define MIZU_POOL_SLOT_MIN 128u
#define MIZU_MIZH_TYPE_OFF ((size_t) 4)
#define MIZU_MIZH_COUNT_OFF ((size_t) 8)
#define MIZU_MIZH_ATTRS_OFF ((size_t) 16)
#define MIZU_MIZS_ATTRS_OFF ((size_t) 4)
#define MIZU_MIZS_COUNT_OFF ((size_t) 8)
#define MIZU_MIZS_STR_SIZE_OFF ((size_t) 16)
#define MIZU_MIZL_COUNT_OFF ((size_t) 4)
#define MIZU_MIZL_ATTRS_OFF ((size_t) 8)
#define MIZU_MIZL_ATTRS_SIZE_OFF ((size_t) 16)
#define MIZU_MIZL_ENTRY_SIZE ((size_t) 32)
#define MIZU_MIZL_DATA_OFFSET_OFF ((size_t) 0)
#define MIZU_MIZL_DATA_SIZE_OFF ((size_t) 8)
#define MIZU_MIZL_SEXPTYPE_OFF ((size_t) 16)
#define MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF ((size_t) 20)
#define MIZU_MIZL_LENGTH_OFF ((size_t) 24)
#define MIZU_MIZL_ENTRY_OFF(i) \
  (MIZU_HEADER_SIZE + MIZU_MIZL_ENTRY_SIZE * (size_t) (i))
#define MIZU_MIZS_OFFSETS_OFF(n) \
  ((int64_t) MIZU_ALIGN64(((uint64_t) (n) + 7) / 8))
#define MIZU_MIZS_ENCODING_OFF(n) \
  (MIZU_MIZS_OFFSETS_OFF(n) + \
   (int64_t) MIZU_ALIGN64(8 * ((uint64_t) (n) + 1)))
#define MIZU_MIZS_DATA_OFF(n) \
  (MIZU_MIZS_ENCODING_OFF(n) + (int64_t) MIZU_ALIGN64((uint64_t) (n)))
#define MIZU_AUX_HI_SHIFT 8
#define MIZU_AUX_TYPE_MASK ((UINT64_C(1) << MIZU_AUX_HI_SHIFT) - 1)
#define MIZU_MORSEL_STATE_BITS 2
#define MIZU_MORSEL_STATE_MASK ((UINT32_C(1) << MIZU_MORSEL_STATE_BITS) - 1)
#define MIZU_MORSEL_WORD(gen, state) \
  ((uint32_t) ((uint32_t) (gen) << MIZU_MORSEL_STATE_BITS | \
               (uint32_t) (state)))
#define MIZU_IX_TAG8_SIZE 9u
#define MIZU_IX_LGL_NA 2
#define MIZU_IX_TASK_OFF_TAG 2u
#define MIZU_IX_TASK_OFF_TARGET 3u
#define MIZU_IX_TASK_OFF_KIND 4u
#define MIZU_IX_TASK_NAME 0
#define MIZU_IX_TASK_SOURCE 1
#define MIZU_IX_TASK_RUNNER 2
#define MIZU_IX_TASK_KIND_N 3
#define MIZU_IX_RUNNER_GEN_SHIFT 32
#define MIZU_IX_ERR_HAS_INDEX 1u
#endif

#define STRUCT(type) printf("struct " #type " %zu\n", sizeof(type))
#define STRUCT_PREFIX(type, member) \
  printf("struct " #type " %zu\n", offsetof(type, member))
#define FIELD(type, member) \
  printf("field " #type "." #member " %zu\n", offsetof(type, member))
#define UINT(name) \
  printf("constant " #name " %" PRIuMAX "\n", (uintmax_t) (name))
#define SINT(name) \
  printf("constant " #name " %" PRIiMAX "\n", (intmax_t) (name))
#define HEX(name) \
  printf("constant " #name " 0x%" PRIxMAX "\n", (uintmax_t) (name))
#define ENUM(name) \
  printf("enum " #name " %" PRIuMAX "\n", (uintmax_t) (name))
#define GEOMETRY(name, value) \
  printf("geometry " name " %" PRIuMAX "\n", (uintmax_t) (value))
#define STRING(name) printf("string " #name " \"%s\"\n", name)
#define MIZS_GEOMETRY(n) \
  do { \
    GEOMETRY("MIZU_MIZS_OFFSETS_OFF(" #n ")", MIZU_MIZS_OFFSETS_OFF(n)); \
    GEOMETRY("MIZU_MIZS_ENCODING_OFF(" #n ")", MIZU_MIZS_ENCODING_OFF(n)); \
    GEOMETRY("MIZU_MIZS_DATA_OFF(" #n ")", MIZU_MIZS_DATA_OFF(n)); \
  } while (0)

static int manifest_compare(const char *left_path, const char *right_path) {
  FILE *left = fopen(left_path, "rb");
  if (left == NULL) {
    perror(left_path);
    return 2;
  }
  FILE *right = fopen(right_path, "rb");
  if (right == NULL) {
    perror(right_path);
    fclose(left);
    return 2;
  }
  int result = 0;
  for (;;) {
    const int l = fgetc(left), r = fgetc(right);
    if (l != r) {
      result = 1;
      break;
    }
    if (l == EOF) break;
  }
  if (result == 1)
    fprintf(stderr, "ABI manifests differ: %s %s\n", left_path, right_path);
  else if (ferror(left) || ferror(right)) {
    fprintf(stderr, "failed to read ABI manifests\n");
    result = 2;
  }
  if (fclose(left) != 0 && result == 0) result = 2;
  if (fclose(right) != 0 && result == 0) result = 2;
  return result;
}

int main(int argc, char **argv) {
  if (argc == 4 && strcmp(argv[1], "--compare") == 0)
    return manifest_compare(argv[2], argv[3]);
  if (argc != 1) {
    fprintf(stderr, "usage: %s [--compare LEFT RIGHT]\n", argv[0]);
    return 2;
  }
  printf("# libmizu wire ABI manifest\n");
  printf("release v%u.%u.%u\n", MIZU_VERSION_MAJOR, MIZU_VERSION_MINOR,
         MIZU_VERSION_PATCH);
  printf("abi %" PRIuMAX "\n", (uintmax_t) MIZU_ABI_VERSION);

  STRUCT(mizu_preamble);
  FIELD(mizu_preamble, magic);
  FIELD(mizu_preamble, version);
  FIELD(mizu_preamble, cap);
  FIELD(mizu_preamble, slot);
  FIELD(mizu_preamble, host_pid);
  FIELD(mizu_preamble, arena_size);
  FIELD(mizu_preamble, drop_offset);
  FIELD(mizu_preamble, drop_size);
  FIELD(mizu_preamble, livedir_offset);
  FIELD(mizu_preamble, livedir_size);
  STRUCT(mizu_entity);
  FIELD(mizu_entity, epoch);
  FIELD(mizu_entity, parked);
  FIELD(mizu_entity, reg);
  FIELD(mizu_entity, pad0);
  FIELD(mizu_entity, ident);
  FIELD(mizu_entity, pad1);
  STRUCT(mizu_slot_hdr);
  FIELD(mizu_slot_hdr, kind);
  FIELD(mizu_slot_hdr, len);
  FIELD(mizu_slot_hdr, aux);
  STRUCT(mizu_shm);
  FIELD(mizu_shm, addr);
  FIELD(mizu_shm, size);
  FIELD(mizu_shm, name);
  FIELD(mizu_shm, name_len);
  FIELD(mizu_shm, pid);
  FIELD(mizu_shm, collapsed);
  FIELD(mizu_shm, view_rw);
  FIELD(mizu_shm, refs);
  STRUCT(mizu_pool_hdr);
  FIELD(mizu_pool_hdr, magic);
  FIELD(mizu_pool_hdr, version);
  FIELD(mizu_pool_hdr, max_workers);
  FIELD(mizu_pool_hdr, max_submitters);
  FIELD(mizu_pool_hdr, inj_cap);
  FIELD(mizu_pool_hdr, deque_cap);
  FIELD(mizu_pool_hdr, result_slots);
  FIELD(mizu_pool_hdr, slot);
  FIELD(mizu_pool_hdr, owner_pid);
  FIELD(mizu_pool_hdr, livedir_offset);
  FIELD(mizu_pool_hdr, livedir_size);
  FIELD(mizu_pool_hdr, worker_ident);
  STRUCT(mizu_wk_slot);
  FIELD(mizu_wk_slot, status);
  FIELD(mizu_wk_slot, id);
  FIELD(mizu_wk_slot, pid);
  FIELD(mizu_wk_slot, park_state);
  FIELD(mizu_wk_slot, park_epoch);
  FIELD(mizu_wk_slot, deque_buf_off);
  FIELD(mizu_wk_slot, deque_cap);
  FIELD(mizu_wk_slot, in_flight_rs);
  FIELD(mizu_wk_slot, in_flight_seq);
  FIELD(mizu_wk_slot, deque_bottom);
  FIELD(mizu_wk_slot, retire);
  FIELD(mizu_wk_slot, pad0);
  FIELD(mizu_wk_slot, pad1);
  FIELD(mizu_wk_slot, deque_top);
  FIELD(mizu_wk_slot, live_dev);
  FIELD(mizu_wk_slot, live_ino);
  FIELD(mizu_wk_slot, stat_tasks);
  FIELD(mizu_wk_slot, stat_steals);
  FIELD(mizu_wk_slot, stat_inj);
  FIELD(mizu_wk_slot, stat_parks);
  FIELD(mizu_wk_slot, stat_helps);
  FIELD(mizu_wk_slot, pad2);
  STRUCT(mizu_sub_slot);
  FIELD(mizu_sub_slot, status);
  FIELD(mizu_sub_slot, park_epoch);
  FIELD(mizu_sub_slot, pid);
  FIELD(mizu_sub_slot, rs_start);
  FIELD(mizu_sub_slot, rs_count);
  FIELD(mizu_sub_slot, live_dev);
  FIELD(mizu_sub_slot, live_ino);
  FIELD(mizu_sub_slot, stat_spills);
  FIELD(mizu_sub_slot, stat_spill_reuse);
  FIELD(mizu_sub_slot, notify);
  FIELD(mizu_sub_slot, pad);
  STRUCT(mizu_rs_hdr);
  FIELD(mizu_rs_hdr, state);
  FIELD(mizu_rs_hdr, waiter_slot);
  FIELD(mizu_rs_hdr, pad0);
  FIELD(mizu_rs_hdr, claimant_pid);
  FIELD(mizu_rs_hdr, ph);
  STRUCT(mizu_entry_hdr);
  FIELD(mizu_entry_hdr, task_id);
  FIELD(mizu_entry_hdr, rs_seq);
  FIELD(mizu_entry_hdr, rs_index);
  FIELD(mizu_entry_hdr, submitter_slot);
  FIELD(mizu_entry_hdr, flags);
  FIELD(mizu_entry_hdr, ph);
  STRUCT(mizu_morsel_hdr);
  FIELD(mizu_morsel_hdr, magic);
  FIELD(mizu_morsel_hdr, version);
  FIELD(mizu_morsel_hdr, flags);
  FIELD(mizu_morsel_hdr, x_kind);
  FIELD(mizu_morsel_hdr, x_type);
  FIELD(mizu_morsel_hdr, out_type);
  FIELD(mizu_morsel_hdr, out_elt);
  FIELD(mizu_morsel_hdr, claim_n);
  FIELD(mizu_morsel_hdr, n);
  FIELD(mizu_morsel_hdr, desc_off);
  FIELD(mizu_morsel_hdr, desc_len);
  FIELD(mizu_morsel_hdr, x_off);
  FIELD(mizu_morsel_hdr, x_len);
  FIELD(mizu_morsel_hdr, out_off);
  FIELD(mizu_morsel_hdr, out_m);
  FIELD(mizu_morsel_hdr, morsel_size);
  FIELD(mizu_morsel_hdr, n_morsels);
  FIELD(mizu_morsel_hdr, state_off);
  FIELD(mizu_morsel_hdr, pad);
  STRUCT_PREFIX(mizu_mizl_entry, valid);
  FIELD(mizu_mizl_entry, data_offset);
  FIELD(mizu_mizl_entry, data_size);
  FIELD(mizu_mizl_entry, sexptype);
  FIELD(mizu_mizl_entry, attrs_size);
  FIELD(mizu_mizl_entry, length);

  HEX(MIZU_MAGIC);
  HEX(MIZU_DROP_R);
  HEX(MIZU_DROP_SOURCE);
  UINT(MIZU_DROP_MAX);
  UINT(MIZU_FIXED_LAYOUT_SIZE);
  UINT(MIZU_OFF_READY);
  UINT(MIZU_OFF_CLOSED);
  UINT(MIZU_CLOSED_HOST);
  UINT(MIZU_CLOSED_PEER);
  UINT(MIZU_CLOSED_BOTH);
  UINT(MIZU_OFF_PEER_PID);
  UINT(MIZU_OFF_FLAGS);
  UINT(MIZU_FLAG_SPIN);
  UINT(MIZU_ENTITY_EPOCH);
  UINT(MIZU_ENTITY_PARKED);
  UINT(MIZU_ENTITY_REG);
  UINT(MIZU_ENTITY_IDENT);
  UINT(MIZU_WAIT_PARKED);
  UINT(MIZU_WAIT_NOTIFY);
  UINT(MIZU_OFF_HP_TAIL);
  UINT(MIZU_OFF_PH_HEAD);
  UINT(MIZU_OFF_PH_TAIL);
  UINT(MIZU_OFF_HP_HEAD);
  GEOMETRY("MIZU_ENTITY_OFFSET(MIZU_ENTITY_HOST)",
           MIZU_ENTITY_OFFSET(MIZU_ENTITY_HOST));
  GEOMETRY("MIZU_ENTITY_OFFSET(MIZU_ENTITY_PEER)",
           MIZU_ENTITY_OFFSET(MIZU_ENTITY_PEER));
  HEX(MIZU_AUX_F_KEEPERLESS);
  HEX(MIZU_STR1_NA);
  SINT(MIZU_NA_INT32);
  SINT(MIZU_NA_INT64);
  HEX(MIZU_NA_REAL_R_BITS);
  HEX(MIZU_NA_REAL_BITS);
  UINT(MIZU_ZC_REFCOUNT_OFF);
  UINT(MIZU_ZC_FLAGS_OFF);
  UINT(MIZU_ZC_FLAG_REFHELD);
  UINT(MIZU_HDR_FLAGS_OFF);
  UINT(MIZU_HDR_FLAG_S4);
  UINT(MIZU_HDR_FLAG_MIZL_TABLE);
  UINT(MIZU_HDR_FLAGS_ALL);
  UINT(MIZU_HDR_VALID_OFF);
  UINT(MIZU_HDR_VALID_COUNT);
  UINT(MIZU_MIZL_TABLE_OFF);
  UINT(MIZU_MIZL_TABLE_PREFIX_SIZE);
  SINT(MIZU_VALID_ABSENT);
  SINT(MIZU_VALID_NA_FREE);
  HEX(MIZU_MIZL_S4);
  UINT(MIZU_MIZL_TAG_REMOTE);
  UINT(MIZU_REF_ID_MAX);
  HEX(MIZU_MAGIC_VEC);
  HEX(MIZU_MAGIC_STR);
  HEX(MIZU_MAGIC_LIST);
  HEX(MIZU_MAGIC_TENSOR);
  UINT(MIZU_HEADER_SIZE);
  UINT(MIZU_NAME_MAX);
  HEX(MIZU_POOL_MAGIC);
  UINT(MIZU_MAX_WORKERS);
  UINT(MIZU_MAX_SUBMITTERS);
  HEX(MIZU_WS_NOTIFY);
  UINT(MIZU_RS_STATE_BITS);
  UINT(MIZU_RS_WK_BITS);
  HEX(MIZU_RS_STATE_MASK);
  UINT(MIZU_RS_WK_SHIFT);
  HEX(MIZU_RS_WK_MASK);
  UINT(MIZU_RS_SEQ_SHIFT);
  UINT(MIZU_ENTRY_RUNNER);
  UINT(MIZU_INJ_META_SIZE);
  UINT(MIZU_INJ_TAIL_OFF);
  UINT(MIZU_INJ_HEAD_OFF);
  UINT(MIZU_TIER_SIZE);
  UINT(MIZU_TIER_READY_OFF);
  UINT(MIZU_TIER_FULL_OFF);
  UINT(MIZU_CTRL_SIZE);
  UINT(MIZU_CTRL_SHUTDOWN_OFF);
  UINT(MIZU_CTRL_PARKED_OFF);
  UINT(MIZU_CTRL_HELP_OFF);
  UINT(MIZU_POOL_SLOT_MIN);
  UINT(MIZU_TASK_SEQ_BITS);
  UINT(MIZU_TASK_RS_BITS);
  HEX(MIZU_TASK_SEQ_MAX);
  UINT(MIZU_RS_SLOTS_MAX);

  HEX(MIZU_CODEC_MAGIC);
  HEX(MIZU_PYMIZU_CODEC_MAGIC);
  HEX(MIZU_PYMIZU_BUNDLE_MAGIC);
  HEX(MIZU_PYMIZU_PICKLE_MAGIC);
  HEX(MIZU_INTEROP_MAGIC);
  GEOMETRY("MIZU_IDENT(MIZU_LANG_R,MIZU_CAP_MIZS|MIZU_CAP_ATTRS)",
           MIZU_IDENT(MIZU_LANG_R, MIZU_CAP_MIZS | MIZU_CAP_ATTRS));
  UINT(MIZU_IX_VERSION);
  UINT(MIZU_IX_DEPTH_MAX);
  UINT(MIZU_IX_TAG8_SIZE);
  UINT(MIZU_IX_LGL_NA);
  UINT(MIZU_IX_TASK_OFF_TAG);
  UINT(MIZU_IX_TASK_OFF_TARGET);
  UINT(MIZU_IX_TASK_OFF_KIND);
  UINT(MIZU_IX_TASK_NAME);
  UINT(MIZU_IX_TASK_SOURCE);
  UINT(MIZU_IX_TASK_RUNNER);
  UINT(MIZU_IX_TASK_KIND_N);
  UINT(MIZU_IX_RUNNER_GEN_SHIFT);
  UINT(MIZU_IX_ERR_HAS_INDEX);
  UINT(MIZU_IX_ERR_OVERHEAD);
  UINT(MIZU_IX_ERR_TYPE_SHARE);

  UINT(MIZU_MIZH_TYPE_OFF);
  UINT(MIZU_MIZH_COUNT_OFF);
  UINT(MIZU_MIZH_ATTRS_OFF);
  UINT(MIZU_MIZS_ATTRS_OFF);
  UINT(MIZU_MIZS_COUNT_OFF);
  UINT(MIZU_MIZS_STR_SIZE_OFF);
  UINT(MIZU_MIZL_COUNT_OFF);
  UINT(MIZU_MIZL_ATTRS_OFF);
  UINT(MIZU_MIZL_ATTRS_SIZE_OFF);
  UINT(MIZU_MIZL_ENTRY_SIZE);
  UINT(MIZU_MIZL_DATA_OFFSET_OFF);
  UINT(MIZU_MIZL_DATA_SIZE_OFF);
  UINT(MIZU_MIZL_SEXPTYPE_OFF);
  UINT(MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF);
  UINT(MIZU_MIZL_LENGTH_OFF);
  GEOMETRY("MIZU_MIZL_ENTRY_OFF(0)", MIZU_MIZL_ENTRY_OFF(0));
  GEOMETRY("MIZU_MIZL_ENTRY_OFF(1)", MIZU_MIZL_ENTRY_OFF(1));
  MIZS_GEOMETRY(0);
  MIZS_GEOMETRY(1);
  MIZS_GEOMETRY(2);
  MIZS_GEOMETRY(7);
  MIZS_GEOMETRY(8);
  MIZS_GEOMETRY(9);
  MIZS_GEOMETRY(63);
  MIZS_GEOMETRY(64);
  MIZS_GEOMETRY(65);
  UINT(MIZU_AUX_HI_SHIFT);
  HEX(MIZU_AUX_TYPE_MASK);
  GEOMETRY("mizu_aux_rawspill_pool(MIZU_TYPE_INT64,27)",
           mizu_aux_rawspill_pool(MIZU_TYPE_INT64, 27));
  GEOMETRY("mizu_aux_shm_vec(MIZU_TYPE_INT64,27)",
           mizu_aux_shm_vec(MIZU_TYPE_INT64, 27));
  GEOMETRY("MIZU_AUX_REF_HOME(0x1FF)", MIZU_AUX_REF_HOME(0x1FF));

  HEX(MIZU_MORSEL_MAGIC);
  UINT(MIZU_MORSEL_CANCEL_OFF);
  UINT(MIZU_MORSEL_GEN_OFF);
  UINT(MIZU_MORSEL_CURSOR_OFF);
  UINT(MIZU_MORSEL_CLAIM_OFF);
  UINT(MIZU_MORSEL_STATE_BITS);
  HEX(MIZU_MORSEL_STATE_MASK);
  HEX(MIZU_MORSEL_GEN_MASK);
  GEOMETRY("MIZU_MORSEL_WORD(7,MIZU_MORSEL_RUNNING)",
           MIZU_MORSEL_WORD(7, MIZU_MORSEL_RUNNING));

  ENUM(MIZU_ENTITY_HOST);
  ENUM(MIZU_ENTITY_PEER);
  ENUM(MIZU_KIND_INLINE);
  ENUM(MIZU_KIND_ARENA);
  ENUM(MIZU_KIND_SHM_RAW);
  ENUM(MIZU_KIND_RAWVEC);
  ENUM(MIZU_KIND_SHM_VEC);
  ENUM(MIZU_KIND_REF);
  ENUM(MIZU_KIND_NIL);
  ENUM(MIZU_KIND_STR1);
  ENUM(MIZU_KIND_RAWSPILL);
  ENUM(MIZU_CE_NATIVE);
  ENUM(MIZU_CE_UTF8);
  ENUM(MIZU_CE_LATIN1);
  ENUM(MIZU_CE_BYTES);
  ENUM(MIZU_TYPE_LGL);
  ENUM(MIZU_TYPE_INT);
  ENUM(MIZU_TYPE_REAL);
  ENUM(MIZU_TYPE_CPLX);
  ENUM(MIZU_TYPE_STR);
  ENUM(MIZU_TYPE_VEC);
  ENUM(MIZU_TYPE_RAW);
  ENUM(MIZU_TYPE_INT64);
  ENUM(MIZU_TYPE_TENSOR);
  ENUM(MIZU_WK_FREE);
  ENUM(MIZU_WK_CLAIMING);
  ENUM(MIZU_WK_LIVE);
  ENUM(MIZU_WK_LEAVING);
  ENUM(MIZU_WK_REAPING);
  ENUM(MIZU_SUB_FREE);
  ENUM(MIZU_SUB_LIVE);
  ENUM(MIZU_SUB_REAPING);
  ENUM(MIZU_RS_FREE);
  ENUM(MIZU_RS_PENDING);
  ENUM(MIZU_RS_RUNNING);
  ENUM(MIZU_RS_OK);
  ENUM(MIZU_RS_ERR);
  ENUM(MIZU_RS_CANCEL);
  ENUM(MIZU_RS_DIED);
  ENUM(MIZU_RS_LOST);
  ENUM(MIZU_WPK_RUNNING);
  ENUM(MIZU_WPK_IDLE);
  ENUM(MIZU_WPK_PARKED);
  ENUM(MIZU_WPK_WAKING);
  ENUM(MIZU_LANG_NONE);
  ENUM(MIZU_LANG_BYTES);
  ENUM(MIZU_LANG_R);
  ENUM(MIZU_LANG_PYTHON);
  ENUM(MIZU_CAP_MIZS);
  ENUM(MIZU_CAP_ATTRS);
  ENUM(MIZU_CAP_MIZL);
  ENUM(MIZU_CAP_TASKREF);
  ENUM(MIZU_CAP_MIZL_REF);
  ENUM(MIZU_CAP_MIZL_TSN);
  ENUM(MIZU_CAP_MIZL_U64V);
  ENUM(MIZU_CAP_LABELED);
  ENUM(MIZU_CAP_ORDERED);
  ENUM(MIZU_CAP_LABELED_STR);
  ENUM(MIZU_CAP_LABELED_FACTOR);
  ENUM(MIZU_CAP_MIZT);
  ENUM(MIZU_IX_TAG_NIL);
  ENUM(MIZU_IX_TAG_LGL1);
  ENUM(MIZU_IX_TAG_INT);
  ENUM(MIZU_IX_TAG_REAL);
  ENUM(MIZU_IX_TAG_STR);
  ENUM(MIZU_IX_TAG_BYTES);
  ENUM(MIZU_IX_TAG_LGLV);
  ENUM(MIZU_IX_TAG_INTV);
  ENUM(MIZU_IX_TAG_REALV);
  ENUM(MIZU_IX_TAG_CPLXV);
  ENUM(MIZU_IX_TAG_RAWV);
  ENUM(MIZU_IX_TAG_STRV);
  ENUM(MIZU_IX_TAG_LIST);
  ENUM(MIZU_IX_TAG_DICT);
  ENUM(MIZU_IX_TAG_I64V);
  ENUM(MIZU_IX_TAG_ATTR);
  ENUM(MIZU_IX_TAG_CPLX);
  ENUM(MIZU_IX_TAG_ERR);
  ENUM(MIZU_IX_TAG_TASK);
  ENUM(MIZU_IX_TAG_REF);
  ENUM(MIZU_IX_TAG_TENSOR);
  ENUM(MIZU_MORSEL_IDLE);
  ENUM(MIZU_MORSEL_RUNNING);
  ENUM(MIZU_MORSEL_ABANDONED);
  ENUM(MIZU_MORSEL_X_DESC);
  ENUM(MIZU_MORSEL_X_RAW);

#define MIZU_TEST_IX_ATTR_STRING(key, literal) \
  printf("string " #key " \"%s\"\n", key);
  MIZU_IX_ATTR_RESERVED_LIST(MIZU_TEST_IX_ATTR_STRING)
#undef MIZU_TEST_IX_ATTR_STRING
  STRING(MIZU_IX_CLASS_FACTOR);
  STRING(MIZU_IX_CLASS_ORDERED);
  STRING(MIZU_IX_CLASS_DATE);
  STRING(MIZU_IX_CLASS_POSIXCT);
  STRING(MIZU_IX_CLASS_POSIXT);
  STRING(MIZU_IX_CLASS_DIFFTIME);
  STRING(MIZU_IX_CLASS_DATAFRAME);
  STRING(MIZU_IX_CLASS_TABLE);
  STRING(MIZU_IX_UNIT_SECS);
  STRING(MIZU_IX_UNIT_MINS);
  STRING(MIZU_IX_UNIT_HOURS);
  STRING(MIZU_IX_UNIT_DAYS);
  STRING(MIZU_IX_UNIT_WEEKS);
  return 0;
}
