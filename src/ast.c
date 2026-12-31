#include "ast.h"

#include "types.h"
#include "utils/helper.h"

// the global fn being copied, its local fns become children of the copy
static _Thread_local ast_fndef_t *ast_copy_global = NULL;

static slice_t *ast_body_copy(module_t *m, slice_t *body);

static ast_stmt_t *ast_stmt_copy(module_t *m, ast_stmt_t *temp);

static ast_call_t *ast_call_copy(module_t *m, ast_call_t *temp);

static ast_catch_t *ast_catch_copy(module_t *m, ast_catch_t *temp);

static ast_match_t *ast_match_copy(module_t *m, ast_match_t *temp);

static ast_select_stmt_t *ast_select_copy(module_t *m, ast_select_stmt_t *temp);

static ast_var_decl_t *ast_var_decl_copy(module_t *m, ast_var_decl_t *temp);

ast_ident *ast_new_ident(char *literal) {
    ast_ident *ident = NEW(ast_ident);
    ident->literal = strdup(literal);
    ident->display_literal = strdup(literal);
    return ident;
}

// the built-in instructions of an asm body, each maps to one lir opcode
static asm_inst_t asm_insts[] = {
        {"MOV", ASM_MOV, LIR_OPCODE_MOVE, false},
        {"LD", ASM_LD, LIR_OPCODE_MOVE, false},
        {"ST", ASM_ST, LIR_OPCODE_MOVE, false},
        {"LEA", ASM_LEA, LIR_OPCODE_LEA, false},
        {"ALLOCA", ASM_ALLOCA, LIR_OPCODE_LEA, false},

        {"ADD", ASM_BINARY, LIR_OPCODE_ADD, false},
        {"SUB", ASM_BINARY, LIR_OPCODE_SUB, false},
        {"MUL", ASM_BINARY, LIR_OPCODE_MUL, false},
        {"SDIV", ASM_BINARY, LIR_OPCODE_SDIV, false},
        {"UDIV", ASM_BINARY, LIR_OPCODE_UDIV, false},
        {"SREM", ASM_BINARY, LIR_OPCODE_SREM, false},
        {"UREM", ASM_BINARY, LIR_OPCODE_UREM, false},
        {"NEG", ASM_UNARY, LIR_OPCODE_NEG, false},

        {"FADD", ASM_BINARY, LIR_OPCODE_ADD, true},
        {"FSUB", ASM_BINARY, LIR_OPCODE_SUB, true},
        {"FMUL", ASM_BINARY, LIR_OPCODE_MUL, true},
        {"FDIV", ASM_BINARY, LIR_OPCODE_SDIV, true},
        {"FNEG", ASM_UNARY, LIR_OPCODE_NEG, true},

        {"VLD", ASM_LD, LIR_OPCODE_VLOAD, false, true},
        {"VST", ASM_ST, LIR_OPCODE_VSTORE, false, true},
        {"VADD", ASM_BINARY, LIR_OPCODE_VADD, false, true},
        {"VSUB", ASM_BINARY, LIR_OPCODE_VSUB, false, true},
        {"VMUL", ASM_BINARY, LIR_OPCODE_VMUL, false, true},
        {"VDIV", ASM_BINARY, LIR_OPCODE_VDIV, false, true},
        {"VAND", ASM_BINARY, LIR_OPCODE_VAND, false, true},
        {"VOR", ASM_BINARY, LIR_OPCODE_VOR, false, true},
        {"VXOR", ASM_BINARY, LIR_OPCODE_VXOR, false, true},

        {"AND", ASM_BINARY, LIR_OPCODE_AND, false},
        {"OR", ASM_BINARY, LIR_OPCODE_OR, false},
        {"XOR", ASM_BINARY, LIR_OPCODE_XOR, false},
        {"NOT", ASM_UNARY, LIR_OPCODE_NOT, false},
        {"SHL", ASM_BINARY, LIR_OPCODE_USHL, false},
        {"USHR", ASM_BINARY, LIR_OPCODE_USHR, false},
        {"SSHR", ASM_BINARY, LIR_OPCODE_SSHR, false},

        {"SEXT", ASM_CONVERT, LIR_OPCODE_SEXT, false},
        {"UEXT", ASM_CONVERT, LIR_OPCODE_UEXT, false},
        {"TRUNC", ASM_CONVERT, LIR_OPCODE_TRUNC, false},
        {"FCVT", ASM_CONVERT, LIR_OPCODE_FEXT, false}, // to an f32 it is LIR_OPCODE_FTRUNC
        {"FTOS", ASM_CONVERT, LIR_OPCODE_FTOSI, false},
        {"FTOU", ASM_CONVERT, LIR_OPCODE_FTOUI, false},
        {"STOF", ASM_CONVERT, LIR_OPCODE_SITOF, false},
        {"UTOF", ASM_CONVERT, LIR_OPCODE_UITOF, false},
        {"BITCAST", ASM_BITCAST, LIR_OPCODE_BITCAST, false},

        {"SEQ", ASM_SET, LIR_OPCODE_SEE, false},
        {"SNE", ASM_SET, LIR_OPCODE_SNE, false},
        {"SLT", ASM_SET, LIR_OPCODE_SLT, false},
        {"SLE", ASM_SET, LIR_OPCODE_SLE, false},
        {"SGT", ASM_SET, LIR_OPCODE_SGT, false},
        {"SGE", ASM_SET, LIR_OPCODE_SGE, false},
        {"SULT", ASM_SET, LIR_OPCODE_USLT, false},
        {"SULE", ASM_SET, LIR_OPCODE_USLE, false},
        {"SUGT", ASM_SET, LIR_OPCODE_USGT, false},
        {"SUGE", ASM_SET, LIR_OPCODE_USGE, false},

        {"JMP", ASM_JMP, LIR_OPCODE_BAL, false},
        {"BEQ", ASM_BRANCH, LIR_OPCODE_BEE, false},
        {"BNE", ASM_BRANCH, LIR_OPCODE_BNE, false},
        {"BLT", ASM_BRANCH, LIR_OPCODE_BLT, false},
        {"BLE", ASM_BRANCH, LIR_OPCODE_BLE, false},
        {"BGT", ASM_BRANCH, LIR_OPCODE_BGT, false},
        {"BGE", ASM_BRANCH, LIR_OPCODE_BGE, false},
        {"BULT", ASM_BRANCH, LIR_OPCODE_BULT, false},
        {"BULE", ASM_BRANCH, LIR_OPCODE_BULE, false},
        {"BUGT", ASM_BRANCH, LIR_OPCODE_BUGT, false},
        {"BUGE", ASM_BRANCH, LIR_OPCODE_BUGE, false},

        {"CALL", ASM_RAW_CALL, LIR_OPCODE_CALL, false},
        {"RET", ASM_RET, LIR_OPCODE_RETURN, false},
        {"NOP", ASM_NOP, LIR_OPCODE_ASM_NOP, false},
};

// not in the table, `fn(args)` is not written with a mnemonic
static asm_inst_t asm_call_inst = {"call", ASM_CALL, LIR_OPCODE_CALL, false};

asm_inst_t *asm_inst_find(char *name) {
    for (int i = 0; i < sizeof(asm_insts) / sizeof(asm_insts[0]); ++i) {
        if (str_equal(asm_insts[i].name, name)) {
            return &asm_insts[i];
        }
    }
    return NULL;
}

static char *ast_naked_regs(list_t *decls) {
    char *text = "";
    for (int i = 0; i < decls->length; ++i) {
        ast_asm_reg_t *reg = ((ast_var_decl_t *) ct_list_value(decls, i))->reg->value;
        text = dsprintf("%s%s%s%s%s", text, i ? ", " : "", reg->arch ? reg->arch : "", reg->arch ? "." : "", reg->name);
    }
    return text;
}

char *ast_naked_call(ast_fndef_t *fn, char *inst) {
    bool has_results = fn->naked_results->length > 0 && str_equal(inst, "CALL");
    return dsprintf("%s%s%s %s(%s)", has_results ? ast_naked_regs(fn->naked_results) : "", has_results ? " = " : "", inst,
                    fn->fn_name, ast_naked_regs(fn->params));
}

asm_inst_t *asm_inst_call() {
    return &asm_call_inst;
}

static list_t *ct_list_type_copy(module_t *m, list_t *temp_list) {
    if (!temp_list) {
        return NULL;
    }
    list_t *list = ct_list_new(sizeof(type_t));
    for (int i = 0; i < temp_list->length; ++i) {
        type_t *temp = ct_list_value(temp_list, i);
        type_t type = type_copy(m, *temp);
        ct_list_push(list, &type);
    }

    return list;
}

static type_interface_t *type_interface_copy(module_t *m, type_interface_t *temp) {
    type_interface_t *interface = COPY_NEW(type_interface_t, temp);
    interface->elements = ct_list_type_copy(m, temp->elements);
    interface->alloc_types = ct_list_type_copy(m, temp->alloc_types);
    interface->deny_types = ct_list_type_copy(m, temp->deny_types);
    return interface;
}

static type_union_t *type_union_copy(module_t *m, type_union_t *temp) {
    type_union_t *union_ = COPY_NEW(type_union_t, temp);
    union_->elements = ct_list_type_copy(m, temp->elements);
    return union_;
}

static type_fn_t *type_fn_copy(module_t *m, type_fn_t *temp) {
    type_fn_t *fn = COPY_NEW(type_fn_t, temp);
    if (temp->fn_name) {
        fn->fn_name = strdup(temp->fn_name);
    }

    fn->param_types = ct_list_type_copy(m, temp->param_types);
    fn->return_type = type_copy(m, temp->return_type);
    return fn;
}

static type_vec_t *type_vec_copy(module_t *m, type_vec_t *temp) {
    type_vec_t *list = COPY_NEW(type_vec_t, temp);
    list->element_type = type_copy(m, temp->element_type);
    return list;
}

static type_chan_t *type_chan_copy(module_t *m, type_chan_t *temp) {
    type_chan_t *t = COPY_NEW(type_chan_t, temp);
    t->element_type = type_copy(m, temp->element_type);
    return t;
}

static type_map_t *type_map_copy(module_t *m, type_map_t *temp) {
    type_map_t *map = COPY_NEW(type_map_t, temp);
    map->key_type = type_copy(m, map->key_type);
    map->value_type = type_copy(m, map->value_type);
    return map;
}

static type_tuple_t *type_tuple_copy(module_t *m, type_tuple_t *temp) {
    type_tuple_t *tuple = COPY_NEW(type_tuple_t, temp);
    tuple->elements = ct_list_type_copy(m, temp->elements);
    return tuple;
}

static type_set_t *type_set_copy(module_t *m, type_set_t *temp) {
    type_set_t *set = COPY_NEW(type_set_t, temp);
    set->element_type = type_copy(m, temp->element_type);
    return set;
}

static type_struct_t *type_struct_copy(module_t *m, type_struct_t *temp) {
    type_struct_t *struct_ = COPY_NEW(type_struct_t, temp);
    if (temp->ident) {
        struct_->ident = strdup(temp->ident);
    }
    struct_->properties = ct_list_new(sizeof(struct_property_t));
    for (int i = 0; i < temp->properties->length; ++i) {
        struct_property_t *temp_property = ct_list_value(temp->properties, i);
        struct_property_t *property = COPY_NEW(struct_property_t, temp_property);
        property->name = strdup(temp_property->name);
        property->type = type_copy(m, temp_property->type);
        property->origin = temp_property->origin ? temp_property->origin : temp_property;

        property->right = ast_expr_copy(m, property->right);

        ct_list_push(struct_->properties, property);
    }
    return struct_;
}

static type_tagged_union_t *type_tagged_union_copy(module_t *m, type_tagged_union_t *temp) {
    type_tagged_union_t *tagged_union = COPY_NEW(type_tagged_union_t, temp);
    if (temp->ident) {
        tagged_union->ident = strdup(temp->ident);
    }

    tagged_union->elements = ct_list_new(sizeof(tagged_union_element_t));
    for (int i = 0; i < temp->elements->length; ++i) {
        tagged_union_element_t *temp_property = ct_list_value(temp->elements, i);
        tagged_union_element_t *property = COPY_NEW(tagged_union_element_t, temp_property);
        property->tag = strdup(temp_property->tag);
        property->type = type_copy(m, temp_property->type);

        ct_list_push(tagged_union->elements, property);
    }
    return tagged_union;
}

static type_alias_t *type_alias_copy(module_t *m, type_alias_t *temp) {
    type_alias_t *alias = COPY_NEW(type_alias_t, temp);
    alias->ident = strdup(temp->ident);
    alias->args = ct_list_type_copy(m, temp->args);
    return alias;
}

static type_ptr_t *type_pointer_copy(module_t *m, type_ptr_t *temp) {
    type_ptr_t *pointer = COPY_NEW(type_ptr_t, temp);
    pointer->value_type = type_copy(m, temp->value_type);
    return pointer;
}

static type_array_t *type_array_copy(module_t *m, type_array_t *temp) {
    type_array_t *array = COPY_NEW(type_array_t, temp);
    array->element_type = type_copy(m, temp->element_type);
    return array;
}

static type_enum_t *type_enum_copy(module_t *m, type_enum_t *temp) {
    type_enum_t *enum_ = COPY_NEW(type_enum_t, temp);
    enum_->element_type = type_copy(m, temp->element_type);

    list_t *properties = ct_list_new(sizeof(enum_property_t));
    for (int i = 0; i < temp->properties->length; ++i) {
        enum_property_t *temp_property = ct_list_value(temp->properties, i);
        enum_property_t *property = NEW(enum_property_t);
        property->name = strdup(temp_property->name);
        if (temp_property->value_expr) {
            property->value_expr = ast_expr_copy(m, temp_property->value_expr);
        }

        property->value = temp_property->value;
        ct_list_push(properties, property);
    }
    enum_->properties = properties;
    return enum_;
}

type_t type_copy(module_t *m, type_t temp) {
    // Reduced types are immutable compiler values. Sharing their finalized
    // type graph avoids recursively duplicating large named structs for every
    // function signature and LIR temporary that references them.
    if (temp.status == REDUCTION_STATUS_DONE) {
        return temp;
    }

    type_t type = temp;
    if (temp.ident) {
        type.ident = strdup(temp.ident);
        type.ident_kind = temp.ident_kind;
        type.args = temp.args;
        if (temp.args) {
            type.args = ct_list_type_copy(m, temp.args);
        }
    }

    switch (temp.kind) {
        case TYPE_VEC: {
            type.vec = type_vec_copy(m, temp.vec);
            break;
        }
        case TYPE_CHAN: {
            type.chan = type_chan_copy(m, temp.chan);
            break;
        }
        case TYPE_ARR: {
            type.array = type_array_copy(m, temp.array);
            break;
        }
        case TYPE_MAP: {
            type.map = type_map_copy(m, temp.map);
            break;
        }
        case TYPE_SET: {
            type.set = type_set_copy(m, temp.set);
            break;
        }
        case TYPE_TUPLE: {
            type.tuple = type_tuple_copy(m, temp.tuple);
            break;
        }
        case TYPE_STRUCT: {
            type.struct_ = type_struct_copy(m, temp.struct_);
            break;
        }
        case TYPE_FN: {
            type.fn = type_fn_copy(m, temp.fn);
            break;
        }
        case TYPE_UNION: {
            type.union_ = type_union_copy(m, temp.union_);
            break;
        }
        case TYPE_TAGGED_UNION: {
            type.tagged_union = type_tagged_union_copy(m, temp.tagged_union);
            break;
        }
        case TYPE_INTERFACE: {
            type.interface = type_interface_copy(m, temp.interface);
            break;
        }

        case TYPE_ENUM: {
            type.enum_ = type_enum_copy(m, temp.enum_);
            break;
        }
        case TYPE_PTR:
        case TYPE_REF: {
            type.ptr = type_pointer_copy(m, temp.ptr);
            break;
        }
        default:
            break;
    }
    return type;
}

static list_t *ast_list_expr_copy(module_t *m, list_t *temp) {
    list_t *elements = ct_list_new(sizeof(ast_expr_t));
    for (int i = 0; i < temp->length; ++i) {
        ast_expr_t *expr = ct_list_value(temp, i);
        ct_list_push(elements, ast_expr_copy(m, expr));
    }
    return elements;
}

static ast_ident *ast_ident_copy(ast_ident *temp) {
    ast_ident *ident = COPY_NEW(ast_ident, temp);
    ident->literal = strdup(temp->literal);
    ident->display_literal = temp->display_literal ? strdup(temp->display_literal) : NULL;
    return ident;
}

// the value is never written to, and a string may have a 0 inside
static ast_literal_t *ast_literal_copy(ast_literal_t *temp) {
    return COPY_NEW(ast_literal_t, temp);
}

static ast_env_access_t *ast_env_access_copy(ast_env_access_t *temp) {
    ast_env_access_t *access = COPY_NEW(ast_env_access_t, temp);
    access->unique_ident = strdup(temp->unique_ident);
    return access;
}

static ast_as_expr_t *ast_as_expr_copy(module_t *m, ast_as_expr_t *temp) {
    ast_as_expr_t *as_expr = COPY_NEW(ast_as_expr_t, temp);
    as_expr->src = *ast_expr_copy(m, &temp->src);
    as_expr->target_type = type_copy(m, temp->target_type);
    as_expr->union_tag = ast_expr_copy(m, temp->union_tag);
    return as_expr;
}

static ast_new_expr_t *ast_new_expr_copy(module_t *m, ast_new_expr_t *temp) {
    ast_new_expr_t *new_expr = COPY_NEW(ast_new_expr_t, temp);
    new_expr->type = type_copy(m, temp->type);
    if (temp->default_expr) {
        new_expr->default_expr = ast_expr_copy(m, temp->default_expr);
    }

    if (temp->properties) {
        list_t *properties = ct_list_new(sizeof(struct_property_t)); // *struct_property_t
        for (int i = 0; i < temp->properties->length; ++i) {
            struct_property_t *temp_property = ct_list_value(temp->properties, i);
            struct_property_t *property = NEW(struct_property_t);
            property->type = type_copy(m, temp_property->type);
            property->name = strdup(temp_property->name);
            property->right = ast_expr_copy(m, temp_property->right);
            ct_list_push(properties, property);
        }

        new_expr->properties = properties;
    }

    return new_expr;
}

static ast_macro_sizeof_expr_t *ast_sizeof_expr_copy(module_t *m, ast_macro_sizeof_expr_t *temp) {
    ast_macro_sizeof_expr_t *sizeof_expr = COPY_NEW(ast_macro_sizeof_expr_t, temp);
    sizeof_expr->target_type = type_copy(m, temp->target_type);
    return sizeof_expr;
}

static ast_macro_offsetof_expr_t *ast_offsetof_expr_copy(module_t *m, ast_macro_offsetof_expr_t *temp) {
    ast_macro_offsetof_expr_t *expr = COPY_NEW(ast_macro_offsetof_expr_t, temp);
    expr->target_type = type_copy(m, temp->target_type);
    return expr;
}

static ast_macro_reflect_hash_expr_t *ast_reflect_hash_expr_copy(module_t *m, ast_macro_reflect_hash_expr_t *temp) {
    ast_macro_reflect_hash_expr_t *expr = COPY_NEW(ast_macro_reflect_hash_expr_t, temp);
    expr->target_type = type_copy(m, temp->target_type);
    return expr;
}

static ast_macro_default_expr_t *ast_default_expr_copy(module_t *m, ast_macro_default_expr_t *temp) {
    ast_macro_default_expr_t *expr = COPY_NEW(ast_macro_default_expr_t, temp);
    expr->target_type = type_copy(m, temp->target_type);
    return expr;
}

static ast_macro_type_eq_expr_t *ast_type_eq_expr_copy(module_t *m, ast_macro_type_eq_expr_t *temp) {
    ast_macro_type_eq_expr_t *expr = COPY_NEW(ast_macro_type_eq_expr_t, temp);
    expr->left_type = type_copy(m, temp->left_type);
    expr->right_type = type_copy(m, temp->right_type);
    return expr;
}

static ast_is_expr_t *ast_is_expr_copy(module_t *m, ast_is_expr_t *temp) {
    ast_is_expr_t *is_expr = COPY_NEW(ast_is_expr_t, temp);
    is_expr->src = ast_expr_copy(m, temp->src);
    is_expr->target_type = type_copy(m, temp->target_type);
    is_expr->union_tag = ast_expr_copy(m, temp->union_tag);
    is_expr->binding = ast_expr_copy(m, temp->binding);
    return is_expr;
}

static ast_tagged_union_t *ast_tagged_union_copy(module_t *m, ast_tagged_union_t *temp) {
    ast_tagged_union_t *tagged_union = COPY_NEW(ast_tagged_union_t, temp);
    tagged_union->union_type = type_copy(m, temp->union_type);
    tagged_union->arg = ast_expr_copy(m, temp->arg);
    return tagged_union;
}

static ast_unary_expr_t *ast_unary_copy(module_t *m, ast_unary_expr_t *temp) {
    ast_unary_expr_t *unary = COPY_NEW(ast_unary_expr_t, temp);
    unary->operand = *ast_expr_copy(m, &temp->operand);
    return unary;
}

static ast_binary_expr_t *ast_binary_copy(module_t *m, ast_binary_expr_t *temp) {
    ast_binary_expr_t *binary = COPY_NEW(ast_binary_expr_t, temp);
    binary->left = *ast_expr_copy(m, &temp->left);
    binary->right = *ast_expr_copy(m, &temp->right);
    return binary;
}

static ast_ternary_expr_t *ast_ternary_copy(module_t *m, ast_ternary_expr_t *temp) {
    ast_ternary_expr_t *ternary = COPY_NEW(ast_ternary_expr_t, temp);
    ternary->condition = *ast_expr_copy(m, &temp->condition);
    ternary->consequent = *ast_expr_copy(m, &temp->consequent);
    ternary->alternate = *ast_expr_copy(m, &temp->alternate);
    return ternary;
}

static ast_map_access_t *ast_map_access_copy(module_t *m, ast_map_access_t *temp) {
    ast_map_access_t *access = COPY_NEW(ast_map_access_t, temp);
    access->left = *ast_expr_copy(m, &temp->left);
    access->key = *ast_expr_copy(m, &temp->key);
    return access;
}

static ast_vec_access_t *ast_list_access_copy(module_t *m, ast_vec_access_t *temp) {
    ast_vec_access_t *access = COPY_NEW(ast_vec_access_t, temp);
    access->left = *ast_expr_copy(m, &temp->left);
    access->index = *ast_expr_copy(m, &temp->index);
    return access;
}

static ast_tuple_access_t *ast_tuple_access_copy(module_t *m, ast_tuple_access_t *temp) {
    ast_tuple_access_t *access = COPY_NEW(ast_tuple_access_t, temp);
    access->left = *ast_expr_copy(m, &temp->left);
    return access;
}

static ast_struct_select_t *ast_struct_select_copy(module_t *m, ast_struct_select_t *temp) {
    ast_struct_select_t *select = COPY_NEW(ast_struct_select_t, temp);
    select->instance = *ast_expr_copy(m, &temp->instance);
    select->key = strdup(temp->key);
    return select;
}


static ast_array_new_t *ast_arr_new_copy(module_t *m, ast_array_new_t *temp) {
    ast_array_new_t *arr_new = COPY_NEW(ast_array_new_t, temp);
    if (temp->elements) {
        arr_new->elements = ast_list_expr_copy(m, temp->elements);
    }


    return arr_new;
}

static ast_vec_new_t *ast_vec_new_copy(module_t *m, ast_vec_new_t *temp) {
    ast_vec_new_t *vec_new = COPY_NEW(ast_vec_new_t, temp);
    if (temp->elements) {
        vec_new->elements = ast_list_expr_copy(m, temp->elements);
    }

    return vec_new;
}

static ast_vec_repeat_new_t *ast_vec_repeat_new_copy(module_t *m, ast_vec_repeat_new_t *temp) {
    ast_vec_repeat_new_t *vec_new = COPY_NEW(ast_vec_repeat_new_t, temp);
    vec_new->default_element = *ast_expr_copy(m, &temp->default_element);
    vec_new->length_expr = *ast_expr_copy(m, &temp->length_expr);

    return vec_new;
}

static ast_map_new_t *ast_map_new_copy(module_t *m, ast_map_new_t *temp) {
    ast_map_new_t *map_new = COPY_NEW(ast_map_new_t, temp);
    list_t *elements = ct_list_new(sizeof(ast_map_element_t));
    for (int i = 0; i < temp->elements->length; ++i) {
        ast_map_element_t *temp_map_element = ct_list_value(temp->elements, i);

        ast_map_element_t *map_element = NEW(ast_map_element_t);
        map_element->key = *ast_expr_copy(m, &temp_map_element->key);
        map_element->value = *ast_expr_copy(m, &temp_map_element->value);
        ct_list_push(elements, map_element);
    }

    map_new->elements = elements;
    return map_new;
}

static ast_set_new_t *ast_set_new_copy(module_t *m, ast_set_new_t *temp) {
    ast_set_new_t *set_new = COPY_NEW(ast_set_new_t, temp);
    list_t *elements = ct_list_new(sizeof(ast_expr_t));
    for (int i = 0; i < temp->elements->length; ++i) {
        ast_expr_t *expr = ct_list_value(temp->elements, i);
        ct_list_push(elements, ast_expr_copy(m, expr));
    }

    set_new->elements = elements;
    return set_new;
}

static ast_tuple_new_t *ast_tuple_new_copy(module_t *m, ast_tuple_new_t *temp) {
    ast_tuple_new_t *tuple_new = COPY_NEW(ast_tuple_new_t, temp);
    tuple_new->elements = ast_list_expr_copy(m, temp->elements);
    return tuple_new;
}

static ast_struct_new_t *ast_struct_new_copy(module_t *m, ast_struct_new_t *temp) {
    ast_struct_new_t *struct_new = COPY_NEW(ast_struct_new_t, temp);
    struct_new->type = type_copy(m, temp->type);

    list_t *properties = ct_list_new(sizeof(struct_property_t));
    for (int i = 0; i < temp->properties->length; ++i) {
        struct_property_t *temp_property = ct_list_value(temp->properties, i);

        struct_property_t *property = NEW(struct_property_t);
        property->type = type_copy(m, temp_property->type);
        property->name = strdup(temp_property->name);
        property->right = ast_expr_copy(m, temp_property->right);
        ct_list_push(properties, property);
    }
    struct_new->properties = properties;
    return struct_new;
}

static ast_vec_slice_t *ast_vec_slice_copy(module_t *m, ast_vec_slice_t *temp) {
    ast_vec_slice_t *slice = COPY_NEW(ast_vec_slice_t, temp);
    slice->left = *ast_expr_copy(m, &slice->left);
    slice->start = *ast_expr_copy(m, &slice->start);
    slice->end = *ast_expr_copy(m, &slice->end);
    return slice;
}

static ast_access_t *ast_access_copy(module_t *m, ast_access_t *temp) {
    ast_access_t *access = COPY_NEW(ast_access_t, temp);
    access->left = *ast_expr_copy(m, &temp->left);
    access->key = *ast_expr_copy(m, &temp->key);
    return access;
}

static ast_expr_select_t *ast_select_expr_copy(module_t *m, ast_expr_select_t *temp) {
    ast_expr_select_t *select = COPY_NEW(ast_expr_select_t, temp);
    select->left = *ast_expr_copy(m, &temp->left);
    select->key = strdup(temp->key);
    select->type_args = temp->type_args ? ct_list_type_copy(m, temp->type_args) : NULL;
    return select;
}

static ast_tuple_destr_t *ast_tuple_destr_copy(module_t *m, ast_tuple_destr_t *temp) {
    ast_tuple_destr_t *tuple_destr = COPY_NEW(ast_tuple_destr_t, temp);
    tuple_destr->elements = ast_list_expr_copy(m, temp->elements);
    return tuple_destr;
}

static ast_macro_async_t *ast_async_copy(module_t *m, ast_macro_async_t *temp) {
    ast_macro_async_t *expr = COPY_NEW(ast_macro_async_t, temp);
    expr->args_copy_stmts = ast_body_copy(m, expr->args_copy_stmts);
    expr->closure_fn = ast_fndef_copy(m, temp->closure_fn);
    expr->closure_fn_void = ast_fndef_copy(m, temp->closure_fn_void);
    expr->origin_call = ast_call_copy(m, temp->origin_call);
    if (expr->flag_expr) {
        expr->flag_expr = ast_expr_copy(m, expr->flag_expr);
    }
    return expr;
}

ast_expr_t *ast_expr_copy(module_t *m, ast_expr_t *temp) {
    if (temp == NULL) {
        return NULL;
    }

    ast_expr_t *expr = COPY_NEW(ast_expr_t, temp);
    switch (temp->assert_type) {
        case AST_EXPR_LITERAL: {
            expr->value = ast_literal_copy(temp->value);
            break;
        }
        case AST_EXPR_IDENT: {
            expr->value = ast_ident_copy(temp->value);
            break;
        }
        case AST_EXPR_ENV_ACCESS: {
            expr->value = ast_env_access_copy(temp->value);
            break;
        }
        case AST_EXPR_BINARY: {
            expr->value = ast_binary_copy(m, temp->value);
            break;
        }
        case AST_EXPR_UNARY: {
            expr->value = ast_unary_copy(m, temp->value);
            break;
        }
        case AST_EXPR_TERNARY: {
            expr->value = ast_ternary_copy(m, temp->value);
            break;
        }
        case AST_VAR_DECL: {
            expr->value = ast_var_decl_copy(m, temp->value);
            break;
        }
        case AST_EXPR_ACCESS: {
            expr->value = ast_access_copy(m, temp->value);
            break;
        }
        case AST_EXPR_VEC_SLICE: {
            expr->value = ast_vec_slice_copy(m, temp->value);
            break;
        }
        case AST_EXPR_VEC_NEW: {
            expr->value = ast_vec_new_copy(m, temp->value);
            break;
        }
        case AST_EXPR_ARRAY_NEW: {
            expr->value = ast_arr_new_copy(m, temp->value);
            break;
        }
        case AST_EXPR_ARRAY_REPEAT_NEW:
        case AST_EXPR_VEC_REPEAT_NEW: {
            expr->value = ast_vec_repeat_new_copy(m, temp->value);
            break;
        }
        case AST_EXPR_ARRAY_ACCESS:
        case AST_EXPR_VEC_ACCESS: {
            expr->value = ast_list_access_copy(m, temp->value);
            break;
        }
        case AST_EXPR_EMPTY_CURLY_NEW: {
            expr->value = temp->value;
            break;
        }
        case AST_EXPR_MAP_NEW: {
            expr->value = ast_map_new_copy(m, temp->value);
            break;
        }
        case AST_EXPR_MAP_ACCESS: {
            expr->value = ast_map_access_copy(m, temp->value);
            break;
        }
        case AST_EXPR_STRUCT_NEW: {
            expr->value = ast_struct_new_copy(m, temp->value);
            break;
        }
        case AST_EXPR_STRUCT_SELECT: {
            expr->value = ast_struct_select_copy(m, temp->value);
            break;
        }
        case AST_EXPR_TUPLE_NEW: {
            expr->value = ast_tuple_new_copy(m, temp->value);
            break;
        }
        case AST_EXPR_TUPLE_DESTR: {
            expr->value = ast_tuple_destr_copy(m, temp->value);
            break;
        }
        case AST_EXPR_TUPLE_ACCESS: {
            expr->value = ast_tuple_access_copy(m, temp->value);
            break;
        }
        case AST_EXPR_SET_NEW: {
            expr->value = ast_set_new_copy(m, temp->value);
            break;
        }
        case AST_CALL: {
            expr->value = ast_call_copy(m, temp->value);
            break;
        }
        case AST_MACRO_ASYNC: {
            expr->value = ast_async_copy(m, temp->value);
            break;
        }
        case AST_FNDEF: {
            expr->value = ast_fndef_copy(m, temp->value);
            break;
        }
        case AST_EXPR_AS: {
            expr->value = ast_as_expr_copy(m, temp->value);
            break;
        }
        case AST_EXPR_NEW: {
            expr->value = ast_new_expr_copy(m, temp->value);
            break;
        }
        case AST_EXPR_IS: {
            expr->value = ast_is_expr_copy(m, temp->value);
            break;
        }
        case AST_EXPR_TAGGED_UNION_ELEMENT:
        case AST_EXPR_TAGGED_UNION_NEW: {
            expr->value = ast_tagged_union_copy(m, temp->value);
            break;
        }
        case AST_CATCH: {
            expr->value = ast_catch_copy(m, temp->value);
            break;
        }
        case AST_MATCH: {
            expr->value = ast_match_copy(m, temp->value);
            break;
        }
        case AST_EXPR_BLOCK: {
            ast_block_expr_t *temp_block = temp->value;
            ast_block_expr_t *block = NEW(ast_block_expr_t);
            block->body = ast_body_copy(m, temp_block->body);
            expr->value = block;
            break;
        }
        case AST_MACRO_EXPR_SIZEOF: {
            expr->value = ast_sizeof_expr_copy(m, temp->value);
            break;
        }
        case AST_MACRO_EXPR_OFFSETOF: {
            expr->value = ast_offsetof_expr_copy(m, temp->value);
            break;
        }
        case AST_MACRO_EXPR_DEFAULT: {
            expr->value = ast_default_expr_copy(m, temp->value);
            break;
        }
        case AST_MACRO_EXPR_REFLECT_HASH: {
            expr->value = ast_reflect_hash_expr_copy(m, temp->value);
            break;
        }
        case AST_MACRO_EXPR_TYPE_EQ: {
            expr->value = ast_type_eq_expr_copy(m, temp->value);
            break;
        }
        case AST_EXPR_SELECT: {
            expr->value = ast_select_expr_copy(m, temp->value);
            break;
        }
        default:
            assertf(false, "ast_expr_copy unknown expr");
    }

    return expr;
}

static ast_expr_fake_stmt_t *ast_expr_fake_copy(module_t *m, ast_expr_fake_stmt_t *temp) {
    ast_expr_fake_stmt_t *stmt = COPY_NEW(ast_expr_fake_stmt_t, temp);
    stmt->expr = *ast_expr_copy(m, &temp->expr);
    return stmt;
}

static ast_var_decl_t *ast_var_decl_copy(module_t *m, ast_var_decl_t *temp) {
    ast_var_decl_t *var_decl = COPY_NEW(ast_var_decl_t, temp);
    var_decl->type = type_copy(m, temp->type);
    var_decl->ident = strdup(temp->ident);
    return var_decl;
}

static ast_vardef_stmt_t *ast_vardef_copy(module_t *m, ast_vardef_stmt_t *temp) {
    ast_vardef_stmt_t *vardef = COPY_NEW(ast_vardef_stmt_t, temp);
    vardef->var_decl = *ast_var_decl_copy(m, &temp->var_decl);
    vardef->global_data = NULL;
    if (temp->right) {
        vardef->right = ast_expr_copy(m, temp->right);
    }
    return vardef;
}

static ast_select_stmt_t *ast_select_copy(module_t *m, ast_select_stmt_t *temp) {
    ast_select_stmt_t *select = COPY_NEW(ast_select_stmt_t, temp);
    slice_t *cases = slice_new();
    SLICE_FOR(temp->cases) {
        ast_select_case_t *match_case = SLICE_VALUE(temp->cases);

        ast_select_case_t *new_select_case = COPY_NEW(ast_select_case_t, match_case);
        if (match_case->on_call) {
            new_select_case->on_call = ast_call_copy(m, match_case->on_call);
        }
        if (match_case->recv_var) {
            new_select_case->recv_var = ast_var_decl_copy(m, match_case->recv_var);
        }
        new_select_case->handle_body = ast_body_copy(m, match_case->handle_body);
        slice_push(cases, new_select_case);
    }

    select->cases = cases;

    return select;
}

static ast_match_t *ast_match_copy(module_t *m, ast_match_t *temp) {
    ast_match_t *match = COPY_NEW(ast_match_t, temp);
    if (match->subject) {
        match->subject = ast_expr_copy(m, temp->subject);
    }

    slice_t *cases = slice_new();
    SLICE_FOR(temp->cases) {
        ast_match_case_t *match_case = SLICE_VALUE(temp->cases);

        ast_match_case_t *new_match_case = COPY_NEW(ast_match_case_t, match_case);
        new_match_case->cond_list = ast_list_expr_copy(m, match_case->cond_list);
        new_match_case->handle_body = ast_body_copy(m, match_case->handle_body);
        slice_push(cases, new_match_case);
    }

    match->cases = cases;

    return match;
}

static ast_catch_t *ast_catch_copy(module_t *m, ast_catch_t *temp) {
    ast_catch_t *catch = COPY_NEW(ast_catch_t, temp);
    catch->try_expr = *ast_expr_copy(m, &temp->try_expr);
    catch->catch_err = *ast_var_decl_copy(m, &temp->catch_err);
    catch->catch_body = ast_body_copy(m, temp->catch_body);
    return catch;
}

static ast_var_tuple_def_stmt_t *ast_var_tuple_def_copy(module_t *m, ast_var_tuple_def_stmt_t *temp) {
    ast_var_tuple_def_stmt_t *stmt = COPY_NEW(ast_var_tuple_def_stmt_t, temp);
    stmt->tuple_destr = ast_tuple_destr_copy(m, temp->tuple_destr);
    stmt->right = *ast_expr_copy(m, &temp->right);
    return stmt;
}

static ast_assign_stmt_t *ast_global_assign_copy(module_t *m, ast_global_assign_stmt_t *temp) {
    ast_assign_stmt_t *stmt = COPY_NEW(ast_assign_stmt_t, temp);
    stmt->left = *ast_expr_copy(m, &temp->left);
    stmt->right = *ast_expr_copy(m, &temp->right);
    return stmt;
}

static ast_assign_stmt_t *ast_assign_copy(module_t *m, ast_assign_stmt_t *temp) {
    ast_assign_stmt_t *stmt = COPY_NEW(ast_assign_stmt_t, temp);
    stmt->left = *ast_expr_copy(m, &temp->left);
    stmt->right = *ast_expr_copy(m, &temp->right);
    return stmt;
}

static ast_if_stmt_t *ast_if_copy(module_t *m, ast_if_stmt_t *temp) {
    ast_if_stmt_t *stmt = COPY_NEW(ast_if_stmt_t, temp);
    stmt->condition = *ast_expr_copy(m, &temp->condition);
    stmt->consequent = ast_body_copy(m, temp->consequent);
    stmt->alternate = ast_body_copy(m, temp->alternate);
    return stmt;
}

static ast_for_cond_stmt_t *ast_for_cond_copy(module_t *m, ast_for_cond_stmt_t *temp) {
    ast_for_cond_stmt_t *stmt = COPY_NEW(ast_for_cond_stmt_t, temp);
    stmt->condition = *ast_expr_copy(m, &temp->condition);
    stmt->body = ast_body_copy(m, temp->body);
    return stmt;
}

static ast_for_iterator_stmt_t *ast_for_iterator_copy(module_t *m, ast_for_iterator_stmt_t *temp) {
    ast_for_iterator_stmt_t *stmt = COPY_NEW(ast_for_iterator_stmt_t, temp);
    if (temp->is_range) {
        stmt->range_start = *ast_expr_copy(m, &temp->range_start);
        stmt->range_end = *ast_expr_copy(m, &temp->range_end);
    } else {
        stmt->iterate = *ast_expr_copy(m, &temp->iterate);
    }
    stmt->first = *ast_var_decl_copy(m, &temp->first);
    stmt->second = temp->second ? ast_var_decl_copy(m, temp->second) : NULL;
    stmt->body = ast_body_copy(m, temp->body);
    return stmt;
}

static ast_for_tradition_stmt_t *ast_tradition_copy(module_t *m, ast_for_tradition_stmt_t *temp) {
    ast_for_tradition_stmt_t *stmt = COPY_NEW(ast_for_tradition_stmt_t, temp);
    stmt->init = ast_stmt_copy(m, temp->init);
    stmt->cond = *ast_expr_copy(m, &temp->cond);
    stmt->update = ast_stmt_copy(m, temp->update);
    stmt->body = ast_body_copy(m, temp->body);
    return stmt;
}

static ast_throw_stmt_t *ast_throw_copy(module_t *m, ast_throw_stmt_t *temp) {
    ast_throw_stmt_t *stmt = COPY_NEW(ast_throw_stmt_t, temp);
    stmt->error = *ast_expr_copy(m, &temp->error);
    return stmt;
}

static ast_return_stmt_t *ast_return_copy(module_t *m, ast_return_stmt_t *temp) {
    ast_return_stmt_t *stmt = COPY_NEW(ast_return_stmt_t, temp);
    stmt->expr = ast_expr_copy(m, temp->expr);
    return stmt;
}

static slice_t *ast_body_copy(module_t *m, slice_t *temp) {
    slice_t *body = slice_new();
    for (int i = 0; i < temp->count; ++i) {
        slice_push(body, ast_stmt_copy(m, temp->take[i]));
    }
    return body;
}

static ast_call_t *ast_call_copy(module_t *m, ast_call_t *temp) {
    ast_call_t *call = COPY_NEW(ast_call_t, temp);
    call->return_type = type_copy(m, temp->return_type);
    call->left = *ast_expr_copy(m, &temp->left);
    call->generics_args = ct_list_type_copy(m, call->generics_args);
    call->args = ast_list_expr_copy(m, temp->args);
    call->spread = temp->spread;
    return call;
}

static ast_typedef_stmt_t *ast_typedef_copy(module_t *m, ast_typedef_stmt_t *temp) {
    ast_typedef_stmt_t *stmt = COPY_NEW(ast_typedef_stmt_t, temp);
    stmt->type_expr = type_copy(m, temp->type_expr);
    return stmt;
}

static ast_stmt_t *ast_stmt_copy(module_t *m, ast_stmt_t *temp) {
    ast_stmt_t *stmt = COPY_NEW(ast_stmt_t, temp);
    switch (temp->assert_type) {
        case AST_STMT_RET:
        case AST_STMT_EXPR_FAKE: {
            stmt->value = ast_expr_fake_copy(m, temp->value);
            break;
        }
        case AST_VAR_DECL: {
            stmt->value = ast_var_decl_copy(m, temp->value);
            break;
        }
        case AST_STMT_VARDEF: {
            stmt->value = ast_vardef_copy(m, temp->value);
            break;
        }
        case AST_STMT_VAR_TUPLE_DESTR: {
            stmt->value = ast_var_tuple_def_copy(m, temp->value);
            break;
        }
        case AST_STMT_ASSIGN: {
            stmt->value = ast_assign_copy(m, temp->value);
            break;
        }
        case AST_STMT_GLOBAL_ASSIGN: {
            stmt->value = ast_global_assign_copy(m, temp->value);
            break;
        }
        case AST_STMT_IF: {
            stmt->value = ast_if_copy(m, temp->value);
            break;
        }
        case AST_STMT_FOR_COND: {
            stmt->value = ast_for_cond_copy(m, temp->value);
            break;
        }
        case AST_STMT_FOR_ITERATOR: {
            stmt->value = ast_for_iterator_copy(m, temp->value);
            break;
        }
        case AST_STMT_FOR_TRADITION: {
            stmt->value = ast_tradition_copy(m, temp->value);
            break;
        }
        case AST_FNDEF: {
            stmt->value = ast_fndef_copy(m, temp->value);
            break;
        }
        case AST_STMT_THROW: {
            stmt->value = ast_throw_copy(m, temp->value);
            break;
        }
        case AST_STMT_RETURN: {
            stmt->value = ast_return_copy(m, temp->value);
            break;
        }
        case AST_STMT_DEFER: {
            ast_defer_stmt_t *temp_stmt = temp->value;
            ast_defer_stmt_t *defer_stmt = COPY_NEW(ast_defer_stmt_t, temp_stmt);
            defer_stmt->body = ast_body_copy(m, temp_stmt->body);
            stmt->value = defer_stmt;
            break;
        }
        case AST_CALL: {
            stmt->value = ast_call_copy(m, temp->value);
            break;
        }
        case AST_STMT_CONTINUE: {
            stmt->value = NULL;
            break;
        }
        case AST_STMT_BREAK: {
            stmt->value = NULL;
            break;
        }
        case AST_CATCH: {
            stmt->value = ast_catch_copy(m, temp->value);
            break;
        }
        case AST_STMT_SELECT: {
            stmt->value = ast_select_copy(m, temp->value);
            break;
        }
        case AST_MATCH: {
            stmt->value = ast_match_copy(m, temp->value);
            break;
        }
        case AST_STMT_TYPEDEF: {
            stmt->value = ast_typedef_copy(m, temp->value);
            break;
        }
        case AST_STMT_CONSTDEF: {
            break; // the analyzer has put the value in where the name is used
        }
        default:
            assertf(false, "[ast_stmt_copy] unknown stmt");
    }

    return stmt;
}

list_t *ast_fn_formals_copy(module_t *m, list_t *temp_formals) {
    list_t *formals = ct_list_new(sizeof(ast_var_decl_t));

    for (int i = 0; i < temp_formals->length; ++i) {
        ast_var_decl_t *temp = ct_list_value(temp_formals, i);
        ast_var_decl_t *var_decl = ast_var_decl_copy(m, temp);
        ct_list_push(formals, var_decl);
    }

    return formals;
}

ast_fndef_t *ast_fndef_copy(module_t *m, ast_fndef_t *temp) {
    ast_fndef_t *fndef = COPY_NEW(ast_fndef_t, temp);
    fndef->return_type = type_copy(m, temp->return_type);
    fndef->params = ast_fn_formals_copy(m, temp->params);
    fndef->type = type_copy(m, temp->type);
    fndef->captures = ct_list_new(sizeof(ast_capture_t));
    for (int i = 0; i < temp->captures->length; ++i) {
        ast_capture_t *capture = ct_list_value(temp->captures, i);
        ast_capture_t copy = {.source = ast_expr_copy(m, capture->source)};
        ct_list_push(fndef->captures, &copy);
    }

    fndef->is_generics = false;
    fndef->global_parent = NULL;
    fndef->pending_where_params = NULL;
    fndef->infer = (infer_fn_t) {0};
    fndef->ret_target_types = stack_new(); // the copies are inferred by several threads

    if (fndef->is_local) {
        assert(ast_copy_global);
        slice_push(ast_copy_global->local_children, fndef);

        fndef->global_parent = ast_copy_global;
    } else {
        ast_copy_global = fndef;
        fndef->local_children = slice_new();
    }

    if (temp->body) {
        fndef->body = ast_body_copy(m, temp->body);
    }

    return fndef;
}
