#include "kernel/ipc.hpp"

#include "kernel/thread.hpp"

namespace {
#ifdef DRAKOS_HOST_TEST
volatile bool s_fail_next_allocation = false;
volatile bool s_fail_next_state_allocation = false;
#endif
}

struct IpcEndpoint::State {
    struct Message {
        uint16_t size;
        uint8_t bytes[IPC_MAX_MESSAGE_SIZE];
    };

    Message messages[IPC_QUEUE_CAPACITY];
    uint32_t head;
    uint32_t count;
    bool closed;
    volatile bool lock_word;

    State() : messages{}, head(0), count(0), closed(false), lock_word(false) {}

    uint64_t lock() {
#ifdef DRAKOS_HOST_TEST
        while (__atomic_test_and_set(&lock_word, __ATOMIC_ACQUIRE))
            __asm__ volatile("pause");
        return 0;
#else
        uint64_t flags;
        asm volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
        while (__atomic_test_and_set(&lock_word, __ATOMIC_ACQUIRE))
            asm volatile("pause");
        return flags;
#endif
    }

    void unlock(uint64_t flags) {
        __atomic_clear(&lock_word, __ATOMIC_RELEASE);
#ifndef DRAKOS_HOST_TEST
        if (flags & 0x200) asm volatile("sti" ::: "memory");
#else
        (void)flags;
#endif
    }
};

IpcEndpoint::IpcEndpoint() : KernelObject(KernelObjectType::IpcEndpoint), state_(nullptr) {}

IpcEndpoint::~IpcEndpoint() {
    delete state_;
    state_ = nullptr;
}

bool IpcEndpoint::initialize() {
#ifdef DRAKOS_HOST_TEST
    if (__atomic_exchange_n(&s_fail_next_state_allocation, false, __ATOMIC_ACQ_REL))
        return false;
#endif
    state_ = new State();
    return state_ != nullptr;
}

IpcEndpoint* ipc_endpoint_create() {
#ifdef DRAKOS_HOST_TEST
    if (__atomic_exchange_n(&s_fail_next_allocation, false, __ATOMIC_ACQ_REL)) return nullptr;
#endif
    IpcEndpoint* endpoint = new IpcEndpoint();
    if (!endpoint) return nullptr;
    if (!endpoint->initialize()) {
        endpoint->release();
        return nullptr;
    }
    return endpoint;
}

#ifdef DRAKOS_HOST_TEST
void ipc_test_fail_next_allocation() {
    __atomic_store_n(&s_fail_next_allocation, true, __ATOMIC_RELEASE);
}

void ipc_test_fail_next_state_allocation() {
    __atomic_store_n(&s_fail_next_state_allocation, true, __ATOMIC_RELEASE);
}
#endif

IpcResult IpcEndpoint::close() {
    if (!state_) return IpcResult::InvalidArgument;
    uint64_t flags = state_->lock();
    if (state_->closed) {
        state_->unlock(flags);
        return IpcResult::AlreadyClosed;
    }
    state_->closed = true;
    scheduler_wake_object_waiters(this);
    state_->unlock(flags);
    return IpcResult::Success;
}

IpcResult IpcEndpoint::send(const void* message, size_t size) {
    if (!state_) return IpcResult::InvalidArgument;
    if (size > IPC_MAX_MESSAGE_SIZE) return IpcResult::MessageTooLarge;
    if (size && !message) return IpcResult::InvalidArgument;
    if (!retain()) return IpcResult::EndpointClosed;
    if (!scheduler_begin_ipc_operation(this)) {
        release();
        return IpcResult::SchedulerUnavailable;
    }

    IpcResult result = IpcResult::Success;
    uint64_t flags = state_->lock();
    if (state_->closed) {
        result = IpcResult::EndpointClosed;
    } else if (state_->count == IPC_QUEUE_CAPACITY) {
        result = IpcResult::QueueFull;
    } else {
        uint32_t tail = (state_->head + state_->count) % IPC_QUEUE_CAPACITY;
        State::Message& slot = state_->messages[tail];
        slot.size = static_cast<uint16_t>(size);
        const auto* source = static_cast<const uint8_t*>(message);
        for (size_t i = 0; i < size; ++i) slot.bytes[i] = source[i];
        ++state_->count;
        scheduler_wake_object_waiters(this);
    }
    state_->unlock(flags);
    scheduler_finish_ipc_operation();
    return result;
}

IpcResult IpcEndpoint::receive(void* buffer, size_t capacity, size_t* message_size,
                               bool block) {
    return receive_impl(buffer, capacity, message_size, block, false);
}

IpcResult IpcEndpoint::receive_with_reference(void* buffer, size_t capacity,
                                               size_t* message_size, bool block) {
    return receive_impl(buffer, capacity, message_size, block, true);
}

IpcResult IpcEndpoint::receive_impl(void* buffer, size_t capacity,
                                    size_t* message_size, bool block,
                                    bool reference_already_retained) {
    if (!state_ || !message_size || (capacity && !buffer)) {
        if (reference_already_retained) release();
        return IpcResult::InvalidArgument;
    }
    *message_size = 0;
    if (!reference_already_retained && !retain()) return IpcResult::EndpointClosed;
    if (!scheduler_begin_ipc_operation(this)) {
        release();
        return IpcResult::SchedulerUnavailable;
    }

    for (;;) {
        uint64_t flags = state_->lock();
        if (state_->count) {
            State::Message& slot = state_->messages[state_->head];
            *message_size = slot.size;
            if (capacity < slot.size) {
                state_->unlock(flags);
                scheduler_finish_ipc_operation();
                return IpcResult::BufferTooSmall;
            }
            auto* destination = static_cast<uint8_t*>(buffer);
            for (size_t i = 0; i < slot.size; ++i) destination[i] = slot.bytes[i];
            state_->head = (state_->head + 1) % IPC_QUEUE_CAPACITY;
            --state_->count;
            state_->unlock(flags);
            scheduler_wake_object_waiters(this);
            scheduler_finish_ipc_operation();
            return IpcResult::Success;
        }
        if (state_->closed) {
            state_->unlock(flags);
            scheduler_finish_ipc_operation();
            return IpcResult::EndpointClosed;
        }
        if (!block) {
            state_->unlock(flags);
            scheduler_finish_ipc_operation();
            return IpcResult::WouldBlock;
        }
        if (!scheduler_prepare_wait_object(this)) {
            state_->unlock(flags);
            scheduler_finish_ipc_operation();
            return IpcResult::SchedulerUnavailable;
        }
        state_->unlock(flags);
        scheduler_yield();
        scheduler_clear_wait_object();
    }
}
