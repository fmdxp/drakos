#pragma once

#include <stddef.h>
#include <stdint.h>
#include "unistd.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPC_MAX_MESSAGE_SIZE 256

// Functions return nonnegative handles/status/byte counts or a negative errno.
int ipc_endpoint_create(void);
int ipc_send(int endpoint, const void* message, size_t size);
ssize_t ipc_receive(int endpoint, void* buffer, size_t capacity,
                    size_t* message_size);
// Close drops only this process-local handle. Shutdown closes the shared queue
// and is allowed only to the creator's administrative handle.
int ipc_close(int endpoint);
int ipc_shutdown(int endpoint);

// Spawn a direct child with one endpoint capability installed before it runs.
// The child obtains that process-local handle once with
// ipc_take_inherited_endpoint().
int64_t spawn_with_ipc(const char* path, const char* const argv[],
                       const char* const envp[], int endpoint);
int ipc_take_inherited_endpoint(void);

#ifdef __cplusplus
}
#endif
