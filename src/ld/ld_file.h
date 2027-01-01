#ifndef NAX_LD_FILE_H
#define NAX_LD_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The bytes of an input, false with errno when it cannot be read. They are mapped, as lld and mold do it: most of an
   archive is never looked at. */
bool ld_read_input(const char *path, const uint8_t **bytes, size_t *size);

#endif
