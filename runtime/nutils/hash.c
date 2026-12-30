#include "hash.h"

#include "nutils.h"
#include "runtime/memory.h"
#include "runtime/nutils/string.h"

static inline uint64_t read4(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t read8(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t mix(uint64_t a, uint64_t b) {
    __uint128_t product = (__uint128_t) a * b;
    return (uint64_t) product ^ (uint64_t) (product >> 64);
}

// wyhash as in memhashFallback of Go, with the constants of wyhash and without the 48 byte stride
static inline uint64_t hash_bytes(const uint8_t *p, uint64_t size, uint64_t seed) {
    const uint64_t k0 = 0xa0761d6478bd642f, k1 = 0xe7037ed1a0b428db, k2 = 0x1d8e4e27c47d124f;
    uint64_t a, b;
    seed ^= k0;
    if (size == 0) {
        return seed;
    } else if (size < 4) {
        a = p[0] | (uint64_t) p[size >> 1] << 8 | (uint64_t) p[size - 1] << 16;
        b = 0;
    } else if (size < 8) {
        a = read4(p);
        b = read4(p + size - 4);
    } else if (size <= 16) {
        a = read8(p);
        b = read8(p + size - 8);
    } else {
        uint64_t rest = size;
        for (; rest > 16; rest -= 16, p += 16) {
            seed = mix(read8(p) ^ k1, read8(p + 8) ^ seed);
        }
        a = read8(p + rest - 16);
        b = read8(p + rest - 8);
    }
    return mix(k2 ^ size, mix(a ^ k1, b ^ seed));
}

// the parts of a struct, a tuple or an array
static uint64_t key_parts(rtype_t *rtype) {
    if (rtype->kind != TYPE_ARR) {
        return rtype->length;
    }
    int64_t *types = (int64_t *) RTDATA(rtype->hashes_offset);
    return rtype->storage_size / rt_find_rtype(types[0])->storage_size; // rtype->length has only 16 bits
}

static rtype_t *key_part(rtype_t *rtype, uint64_t i, uint64_t *offset) {
    int64_t *types = (int64_t *) RTDATA(rtype->hashes_offset);
    if (rtype->kind == TYPE_STRUCT) {
        rtype_field_t *field = (rtype_field_t *) types + i;
        *offset = field->offset;
        return rt_find_rtype(field->hash);
    }
    if (rtype->kind == TYPE_TUPLE) {
        *offset = types[rtype->length + i];
        return rt_find_rtype(types[i]);
    }
    rtype_t *element = rt_find_rtype(types[0]);
    *offset = i * element->storage_size;
    return element;
}

// what a union, a tagged union, an any or an interface holds
typedef struct {
    int64_t tag; // the hash of the type, in a tagged union its tag
    rtype_t *rtype;
    void *value;
} key_held_t;

static key_held_t key_held(rtype_t *rtype, void *key) {
    if (rtype->kind == TYPE_ANY) {
        n_any_t *any = key;
        bool boxed = any->rtype->storage_kind == STORAGE_KIND_IND;
        return (key_held_t) {any->rtype->hash, any->rtype, boxed ? any->value.ptr_value : &any->value};
    }
    if (rtype->kind == TYPE_INTERFACE) {
        n_interface_t *interface = key;
        rtype_t *held = interface->vtable->rtype;
        bool boxed = held->storage_kind != STORAGE_KIND_PTR;
        return (key_held_t) {held->hash, held, boxed ? interface->value.ptr_value : &interface->value};
    }
    if (rtype->kind == TYPE_UNION) {
        n_union_t *u = key;
        return (key_held_t) {u->rtype->hash, u->rtype, &u->value};
    }
    n_tagged_union_t *tagged = key;
    int64_t *types = (int64_t *) RTDATA(rtype->hashes_offset);
    int64_t i = 0;
    while (types[rtype->length + i] != tagged->tag_hash) {
        i++;
    }
    return (key_held_t) {tagged->tag_hash, rt_find_rtype(types[i]), &tagged->value};
}

static uint64_t key_hash_by_kind(rtype_t *rtype, void *key, uint64_t seed);

static inline uint64_t key_hash(rtype_t *rtype, void *key, uint64_t seed) {
    return rtype->regular_memory ? hash_bytes(key, rtype->storage_size, seed) : key_hash_by_kind(rtype, key, seed);
}

static uint64_t key_hash_by_kind(rtype_t *rtype, void *key, uint64_t seed) {
    switch (rtype->kind) {
        case TYPE_STRING: {
            n_string_t *s = key;
            return hash_bytes(s->data, s->length, seed);
        }
        case TYPE_STRUCT:
        case TYPE_TUPLE:
        case TYPE_ARR: {
            uint64_t parts = key_parts(rtype);
            for (uint64_t i = 0; i < parts; ++i) {
                uint64_t offset;
                rtype_t *part = key_part(rtype, i, &offset);
                seed = key_hash(part, (uint8_t *) key + offset, seed);
            }
            return seed;
        }
        case TYPE_UNION:
        case TYPE_TAGGED_UNION:
        case TYPE_ANY:
        case TYPE_INTERFACE: {
            key_held_t held = key_held(rtype, key);
            return key_hash(held.rtype, held.value, seed ^ (uint64_t) held.tag);
        }
        default: // a vec, a map and a set are the memory they refer to, a fn is its code: the first word
            return hash_bytes(key, POINTER_SIZE, seed);
    }
}

static bool key_equal_by_kind(rtype_t *rtype, void *a, void *b);

static inline bool key_equal(rtype_t *rtype, void *a, void *b) {
    if (rtype->regular_memory) {
        return rtype->storage_size == 8 ? read8(a) == read8(b) : memcmp(a, b, rtype->storage_size) == 0;
    }
    return key_equal_by_kind(rtype, a, b);
}

static bool key_equal_by_kind(rtype_t *rtype, void *a, void *b) {
    switch (rtype->kind) {
        case TYPE_STRING:
            return string_ee(a, b);
        case TYPE_STRUCT:
        case TYPE_TUPLE:
        case TYPE_ARR: {
            uint64_t parts = key_parts(rtype);
            for (uint64_t i = 0; i < parts; ++i) {
                uint64_t offset;
                rtype_t *part = key_part(rtype, i, &offset);
                if (!key_equal(part, (uint8_t *) a + offset, (uint8_t *) b + offset)) {
                    return false;
                }
            }
            return true;
        }
        case TYPE_UNION:
        case TYPE_TAGGED_UNION:
        case TYPE_ANY:
        case TYPE_INTERFACE: {
            key_held_t held_a = key_held(rtype, a);
            key_held_t held_b = key_held(rtype, b);
            return held_a.tag == held_b.tag && key_equal(held_a.rtype, held_a.value, held_b.value);
        }
        default:
            return read8(a) == read8(b);
    }
}

uint32_t hash_key(rtype_t *rtype, void *key) {
    return (uint32_t) key_hash(rtype, key, 0);
}

uint64_t *hash_table_find(hash_table_t *t, void *key, uint32_t hash) {
    uint64_t mask = t->capacity - 1;
    uint64_t i = hash & mask;
    for (; t->slots[i] != 0; i = (i + 1) & mask) {
        uint64_t slot = t->slots[i];
        if (slot >> 32 == hash &&
            key_equal(t->key_rtype, t->keys + hash_slot_index(slot) * t->key_rtype->storage_size, key)) {
            break;
        }
    }
    return &t->slots[i];
}

uint64_t *hash_table_grow(uint64_t *slots, uint64_t capacity) {
    if (capacity > UINT32_MAX) {
        rti_panic_at(0, "too many keys in a map or set"); // a slot has 32 bits for the place of a key
    }
    uint64_t *grown = rti_gc_malloc(sizeof(uint64_t) * capacity * 2, NULL);
    uint64_t mask = capacity * 2 - 1;
    for (uint64_t i = 0; i < capacity; ++i) {
        if (slots[i] == 0) {
            continue;
        }
        uint64_t j = (slots[i] >> 32) & mask;
        while (grown[j] != 0) {
            j = (j + 1) & mask;
        }
        grown[j] = slots[i];
    }
    return grown;
}

int64_t hash_table_delete(hash_table_t *t, uint64_t length, void *key) {
    uint64_t *slots = t->slots;
    uint64_t mask = t->capacity - 1;
    uint64_t key_size = t->key_rtype->storage_size;
    uint64_t hole = hash_table_find(t, key, hash_key(t->key_rtype, key)) - slots;
    if (slots[hole] == 0) {
        return -1;
    }

    uint64_t index = hash_slot_index(slots[hole]);
    uint64_t last = length - 1;
    void *last_key = t->keys + last * key_size;
    if (index != last) {
        uint64_t i = hash_key(t->key_rtype, last_key) & mask;
        while (hash_slot_index(slots[i]) != last) {
            i = (i + 1) & mask;
        }
        slots[i] = hash_slot(slots[i] >> 32, index);
        rti_write_barrier_rtype(t->keys + index * key_size, last_key, t->key_rtype);
    }
    // the cleared key can live on in a stack the gc has scanned
    rti_shade_rtype(last_key, t->key_rtype);
    memset(last_key, 0, key_size);

    // Instead of a mark for the deleted key, a slot after it that probing would no longer reach moves into the hole
    // (Knuth, The Art of Computer Programming 6.4, algorithm R).
    for (uint64_t i = (hole + 1) & mask; slots[i] != 0; i = (i + 1) & mask) {
        uint64_t home = (slots[i] >> 32) & mask;
        if (((i - home) & mask) >= ((i - hole) & mask)) {
            slots[hole] = slots[i];
            hole = i;
        }
    }
    slots[hole] = 0;
    return (int64_t) index;
}
