#pragma once

#include <stddef.h>
#include <stdint.h>
#include "kernel/handle.hpp"

constexpr size_t IPC_MAX_MESSAGE_SIZE = 256;
constexpr uint32_t IPC_QUEUE_CAPACITY = 16;

enum class IpcResult : uint8_t {
    Success,
    InvalidArgument,
    MessageTooLarge,
    BufferTooSmall,
    QueueFull,
    WouldBlock,
    EndpointClosed,
    AlreadyClosed,
    SchedulerUnavailable,
};

class IpcEndpoint final : public KernelObject {
public:
    // Close wakes blocked receivers. Buffered messages remain receivable.
    IpcResult close();
    // Send copies a bounded message and never blocks; a full queue returns QueueFull.
    IpcResult send(const void* message, size_t size);
    // Receive copies one message. A short buffer leaves it queued and reports its size.
    IpcResult receive(void* buffer, size_t capacity, size_t* message_size,
                      bool block = true);
    // Consumes one caller-owned retained endpoint reference and tracks it on
    // the current thread, including when a blocking receiver is terminated.
    IpcResult receive_with_reference(void* buffer, size_t capacity,
                                    size_t* message_size, bool block = true);

private:
    struct State;
    IpcEndpoint();
    ~IpcEndpoint() override;
    bool initialize();
    IpcResult receive_impl(void* buffer, size_t capacity, size_t* message_size,
                           bool block, bool reference_already_retained);
    State* state_;
    friend IpcEndpoint* ipc_endpoint_create();
};

// Returns one caller-owned reference. Release it with endpoint->release().
IpcEndpoint* ipc_endpoint_create();

#ifdef DRAKOS_HOST_TEST
// Host-test-only allocation failure injection.
void ipc_test_fail_next_allocation();
void ipc_test_fail_next_state_allocation();
#endif
