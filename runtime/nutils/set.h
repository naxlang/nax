#ifndef NAX_SET_H
#define NAX_SET_H

#include "utils/type.h"

n_set_t rt_set_new(uint64_t rtype_hash, uint64_t key_hash);

void rt_set_new_out(n_set_t *out, uint64_t rtype_hash, uint64_t key_hash);

bool rt_set_add(n_set_t *m, void *key_ref);

bool rt_set_contains(n_set_t *m, void *key_ref);

void rt_set_delete(n_set_t *m, void *key_ref);

#endif // NAX_SET_H
