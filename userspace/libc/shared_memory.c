#include "shared_memory.h"
#include "syscall.h"

int shared_memory_create(size_t size) {
    return (int)syscall1(SYS_shared_memory_create, (uint64_t)size);
}

intptr_t shared_memory_map(int handle, uintptr_t address, size_t size,
                           size_t offset, unsigned permissions) {
    return (intptr_t)syscall5(SYS_shared_memory_map, (uint64_t)(uint32_t)handle,
        (uint64_t)address, (uint64_t)size, (uint64_t)offset,
        (uint64_t)permissions);
}

int shared_memory_unmap(uintptr_t address, size_t size) {
    return (int)syscall2(SYS_shared_memory_unmap, (uint64_t)address,
                         (uint64_t)size);
}

int64_t spawn_with_shared_memory(const char* path, const char* const argv[],
                                 const char* const envp[], int handle,
                                 unsigned permissions) {
    return (int64_t)syscall5(SYS_spawn_with_shared_memory, (uint64_t)path,
        (uint64_t)argv, (uint64_t)envp, (uint64_t)(uint32_t)handle,
        (uint64_t)permissions);
}

int shared_memory_take_inherited(void) {
    return (int)syscall0(SYS_shared_memory_take_inherited);
}
