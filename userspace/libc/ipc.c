#include "ipc.h"
#include "syscall.h"

int ipc_endpoint_create(void) {
    return (int)syscall0(SYS_ipc_endpoint_create);
}

int ipc_send(int endpoint, const void* message, size_t size) {
    return (int)syscall3(SYS_ipc_send, (uint64_t)(uint32_t)endpoint,
                         (uint64_t)message, (uint64_t)size);
}

ssize_t ipc_receive(int endpoint, void* buffer, size_t capacity,
                    size_t* message_size) {
    return (ssize_t)syscall4(SYS_ipc_receive, (uint64_t)(uint32_t)endpoint,
        (uint64_t)buffer, (uint64_t)capacity, (uint64_t)message_size);
}

int ipc_close(int endpoint) {
    return close(endpoint);
}

int ipc_shutdown(int endpoint) {
    return (int)syscall1(SYS_ipc_shutdown, (uint64_t)(uint32_t)endpoint);
}

int64_t spawn_with_ipc(const char* path, const char* const argv[],
                       const char* const envp[], int endpoint) {
    return (int64_t)syscall4(SYS_spawn_with_ipc, (uint64_t)path,
        (uint64_t)argv, (uint64_t)envp, (uint64_t)(uint32_t)endpoint);
}

int ipc_take_inherited_endpoint(void) {
    return (int)syscall0(SYS_ipc_take_inherited);
}
