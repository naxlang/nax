#ifndef NAX_RUNTIME_HASH_H
#define NAX_RUNTIME_HASH_H

#include "utils/type.h"

#define HASH_DEFAULT_CAPACITY 16

/**
 * The hash table of a map or a set, laid out as in indexmap 1.0 of Rust: the keys lie one after the other in key_data,
 * a slot of the table has the hash of a key in its upper half and 1 + the place of the key in its lower half, 0 is an
 * empty slot. The capacity is a power of two, probing is linear, and at least a quarter of the slots is empty.
 */
typedef struct {
    uint64_t *slots;
    uint64_t capacity;
    uint8_t *keys;
    rtype_t *key_rtype;
} hash_table_t;

static inline uint64_t hash_slot(uint32_t hash, uint64_t index) {
    return (uint64_t) hash << 32 | (index + 1);
}

static inline uint64_t hash_slot_index(uint64_t slot) {
    return (uint32_t) slot - 1;
}

// whether one more key would leave less than a quarter of the slots empty
static inline bool hash_table_full(uint64_t length, uint64_t capacity) {
    return (length + 1) * 4 > capacity * 3;
}

uint32_t hash_key(rtype_t *rtype, void *key);

// the slot of the key, or the empty one where it belongs
uint64_t *hash_table_find(hash_table_t *t, void *key, uint32_t hash);

// a table twice as large with the same keys
uint64_t *hash_table_grow(uint64_t *slots, uint64_t capacity);

// Deletes one of the length keys, the last one takes its place in keys. Returns that place, -1 when there is no such key.
int64_t hash_table_delete(hash_table_t *t, uint64_t length, void *key);

#endif // NAX_HASH_H
