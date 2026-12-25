#ifndef NAX_SRC_NATIVE_FLOW_H_
#define NAX_SRC_NATIVE_FLOW_H_

#include "utils/slice.h"
#include "utils/table.h"
#include <stdbool.h>

/**
 * The jumps and labels of the asm of a function, as an arch reads its instructions: the passes over them that every
 * arch runs are written once on top of it
 */
typedef struct {
    // the name of a label, NULL for any other instruction. *local, when given, is whether only this function names it
    char *(*label)(void *a, bool *local);
    // the label a jump or a conditional branch goes to, NULL for any other instruction
    char *(*target)(void *a);
    // a jump or a ret: the next instruction does not run after it
    bool (*ends)(void *a);
    // the conditional branch t, where the conditional branch a goes, tests what a tested. NULL: no arch test does
    bool (*same_test)(void *a, void *t);
    // a copy of a that goes where the jump or the label t goes
    void *(*retarget)(void *a, void *t);
    // counts each label the instruction a names into refs
    void (*refs)(void *a, table_t *refs);
    // `a L; m; L:` as one instruction, NULL when a or m is not one to select with
    void *(*select)(void *a, void *m);
    // a copy of a with operands of its own, NULL when a is not one to copy: a call or a raw instruction
    void *(*copy)(void *a);
    // the conditional branch a with the opposite test, that goes where the jump j goes. NULL when a has none
    void *(*invert)(void *a, void *j);
} flow_arch_t;

// the instructions before the jump or the ret of a run that a jump to it is replaced with, LLVM's tail-dup-size
#define FLOW_TAIL_RUN 2

// label -> 1 + the index of the first instruction after it
table_t *flow_first_insts(flow_arch_t *arch, slice_t *ops);

// the labels from ops[from] on, up to the first instruction, name target
bool flow_label_at(flow_arch_t *arch, slice_t *ops, int from, char *target);

void flow_thread_branches(flow_arch_t *arch, slice_t *ops);

slice_t *flow_drop_unreachable(flow_arch_t *arch, slice_t *ops);

slice_t *flow_select_moves(flow_arch_t *arch, slice_t *ops);

slice_t *flow_invert_branches(flow_arch_t *arch, slice_t *ops);

slice_t *flow_tail_dup(flow_arch_t *arch, slice_t *ops);

#endif //NAX_SRC_NATIVE_FLOW_H_
