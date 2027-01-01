#ifndef NAX_TEST_RUNTIME_H
#define NAX_TEST_RUNTIME_H

#include "runtime/memory.h"
#include "runtime/processor.h"
#include "runtime/runtime.h"

addr_t rt_fn_main_base;

uint64_t rt_symdef_count;
symdef_t rt_symdef_data;

uint64_t rt_fndef_count;
fndef_t rt_fndef_data; // 仅需要修复一下 gc_bits 数据即可
uint64_t rt_fnframe_offset = 0;

uint64_t rt_caller_count;
caller_t rt_caller_data; // 仅需要修复一下 gc_bits 数据即可

uint64_t rt_rtype_count;
rtype_t rt_rtype_data[1];
uint64_t rt_rtype_slots_offset;
uint64_t rt_rtype_slots_cap;

uint8_t main_is_fn;
void rt_run_main_x(void);
void (*rt_run_main)(void) = rt_run_main_x;

#endif //NAX_TEST_RUNTIME_H
