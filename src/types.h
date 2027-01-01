#ifndef NAX_TYPES_H
#define NAX_TYPES_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "binary/elf/elf.h"
#include "utils/bitmap.h"
#include "utils/ct_list.h"
#include "utils/linked.h"
#include "utils/sc_map.h"
#include "utils/slice.h"
#include "utils/stack.h"
#include "utils/table.h"
#include "utils/toml.h"
#include "utils/type.h"

#define OUTPUT_EXE 1 // 可执行文件
#define OUTPUT_OBJ 2 // 目标文件(可重定位文件)

typedef uint64_t flag_t;

typedef enum {
    ALLOC_KIND_NULL = 0, // 不需要分配寄存器, 例如 label/symbol
    ALLOC_KIND_STACK = 1, // 必须 spill 到栈中, 例如 LEA 的左值
    ALLOC_KIND_MUST = 2, // 必须分配寄存器
    ALLOC_KIND_SHOULD = 3, // 尽量分配寄存器，但不强制
    ALLOC_KIND_FLOAT = 4, // 浮点常量 kind
} alloc_kind_e;

typedef enum {
    LIR_FLAG_FIRST = 1,
    LIR_FLAG_SECOND,
    LIR_FLAG_ADDEND, // for FMA instructions (MADD/MSUB/FMADD/FMSUB)
    LIR_FLAG_OUTPUT,
    LIR_FLAG_ALLOC_INT,
    LIR_FLAG_ALLOC_FLOAT,
    LIR_FLAG_ALLOC_MUST, // 必须分配寄存器
    LIR_FLAG_ALLOC_SHOULD, // 可以分可以不分配
    LIR_FLAG_ALLOC_NOT, // 绝对不能分配寄存器
    LIR_FLAG_USE,
    LIR_FLAG_DEF,
    LIR_FLAG_INDIRECT_ADDR_BASE,
    LIR_FLAG_INDIRECT_ADDR_INDEX,
    LIR_FLAG_CONST, // var 中存在的是常量
    LIR_FLAG_CALLEE_SAVED, // 标记 callee-saved 寄存器
} lir_flag_t;

typedef enum {
    // 前端
    CT_STAGE_SCANNER = 1,
    CT_STAGE_PARSER,
    CT_STAGE_ANALYZER,
    CT_STAGE_GENERIC,
    CT_STAGE_INFER,
    CT_STAGE_LINEAR,
    CT_STAGE_CFG, // return check 是基于 cfg 的

    // 后端
    CT_STAGE_SSA,
    CT_STAGE_LOWER,
    CT_STAGE_REG_ALLOC,
    CT_STAGE_NATIVE, // 编程了汇编源语，不再受 closure 约束
} ct_stage;

typedef enum {
    MODULE_TYPE_MAIN = 1, // 入口文件
    MODULE_TYPE_COMMON = 2, // 标准 module
    MODULE_TYPE_BUILTIN = 4,
} module_type_t;

// an 8 byte address the linker writes into a global symbol
typedef struct {
    uint64_t offset; // where in the symbol the address goes
    char *name; // the symbol the address points to
    int64_t addend; // bytes past that symbol. Of the rtype in a vtable its index until vtables_locate
    bool is_fn;
} asm_global_reloc_t;

typedef struct {
    char *name; // 符号名称
    size_t size; // 符号大小，单位 byte, 生成符号表的时候需要使用
    uint32_t alignment; // 符号的自然对齐，单位 byte；0 等同于 1
    uint8_t *value; // 符号值
    slice_t *relocs; // asm_global_reloc_t, the addresses in value, NULL when it has none

    // a constant of an op or a vtable, until the closures that made it are merged: the module keeps one symbol for each
    // content, see closure_symbols_merge
    char *const_key; // names the content, NULL for any other symbol
    bool is_vtable;
    bool is_literal; // nothing writes to it
    int const_names; // the names the closure had made when it needed the symbol
    int const_strlen; // of a constant
} asm_global_symbol_t;

// whether the symbol needs no bytes in the file, as a variable without a value
static inline bool asm_global_symbol_is_zero(const asm_global_symbol_t *symbol) {
    for (size_t i = 0; symbol->value && i < symbol->size; ++i) {
        if (symbol->value[i] != 0) return false;
    }
    return !symbol->relocs;
}

typedef struct {
    string name;
    uint8_t index; // index 对应 intel 手册表中的索引，可以直接编译进 modrm 中
    uint8_t size; // 实际的位宽, 对应 intel 手册
    uint8_t alloc_id; // 寄存器分配期间的 id，能通过 id 进行唯一检索
    flag_t flag;
} reg_t; // 做类型转换

typedef struct {
    char *source;
    char *current;
    char *guard;
    int length;

    int line; // 当前所在代码行，用于代码报错提示
    int column; // 当前 scan 所在 column

    char space_prev; // 进入空行之前上一个字符
    char space_next;
} scanner_cursor_t;

typedef struct {
    linked_node *current;
} parser_cursor_t;

// 这里包含 body, 所以属于 def
typedef struct ast_fndef_t ast_fndef_t; // 既可以是 expression,也可以是 stmt
typedef struct module_t module_t;
typedef struct ast_stmt_t ast_stmt_t;

typedef struct {
    uint8_t type;
    void *decl; // ast_var_decl,ast_type_decl_stmt,ast_new_fn
    string ident; // 原始名称
    string unique_ident; // 唯一名称
    int depth; // 变量声明的深度，如果变量的 depth == depth 则说明同一作用域下重复声明

    // Macro hygiene as in Rust: a variable is seen only by names written in the same macro
    // expansion (mark), the caller's own code has mark 0. Constants, types and functions are seen
    // by every name.
    bool hygienic;
    uint32_t mark;
} local_ident_t;

/**
 * 词法作用域
 */
typedef struct analyzer_fndef_t {
    struct analyzer_fndef_t *parent;

    ast_fndef_t *fndef;
    slice_t *locals; // local_ident
    // 当前函数内的块作用域深度(基于当前函数,所以初始值为 0, 用于块作用域判定)
    uint8_t scope_depth;

    table_t *captures; // unique ident -> ast_env_access_t*
} analyzer_fndef_t;

typedef struct {
    ct_stage stage;
    int line;
    int column;
    char msg[1024];
} ct_error_t;

/**
 * SourceFile: one physical source file
 * owns scanning, parsing, source positions and the file's own imports
 * a module may consist of several SourceFiles (a directory module); imports/aliases only take
 * effect in the file declaring them
 */
typedef struct {
    char *path; // full file path
    char *dir; // directory containing the file
    char *rel_path; // path relative to the package (or root), used in diagnostics and for stable sorting
    char *source; // 文件内容

    linked_t *token_list;
    slice_t *stmt_list;

    // file-local import scope
    slice_t *imports; // ast_import_t
    table_t *import_table; // import as -> ast_import_t
    table_t *selective_import_table; // ast_import_select_t

    slice_t *fn_list; // top-level fndefs in this file, bodies analyzed after declaration collection

    struct module_t *module; // the module this file is a part of
    int temp_count; // the vars the parser made for the arguments of @async
    uint8_t target_arch; // the arch every #!target alternative names, 0 when not locked to one
} source_file_t;

/**
 * 可以理解为 module(ModuleUnit) 维度数据
 * path 基于 import 编译， import 能提供完整的 full_path 以及 module_name
 * Target district
 */
struct module_t {
    char *source; // content of the file being processed
    char *source_path; // full path of the file being processed
    char *source_dir; // directory of the file being processed, without xxx.n
    char *ident; // internal symbol table prefix, qualified by the package instance
    char *display_ident; // user-facing logical module name
    char *mod_ident; // declaration shared by all source parts, NULL when it may be omitted
    char *label_prefix;
    char *rel_path; // 从 root 计算出来的相对路径

    // a module consists of one or more source parts
    slice_t *sources; // source_file_t*
    source_file_t *current_source; // the source part currently being processed
    slice_t *module_imports; // union of every part's imports, used to build the dependency graph

    // 用于 analyzer ident 时需要将 ident 改为 package.module 中的真实符号
    char *package_dir;
    toml_table_t *package_conf;

    // parser/analyzer/infer/compiler 阶段的所有异常都写入到这里
    slice_t *intercept_errors;
    slice_t *errors;

    // bool entry; // 入口
    module_type_t type;
    bool is_x; // the module is compiled from a .x source (x mode)

    scanner_cursor_t s_cursor;
    linked_t *token_list; // scanner 结果

    int var_unique_count; // 同一个 module 下到所有变量都会通过该 ident 附加唯一标识
    int64_t *unnamed_unique_count; // the same for a module without an ident: all of them count together
    int test_count; // names the tests of the module

    // parser
    parser_cursor_t p_cursor;

    slice_t *stmt_list;

    // parser 阶段辅助记录当前的 type_param, 当进入到 fn body 或者 struct def 时可以准确识别当前是 type param 还是 alias, 仅仅使用到 key
    table_t *parser_type_params_table;

    /**
     * 部分表达式只有在 match cond 中可以使用，比如 is T, n if n xxx 等
     */
    bool parser_match_cond;
    bool parser_match_subject; // 是否包含 subject

    // macro: definitions of this module and every user macro call found while parsing
    table_t *macro_table; // ident -> ast_macrodef_t*
    table_t *const_fn_table; // ident -> ast_fndef_t*, a const fn runs at compile time only
    slice_t *macro_calls; // ast_macro_call_t*
    bool parser_in_macro; // parsing a macro body, where quote and compile-time @ calls are allowed
    char *parser_macro; // the macro whose expansion is being parsed, the new nodes remember it

    // analyzer defer 语义检查，>0 表示当前位于 defer block 内
    int64_t in_defer_block_depth;

    // analyzer
    analyzer_fndef_t *analyzer_current;
    ast_fndef_t *analyzer_global;
    int analyzer_fn; // the number of analyzer_global in the program
    int analyzer_locals; // how many names its locals have so far, see local_unique_ident

    // 编译器前端统一使用
    int current_line;
    int current_column;

    // the macro of the node set by SET_LINE_COLUMN, and that node's position: an error reported at
    // this position names the macro, other sites move current_line without clearing it
    char *current_macro;
    int current_macro_line;
    int current_macro_column;

    // infer
    ast_fndef_t *current_fn; // 当前正在 infer 都 fn, return 时需要基于改值判断 return type
    // infer 阶段为 type_param 赋值，key 是 type_param, value 是赋值的具体类型(该类型需要 reduction)
    // reduction 是递归的，所以需要一个全局变量存储当前 type_param 的具体值
    // stack 的值是 table_t*, key 是 type_param, value 是赋值的具体类型(该类型需要 reduction)
    ct_stack_t *infer_type_args_stack;
    void *fake_stmt_expr; // ast_expr_t, the expr of the expression statement being inferred, NULL outside one

    // compiler
    struct closure_t *current_closure;
    // the literal linear_expr builds next goes into the place an assignment writes, and its fields read memory that
    // place may hold: it reads them all before it stores any (linear_literal_reads_first)
    bool literal_reads_first;

    // call init stmt
    ast_stmt_t *call_init_stmt; // analyzer 阶段写入

    // 分析阶段(包括 closure_t 构建,全局符号表构建), 根据是否为 main 生成
    // import/symbol/asm_global_symbols(symbol)/closure_decls
    slice_t *imports; // ast_import_t, 图遍历 imports
    table_t *import_table; // 使用处做符号改写使用
    table_t *selective_import_table; // selective imports (ast_import_select_t*)

    // 对外全局符号 -> 三种类型 var/fn/type_decl
    ast_fndef_t *fn_init;
    table_t *global_symbol_table;
    slice_t *global_symbols; // symbol_t, 这里只存储全局符号
    slice_t *global_vardef; // 用于在 infer 阶段进行类型推导

    slice_t *ast_fndefs;
    slice_t *ast_typedefs;
    linked_t *temp_worklist; // ast_fndef, the fns specialized so far whose bodies are to be inferred

    // closure_t
    slice_t *closures; // 包含 lir, 无论是 local 还是 global 都会在这里进行注册

    // native -> opcodes
    int asm_temp_var_decl_count;
    slice_t *asm_operations; // 和架构相关
    slice_t *asm_global_symbols; // 和架构无关

    // elf target.o
    string object_file;
};

// the module of m, which may be the copy of it a thread works on
static inline module_t *module_self(module_t *m) {
    return m->current_source->module;
}

/**
 * 遍历期间，block 第一次被访问时打上 visited 标识
 * 当 block 的所有 succs 被遍历后，该块同时被标记为 active
 * visited 在 iteration 期间不会被清除,而 active 标志则会在处理完所有后继后清除？
 */
typedef struct {
    bool visited;
    bool active;
    bool header;
    bool end;
    bool *index_map; // loop index -> the block is in that loop, one entry for each loop of the fn
    int index; // 默认值为 -1， 标识不在循环中 block maybe in multi loops，index is unique number in
    // innermost(最深的) loop
    uint8_t depth; // block 的嵌套级别,数字越高嵌套的越深
    bool vector; // 是否可以进行向量优化
    bool has_call; // 循环中是否包含 call 指令，如果包含则所有寄存器都会被 break
} loop_t;

typedef struct basic_block_t {
    uint64_t id; // label 标号, 基本块编号(可以方便用于数组索引)， 和 op_label 还是要稍微区分一下,
    string name;

    // op pointer
    //    linked_node *phi; // fist_node 即可
    linked_node *first_op; // 跳过了 phi 和 label 的指令开始位置
    linked_node *last_op; // last_node 即可
    linked_t *operations;

    slice_t *preds;
    slice_t *succs;
    slice_t *forward_succs; // 当前块正向的 succ 列表
    struct basic_block_t *backward_succ; // loop end
    int incoming_forward_count; // number of forward predecessors
    slice_t *loop_ends; // 仅 loop header 有这个值

    slice_t *live_out;
    struct var_counts *use_count; // peephole: the reads of each var in the block
    struct var_counts *reads_outside; // peephole: its reads in the other blocks of the fn
    slice_t *ssa_live_in; // ssa 阶段计算的精确 live in
    // 一个变量如果在当前块被使用，或者再当前块的后继块中被使用，则其属于入口活跃
    slice_t *alloc_live_in; // reg alloc interval build 阶段产生临时 live in，未计算循环产生的 live in 所以是不完整的
    // employer
    struct basic_block_t *imm_domer; // 当前块的直接(最近)支配者, NULL for the entry and a block nothing reaches
    int rpo; // the place in a reverse postorder walk, from 1, 0 for a block nothing reaches
    int dom_in; // when a walk of the dominator tree enters the block and when it leaves it
    int dom_out;
    uint32_t walk; // the last walk that came to the block, see lir_walk_new
    bool back_edge_to; // ssa_opt: a loop header, a back edge goes to it
    bool is_asm; // the lines of an asm, of the closure itself or of one inline_asm put here: they stay as they are written
    slice_t *df;
    // employee
    slice_t *imm_domees; // 当前块直接支配了那些块，也就是哪些块已当前块作为最近支配块,其组成了支配者树

    // loop detection
    loop_t loop;
} basic_block_t;

// 寄存器分配 ------------------------------------------------------------------------------------------------------
/**
 * 存放在寄存器或者内存中, var a = 1
 */
typedef struct {
    string ident; // ssa 后的新名称
    string old; // ssa 之前的名称
    uint32_t id; // the number of ident among the vars of its closure, from 1, 0 until lir_var_id gives it one

    flag_t flag;
    type_t type;
    value_casting imm_value;
    linked_t *remat_ops; // 重物化指令序列 (LEA + MOVE)
    reg_t *must_hint; // 期望分配的固定寄存器(用于 call 参数)
    bool by_ref; // a call arg the callee may get without a copy: nothing reads its aggregate after the call
} lir_var_t;

typedef struct {
    int value;
    alloc_kind_e kind;
} use_pos_t;

typedef struct {
    int from; // 包含
    int to; // 不包含
} interval_range_t;

// interval 分为两种，一种是虚拟寄存器，一种是固定寄存器
typedef struct interval_t {
    int index; // 对应的 var 对应的 interval 编号，可能是物理寄存器，也可能是虚拟寄存器产生的 index
    interval_range_t *first_range;
    interval_range_t *last_range;
    linked_t *ranges;
    // allocate_walk's place in ranges: the first range that ends after walk_pos, NULL to start from the first
    linked_node *walk_range;
    int walk_pos;
    slice_t *range_list;
    linked_t *use_pos_list; // 存储 use_position 列表
    struct interval_t *parent;
    linked_t *children; // 动态数组

    lir_var_t *var; // var 中存储着 stack slot

    int64_t *stack_slot; // slot 对栈帧顶部的偏移(0), 值向上增长，比如 stack_slot = -8, size = 8，表示值存储在 (top-8) ~ top
    bool spilled; // 当前 interval 是否是溢出状态,去 stack_slot 中找对应的插槽
    // 当有多个空闲 register 时，优先分配 hint 对应的 register
    struct interval_t *reg_hint;
    slice_t *phi_hints; // phi def interval 对应的多个 body interval,def interval 优先分配 body var 已经分配的寄存器
    struct interval_t *phi_def; // a phi body var: the phi it feeds, its register saves the move on that edge
    struct interval_t *moved_to; // the register a move puts the value in, at once or by way of other vars
    uint8_t assigned; // 分配的 reg id, 通过 alloc_regs[assigned] 可以定位唯一寄存器

    lir_flag_t alloc_type; // VR_FLAG_ALLOC_INT,VR_FLAG_ALLOC_FLOAT
    bool fixed; // 是否是物理寄存器所产生的 interval, index 对应物理寄存器的编号，通常小于 40

    bool is_const_float; // 定义常量产生的 var, 比如 mov imm -> v; also the address of a frame aggregate, see mark_stack_remat
    bool after_call; // the part of a value right after a call it waited across in its slot, see allocate_walk
    linked_t *remat_ops; // 重物化指令序列 (LEA + MOVE)
} interval_t;

typedef struct {
    slice_t *from_list;
    slice_t *to_list;
    basic_block_t *insert_block;
    int insert_id;
} resolver_t;

// lir ------------------------------------------------------------------------------------------------------
typedef enum {
    LIR_OPERAND_NULL = 0,
    LIR_OPERAND_VAR, // 虚拟寄存器? 那我凭什么给虚拟寄存器分配内存地址？又或者是 symbol?
    LIR_OPERAND_REG,
    LIR_OPERAND_SYMBOL_VAR, // 虚拟寄存器? 那我凭什么给虚拟寄存器分配内存地址？
    LIR_OPERAND_SYMBOL_TLS, // TLS 类型 VAR
    LIR_OPERAND_STACK,
    LIR_OPERAND_PHI_BODY,
    LIR_OPERAND_PARAMS,
    LIR_OPERAND_ARGS,
    LIR_OPERAND_SYMBOL_LABEL, // 指令里面都有 label 指令了，operand 其实只需要 symbol 就行了，没必要多余的 label
    // 误导把？
    LIR_OPERAND_IMM,
    LIR_OPERAND_INDIRECT_ADDR,
    LIR_OPERAND_VARS, // 与 pyi_body, formals 一样都是 slice_t + lir_var
    LIR_OPERAND_REGS, // 与 pyi_body, formals 一样都是 slice_t + reg_t
} lir_operand_type_t;

typedef enum {
    LIR_OPCODE_ADD = 1,
    LIR_OPCODE_SUB,
    LIR_OPCODE_MUL, // 无符号
    LIR_OPCODE_UDIV,
    LIR_OPCODE_SDIV, // 有符号除法
    LIR_OPCODE_UREM, // remainder
    LIR_OPCODE_SREM, // 有符号 REM
    LIR_OPCODE_UMULH, // the high 64 bits of the product of two u64
    LIR_OPCODE_SMULH, // and of two i64
    LIR_OPCODE_NEG, // -取负数

    // int 类型转换
    LIR_OPCODE_UEXT, // int 无符号扩展 (u8 -> u32, u8 -> u64)
    LIR_OPCODE_SEXT, // int 有符号扩展 (i8 -> i32, i8 -> i64)
    LIR_OPCODE_TRUNC, // int 大位宽截断 (i64 -> i32, i64 -> i8)
    LIR_OPCODE_FTRUNC,
    LIR_OPCODE_FEXT,
    LIR_OPCODE_FTOSI,
    LIR_OPCODE_FTOUI,
    LIR_OPCODE_SITOF,
    LIR_OPCODE_UITOF,
    LIR_OPCODE_BITCAST, // the same bits in the other register file, int <-> float of one width


    // 向量运算相关指令
    LIR_OPCODE_VLOAD,
    LIR_OPCODE_VSTORE,
    LIR_OPCODE_VADD,
    LIR_OPCODE_VSUB,
    LIR_OPCODE_VMUL,
    LIR_OPCODE_VDIV,
    LIR_OPCODE_VAND,
    LIR_OPCODE_VOR,
    LIR_OPCODE_VXOR,

    // 位运算
    LIR_OPCODE_SSHR, // >> 有符号右移
    LIR_OPCODE_USHR, // >> 无符号右移
    LIR_OPCODE_USHL, // << 无符号左移
    LIR_OPCODE_AND, // &
    LIR_OPCODE_OR, // |
    LIR_OPCODE_XOR, // ^
    LIR_OPCODE_NOT, // 按位取反

    LIR_OPCODE_CLR, // clean reg
    LIR_OPCODE_CLV, // clean up var, result is var，等同于首次变量注册的功能
    LIR_OPCODE_SLT, // <
    LIR_OPCODE_USLT, // unsigned set less than <
    LIR_OPCODE_SLE, // <=
    LIR_OPCODE_USLE, // unsigned set less than or equal <=
    LIR_OPCODE_SGT, // >
    LIR_OPCODE_USGT, // unsigned set greater than >
    LIR_OPCODE_SGE, // >=
    LIR_OPCODE_USGE, // unsigned set greater than or equal >=

    LIR_OPCODE_SEE, // ==
    LIR_OPCODE_SNE, // !=

    LIR_OPCODE_LEA, // 取地址, lea _,_ => v_1 (v_1 必须是有效的内存地址)
    // LIR_OPCODE_LIA, // load indirect addr to reg(var) ，将内存中的数据加载到寄存器中, amd64: mov [rax] -> rdx
    // LIR_OPCODE_SIA, // store reg(var) to indirect addr，将寄存器中的数据存入内存

    LIR_OPCODE_PHI, // 复合指令, 位置在 first_param
    LIR_OPCODE_MOVE,

    LIR_OPCODE_BLT,
    LIR_OPCODE_BLE,
    LIR_OPCODE_BGT,
    LIR_OPCODE_BGE,
    LIR_OPCODE_BULT,
    LIR_OPCODE_BULE,
    LIR_OPCODE_BUGT,
    LIR_OPCODE_BUGE,

    LIR_OPCODE_BEE, // branch if eq a,b
    LIR_OPCODE_BNE, // branch if eq a,b

    LIR_OPCODE_BAL, // branch always
    LIR_OPCODE_PUSH, // first
    LIR_OPCODE_POP, // output
    LIR_OPCODE_CALL, // 复合指令，位置在 second
    LIR_OPCODE_RT_CALL,

    LIR_OPCODE_RETURN, // return != ret, 其主要是做了 mov res -> rax
    LIR_OPCODE_RET,

    LIR_OPCODE_LABEL,
    LIR_OPCODE_FN_BEGIN, // output 为 formals 操作数
    LIR_OPCODE_FN_END, // 无操作数

    LIR_OPCODE_SAFEPOINT,

    LIR_OPCODE_NOP, // 空的，不做任何操作的指令，但是将用于 ssa 的完整 use-def
    LIR_OPCODE_ASM_NOP, // NOP of an asm body, one nop instruction

    // an inst call: first holds the inputs, second the outputs, output the label of a branch
    LIR_OPCODE_RAW_ASM,

    // copy addend (an imm) bytes from the address in second to the address in first, no output. The two areas are
    // either disjoint or the same, the registers of first and second are unchanged afterwards, and it neither calls
    // nor reaches a safepoint. Each native expands it with its reserved scratch registers only
    LIR_OPCODE_MEMCPY,

    // Fused Multiply-Add/Subtract (ARM64)
    ARM64_OPCODE_MADD, // Rd = Ra + Rn * Rm (integer)
    ARM64_OPCODE_MSUB, // Rd = Ra - Rn * Rm (integer)
    ARM64_OPCODE_FMADD, // Rd = Ra + Rn * Rm (floating-point)
    ARM64_OPCODE_FMSUB, // Rd = Ra - Rn * Rm (floating-point)
    ARM64_OPCODE_FNMSUB, // Rd = Rn * Rm - Ra (floating-point)

    // rotate right: first an integer var of 4 or 8 bytes, second the imm amount in 1..bits-1 (ARM64)
    ARM64_OPCODE_ROR,

    // first op (second shifted by the op's shift_kind and shift_amount): integer vars of 4 or 8 bytes (ARM64)
    ARM64_OPCODE_ADD_SH,
    ARM64_OPCODE_SUB_SH,
    ARM64_OPCODE_AND_SH,
    ARM64_OPCODE_ORR_SH,
    ARM64_OPCODE_EOR_SH,

    // float math the call to libm floorf/ceilf/truncf/roundf/sqrtf (and the f64 forms) becomes: one instruction, no call.
    // first is the float input, output the float result of the same width
    ARM64_OPCODE_FRINTM, // floor
    ARM64_OPCODE_FRINTP, // ceil
    ARM64_OPCODE_FRINTZ, // trunc
    ARM64_OPCODE_FRINTA, // round, ties away from zero
    LIR_OPCODE_FSQRT, // arm64 and amd64

    // amd64 selects (ssa_opt select_branches). SELECT: first holds the args (a, b, t, f), output = t when the compare
    // branch op->cond of a and b would jump, f when not. FMIN and FMAX: output = first < second (first > second) ?
    // first : second, as minss and maxss: second on a NaN or on equal operands
    LIR_OPCODE_SELECT,
    LIR_OPCODE_FMIN,
    LIR_OPCODE_FMAX,

    AMD64_OPCODE_CQO, // rdx = the sign of rax, the high half of the dividend of idiv
} lir_opcode_t;

typedef struct lir_operand_t lir_operand_t;

/**
 * 四元组
 * add first second -> result
 * move first -> result // a = 12
 * 例如
 * call sum.n 12, 14 // 指令是 call
 * first param 是函数名称（label）
 * second param 是函数参数，函数调用并不产生新的变量，因此没必要放在 result 中
 * 原则上会新增变量的放在 result,使用变量放在 first/second
 *
 * label: 同样也是使用 first_param
 */
typedef struct lir_op_t {
    lir_opcode_t code;
    lir_operand_t *first; // 参数1
    lir_operand_t *second; // 参数2
    lir_operand_t *addend; // for FMA instructions (MADD/MSUB/FMADD/FMSUB)
    lir_operand_t *output; // 参数3
    int id; // 编号, 也就是寄存器分配期间的 position, 一般都是顺序编码的
    char resolve_char;
    bool raw_call; // `CALL f(R5, R8)` in an asm body: the call instruction alone, no abi, no register clobber
    // a CALL whose result goes through the result pointer (x8, rdi) straight into the aggregate this var points to:
    // lowering passes it instead of a slot of its own (ssa_opt call_result_in_place)
    lir_operand_t *result_ref;
    // a RETURN or CALL of an aggregate of this type the native convention passes in registers: the RETURN gives its
    // scalars in second, the CALL in its output (src/lower/abi.h)
    type_t *exploded;
    // a move the register allocator inserted: the parent intervals of the var it reads and of the var it writes
    struct interval_t *move_from;
    struct interval_t *move_to;
    // allocation ids that hold a value at the op though no interval says so, see coalesce_def_moves: no scratch
    uint64_t held_regs;
    // the ARM64_OPCODE_*_SH ops: second shifted by shift_amount, shift_kind 0 lsl, 1 lsr, 2 asr
    uint8_t shift_kind;
    uint8_t shift_amount;
    lir_opcode_t cond; // SELECT: the compare branch code

    int line;
    int column;
    void *raw; // lir_raw_asm_t* of a RAW_ASM op
    struct closure_t *asm_body; // of a CALL: the #inline always asm that takes its place after ssa_opt, see inline_asm
} lir_op_t;

// An aggregate lir_stack_alloc puts on the stack. Its LEA is the only way to its memory, so the stack merge pass
// (src/register/stack_merge.c) can give aggregates whose lives do not overlap the same memory.
typedef struct {
    int id; // index in closure_t.stack_aggs
    int64_t size; // aligned to POINTER_SIZE
    type_t type;
    bool has_ptr;
    lir_operand_t *operand; // the LIR_OPERAND_STACK of its slot
} stack_agg_t;

// a call the runtime can tell the place of in a panic, is_panic_site
typedef struct {
    uint64_t offset; // from the start of the fn to the end of the call
    int line;
    int column;
} call_site_t;

/**
 * 1. cfg 需要专门构造一个结尾 basic block 么，用来处理函数返回值等？其一定位于 blocks[count - 1]
 * 形参有一条专门的指令 lir_formal 编译这条指令的时候处理形参即可
 * lir_formal 在寄存器分配阶段已经分配了合适的 stack or reg, 所以依次遍历处理即可
 * 如果函数的返回值大于 8 个字节，则需要引用传递返回, ABI 规定形参 1 为引用返回地址
 * 假如形参和所有局部变量占用的总长为 N Byte, 那么 -n(rbp) 处存储的就是最后一个形参的位置(向上存储)
 * 所以还是需要 closure_t 增加一个字段记录大值地址响应值, 从而可以正常返回
 *
 * 2. closure_t 可以能定义在文件中的全局函数，也可能是定义在结构体中的局部函数，在类型推导阶段是有能力识别到函数的左值
 * 是一个变量，还是结构体的元素
 */
typedef struct closure_t {
    // lir_var*, 寄存器分配将基于该 var 列表进行 interval 的创建
    // 这里的 def 不是变量定义，而是 ssa 中的定值
    slice_t *var_defs;
    slice_t *blocks; // 根据解析顺序得到, 在 linear scan 时进行了排序

    // the vars are numbered from 1, the passes keep what they know of a var in an array under its number: lir_var_id
    table_t *var_ids; // ident -> number, of the vars ssa did not rename
    uint32_t var_count;
    uint32_t walk_count; // lir_walk_new

    table_t *match_has_ret; // 记录 match 表达式是否有返回值

    basic_block_t *entry; // 基本块入口, 指向 blocks[0]
    interval_t **intervals; // by lir_var_id, of the vars and of the registers under their names: interval_of
    uint32_t intervals_cap;
    interval_t *reg_intervals[UINT8_MAX]; // by alloc_id
    linked_node **op_nodes; // by op id, the first op of its block after the id, see block_insert_mov
    int op_nodes_count;
    int *label_blocks; // by op id, the index of the block whose label has it, 0 for none: interval_free_until
    int label_blocks_count;
    int interval_count; // 虚拟寄存器的偏移量 从 40 开始算，在这之前都是物理寄存器

    // 定义环境
    char *linkident; // link symbol name
    char *end_label; // 函数的结束地址 label
    char *error_label; // 遇到表达式错误时需要调整到的目标 label

    struct is_source_t *is_source; // the condition of an if being linearized, see linear_if
    char *catch_panic_label; // the catch right after the expression being linearized takes its panic
    lir_operand_t *errable_storage; // the errable<T,E> this fn returns, in its stack frame

    ct_stack_t *continue_labels; // 用于 for continue lir_operand*
    ct_stack_t *break_labels; // 用于 for break lir_operand*
    ct_stack_t *ret_targets; // default type_unknown
    ct_stack_t *ret_labels; // default type_unknown
    ct_stack_t *defer_scopes; // linear_defer_scope_t*

    // lir_operand_t, 大返回值引导
    void *return_big_operand;
    // the var a RETURN returns, whose LEA of its stack slot lowering may make the caller's return buffer instead
    // (src/ssa_opt.c nrvo_mark): the copy to the buffer at the return goes away. nrvo_more: others made and
    // returned in a block nothing reaches from nrvo_ident's, which have the buffer to themselves too
    char *nrvo_ident;
    table_t *nrvo_more;
    type_t type;

    linked_t *operations; // 指令列表

    // gc 使用
    int64_t stack_offset; // 用于栈区内存分配，基于 rbp 计算，值 > 0. rsp 在函数的入口点之前应该始终保持 16byte 对齐
    int64_t call_stack_max_offset; // 用于函数调用时需要通过内存进行传递的参数, 多个函数调用取最大栈空间即可
    bitmap_t *stack_gc_bits;
    int safepoint_count; // the safepoints native made so far, each has its .preempt.N / .sp.end.N labels
    slice_t *stack_aggs; // stack_agg_t*, in the order lir_stack_alloc made them
    slice_t *new_rtype_aggs; // the ones of a type that has no rtype yet, while linear runs on all cores. NULL after it
    table_t *stack_pins; // var ident before ssa -> the var, a & or an as anyptr took the address it points to

    // runtime 参数可能保存在 stack 也可能保存在 reg 中。
    // 无论保存在哪里，其都是一个 8byte 的 pointer
    uint64_t fn_runtime_stack;
    void *env_operand; // lir_operand_t

    // loop collect
    int loop_count;
    slice_t *loop_headers;
    slice_t *loop_ends;

    // refer module
    uint64_t text_count; // asm_operations 编译完成后占用的 count
    list_t *call_sites; // call_site_t, in the order of the code
    slice_t *asm_operations; // 和架构相关, 首个 opcode 一定是 label
    slice_t *asm_build_temps; // 架构相关编译临时
    slice_t *asm_symbols; // asm_global_symbol_t
    table_t *local_imm_table;
    table_t *const_table; // asm_global_symbol_t.const_key -> the symbol, of the constants and vtables of the closure

    // what linear knows of the vars of the closure beside the symbol table, NULL as long as there is none
    table_t *temp_symbols; // ident -> symbol_t, the vars linear made that an expression names
    table_t *storages; // ident -> lir_var_t, the address of the stack slot (.x) or shared cell (.n) the var is in

    int const_count;

    // linear and the backend number the names they make per closure, the closures are compiled at the same time
    int id; // of the closure in the build
    int label_count;
    int child_count; // the parts intervals were split into
    int memcpy_count; // the loops native made for copies
    int float_eq_count; // the labels native made for float == and !=

    linked_t *temp_ops; // MIR pass 中需要插入到 first_block 开头的指令
    module_t *module;

    uint64_t rt_fndef_index;

    bool exists_call;
    bool exists_sp;

    slice_t *callee_saved; // 记录函数中使用的 callee-saved 寄存器 (reg_t*)

    // the scratch registers native takes for the op it generates, see scratch_reg
    uint64_t *reg_taken; // by op id, the allocation ids an interval holds there
    int reg_taken_count;
    int64_t lend_slot; // a cell per scratch where a lent register waits, 0 until a lend needs it
    bool lend_missing; // a lend found no lend_slot, native generates the function again with one
    bool aligned; // holds an "align": the fn starts at 16 bytes itself (amd64)
    bool frameless; // a leaf that touches no stack: no fp/lr frame is made (arm64)
    bool in_asm; // lower and native: the op at hand is of a block that is_asm
    basic_block_t *scratch_block;
    lir_op_t *scratch_op;
    bool scratch_taken_known;
    uint64_t scratch_taken;
    reg_t *scratch[2][2]; // [is_float][n]
    bool scratch_lent[2][2];

    bool asm_wide_vector; // the asm body writes a ymm or zmm, vzeroupper goes before a call and RET, not in #naked asm

    ast_fndef_t *fndef;
} closure_t;

// whether lowering puts `ident` in the caller's return buffer (ssa_opt nrvo_mark)
static inline bool closure_nrvo(closure_t *c, char *ident) {
    return c->nrvo_ident && (strcmp(c->nrvo_ident, ident) == 0 || (c->nrvo_more && table_exist(c->nrvo_more, ident)));
}

/**
 * 段表与相应的二进制数据合并
 */
typedef struct section_t {
    // Elf64_Shdr 原始字段继承
    uint64_t sh_name; // 段名称，段表字符串表 slot ~ \0
    uint64_t sh_type; // 段类型，
    uint64_t sh_flags;
    uint64_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
    uint64_t sh_size;
    uint64_t sh_offset;
    addr_t sh_addr; // 可重定位地址

    uint64_t data_count; // 数据位置, 等同于 data_offset
    uint64_t data_capacity; // 极限容量
    uint8_t *data; // 段二进制数据
    int sh_index; // 段表索引
    char name[1024]; // 段表名称字符串冗余

    // 排序字段
    int actual_sh_index;
    int actual_sh_weight;
    uint64_t phdr_flags; // 第8位表示是否需要 PT_LOAD 装载到内存中

    struct section_t *link; // 部分 section 需要 link 其他字段, 如符号表的 link 指向字符串表
    struct section_t *relocate; // 当前段指向的的重定位段,如当前段是 text,则 cross_relocate 指向 .rela.text
    struct section_t *prev; // slice 中的上一个 section
} section_t;

typedef struct {
    uint64_t got_offset;
    uint64_t plt_offset;
    uint64_t plt_sym;
    int dyn_index;
} sym_attr_t;

/**
 * 链接器核心数据结构，通用于 elf/macho
 */
typedef struct {
    slice_t *sections;
    slice_t *private_sections;
    table_t *symtab_hash; // 直接指向符号表 sym
    section_t *symtab_section;
    sym_attr_t *sym_attrs;
    uint64_t sym_attrs_count;
    section_t *bss_section;
    section_t *data_section;
    section_t *text_section;

    // tls section
    section_t *tdata_section;
    section_t *tbss_section;

    bool leading_underscore;

    section_t *rodata_section;

    section_t *got;
    section_t *plt;
    section_t *data_rtype_section;
    section_t *data_caller_section;
    section_t *data_fndef_section;
    section_t *data_symdef_section;
    section_t *ndata_section;
    section_t *nstrtable_section;

    // debug section
    /* debug sections */
    section_t *stab_section;
    section_t *dwarf_info_section;
    section_t *dwarf_abbrev_section;
    section_t *dwarf_line_section;
    section_t *dwarf_aranges_section;
    section_t *dwarf_str_section;
    section_t *dwarf_line_str_section;

    uint64_t shf_RELRO; /* section flags for RELRO sections */

    // 可执行文件构建字段
    Elf64_Phdr *phdr_list; // 程序头表
    uint64_t phdr_count; // 程序头表数量

    uint64_t file_offset;
    char *output; // 完整路径名称
    uint8_t output_type;

    // riscv64 专用
    struct {
        uint64_t addr;
        uint64_t val;
    } last_hi;

    // macho_专用
    void *macho; // macho 结构缓存
    char *macho_install_name;
    uint32_t macho_compatibility_version;
    uint32_t macho_current_version;
} elf_context_t;

type_t type_copy(module_t *m, type_t temp);

bool type_union_compare(type_union_t *dst, type_union_t *src, table_t* visited);

bool type_generics(type_t dst, type_t src, table_t *generics_param_table);

bool type_compare(type_t dst, type_t src);

bool type_compare_visited(type_t dst, type_t src, table_t *visited);

bool type_compare_no_ident(type_t dst, type_t src);

type_t reduction_type(module_t *m, type_t t);

#endif // NAX_TYPES_H
