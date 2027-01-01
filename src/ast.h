#ifndef NAX_SRC_AST_H_
#define NAX_SRC_AST_H_

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "module_index.h"
#include "package.h"
#include "types.h"
#include "utils/assertf.h"
#include "utils/ct_list.h"
#include "utils/sc_map.h"
#include "utils/slice.h"
#include "utils/stack.h"
#include "utils/table.h"
#include "utils/type.h"

typedef enum {
    AST_EXPR_LITERAL = 1, // 常数值 => 预计将存储在 data 段中
    AST_EXPR_BINARY,
    AST_EXPR_UNARY,
    AST_EXPR_TERNARY, // condition ? consequent : alternate
    AST_EXPR_IDENT,
    AST_EXPR_AS,
    AST_EXPR_IS,
    AST_EXPR_TAGGED_UNION_ELEMENT, // is option.some
    AST_EXPR_TAGGED_UNION_NEW, // Option.some(42)

    // marco
    AST_MACRO_EXPR_SIZEOF,
    AST_MACRO_EXPR_OFFSETOF, // @offsetof(T, field)
    AST_MACRO_EXPR_REFLECT_HASH,
    AST_MACRO_EXPR_TYPE_EQ,
    AST_MACRO_EXPR_DEFAULT,
    AST_MACRO_ASYNC,

    AST_EXPR_NEW, // new person

    AST_EXPR_MAP_ACCESS,
    AST_EXPR_VEC_ACCESS,
    AST_EXPR_VEC_SLICE,
    AST_EXPR_ARRAY_ACCESS,
    AST_EXPR_TUPLE_ACCESS,
    AST_EXPR_STRUCT_SELECT,

    AST_EXPR_ENV_ACCESS,

    AST_EXPR_VEC_NEW, // [1, 2, 3]
    AST_EXPR_ARRAY_NEW, // [1, 2, 3]
    AST_EXPR_VEC_REPEAT_NEW, // [0;12]
    AST_EXPR_ARRAY_REPEAT_NEW, // [0;12]
    AST_EXPR_EMPTY_CURLY_NEW, // {}
    AST_EXPR_MAP_NEW, // {"a": 1, "b": 2}
    AST_EXPR_SET_NEW, // {1, 2, 3, 4}
    AST_EXPR_TUPLE_NEW, // (1, 1.1, true)
    AST_EXPR_TUPLE_DESTR, // (var_a, var_b, (var_c, var_d))
    AST_EXPR_STRUCT_NEW, // person {a = 1; b = 2}
    AST_EXPR_BLOCK,
    AST_EXPR_QUOTE, // quote { ... } inside a macro body, evaluated at compile time only
    AST_EXPR_ASM_REG, // R0, SP or amd64.RAX inside an asm body
    AST_EXPR_ASM_MEM, // [base + index * scale + disp] inside an asm body

    // 抽象复合类型
    AST_EXPR_ACCESS,
    AST_EXPR_SELECT,
    AST_VAR_DECL,

    // stmt
    AST_STMT_EXPR_FAKE,
    AST_STMT_BREAK,
    AST_STMT_CONTINUE,
    AST_STMT_MOD,
    AST_STMT_IMPORT,
    AST_STMT_VARDEF,
    AST_STMT_CONSTDEF,
    AST_STMT_ERRSET,
    AST_STMT_VAR_TUPLE_DESTR,
    AST_STMT_ASSIGN,
    AST_STMT_GLOBAL_ASSIGN,
    AST_STMT_RET,
    AST_STMT_RETURN,
    AST_STMT_IF,
    AST_STMT_THROW,
    AST_STMT_DEFER,
    AST_STMT_FOR_ITERATOR,
    AST_STMT_FOR_COND,
    AST_STMT_FOR_TRADITION,
    AST_STMT_TYPEDEF,
    AST_STMT_SELECT,
    AST_CALL,
    AST_CATCH,
    AST_MATCH,
    AST_FNDEF, // fn def (其包含 body)
    AST_STMT_ENV_CLOSURE, // closure def
    AST_STMT_ASM, // one instruction of an asm body
    AST_STMT_ASM_LABEL, // name: inside an asm body

    AST_MACRO_CALL,
} ast_type_t;

typedef enum {
    // ARITHMETIC 运算
    AST_OP_ADD, // +
    AST_OP_SUB, // -
    AST_OP_MUL, // *
    AST_OP_DIV, // /
    AST_OP_REM, // %

    // unary
    AST_OP_NOT, // unary bool !right, right must bool
    AST_OP_NEG, // unary number -right
    AST_OP_BNOT, // unary binary ~right, right must int
    AST_OP_LA, // &var = load addr var
    AST_OP_IA, // indirect addr  *q

    // 位运算
    AST_OP_AND,
    AST_OP_OR,
    AST_OP_XOR,
    AST_OP_LSHIFT,
    AST_OP_RSHIFT,

    AST_OP_LT, // <
    AST_OP_LE, // <=
    AST_OP_GT, // >
    AST_OP_GE, // >=
    AST_OP_EE, // ==
    AST_OP_NE, // !=

    AST_OP_AND_AND, // &&
    AST_OP_OR_OR, // ||
} ast_expr_op_t;

static string ast_expr_op_str[] = {
    [AST_OP_ADD] = "+",
    [AST_OP_SUB] = "-",
    [AST_OP_MUL] = "*",
    [AST_OP_DIV] = "/",
    [AST_OP_REM] = "%",

    [AST_OP_AND] = "&",
    [AST_OP_OR] = "|",
    [AST_OP_XOR] = "^",
    [AST_OP_BNOT] = "~",
    [AST_OP_LSHIFT] = "<<",
    [AST_OP_RSHIFT] = ">>",

    [AST_OP_LT] = "<",
    [AST_OP_LE] = "<=",
    [AST_OP_GT] = ">", // >
    [AST_OP_GE] = ">=", // >=
    [AST_OP_EE] = "==", // ==
    [AST_OP_NE] = "!=", // !=
    [AST_OP_OR_OR] = "||",
    [AST_OP_AND_AND] = "&&",

    [AST_OP_NOT] = "!", // unary !right
    [AST_OP_NEG] = "-", // unary -right
};

struct ast_stmt_t {
    int line;
    int column;
    bool error;
    char *macro; // the macro whose expansion produced the node, named at the end of its errors

    ast_type_t assert_type; // 声明语句类型
    void *value;
};

typedef struct {
    int line;
    int column;
    char *macro; // the macro whose expansion produced the node, named at the end of its errors
    ast_type_t assert_type; // 表达式断言
    type_t type; // 表达式自身的类型
    type_t target_type; // 表达式赋值的目标的 type
    void *value;
} ast_expr_t;

typedef struct {
} ast_continue_t;

typedef struct {
} ast_break_t;

typedef struct {
    char *literal;
    char *display_literal; // original spelling retained for diagnostics
    uint32_t mark; // the macro expansion the name was written in, 0 outside macros, see local_ident_t
    // source_file_t* of a macro template in another file the name was written in, NULL otherwise. A global
    // name resolves in that file's module, see analyzer_name_scope
    void *source;
} ast_ident;

typedef struct {
    type_t type;

    list_t *properties; // *struct_property_t
    ast_expr_t *default_expr; // scalar expr
    type_t box_type; // new fn(...)(f): the heap struct {entry, captures}
} ast_new_expr_t;

/**
 * a as int
 *
 * union as option.ok
 */
typedef struct {
    type_t target_type;
    ast_expr_t *union_tag;
    char *impl_args_hash; // Specialized receiver used by an interface vtable.

    ast_expr_t src;
} ast_as_expr_t;

/**
 * a is int v
 */
typedef struct {
    type_t target_type;

    ast_expr_t *union_tag; // xxx.xxx

    ast_expr_t *src;
    ast_expr_t *binding;
} ast_is_expr_t;

typedef struct {
    type_t target_type;
} ast_macro_default_expr_t;

typedef struct {
    type_t target_type;
} ast_macro_sizeof_expr_t;

typedef struct {
    type_t target_type;
    char *field;
} ast_macro_offsetof_expr_t;

typedef struct {
    type_t left_type;
    type_t right_type;
} ast_macro_type_eq_expr_t;

typedef struct {
    type_t target_type;
} ast_macro_reflect_hash_expr_t;

// 调用函数
typedef struct {
    type_t return_type; // call return type
    ast_expr_t left;

    list_t *generics_args; // type_t

    list_t *args; // *ast_expr
    bool spread;
    bool inject_self_arg;
} ast_call_t;

typedef struct {
    slice_t *args_copy_stmts; // ast_stmt_t
    ast_fndef_t *closure_fn;
    ast_fndef_t *closure_fn_void;
    ast_call_t *origin_call; // 未封闭之前的 call

    ast_expr_t *flag_expr;
    type_t return_type;
} ast_macro_async_t;

// 一元表达式
typedef struct {
    ast_expr_op_t op; // 取反，取绝对值, 解引用等,取指针，按位取反
    ast_expr_t operand; // 操作对象
} ast_unary_expr_t;

typedef struct {
    slice_t *body;
} ast_block_expr_t;

// One piece of a quote template: a raw token, `$name`, or `$(expr)`
typedef struct {
    // token_t*, raw token, NULL for an escape. Kept untyped because ast.h is included next to
    // system headers that define their own token_t
    void *token;
    char *ident; // $name
    ast_expr_t *expr; // $(expr)
    int line;
    int column;
} ast_quote_item_t;

typedef struct {
    slice_t *items; // ast_quote_item_t*
} ast_quote_expr_t;

typedef struct {
    char *ident; // _ for a register an inst clobbers
    char *constraint; // expr, ident, block, stmt, pat, ty, literal, tt, item, imm, reg, label..., or a fixed register such as amd64.RAX
    bool is_rest; // ...[expr] xs
    int line;
    int column;
} ast_macro_param_t;

typedef struct {
    slice_t *params; // ast_macro_param_t*
    slice_t *outputs; // ast_macro_param_t*, the registers an inst writes: `:(reg rd)`
    ast_expr_t *quote; // -> quote { ... }
    slice_t *body; // -> { ... }, compile-time statements
} ast_macro_arm_t;

typedef struct {
    char *ident;
    bool is_pub;
    void *source; // source_file_t* that defines the macro
    slice_t *arms; // ast_macro_arm_t*
    uint8_t target_arch; // the arch every #target alternative names, 0 when not locked to one
    bool is_inst; // declared with inst: its arms return machine code, a call is an instruction of an asm body
    int line;
    int column;
} ast_macrodef_t;

typedef enum {
    ASM_MOV = 1, // dst = MOV src, `dst = src` is the same
    ASM_LD, // dst = LD [mem]
    ASM_ST, // [mem] = ST src
    ASM_LEA, // dst = LEA [mem], or the address of a global symbol
    ASM_ALLOCA, // dst = ALLOCA T, the address of room for a T in the frame
    ASM_BINARY, // dst = OP a, b
    ASM_UNARY, // dst = OP a
    ASM_CONVERT, // dst = OP a, between two widths or between int and float
    ASM_BITCAST, // dst = BITCAST a, the same bits in a type of the same width
    ASM_SET, // bool = OP a, b
    ASM_BRANCH, // OP a, b, label
    ASM_JMP, // JMP label
    ASM_CALL, // dst = fn(args) or fn(args), the abi moves the arguments and the result
    ASM_RAW_CALL, // CALL fn, the call instruction alone
    ASM_RET, // RET or RET a
    ASM_NOP,
} asm_kind_t;

typedef struct {
    char *name;
    asm_kind_t kind;
    lir_opcode_t code;
    bool is_float; // the F instructions take float operands
    bool is_vector; // the V instructions take 128 bit vectors
} asm_inst_t;

asm_inst_t *asm_inst_find(char *name);

// UEXT and SEXT take [memory] as u8 too, one load that extends
static inline bool asm_inst_extends(asm_inst_t *inst) {
    return inst->code == LIR_OPCODE_UEXT || inst->code == LIR_OPCODE_SEXT;
}

// R5 = CALL f(R5, arm64.X8), or without the results JMP f(R5, arm64.X8), as the signature of #naked asm f writes it
char *ast_naked_call(ast_fndef_t *fn, char *inst);

// `fn(args)` is a call without a mnemonic
asm_inst_t *asm_inst_call();

// a register inside an asm body, a generic one such as R0 and SP, or an arch one such as amd64.RAX
typedef struct {
    char *name; // R0, SP, RAX
    char *arch; // amd64, arm64 or riscv64 for an arch register, NULL for a generic one
} ast_asm_reg_t;

// [base + index * scale + disp]: the parser keeps the terms after the base, the analyzer sorts them
typedef struct {
    ast_expr_t *base;
    slice_t *terms; // ast_expr_t*, a term after '-' is a negation
    ast_expr_t *index; // a variable or a register, NULL without one
    uint8_t scale;
    int64_t disp;
    slice_t *layouts; // ast_expr_t*, the @offsetof and @sizeof terms: infer adds them to disp
    type_t type; // what UEXT and SEXT read there, the u8 of [p] as u8
} ast_asm_mem_t;

typedef struct {
    char *ident;
    uint32_t mark;
    char *unique; // the label in the lir, set by the analyzer
} ast_asm_label_t;

// A user macro call recorded by the parser and expanded by the macro expand pass
typedef struct {
    char *ident;
    char *qualifier; // alias in alias.@name(...), NULL for a macro of the same module
    slice_t *args; // each arg is a slice_t* of token_t*
    int line;
    int column;
    void *source; // source_file_t* of the module being parsed, errors at the call are reported in it
    void *scope; // source_file_t* where the call was written, its module and imports resolve the name
    bool in_asm; // written in an asm body, the expansion is parsed as asm statements
    bool inst_form; // written as NAME operands, an undefined name reads as an unknown instruction
    bool top_level; // written at the top level of a file, the expansion is declarations
    bool label_form; // written as #name args above a declaration, which is the last argument
    slice_t *dsts; // ast_asm_dst_t*, the results in `lo, hi = @UMUL(a, b)`, NULL without them
    ast_block_expr_t *block; // expression position: the expansion becomes this block
    ast_stmt_t *stmt; // statement position: the expression statement holding the call
    slice_t *stmt_list; // statement position: the list holding stmt, the expansion is spliced into it
    int depth; // nesting depth of expansions, guards against unbounded recursion
    bool expanded;
} ast_macro_call_t;

// 二元表达式
typedef struct {
    ast_expr_op_t op; // +/-/*// 等 二元表达式
    ast_expr_t right;
    ast_expr_t left;
} ast_binary_expr_t;

// 三元表达式 condition ? consequent : alternate
typedef struct {
    ast_expr_t condition;
    ast_expr_t consequent;
    ast_expr_t alternate;
} ast_ternary_expr_t;

typedef enum {
    PARAM_SELF_NULL = 0,
    PARAM_SELF_T, // int/float/bool/anyptr/string/vec/map/chan/
    PARAM_SELF_REF_T, // &self
    PARAM_SELF_PTR_T,
} ast_param_self_kind_t;

// 值类型
typedef struct {
    type_kind kind;
    char *value;
    int64_t len; // string 时 len
    bool flipped; // the value is ~ of a number without a type: the bits above the type it takes do not count
} ast_literal_t; // 标量值

// (xx, xx, xx)
typedef struct {
    // var 中, ast_expr 的 type 是  ast_var_decl 和 ast_tuple_destr
    // assign 中 (a, b, (c.e, d[0])) = (1, 2) ast_expr 可能是所有 operand 类型，包括 ast_tuple_destr 自身
    list_t *elements; // ast_expr
} ast_tuple_destr_t;

// 仅仅包含了声明
// int a;
typedef struct {
    char *ident;
    type_t type;

    bool is_pub; // module 外可见, 默认 false

    ast_fndef_t *bound_fn; // Statically known callback target of an immutable local.
    bool written; // Assigned or addressed anywhere in the lexical scope.
    bool shared_capture; // The variable lives in a shared .n cell.
    bool address_taken; // `&x`, or a call that takes *self: a local scalar then needs a stable slot across SSA definitions.
    uint32_t mark; // the macro expansion the name was written in, 0 outside macros, see local_ident_t
    ast_expr_t *reg; // #naked asm: the register a parameter or a result is in
} ast_var_decl_t;

typedef struct {
    ast_expr_t *expr; // where the result goes: a variable, a register or memory
    ast_var_decl_t *decl; // set when the line declares the variable, `T name =` or `name =` the first time
    bool is_reg_decl; // `T REG =`, the line gives the register a type, expr is the register
    type_t reg_type; // the type of the register when is_reg_decl is set
} ast_asm_dst_t;

typedef struct {
    asm_inst_t *inst;
    int line; // where the instruction name is, errors about the instruction point there
    int column;
    slice_t *dsts; // ast_asm_dst_t*
    slice_t *srcs; // ast_expr_t*, the label of a branch is an ident, CALL has a single call expression
    type_t type; // the type the instruction works on, set by infer
    type_t slot; // ALLOCA: the type it makes room for

    // a call of a declared inst, the built-in instruction above is NULL then
    ast_macrodef_t *macro;
    ast_macro_arm_t *arm; // the arm infer picks for the operands
    uint32_t label_mask; // the srcs that are labels, set by the analyzer
} ast_asm_inst_t;

typedef struct {
    char *ident;
    type_t type;
    ast_expr_t *right;
    bool processing;
    bool is_pub; // module 外可见, 默认 false
    source_file_t *source; // the file that declares a global const, NULL for a local one
} ast_constdef_stmt_t;

// `errdef NAME 'message'` registers a named error, an errset, that is public to every importer. Its
// identity is the declaration itself: `id` is unique across the whole program and 0 is never assigned.
typedef struct {
    char *ident;
    char *msg; // the optional message, NULL without one
    int64_t id;
} ast_errset_stmt_t;

typedef struct {
    ast_expr_t left; // a  或 foo.bar.car 或者 d[0] 或者 (xx, xx, xx)
    ast_expr_t right;
    ast_var_decl_t *var_decl; // ref global var decl
    bool compound; // a += b, the left of the binary expr in right is the left here
} ast_global_assign_stmt_t, ast_assign_stmt_t;

// 包含了声明与赋值，所以统称为定义
typedef struct {
    ast_var_decl_t var_decl; // 左值
    ast_expr_t *right; // 右值
    uint8_t *global_data; // global_eval pass 生成的编译期初始化数据
    char *rel_path; // declaring source file for multi-file module diagnostics
} ast_vardef_stmt_t;

typedef struct {
    ast_expr_t expr;
} ast_expr_fake_stmt_t, ast_ret_stmt_t;

// 基于 tuple 解构语法的变量快速赋值
// var (a, b, (c, d)) = (1, 2, (3, 4))
// 通过 tuple destruct 快速定义变量
typedef struct {
    ast_tuple_destr_t *tuple_destr;
    ast_expr_t right;
} ast_var_tuple_def_stmt_t;

typedef struct {
    ast_expr_t condition;
    slice_t *consequent; // ast_stmt
    slice_t *alternate;
} ast_if_stmt_t;

/**
 * for (true) {}
 */
typedef struct {
    ast_expr_t condition;
    slice_t *body;
} ast_for_cond_stmt_t;

/**
 * throw "not found"
 */
typedef struct {
    ast_expr_t error;
} ast_throw_stmt_t;

typedef struct {
    ast_expr_t expr; // expr type must union type
} ast_boom_t;

/**
 * int a = b[1].c() catch err {}
 * a.b = d() catch err {}
 *
 * expr() catch err {}
 */
typedef struct {
    ast_expr_t try_expr;
    ast_var_decl_t catch_err;
    slice_t *catch_body;
} ast_catch_t;

/**
 * match nice {
	test() -> 12
	int|string -> {
		int a = 1
		break a
	}
	_ -> 12
}
 */


/**
 * 条件表达式模式和常量两种模式, 其实只有一种模式，主要是看 case 的类型
 */
typedef struct {
    // cond 可以是常量，也可以是具体表达式(包含 match 模式下的特殊类型表达式。比如 n if xxx, is xxx)
    // 当多个常量使用 | 分隔时，进行分解生成 cond
    list_t *cond_list;

    bool is_default; //  使用了 ident 并且 ident 是 _, 在 analyzer 阶段会被解析为 default。default 必须在最后一栏

    bool insert_auto_as;
    slice_t *handle_body;
} ast_match_case_t;

typedef struct {
    ast_expr_t *subject;
    slice_t *cases; // ast_match_case*
} ast_match_t;


/**
 * for (int i = 0; i < 100; i++) {}
 */
typedef struct {
    ast_stmt_t *init;
    ast_expr_t cond;
    ast_stmt_t *update;
    slice_t *body;
} ast_for_tradition_stmt_t;

/**
 * for (key,value in list)
 * for (key in list)
 */
typedef struct {
    ast_expr_t iterate; // list, foo.list, bar[0]

    // for i in start..end {}
    bool is_range;
    ast_expr_t range_start;
    ast_expr_t range_end;

    ast_var_decl_t first; // 类型推导, type 可能是 int 或者 string
    ast_var_decl_t *second; // value 可选，可能为 null
    slice_t *body;
} ast_for_iterator_stmt_t;

typedef struct {
    ast_expr_t *expr;
} ast_return_stmt_t;

typedef struct {
    slice_t *body; // ast_stmt
} ast_defer_stmt_t;

// mod <ident>, only valid at the head of a file, marks this file as a source part of its directory module
typedef struct {
    char *ident;
} ast_mod_stmt_t;

// Selective import item: {sqrt, pow, Pi as pi}
typedef struct {
    char *ident; // symbol name to import
    char *alias; // optional alias (NULL if not aliased)
} ast_import_select_item_t;

// import "module_path" module_name alias
typedef struct {
    // file or package one of the two
    char *file; // import 'xxx' or
    slice_t *ast_package; // a.b.c.d package 字符串数组
    char *as; // import "foo/bar" as xxx, import 别名，没有别名则使用 bar 作为名称

    // Selective import support: import math.{sqrt, pow, Pi as pi}
    bool is_selective; // true if using {item1, item2} syntax
    slice_t *select_items; // slice of ast_import_select_item_t*, NULL if not selective

    // 通过上面的 file 或者 package 解析出的完整 package 路径
    // full_path 对应的 module 会属于某一个 package, 需要记录一下对应的 package conf, 否则单凭一个 full_path 还不足以定位到
    // 对应的 package.toml
    uint8_t module_type;
    char *full_path;
    toml_table_t *package_conf;
    char *package_dir; // 这也是 import module 的 workdir
    bool use_links;

    char *module_ident; // user-facing logical module name
    char *module_key; // package-instance-qualified symbol table prefix
    struct module_unit_t *module_unit; // the resolved ModuleUnit, NULL in single-file compatibility mode
} ast_import_t;

// Tracks a selective import reference for symbol resolution
typedef struct {
    char *module_ident; // The module the symbol comes from
    char *original_ident; // Original symbol name in that module
    ast_import_t *import; // Reference to parent import
} ast_import_select_t;

/**
 * 虽然共用了 ast_struct_property, 但是使用的字段是不同的，
 * 使用了 key, value
 * people {
 *    a = 1,
 *    b = 2,
 *    c = 3
 * }
 */
typedef struct {
    char *ident; // ident 冗余

    // parser 阶段是 typedef ident
    // infer 完成后是 typeuse_struct
    type_t type;

    list_t *properties; // struct_property_t
} ast_struct_new_t;

// 1. a.b
// 2. a.c.b
// 3. a[1].b
// 4. a().b
// ...
// a_233().b 左值可以编译成
// call a_233;
// type.b = 12; ??
// module_name.test
typedef struct {
    ast_expr_t left; // left is struct or package
    string key;
    // generic args for left type: foo<T>.bar
    list_t *type_args; // type_t
} ast_expr_select_t;

/**
select {
    ch.on_recv() -> msg {
        continue
    }
    ch.on_send(msg) -> {
        break
    }
    _ -> {
    }
}
*/
typedef struct {
    ast_call_t *on_call; // 可选
    ast_var_decl_t *recv_var; // 可选
    bool is_recv;
    bool is_default; // default 没有 on_call 和 recv_var
    slice_t *handle_body;
} ast_select_case_t;

typedef struct {
    slice_t *cases; // ast_select_case_t
    bool has_default;
    int16_t send_count;
    int16_t recv_count;
} ast_select_stmt_t;

typedef struct {
    ast_expr_t instance; // type is ref<struct> or struct
    string key;
    struct_property_t *property; // 冗余方便计算
} ast_struct_select_t;

/**
 * 如何确定 left_type?
 * optimize 表达式阶段生成该值，不行也要行！
 */
typedef struct {
    type_t element_type; // 访问的 value 的类型
    ast_expr_t left;
    ast_expr_t index;
} ast_vec_access_t, ast_array_access_t;

typedef struct {
    type_t element_type; // index 对应的 value 的 type
    ast_expr_t left;
    uint64_t index;
} ast_tuple_access_t;

typedef struct {
    type_t key_type;
    type_t value_type;

    ast_expr_t left;
    ast_expr_t key;
} ast_map_access_t;

// foo.bar[key()], bar[]
typedef struct {
    ast_expr_t left; // string/list/map/set/tuple
    ast_expr_t key;
} ast_access_t;

typedef struct {
    ast_expr_t left;
    ast_expr_t start;
    ast_expr_t end;
} ast_vec_slice_t;

// [1,a.b, call()]
typedef struct {
    list_t *elements; // ast_expr
} ast_array_new_t;

typedef struct {
    ast_expr_t default_element; // ast_expr
    ast_expr_t length_expr;
} ast_array_repeat_new_t, ast_vec_repeat_new_t;

typedef struct {
    list_t *elements; // ast_expr, nullable
} ast_vec_new_t;

typedef struct {
    ast_expr_t key;
    ast_expr_t value;
} ast_map_element_t;

// {key: value}
// var s = {1, 2, 3, call(), xxx}
typedef struct {
    list_t *elements; // ast_map_element or ast_expr
} ast_map_new_t, ast_set_new_t, ast_empty_curly_new_t;

// var s = (1, 2, 2.14, 1.15, true)
typedef struct {
    list_t *elements; // 值为 ast_expr
} ast_tuple_new_t;

typedef struct {
    type_t union_type; // 完整的 enum 类型
    char *tagged_name; // infer 时用于定位具体的 enum
    tagged_union_element_t *element; // find element by tagged_name

    ast_expr_t *arg;
} ast_tagged_union_t;

typedef struct {
    int index;
    char *unique_ident;
} ast_env_access_t;

typedef struct {
    list_t *elements;
} ast_generics_constraints;

typedef struct {
    char *ident; // generic param
    ast_generics_constraints constraints;
} ast_generics_param_t;

/**
 * type my_int = int
 * type my_string =  string
 * type my_my_string =  my_string
 * type my = struct {}
 */
typedef struct {
    string ident; // my_int (自定义的类型名称)
    list_t *params; // *ast_generics_param|null
    type_t type_expr; // int (类型)
    bool is_alias; // 是否仅作为别名
    bool is_interface; // 快速识别
    bool is_enum;
    bool is_tagged_union;
    list_t *impl_interfaces; // type_t, typedef 可以实现多个接口, 对于 interface 来说则是自身扩展
    struct sc_map_sv method_table; // key = ident, value = ast_fndef_t
    int64_t hash;
    bool is_pub; // module 外可见, 默认 false
    struct infer_log_t *infer_log; // what reducing type_expr adds to the program, NULL when it was added right away
    bool is_unreduced; // type_expr cannot be reduced, each fn that names the type finds the error
} ast_typedef_stmt_t;

typedef struct {
    ast_expr_t *source; // Expression in the enclosing function.
    int64_t offset;
    bool shared;
} ast_capture_t;

// 这里包含 body, 所以属于 def
typedef enum {
    AST_INLINE_AUTO = 0,
    AST_INLINE_ALWAYS, // #inline always: every direct call is inlined, a call that cannot be is an error
    AST_INLINE_NEVER, // #inline never: every call stays a call
} ast_inline_kind_t;

// Where infer is with a fn. It works on many fns at a time, see src/semantic/infer.c
typedef struct {
    atomic_bool reached; // a fn of the source: something in the program names it, see infer_reach
    struct infer_log_t *decl_log; // a fn of the source: what reducing its types adds to the program
    struct infer_item_t *item; // infers the body and those of the local fns
    bool returns_fn; // the return type is the fn the body returns, so whoever calls it needs the body inferred
    struct infer_item_t *body_by; // returns_fn: the item inferring the body, NULL when it is done
    struct infer_log_t *body_log; // returns_fn: what inferring the body adds to the program
    ast_fndef_t *special_of; // a specialized fn: the template it was copied from
    struct infer_item_t *special_by; // a specialized fn: the item making it, NULL when it is made
    atomic_bool special_made; // a specialized fn: any thread may use it
    struct infer_log_t *special_log; // a specialized fn: what making it adds to the program
} infer_fn_t;

struct ast_fndef_t {
    // 可执行文件中的 label, symbol 中表现为 FN 类型，但是如果 fn 引用了外部的环境，则不能直接调用该 fn, 需要将 fn 关联的环境一起传递进来
    char *symbol_name;

    type_t return_type;
    list_t *params; // ast_var_decl_t*
    bool rest_param;
    slice_t *body; // ast_stmt* 函数体
    void *closure; // closure 数据冗余

    ast_fndef_t *callback_template;
    ast_fndef_t *callback_base; // the fn this one specializes for its callbacks, or that of the fn around it
    bool body_inferred;
    bool return_bound;
    infer_fn_t infer;

    // infer call 时具体为 generics_params 分配的 args, 不需要单独初始化
    table_t *generics_args_table;
    char *generics_args_hash; // 基于 gen args 计算的 hash 值，可以唯一标记当前函数

    // example:
    // fn list_first<T,U>()
    // fn vec<T>.first()
    list_t *generics_params; // ast_generic_param

    type_t impl_type;
    ast_param_self_kind_t self_kind;

    list_t *captures; // ast_capture_t, in lexical order

    type_t type; // 类型冗余一份

    // 默认为 null, 当前函数为泛型 fn 时才会有值，local fn 同样有值且和 global fn 同值
    // key is generic->ident, value is *type_t
    table_t *generic_assign;

    // 默认为 null，如果是 local fn, 则指向定义的 global fn
    struct ast_fndef_t *global_parent;

    // 仅当前 fn 为 global fn 时才有可能存在一个或者多个 child_fndefs
    slice_t *local_children;

    // analyzer 时赋值
    bool is_local; // 是否是全局函数
    bool is_tpl; // 是否是 tpl 函数

    bool is_impl; // 是否是 impl fn
    // impl fn without self receiver
    bool is_static;
    bool is_x; // the fn belongs to an .x module (x mode)
    bool is_asm; // declared with asm, the body is asm statements
    bool is_naked; // #naked asm: no prologue, no epilogue and no abi moves
    list_t *naked_results; // ast_var_decl_t, #naked asm: the registers its results are in
    uint8_t inline_kind; // ast_inline_kind_t: #inline always forces the inlining of its calls, #inline never forbids it
    table_t *asm_reg_types; // asm: register name -> type_t*, the registers `T REG =` gave a type
    table_t *asm_reg_mentions; // asm: register name -> name, the registers the body named so far
    int64_t asm_vector_bytes; // asm: the bytes of the widest vector an inst or a CALL has in one register, else 0
    uint8_t target_arch; // the arch every #target alternative names, 0 when not locked to one

    bool is_errable;

    // tpl fn 可以自定义 #linkid 宏, 用来自定义链接符号名称
    char *linkid;
    // parser 暂存 #where 约束，进入 parser_fndef_stmt 后会并入 generics_params
    list_t *pending_where_params; // ast_generics_param_t

    // 当 self_kind == PARAM_SELF_T 时，interface 存储指针数据但方法期望值类型
    // receiver_wrapper 用于接收指针参数，解引用后调用原函数
    char *receiver_wrapper_ident;

    bool is_generics; // 是否是泛型

    bool is_async; // coroutine closure fn, default is false
    bool is_pub; // module 外可见, 默认 false

    bool is_test;
    char *test_name;

    // catch err { 12 }
    ct_stack_t *ret_target_types;

    // dump error
    char *fn_name;
    char *fn_name_with_pkg;
    char *rel_path;
    int column;
    int line;
    module_t *module; // module 绑定
};

ast_ident *ast_new_ident(char *literal);

ast_fndef_t *ast_fndef_copy(module_t *m, ast_fndef_t *temp);

ast_expr_t *ast_expr_copy(module_t *m, ast_expr_t *temp);

// a number literal, or one negated: -1
static inline bool ast_is_number_literal(ast_expr_t *e) {
    if (e->assert_type == AST_EXPR_UNARY && ((ast_unary_expr_t *) e->value)->op == AST_OP_NEG) {
        e = &((ast_unary_expr_t *) e->value)->operand;
    }
    if (e->assert_type != AST_EXPR_LITERAL) return false;
    ast_literal_t *literal = e->value;
    return is_number(literal->kind);
}

static bool ast_is_arithmetic_op(ast_expr_op_t op) {
    return op == AST_OP_LSHIFT ||
           op == AST_OP_RSHIFT ||
           op == AST_OP_AND ||
           op == AST_OP_OR ||
           op == AST_OP_XOR ||
           op == AST_OP_REM ||
           op == AST_OP_ADD ||
           op == AST_OP_SUB ||
           op == AST_OP_MUL ||
           op == AST_OP_DIV;
}

static bool ast_is_logic_op(ast_expr_op_t op) {
    return op == AST_OP_OR_OR ||
           op == AST_OP_AND_AND ||
           op == AST_OP_LT ||
           op == AST_OP_LE ||
           op == AST_OP_GT ||
           op == AST_OP_GE ||
           op == AST_OP_EE ||
           op == AST_OP_NE;
}

static inline ast_generics_param_t *ast_generics_param_new(int line, int column, char *ident) {
    ast_generics_param_t *param = NEW(ast_generics_param_t);
    param->ident = ident;

    param->constraints.elements = ct_list_new(sizeof(type_t));
    return param;
}

static inline ast_expr_t *ast_ident_expr(int line, int column, char *literal) {
    ast_expr_t *expr = NEW(ast_expr_t);
    expr->assert_type = AST_EXPR_IDENT;
    expr->value = ast_new_ident(literal);
    expr->line = line;
    expr->column = column;
    return expr;
}

static inline ast_expr_t *ast_int_expr(int line, int column, uint64_t number) {
    ast_expr_t *expr = NEW(ast_expr_t);
    expr->assert_type = AST_EXPR_LITERAL;
    expr->line = line;
    expr->column = column;
    ast_literal_t *literal = NEW(ast_literal_t);
    literal->kind = TYPE_INT;
    literal->value = itoa(number);
    expr->value = literal;
    return expr;
}

static inline ast_expr_t *ast_string_expr(int line, int column, char *value) {
    ast_expr_t *expr = NEW(ast_expr_t);
    expr->assert_type = AST_EXPR_LITERAL;
    expr->line = line;
    expr->column = column;
    ast_literal_t *literal = NEW(ast_literal_t);
    literal->kind = TYPE_STRING;
    literal->value = value;
    literal->len = value ? (int64_t) strlen(value) : 0;
    expr->value = literal;
    return expr;
}

static inline ast_expr_t *ast_bool_expr(int line, int column, bool b) {
    ast_expr_t *expr = NEW(ast_expr_t);
    expr->assert_type = AST_EXPR_LITERAL;
    expr->line = line;
    expr->column = column;
    ast_literal_t *literal = NEW(ast_literal_t);
    literal->kind = TYPE_BOOL;
    if (b) {
        literal->value = "true";
    } else {
        literal->value = "false";
    }
    expr->value = literal;
    return expr;
}

static inline ast_expr_t *ast_load_addr(ast_expr_t *target) {
    ast_expr_t *result = NEW(ast_expr_t);

    ast_unary_expr_t *expr = NEW(ast_unary_expr_t);
    expr->operand = *target;
    expr->op = AST_OP_LA;

    result->line = target->line;
    result->column = target->column;
    result->assert_type = AST_EXPR_UNARY;
    result->value = expr;
    result->type = type_ptrof(target->type);
    return result;
}

static inline ast_expr_t *ast_indirect_addr(ast_expr_t *target) {
    ast_expr_t *result = NEW(ast_expr_t);

    ast_unary_expr_t *expr = NEW(ast_unary_expr_t);
    expr->operand = *target;
    expr->op = AST_OP_IA;

    assert(target->type.kind == TYPE_PTR || target->type.kind == TYPE_REF);

    result->line = target->line;
    result->column = target->column;
    result->assert_type = AST_EXPR_UNARY;
    result->value = expr;
    result->type = target->type.ptr->value_type;
    return result;
}

/**
 * 已经 infer 过了
 * @param expr
 * @param target_type
 * @return
 */
static inline ast_expr_t ast_type_as(ast_expr_t expr, type_t target_type) {
    assertf(target_type.status == REDUCTION_STATUS_DONE, "target type not reduction");
    ast_expr_t *result = NEW(ast_expr_t);

    ast_as_expr_t *convert = NEW(ast_as_expr_t);
    convert->src = expr;
    convert->target_type = target_type;

    result->assert_type = AST_EXPR_AS;
    result->value = convert;
    result->type = target_type;
    return *result;
}

static inline bool is_bool_operand_operator(ast_expr_op_t op) {
    return op == AST_OP_AND_AND || op == AST_OP_OR_OR;
}

/**
 * 部分运算符只支持 int 类型数值运算，此时数值类型提升也拯救不了该运算
 * @return
 */
static inline bool is_integer_operator(ast_expr_op_t op) {
    return op == AST_OP_REM || op == AST_OP_LSHIFT || op == AST_OP_RSHIFT || op == AST_OP_AND || op == AST_OP_OR ||
           op == AST_OP_XOR ||
           op == AST_OP_BNOT;
}

static inline bool can_assign(ast_type_t t) {
    if (t == AST_EXPR_IDENT || t == AST_EXPR_ACCESS || t == AST_EXPR_SELECT || t == AST_EXPR_MAP_ACCESS ||
        t == AST_EXPR_VEC_ACCESS ||
        t == AST_EXPR_ENV_ACCESS || t == AST_EXPR_STRUCT_SELECT) {
        return true;
    }
    return false;
}

static inline ast_fndef_t *ast_fndef_new(module_t *m, int line, int column) {
    ast_fndef_t *fndef = NEW(ast_fndef_t);
    fndef->is_async = false;
    fndef->is_pub = false;
    fndef->is_test = false;
    fndef->test_name = NULL;
    fndef->module = module_self(m);
    fndef->rel_path = m->rel_path;
    fndef->symbol_name = NULL;
    fndef->linkid = NULL;
    fndef->pending_where_params = NULL;
    fndef->line = line;
    fndef->column = column;
    fndef->local_children = slice_new();
    fndef->ret_target_types = stack_new();
    fndef->generics_params = NULL;
    fndef->is_impl = false;
    fndef->is_x = m->is_x;
    fndef->captures = ct_list_new(sizeof(ast_capture_t));

    return fndef;
}

#endif // NAX_SRC_AST_H_
