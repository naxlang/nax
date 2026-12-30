#include "map.h"
#include "array.h"
#include "hash.h"

static inline hash_table_t map_table(n_map_t *m) {
    rtype_t *key_rtype = rt_find_rtype(m->key_rtype_hash);
    assert(key_rtype && "cannot find key_rtype by hash");
    return (hash_table_t) {m->hash_table, m->capacity, m->key_data, key_rtype};
}

static void map_init(n_map_t *m) {
    m->capacity = HASH_DEFAULT_CAPACITY;
    m->length = 0;
    m->hash_table = rti_gc_malloc(sizeof(uint64_t) * m->capacity, NULL);
    m->key_data = rti_array_new(rt_find_rtype(m->key_rtype_hash), m->capacity);
    m->value_data = rti_array_new(rt_find_rtype(m->value_rtype_hash), m->capacity);
}

static void map_grow(n_map_t *m) {
    rtype_t *key_rtype = rt_find_rtype(m->key_rtype_hash);
    rtype_t *value_rtype = rt_find_rtype(m->value_rtype_hash);
    n_map_t old_map = *m;

    m->capacity *= 2;
    // the barrier shades the old arrays, the keys and values reach the new ones by a plain copy below
    rti_write_barrier_ptr(&m->hash_table, hash_table_grow(old_map.hash_table, old_map.capacity), false);
    rti_write_barrier_ptr(&m->key_data, rti_array_new(key_rtype, m->capacity), false);
    rti_write_barrier_ptr(&m->value_data, rti_array_new(value_rtype, m->capacity), false);
    memcpy(m->key_data, old_map.key_data, m->length * key_rtype->storage_size);
    memcpy(m->value_data, old_map.value_data, m->length * value_rtype->storage_size);
}

n_map_t rt_map_new(uint64_t rtype_hash, uint64_t key_rhash, uint64_t value_rhash) {
    n_map_t map_data = {0};
    map_data.key_rtype_hash = key_rhash;
    map_data.value_rtype_hash = value_rhash;
    map_init(&map_data);
    return map_data;
}

n_map_t *rt_map_alloc(uint64_t rtype_hash, uint64_t key_rhash, uint64_t value_rhash) {
    rtype_t *map_rtype = rt_find_rtype(rtype_hash);
    assertf(map_rtype, "cannot find map rtype with hash=%lu", rtype_hash);

    n_map_t map_data = rt_map_new(rtype_hash, key_rhash, value_rhash);
    n_map_t *map_heap = rti_gc_malloc(map_rtype->gc_heap_size, map_rtype);
    *map_heap = map_data;
    DEBUGF("[rt_map_alloc] success, map_heap=%p, len=%lu, cap=%lu", map_heap, map_heap->length, map_heap->capacity);
    return map_heap;
}

void rt_map_new_out(n_map_t *out, uint64_t rtype_hash, uint64_t key_rhash, uint64_t value_rhash) {
    n_map_t map_data = rt_map_new(rtype_hash, key_rhash, value_rhash);
    *out = map_data;
    DEBUGF("[rt_map_new_out] success, out=%p, len=%lu, cap=%lu", out, out->length, out->capacity);
}

// the address of the value of the key, NULL when the map has no such key
static void *map_find(n_map_t *m, void *key_ref) {
    if (m->capacity == 0) {
        return NULL;
    }
    hash_table_t table = map_table(m);
    uint64_t slot = *hash_table_find(&table, key_ref, hash_key(table.key_rtype, key_ref));
    if (slot == 0) {
        return NULL;
    }
    return m->value_data + hash_slot_index(slot) * rt_rtype_stack_size(m->value_rtype_hash);
}

/**
 * m["key"]
 * @return the address of the value
 * caught: a catch right after the access takes a missing key, reported by returning 0
 */
n_anyptr_t rt_map_access(n_map_t *m, void *key_ref, bool caught) {
    void *value = map_find(m, key_ref);
    if (!value && !caught) {
        char *key_str = rtype_value_to_str(rt_find_rtype(m->key_rtype_hash), key_ref);
        rti_panic(tlsprintf("key '%s' not found in map", key_str));
    }
    return (n_anyptr_t) value;
}

/**
 * m["key"] = v
 * @return the address v goes to
 */
n_anyptr_t rt_map_assign(n_map_t *m, void *key_ref) {
    if (m->capacity == 0) {
        map_init(m);
    }

    hash_table_t table = map_table(m);
    uint32_t hash = hash_key(table.key_rtype, key_ref);
    uint64_t *slot = hash_table_find(&table, key_ref, hash);
    if (*slot == 0) {
        if (hash_table_full(m->length, m->capacity)) {
            map_grow(m);
            table = map_table(m);
            slot = hash_table_find(&table, key_ref, hash);
        }
        *slot = hash_slot(hash, m->length++);
    }

    uint64_t index = hash_slot_index(*slot);
    rti_write_barrier_rtype(m->key_data + index * table.key_rtype->storage_size, key_ref, table.key_rtype);
    return (n_anyptr_t) (m->value_data + index * rt_rtype_stack_size(m->value_rtype_hash));
}

/**
 * @param m
 * @param key_ref
 * @return
*/
void rt_map_delete(n_map_t *m, void *key_ref) {
    if (m->capacity == 0) {
        return;
    }
    hash_table_t table = map_table(m);
    int64_t index = hash_table_delete(&table, m->length, key_ref);
    if (index == -1) {
        return;
    }

    // the last value follows its key
    m->length--;
    rtype_t *value_rtype = rt_find_rtype(m->value_rtype_hash);
    uint64_t value_size = value_rtype->storage_size;
    void *last_value = m->value_data + m->length * value_size;
    if ((uint64_t) index != m->length) {
        rti_write_barrier_rtype(m->value_data + index * value_size, last_value, value_rtype);
    }
    // the cleared value can live on in a stack the gc has scanned
    rti_shade_rtype(last_value, value_rtype);
    memset(last_value, 0, value_size);
}

uint64_t rt_map_length(n_map_t *l) {

    return l->length;
}

bool rt_map_contains(n_map_t *m, void *key_ref) {
    return map_find(m, key_ref) != NULL;
}
