#include "rtype.h"

rtype_t *rt_null_rtype = NULL;

// GC_RTYPE(TYPE_STRUCT, 4, TYPE_GC_SCAN, TYPE_GC_SCAN, TYPE_GC_SCAN, TYPE_GC_NOSCAN);
rtype_t linkco_rtype = {0}; // rtype 预生成

// gc_rtype(TYPE_UINT8, 0);
rtype_t string_element_rtype = {0};

// (GC_RTYPE(TYPE_STRING, 7, TYPE_GC_SCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN);)
rtype_t string_rtype = {0};

rtype_t string_ref_rtype = {0};

// GC_RTYPE(TYPE_STRUCT, 4, TYPE_GC_SCAN, TYPE_GC_SCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN);
rtype_t errort_trace_rtype = {0};

// GC_RTYPE(TYPE_VEC, 5, TYPE_GC_SCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN, TYPE_GC_NOSCAN)
rtype_t vec_rtype = {0};

rtype_t pointer_slot_rtype = {0};

rtype_t *rt_find_rtype(int64_t hash) {
    uint32_t *slots = (uint32_t *) RTDATA(rt_rtype_slots_offset);
    uint32_t mask = rt_rtype_slots_cap - 1;
    for (uint32_t i = (uint32_t) hash & mask; slots[i]; i = (i + 1) & mask) {
        rtype_t *rtype = &rt_rtype_data[slots[i] - 1];
        if (rtype->hash == hash) {
            return rtype;
        }
    }
    return NULL;
}

void *rt_find_data(int64_t offset) {
    return RTDATA(offset);
}

void *rt_find_strtable(int64_t offset) {
    return STRTABLE(offset);
}
