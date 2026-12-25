#include "src/binary/encoding/amd64/asm.h"
#include "src/binary/encoding/arm64/asm.h"
#include "src/lir.h"
#include "tests/test.h"

// the ops of the fn named name with the code
static int count_ops(char *name, lir_opcode_t code) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            count += ((lir_op_t *) node->value)->code == code;
        }
    }
    return count;
}

// the amd64 instructions of the fn named name whose name starts with prefix
static int count_insts(char *name, char *prefix) {
    symbol_t *symbol = symbol_table_get_noref(name);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->asm_operations->count; ++i) {
        amd64_asm_inst_t *inst = c->asm_operations->take[i];
        count += strncmp(inst->name, prefix, strlen(prefix)) == 0;
    }
    return count;
}

// the arm64 instructions of the fn named name with the opcode
static int count_arm64(char *name, int opcode) {
    symbol_t *symbol = symbol_table_get_noref(name);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->asm_operations->count; ++i) {
        count += ((arm64_asm_inst_t *) c->asm_operations->take[i])->raw_opcode == opcode;
    }
    return count;
}

// The ifs amd64 and arm64 turn into a min, a max and a conditional select (floats on NaN, +0 and -0, ints, bools of a
// compare, a && b and a || b), the branches a test before them decided, and the loops a jmp enters and continues at
// their condition
static void test_basic() {
    char *raw = exec_output();
    char *str = "nan,nan,nan,nan,nan,11 nan,nan,-0,nan,nan,11 nan,nan,+0,nan,nan,11 nan,nan,15,nan,nan,11 nan,nan,-20,nan,nan,11 \n"
                "-0,-0,nan,-0,-0,11 -0,-0,-0,-0,-0,12 -0,-0,+0,+0,-0,12 -0,15,15,-0,-0,11 -20,-0,-0,-20,-0,21 \n"
                "+0,+0,nan,+0,+0,11 +0,+0,-0,-0,+0,12 +0,+0,+0,+0,+0,12 +0,15,15,+0,+0,11 -20,+0,+0,-20,+0,21 \n"
                "15,15,nan,15,15,11 -0,15,15,-0,15,21 +0,15,15,+0,15,21 15,15,15,15,15,12 -20,15,15,-20,15,21 \n"
                "-20,-20,nan,-20,+0,11 -20,-0,-0,-20,+0,11 -20,+0,+0,-20,+0,11 -20,15,15,-20,+0,11 -20,-20,-20,-20,+0,12 \n"
                "302 300 303 4302 4300 4303 401 400 403 4401 4400 4403 | 0 3 0 8 \n"
                "302 300 303 502 500 503 301 300 303 501 500 503 | 1 2 0 8 \n"
                "302 300 303 4302 4300 4303 301 300 303 4301 4300 4303 | -1 2 2 9 \n"
                "2302 2300 2303 2302 2300 2303 1301 1300 1303 1301 1300 1303 | -1 2 0 9 \n"
                "9280 8480 17120 14 18\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
    if (BUILD_ARCH == ARCH_RISCV64) {
        return 0;
    }
    // the phis of the ifs: the max and min of the compared floats, a select of ints, and and or for a && b and a || b
    assert_int_equal(count_ops("main.clamp_hi", LIR_OPCODE_FMIN), 1);
    assert_int_equal(count_ops("main.clamp_lo", LIR_OPCODE_FMAX), 1);
    assert_int_equal(count_ops("main.track_max", LIR_OPCODE_FMAX), 1);
    assert_int_equal(count_ops("main.floor64", LIR_OPCODE_FMAX), 1);
    // v >= m ? m : v is no minss on a NaN
    assert_int_equal(count_ops("main.ge_clamp", LIR_OPCODE_FMIN) + count_ops("main.ge_clamp", LIR_OPCODE_FMAX), 0);
    assert_int_equal(count_ops("main.fpick", LIR_OPCODE_SELECT), 1);
    assert_int_equal(count_ops("main.axis", LIR_OPCODE_SELECT), 2);
    assert_int_equal(count_ops("main.pick_u32", LIR_OPCODE_SELECT), 1);
    assert_int_equal(count_ops("main.neg_k", LIR_OPCODE_SELECT), 2);
    assert_int_equal(count_ops("main.and_or", LIR_OPCODE_AND), 1);
    assert_int_equal(count_ops("main.and_or", LIR_OPCODE_OR), 1);
    if (BUILD_ARCH == ARCH_ARM64) {
        assert_int_equal(count_arm64("main.larger", R_CSEL), 1);
        assert_int_equal(count_arm64("main.and_or", R_CSEL), 2);
        assert_int_equal(count_arm64("main.clamp_hi", R_FCSEL), 1);
        return 0;
    }
    assert_int_equal(count_insts("main.and_or", "cmov"), 2);
}
