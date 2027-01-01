#include "builtin.h"

#include <assert.h>
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "runtime.h"
#include "runtime/memory.h"

static char *space = " ";

// The shortest text that reads back as v, in the form of Go's Println, as fmt.sprintf writes %v: %g with an exponent
// from 1e6 on. single: v is an f32
static int print_float(char *buf, double v, bool single) {
    if (isnan(v)) {
        return sprintf(buf, "nan"); // some C libraries print its sign
    }
    if (isinf(v)) {
        return sprintf(buf, "%f", v);
    }

    // a text with this many digits comes back out of every normal float
    int digits = single ? FLT_DIG : DBL_DIG;
    if (fabs(v) < (single ? FLT_MIN : DBL_MIN)) {
        digits = 1;
    }
    bool large = fabs(v) >= 1e6;
    int n;
    do {
        n = large ? sprintf(buf, "%.*e", digits - 1, v) : sprintf(buf, "%.*g", digits, v);
        digits++;
    } while ((single ? strtof(buf, NULL) : strtod(buf, NULL)) != v);

    if (large) { // %e keeps the zeros at the end
        char *exp = strchr(buf, 'e');
        char *end = exp;
        while (end[-1] == '0') {
            end--;
        }
        if (end[-1] == '.') {
            end--;
        }
        memmove(end, exp, buf + n + 1 - exp);
        n -= exp - end;
    }
    return n;
}

// type_any_t 是 nax 中的类型，在 c 中是认不出来的
// 这里按理来说应该填写 void*, 写 type_any_t 就是为了语义明确
static void print_arg(n_any_t *arg) {
    char sprint_buf[1024];

    assert(arg && "[runtime.print_arg] arg is null");
    DEBUGF("[runtime.print_arg] arg=%p, ptr_value=%p", arg, arg->value.ptr_value);
    assert(arg->rtype && "[runtime.print_arg] arg->rtype is null");
    DEBUGF("[runtime.print_arg] arg->rtype=%p, kind=%s, arg->value=%lu", arg->rtype, type_kind_str[arg->rtype->kind],
           arg->value.i64_value);

    void *value_ptr = arg->value.ptr_value;

    if (arg->rtype->kind == TYPE_STRING) {
        // n_string_t 在内存视角，应该是由 2 块内存组成，一个是字符个数，一个是指向的数据结构(同样是内存视角)
        n_string_t *s = value_ptr;// 字符串的内存视角
        assert(s && "[runtime.print_arg] string is null");

        DEBUGF("[runtime.print_arg] string=%p, length=%lu, data=%p, cap=%lu", s, s->length, s->data, s->capacity);


        if (s->length == 0) {// 什么也不需要输出
            DEBUGF("[runtime.print_arg] string length is 0 not write, ");
            return;
        }

        VOID write(STDOUT_FILENO, s->data, s->length);
        return;
    }

    if (arg->rtype->kind == TYPE_FLOAT64 || arg->rtype->kind == TYPE_FLOAT) {
        int n = print_float(sprint_buf, arg->value.f64_value, false);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }

    if (arg->rtype->kind == TYPE_FLOAT32) {
        int n = print_float(sprint_buf, arg->value.f32_value, true);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }


    if (arg->rtype->kind == TYPE_UINT || arg->rtype->kind == TYPE_UINT64) {
#ifdef __LINUX
        int n = sprintf(sprint_buf, "%lu", arg->value.u64_value);
#else
        int n = sprintf(sprint_buf, "%llu", arg->value.u64_value);
#endif
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    // an errset_t is a u32 at run time and prints its name
    if (arg->rtype->hash == hash_string(ERRSET_IDENT)) {
        char *name = ERRSET_NAME(arg->value.u32_value);
        VOID write(STDOUT_FILENO, name, strlen(name));
        return;
    }
    if (arg->rtype->kind == TYPE_UINT32) {
        int n = sprintf(sprint_buf, "%u", arg->value.u32_value);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    if (arg->rtype->kind == TYPE_UINT16) {
        int n = sprintf(sprint_buf, "%u", arg->value.u16_value);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    if (arg->rtype->kind == TYPE_UINT8) {
        int n = sprintf(sprint_buf, "%u", arg->value.u8_value);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    if (arg->rtype->kind == TYPE_INT || arg->rtype->kind == TYPE_INT64) {
#ifdef __LINUX
        int n = sprintf(sprint_buf, "%ld", arg->value.i64_value);
#else
        int n = sprintf(sprint_buf, "%lld", arg->value.i64_value);
#endif

        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    if (arg->rtype->kind == TYPE_INT32) {
        int n = sprintf(sprint_buf, "%d", arg->value.i32_value);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    if (arg->rtype->kind == TYPE_INT16) {
        int n = sprintf(sprint_buf, "%d", arg->value.i16_value);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    if (arg->rtype->kind == TYPE_INT8) {
        int n = sprintf(sprint_buf, "%d", arg->value.i8_value);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }
    if (arg->rtype->kind == TYPE_BOOL) {
        char *raw = "false";
        if (arg->value.bool_value) {
            raw = "true";
        }
        VOID write(STDOUT_FILENO, raw, strlen(raw));
        return;
    }
    if (arg->rtype->kind == TYPE_NULL) {
        char *raw = "null";
        VOID write(STDOUT_FILENO, raw, strlen(raw));
        return;
    }

    if (arg->rtype->kind == TYPE_ENUM) {
        int n = sprintf(sprint_buf, "0x%" PRIx64, arg->value.u64_value);
        VOID write(STDOUT_FILENO, sprint_buf, n);
        return;
    }

    // 其他所有类型都打印 ptr 地址
    int n = sprintf(sprint_buf, "%p", value_ptr);
    VOID write(STDOUT_FILENO, sprint_buf, n);
}


void print(n_vec_t args) {
    // any_trans 将 int 转换成了堆中的一段数据，并将堆里面的其实地址返回了回去
    // 所以 args.data 是一个堆里面的地址，其指向的堆内存区域是 [any_start_ptr1, any_start_ptr2m, ...]
    addr_t base = (addr_t) args.data;// 把 data 中存储的值赋值给 p
    uint64_t element_size = sizeof(n_any_t);

    DEBUGF("[runtime.print] args len=%lu, data=%p, element_size=%lu", args.length, (void *) base,
           element_size);

    for (int i = 0; i < args.length; ++i) {
        addr_t p = base + (i * element_size);

        // 将 p 中存储的地址赋值给 a, 此时 a 中存储的是一个堆中的地址，其结构是 memory_any_t
        // void* p 只是转换为指针类型，而不会读取其中的值，所以这里 n_any_t* 是目标值, *value 才是读取 p 中的地址
        n_any_t *any_arg = (n_any_t *) p;

        DEBUGF("[runtime.print] any arg i=%d, addr=%p, any_arg_value=%p ", i, (void *) p, any_arg);

        print_arg(any_arg);
    }
}

void println(n_vec_t args) {
    // any_trans 将 int 转换成了堆中的一段数据，并将堆里面的其实地址返回了回去
    // 所以 args.data 是一个堆里面的地址，其指向的堆内存区域是 [any_start_ptr1, any_start_ptr2m, ...]
    addr_t base = (addr_t) args.data;// 把 data 中存储的值赋值给 p
    uint64_t element_size = sizeof(n_any_t);

    DEBUGF("[runtime.println] args len=%lu, data=%p, element_size=%lu", args.length, (void *) base,
           element_size);

    for (int i = 0; i < args.length; ++i) {
        addr_t p = base + (i * element_size);

        // 将 p 中存储的地址赋值给 a, 此时 a 中存储的是一个堆中的地址，其结构是 memory_any_t
        // void* p 只是转换为指针类型，而不会读取其中的值，所以这里 n_any_t* 是目标值, *value 才是读取 p 中的地址
        n_any_t *any_arg = (n_any_t *) p;

        DEBUGF("[runtime.println] any arg i=%d, addr=%p, any_arg_value=%p ", i, (void *) p, any_arg);

        print_arg(any_arg);

        if (i < (args.length - 1)) {
            VOID write(STDOUT_FILENO, space, 1);
        }
    }

    VOID write(STDOUT_FILENO, "\n", 1);
}
