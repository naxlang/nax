#include "set.h"
#include "array.h"
#include "hash.h"

static inline hash_table_t set_table(n_set_t *m) {
    rtype_t *key_rtype = rt_find_rtype(m->key_rtype_hash);
    assert(key_rtype && "cannot find key_rtype by hash");
    return (hash_table_t) {m->hash_table, m->capacity, m->key_data, key_rtype};
}

static void set_init(n_set_t *m) {
    m->capacity = HASH_DEFAULT_CAPACITY;
    m->length = 0;
    m->hash_table = rti_gc_malloc(sizeof(uint64_t) * m->capacity, NULL);
    m->key_data = rti_array_new(rt_find_rtype(m->key_rtype_hash), m->capacity);
}

static void set_grow(n_set_t *m) {
    rtype_t *key_rtype = rt_find_rtype(m->key_rtype_hash);
    n_set_t old_set = *m;

    m->capacity *= 2;
    // the barrier shades the old arrays, the keys reach the new one by a plain copy below
    rti_write_barrier_ptr(&m->hash_table, hash_table_grow(old_set.hash_table, old_set.capacity), false);
    rti_write_barrier_ptr(&m->key_data, rti_array_new(key_rtype, m->capacity), false);
    memcpy(m->key_data, old_set.key_data, m->length * key_rtype->storage_size);
}

n_set_t rt_set_new(uint64_t rtype_hash, uint64_t key_hash) {
    n_set_t set_data = {0};
    set_data.key_rtype_hash = key_hash;
    set_init(&set_data);
    return set_data;
}

void rt_set_new_out(n_set_t *out, uint64_t rtype_hash, uint64_t key_hash) {
    n_set_t set_data = rt_set_new(rtype_hash, key_hash);
    *out = set_data;
    DEBUGF("[rt_set_new_out] success, out=%p, len=%lu, cap=%lu", out, out->length, out->capacity);
}

/**
 * 如果值已经存在则返回 false
 * @param m
 * @param key_ref
 * @return
 */
bool rt_set_add(n_set_t *m, void *key_ref) {
    if (m->capacity == 0) {
        set_init(m);
    }

    hash_table_t table = set_table(m);
    uint32_t hash = hash_key(table.key_rtype, key_ref);
    uint64_t *slot = hash_table_find(&table, key_ref, hash);
    bool added = *slot == 0;
    if (added) {
        if (hash_table_full(m->length, m->capacity)) {
            set_grow(m);
            table = set_table(m);
            slot = hash_table_find(&table, key_ref, hash);
        }
        *slot = hash_slot(hash, m->length++);
    }

    void *dst = m->key_data + hash_slot_index(*slot) * table.key_rtype->storage_size;
    rti_write_barrier_rtype(dst, key_ref, table.key_rtype);
    return added;
}

/**
 * 判断 key 是否存在于 set 中
 * @param m
 * @param key_ref
 * @return
 */
bool rt_set_contains(n_set_t *m, void *key_ref) {
    if (m->capacity == 0) {
        return false;
    }
    hash_table_t table = set_table(m);
    return *hash_table_find(&table, key_ref, hash_key(table.key_rtype, key_ref)) != 0;
}

void rt_set_delete(n_set_t *m, void *key_ref) {
    if (m->capacity == 0) {
        return;
    }
    hash_table_t table = set_table(m);
    if (hash_table_delete(&table, m->length, key_ref) != -1) {
        m->length--;
    }
}
