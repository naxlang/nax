#include "flow.h"
#include "utils/helper.h"
#include <stdint.h>

table_t *flow_first_insts(flow_arch_t *arch, slice_t *ops) {
    table_t *first_of = table_new();
    for (int i = 0; i < ops->count; ++i) {
        char *label = arch->label(ops->take[i], NULL);
        if (!label) {
            continue;
        }
        int j = i + 1;
        while (j < ops->count && arch->label(ops->take[j], NULL)) {
            j++;
        }
        if (j < ops->count) {
            table_set(first_of, label, (void *) (intptr_t) (j + 1));
        }
    }
    return first_of;
}

bool flow_label_at(flow_arch_t *arch, slice_t *ops, int from, char *target) {
    char *label;
    for (int j = from; j < ops->count && (label = arch->label(ops->take[j], NULL)); ++j) {
        if (str_equal(label, target)) {
            return true;
        }
    }
    return false;
}

// how many instructions name each label
static table_t *flow_label_refs(flow_arch_t *arch, slice_t *ops) {
    table_t *refs = table_new();
    for (int i = 0; i < ops->count; ++i) {
        if (!arch->label(ops->take[i], NULL)) {
            arch->refs(ops->take[i], refs);
        }
    }
    return refs;
}

/**
 * A jump or a branch whose target starts with a jump, or a branch whose target starts with a branch of the same test,
 * goes where that goes: the `LABEL L; jmp M` block of an edge costs a second jump each time the branch is taken, and
 * the chain of a bool that `&&` or `||` makes, tested once per operand, becomes one jump when an operand decides it
 */
void flow_thread_branches(flow_arch_t *arch, slice_t *ops) {
    table_t *first_of = flow_first_insts(arch, ops);
    for (int i = 0; i < ops->count; ++i) {
        void *a = ops->take[i];
        char *name = arch->target(a);
        if (!name) {
            continue;
        }
        char *to = name;
        void *last = NULL;
        for (int k = 0; k < 16; ++k) {
            intptr_t at = (intptr_t) table_get(first_of, to);
            if (!at) {
                break;
            }
            void *t = ops->take[at - 1];
            char *next = arch->target(t);
            if (!next || t == a || !(arch->ends(t) || (arch->same_test && arch->same_test(a, t))) ||
                str_equal(next, name)) {
                break;
            }
            to = next;
            last = t;
        }
        if (last) {
            ops->take[i] = arch->retarget(a, last);
        }
    }
    table_free(first_of);
}

/**
 * Code after a jump or a ret that no jump reaches is dropped: the `LABEL L; jmp M` blocks of the edges that threading
 * went around. A jump to the label right after it goes too. A label stays, it takes no space
 */
slice_t *flow_drop_unreachable(flow_arch_t *arch, slice_t *ops) {
    table_t *used = flow_label_refs(arch, ops);
    slice_t *kept = slice_capacity_new(ops->count);
    bool dead = false;
    for (int i = 0; i < ops->count; ++i) {
        void *a = ops->take[i];
        bool local;
        char *label = arch->label(a, &local);
        if (label) {
            if (i == 0 || !local || table_get(used, label)) {
                dead = false;
            }
            slice_push(kept, a);
        } else if (!dead) {
            slice_push(kept, a);
            dead = arch->ends(a);
        }
    }
    table_free(used);

    // jmp L; LABEL..; LABEL L
    slice_t *out = slice_capacity_new(kept->count);
    for (int i = 0; i < kept->count; ++i) {
        void *a = kept->take[i];
        char *target = arch->ends(a) ? arch->target(a) : NULL;
        if (!target || !flow_label_at(arch, kept, i + 1, target)) {
            slice_push(out, a);
        }
    }
    return out;
}

/**
 * jcc L; mov r, s; L: -> one instruction that the arch selects with, a cmov or a csel: the flags keep the value or
 * take the other one, no branch to predict. The min, max and clamp of an `if a < x { x = a }`
 */
slice_t *flow_select_moves(flow_arch_t *arch, slice_t *ops) {
    table_t *refs = flow_label_refs(arch, ops);
    slice_t *kept = slice_capacity_new(ops->count);
    for (int i = 0; i < ops->count; ++i) {
        void *a = ops->take[i];
        char *target = arch->target(a);
        // the move after the labels of its block that nothing jumps to
        int at = i + 1;
        char *label;
        while (target && at < ops->count && (label = arch->label(ops->take[at], NULL))) {
            if (table_get(refs, label)) {
                target = NULL;
                break;
            }
            at++;
        }
        void *sel = target && flow_label_at(arch, ops, at + 1, target) ? arch->select(a, ops->take[at]) : NULL;
        if (sel) {
            slice_push(kept, sel);
            i = at;
            continue;
        }
        slice_push(kept, a);
    }
    table_free(refs);
    return kept;
}
