#pragma once

#include <stddef.h>
#include <stdint.h>
#include "unistd.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SHARED_MEMORY_READ  (1u << 0)
#define SHARED_MEMORY_WRITE (1u << 1)
#define SHARED_MEMORY_MAX_SIZE (16u * 1024u * 1024u)

// Sizes, mapping addresses, and offsets must be 4096-byte aligned. Create and
// map calls return nonnegative handles/addresses, or a negative errno value.
int shared_memory_create(size_t size);
intptr_t shared_memory_map(int handle, uintptr_t address, size_t size,
                           size_t offset, unsigned permissions);
int shared_memory_unmap(uintptr_t address, size_t size);

// Passes a shared-memory capability to a direct child at creation. The child
// receives READ and MAP plus WRITE only when requested and held by the parent.
int64_t spawn_with_shared_memory(const char* path, const char* const argv[],
                                 const char* const envp[], int handle,
                                 unsigned permissions);
int shared_memory_take_inherited(void);

#ifdef __cplusplus
}
#endif
