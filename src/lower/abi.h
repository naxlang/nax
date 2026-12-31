#ifndef NAX_SRC_LOWER_ABI_H_
#define NAX_SRC_LOWER_ABI_H_

#include "src/lir.h"

/**
 * An aggregate the native convention passes in registers, as Swift's IRGen passes a value: exploded into its scalars
 * in the body, coerced to the registers of the convention at the call boundary (clang's coerce types, Rust's
 * CastTarget). Each arch only says which bytes go in which register; how the fields get there is the same for all.
 */

// a 16 byte aggregate has 16 scalars at most, an HFA of arm64 4
#define ABI_FIELDS_MAX 16
#define ABI_PARTS_MAX 4

// a scalar of an aggregate, in the order of the layout
typedef struct {
    int64_t offset;
    type_t type;
} abi_field_t;

// the bytes [offset, offset + size) of an aggregate that one register carries: a float register when is_float
typedef struct {
    int64_t offset;
    int64_t size;
    bool is_float;
} abi_part_t;

typedef struct {
    int count;
    abi_part_t parts[ABI_PARTS_MAX];
} abi_parts_t;

// the scalars of t: a field of a kind with no scalar layout of its own (a union, an any) is taken a word at a time
int abi_fields(type_t t, abi_field_t *fields);

// the registers an aggregate of type t is passed and returned in, false when through memory
bool abi_parts(type_t t, abi_parts_t *out);

// the registers parts take, in their order: an int part the next of ints, a float part the next of floats. ni and nf
// count those taken
typedef struct {
    const uint8_t *ints;
    const uint8_t *floats;
    uint8_t ni;
    uint8_t nf;
} abi_regs_t;

// a call passes the parameters of #naked asm in the registers its signature names, and reads its results from those
bool abi_naked(ast_fndef_t *fn);

/**
 * Before sroa: `RETURN p` of an aggregate returned in registers also gives the fields of p, read before it, in its
 * second operand, and `CALL -> r` gives the fields in its output, stored into a slot r points to after it. sroa keeps
 * the fields in registers when nothing else needs the aggregate in memory
 */
void abi_explode(closure_t *c);

/**
 * Before lower: the fields of such a RETURN and CALL are made into the values of their registers, and taken apart
 * from them, by ops the lower of each arch then lowers as any other
 */
void abi_coerce(closure_t *c);

// lower: an argument of type t in registers, ptr points to it: each part loaded into a temp hinted to its register,
// pushed to use_vars
void abi_lower_arg(closure_t *c, linked_t *list, type_t t, lir_operand_t *ptr, abi_regs_t *regs, slice_t *use_vars);

// lower: a parameter of type t in registers, stored into the slot dst points to
void abi_lower_param(closure_t *c, linked_t *list, type_t t, lir_operand_t *dst, abi_regs_t *regs);

// lower: the values of the registers a RETURN abi_coerce made gives, moved into them
void abi_lower_return(closure_t *c, lir_op_t *op, linked_t *list, abi_regs_t regs);

// lower: a CALL abi_coerce made, its output the registers of the result, then moved into the vars it gave
void abi_lower_call_result(closure_t *c, lir_op_t *op, linked_t *list, abi_regs_t regs);

#endif //NAX_SRC_LOWER_ABI_H_
