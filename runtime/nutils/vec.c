#include "vec.h"

#include "array.h"
#include "runtime/runtime.h"
#include "utils/helper.h"

static void rti_vec_grow(n_vec_t *vec, rtype_t *element_rtype, int64_t custom_capacity) {
    void *old_data = vec->data;

    if (custom_capacity) {
        vec->capacity = custom_capacity;
    } else if (vec->capacity > 0) {
        vec->capacity = vec->capacity * 2;
    } else {
        vec->capacity = VEC_DEFAULT_CAPACITY;
    }

    assertf(element_rtype, "cannot find element_rtype with hash");

    n_array_t *new_data = rti_array_new(element_rtype, vec->capacity);

    DEBUGF("[rt_vec_grow] old_vec=%p, len=%lu, cap=%lu, new_vec=%p", vec, vec->length, vec->capacity, new_data);

    if (vec->length > 0) {
        rti_write_barrier_array(new_data, vec->data, element_rtype, vec->length);
    }

    // vec->data = new_data; new_data 是 gc_malloc 新申请的已经进行了 write_barrier 处理
    rti_write_barrier_ptr(&vec->data, new_data, false);
}

/**
 * 通常用于已存在元素的数组初始化
 */
n_vec_t rt_unsafe_vec_new(int64_t element_hash, int64_t length) {
    DEBUGF("[rt_vec_new] element_hash=%lu, len=%lu", element_hash, length);

    assertf(element_hash > 0, "element_hash must be a valid hash");

    int64_t capacity = length;
    if (capacity == 0) {
        capacity = VEC_DEFAULT_CAPACITY;
    }

    rtype_t *element_rtype = rt_find_rtype(element_hash);
    assert(element_rtype && "cannot find element_rtype with hash");

    // - 进行内存申请,申请回来一段内存是 memory_vec_t 大小的内存, memory_vec_* 就是限定这一片内存区域的结构体表示
    // 虽然数组也这么表示，但是数组本质上只是利用了 vec_data + 1 时会按照 sizeof(memory_vec_t) 大小的内存区域移动
    // 的技巧而已，所以这里要和数组结构做一个区分
    n_vec_t vec = {0};
    vec.capacity = capacity;
    vec.length = length;
    vec.data = rti_array_new(element_rtype, capacity);

    DEBUGF("[rt_vec_new] success, vec=%p, data=%p", &vec, vec.data);
    return vec;
}

/**
 * [string] 对于这样的声明，现在默认其 element 元素是存储在堆上的
 * @param element_hash
 * @param length vec 大小，允许为 0，当 capacity = -1 时，使用 default_capacity
 * @return
 */
n_vec_t rt_vec_new(int64_t element_hash, int64_t length, void *value_ref) {
    DEBUGF("[rt_vec_new] element_hash=%lu, len=%lu", element_hash, length);

    assertf(element_hash > 0, "element_hash must be a valid hash");

    if (length < 0) {
        addr_t ret_addr = CALLER_RET_ADDR();
        rti_panic_at(ret_addr, "len must be greater than 0");
    }
    int64_t capacity = length;
    if (capacity == 0) {
        capacity = VEC_DEFAULT_CAPACITY;
    }

    rtype_t *element_rtype = rt_find_rtype(element_hash);
    assert(element_rtype && "cannot find element_rtype with hash");
    int64_t element_size = element_rtype->storage_size;

    // - 进行内存申请,申请回来一段内存是 memory_vec_t 大小的内存, memory_vec_* 就是限定这一片内存区域的结构体表示
    // 虽然数组也这么表示，但是数组本质上只是利用了 vec_data + 1 时会按照 sizeof(memory_vec_t) 大小的内存区域移动
    // 的技巧而已，所以这里要和数组结构做一个区分
    n_vec_t vec = {0};
    vec.capacity = capacity;
    vec.length = length;
    if (capacity > 0) {
        vec.data = rti_array_new(element_rtype, capacity);

        if (length > 0) {
            // the new array is all zero
            if (memcmp(value_ref, vec.data, element_size) != 0) {
                DEBUGF("[rt_vec_new] will set default value_ref=%p, element_size=%lu", value_ref, element_size);

                for (int64_t i = 0; i < length; i++) {
                    void *dst = vec.data + (i * element_size);
                    rti_write_barrier_rtype(dst, value_ref, element_rtype);
                }
            }
        }
    }

    DEBUGF("[rt_vec_new] success, vec=%p, data=%p", &vec, vec.data);
    return vec;
}

n_vec_t rt_vec_cap(int64_t element_hash, int64_t capacity) {
    if (capacity < 0) {
        addr_t ret_addr = CALLER_RET_ADDR();
        rti_panic_at(ret_addr, "cap must be greater than 0");
    }


    DEBUGF("[rt_vec_cap] element_hash=%lu, cap=%lu", element_hash, capacity);

    assertf(element_hash > 0, "element_hash must be a valid hash");

    int64_t length = 0;

    rtype_t *element_rtype = rt_find_rtype(element_hash);
    assert(element_rtype && "cannot find element_rtype with hash");

    // - 进行内存申请,申请回来一段内存是 memory_vec_t 大小的内存, memory_vec_* 就是限定这一片内存区域的结构体表示
    // 虽然数组也这么表示，但是数组本质上只是利用了 vec_data + 1 时会按照 sizeof(memory_vec_t) 大小的内存区域移动
    // 的技巧而已，所以这里要和数组结构做一个区分
    n_vec_t vec = {0};
    vec.capacity = capacity;
    vec.length = length;
    if (capacity > 0) { // default empty
        vec.data = rti_array_new(element_rtype, capacity);
    }

    DEBUGF("[rt_vec_cap] success, vec=%p, data=%p, cap=%d", &vec, vec.data, capacity);
    return vec;
}

n_vec_t *rt_vec_alloc(int64_t element_hash, int64_t capacity) {
    n_vec_t vec = rt_vec_cap(element_hash, capacity);
    n_vec_t *vec_heap = rti_gc_malloc(vec_rtype.gc_heap_size, &vec_rtype);
    *vec_heap = vec;
    DEBUGF("[rt_vec_alloc] success, vec_heap=%p, data=%p, cap=%d", vec_heap, vec_heap->data, capacity);
    return vec_heap;
}

void rt_vec_new_out(n_vec_t *out, int64_t element_hash, int64_t capacity) {
    n_vec_t vec = rt_vec_cap(element_hash, capacity);
    *out = vec;
    DEBUGF("[rt_vec_new_out] success, out=%p, data=%p, cap=%d", out, out->data, capacity);
}

/**
 * @param l
 * @param index
 * @param value_ref
 */
void rti_vec_access(n_vec_t *l, uint64_t index, void *value_ref, uint64_t element_size) {
    if (index >= l->length) {
        char *msg = tlsprintf("index out of range [%d] with length %d", index, l->length);
        DEBUGF("[runtime.rti_vec_access] has err %s", msg);
        rti_panic(msg);

        return;
    }

    // 计算 offset
    uint64_t offset = element_size * index; // (size unit byte) * index
    memmove(value_ref, l->data + offset, element_size);
}

/**
 * index 必须在 length 范围内
 * @param l
 * @param index
 * @param ref
 * @return
 */
void rti_vec_assign(n_vec_t *l, uint64_t index, void *ref, rtype_t *element_rtype) {
    // assert(index <= l->length - 1 && "index out of range [%d] with length %d", index, l->length);
    assert(index <= l->length - 1 && "index out of range"); // TODO runtime 错误提示优化

    assert(element_rtype && "element_rtype is null");

    // 计算 offset
    uint64_t offset = element_rtype->storage_size * index; // (size unit byte) * index
    void *p = l->data + offset;

    rti_write_barrier_rtype(p, ref, element_rtype);
}

uint64_t rt_vec_length(n_vec_t *l) {
    return l->length;
}

uint64_t rt_vec_capacity(n_vec_t *l) {
    return l->capacity;
}

void *rt_vec_ref(n_vec_t *l) {
    return l->data;
}

void rt_vec_grow(n_vec_t *vec, int64_t element_hash, int64_t custom_capacity) {
    assert(element_hash);
    rtype_t *element_rtype = rt_find_rtype(element_hash);
    assert(element_rtype);
    rti_vec_grow(vec, element_rtype, custom_capacity);
}

/**
 * ref 指向 element value 值所在的地址，其可能是一个栈地址，也可能是一个堆地址
 * @param vec
 * @param ref
 */
void rti_vec_push(n_vec_t *vec, rtype_t *element_rtype, void *ref) {
    assert(ref > 0 && "ref must be a valid address");

    DEBUGF("[rti_vec_push] vec=%p, ref=%p, len=%ld, cap=%ld", vec, ref, vec->length, vec->capacity);

    DEBUGF("[vec_push] vec=%p,data=%p, current_length=%lu, value_ref=%p, value_data(uint64)=%0lx", vec, vec->data,
           vec->length, ref,
           (uint64_t) fetch_int_value((addr_t) ref, 8));

    if (vec->length == vec->capacity) {
        DEBUGF("[vec_push] current len=%lu equals cap, trigger grow, next capacity=%lu", vec->length,
               vec->capacity * 2);
        rti_vec_grow(vec, element_rtype, 0);
    }

    uint64_t index = vec->length++;
    rti_vec_assign(vec, index, ref, element_rtype);
}

void rt_vec_push(n_vec_t *vec, int64_t element_hash, void *ref) {
    rtype_t *element_rtype = rt_find_rtype(element_hash);
    assert(element_rtype);
    rti_vec_push(vec, element_rtype, ref);
}

/**
 * 共享 array_data
 * @param rtype_hash
 * @param l
 * @param start 起始 index [start, end)
 * @param end 结束 index, end 如果 == -1 则解析为 len()
 * @return
 */
// the panic message of slicing l with [start, end), NULL when the slice is valid
char *rti_vec_slice_error(n_vec_t *l, int64_t start, int64_t end) {
    if (end == -1) {
        end = l->length;
    }

    // start end 检测
    if (start > l->length || end > l->length || start < 0 || end < 0) {
        return tlsprintf("slice [%d:%d] out of vec with length %d", start, end, l->length);
    }

    if (start > end) {
        return tlsprintf("invalid index values, must be low %d <= high %d", start, end);
    }

    return NULL;
}

n_vec_t rt_vec_slice(n_vec_t *l, int64_t start, int64_t end, int64_t element_size) {
    char *msg = rti_vec_slice_error(l, start, end);
    if (msg) {
        addr_t ret_addr = CALLER_RET_ADDR();
        rti_panic_at(ret_addr, msg);
    }

    if (end == -1) {
        end = l->length;
    }

    DEBUGF("[vec_slice] element_size=%lu, start=%lu, end=%lu", element_size, start, end);
    int64_t length = end - start;

    n_vec_t sliced_vec = {0};
    sliced_vec.capacity = length;
    sliced_vec.length = length;
    sliced_vec.data = l->data + start * element_size;

    DEBUGF("[rt_vec_slice] old %p, new %p", l, &sliced_vec);
    return sliced_vec;
}


void rt_vec_append(n_vec_t *dst, n_vec_t *src, int64_t element_hash) {
    rtype_t *element_rtype = rt_find_rtype(element_hash);
    assert(element_rtype);

    // assert(dst->ele_rhash == src->ele_rhash && "The types of the two vecs are different");
    int64_t length = dst->length + src->length;
    if (length > dst->capacity) {
        // at least double as push does, a capacity that only just fits makes repeated appends quadratic
        int64_t capacity = dst->capacity * 2;
        rti_vec_grow(dst, element_rtype, capacity > length ? capacity : length + 1);
    }

    rti_write_barrier_array(dst->data + dst->length * element_rtype->storage_size, src->data, element_rtype, src->length);
    dst->length += src->length;
}

/**
 * 不影响原来的 vec，而是返回一个新的 vec
 * @param rtype_hash
 * @param a
 * @param b
 * @return
 */
n_vec_t rt_vec_concat(n_vec_t *a, n_vec_t *b, int64_t element_hash) {
    assert(element_hash);
    DEBUGF("[vec_concat] a=%p, b=%p", a, b);

    int64_t length = a->length + b->length;
    n_vec_t merged = rt_vec_cap(element_hash, length);
    merged.length = length;
    DEBUGF("[vec_concat] a->len=%lu, b->len=%lu", a->length, b->length);

    // 合并 a
    void *dst = merged.data;
    rtype_t *element_rtype = rt_find_rtype(element_hash);
    rti_write_barrier_array(dst, a->data, element_rtype, a->length);

    // 合并 b
    dst = merged.data + (a->length * element_rtype->storage_size);
    rti_write_barrier_array(dst, b->data, element_rtype, b->length);

    return merged;
}

n_anyptr_t rt_vec_element_addr(n_vec_t *l, uint64_t index, uint64_t element_size) {
    assert(l);

    DEBUGF("[rt_vec_element_addr] l=%p, element_size=%lu, index=%lu, length=%ld", l, element_size, index,
           l->length);

    if (index >= l->length) {
        char *msg = tlsprintf("index out of vec [%d] with length %d", index, l->length);
        DEBUGF("[runtime.rt_vec_element_addr] has err %s", msg);
        rti_panic(msg);
        return 0;
    }

    // 计算 offset
    uint64_t offset = element_size * index; // (size unit byte) * index

    DEBUGF("[rt_vec_element_addr] l->data=%p, offset=%lu, result=%p", l->data, offset, (l->data + offset));
    return (n_anyptr_t) l->data + offset;
}

n_anyptr_t rt_vec_iterator(n_vec_t *l, int64_t element_hash) {
    assert(element_hash);
    rtype_t *element_rtype = rt_find_rtype(element_hash);
    assert(element_rtype);

    if (l->length == l->capacity) {
        DEBUGF("[rt_vec_iterator] current_length=%lu == capacity, trigger grow, next capacity=%lu", l->length,
               l->capacity * 2);
        rti_vec_grow(l, element_rtype, 0);
    }
    uint64_t index = l->length++;

    n_anyptr_t addr = rt_vec_element_addr(l, index, element_rtype->storage_size);
    DEBUGF("[rt_vec_iterator] addr=%lx", addr);
    return addr;
}

n_vec_t rti_vec_new(rtype_t *element_rtype, int64_t length, int64_t capacity) {
    if (capacity == 0) {
        if (length > 0) {
            capacity = length;
        } else {
            capacity = VEC_DEFAULT_CAPACITY;
        }
    }

    assert(vec_rtype.gc_heap_size == sizeof(n_vec_t));
    assert(capacity >= length && "capacity must be greater than length");
    assert(element_rtype && "ele_rtype is empty");

    // 申请 vec 空间
    n_vec_t vec = {0};
    vec.capacity = capacity;
    vec.length = length;
    vec.data = rti_array_new(element_rtype, capacity);

    DEBUGF("[rt_vec_new] success, vec=%p, data=%p", &vec, vec.data);
    return vec;
}

/**
 * 类似 Go 的copy 内置函数，返回实际复制的元素数量
 * @param dst 目标 vec（必须预先分配空间）
 * @param src 源 vec
 * @param element_hash 只有 gc 开着写屏障时才用它查元素类型
 * @param element_size 元素大小，.x 程序的类型表里不一定有这个元素类型
 * @return 实际复制的元素数量（取 dst 剩余空间和src长度的最小值）
 */
uint64_t rt_vec_copy(n_vec_t *dst, n_vec_t *src, int64_t element_hash, int64_t element_size) {
    uint64_t copy_len = src->length < dst->length ? src->length : dst->length;

    if (copy_len > 0) {
        if (gc_barrier_get()) {
            rtype_t *element_rtype = rt_find_rtype(element_hash);
            assert(element_rtype);
            rti_write_barrier_array(dst->data, src->data, element_rtype, copy_len);
        } else {
            memmove(dst->data, src->data, copy_len * element_size);
        }
    }

    DEBUGF("[rt_vec_copy] copied %lu elements from %p to %p", copy_len, src, dst);
    return copy_len;
}
