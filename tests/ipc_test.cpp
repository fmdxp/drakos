#include "kernel/ipc.hpp"
#include "kernel/thread.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {
struct HostThreadState {
    KernelObject* operation_reference = nullptr;
    const void* wait_owner = nullptr;
    bool notified = false;
    std::condition_variable condition;
};

std::mutex g_scheduler_lock;
std::vector<HostThreadState*> g_threads;
thread_local HostThreadState g_current;

void register_current() {
    std::lock_guard<std::mutex> guard(g_scheduler_lock);
    for (HostThreadState* thread : g_threads)
        if (thread == &g_current) return;
    g_threads.push_back(&g_current);
}

bool wait_until_blocked(const void* owner, uint32_t expected) {
    for (size_t attempt = 0; attempt < 10000; ++attempt) {
        if (scheduler_count_object_waiters(owner) == expected) return true;
        std::this_thread::yield();
    }
    return false;
}

bool check(bool condition, const char* message) {
    if (!condition) std::fprintf(stderr, "FAIL: %s\n", message);
    return condition;
}
}

bool scheduler_begin_ipc_operation(KernelObject* retained_reference) {
    register_current();
    std::lock_guard<std::mutex> guard(g_scheduler_lock);
    if (!retained_reference || g_current.operation_reference) return false;
    g_current.operation_reference = retained_reference;
    return true;
}

void scheduler_finish_ipc_operation() {
    KernelObject* reference = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_scheduler_lock);
        reference = g_current.operation_reference;
        g_current.operation_reference = nullptr;
        g_current.wait_owner = nullptr;
        for (auto current = g_threads.begin(); current != g_threads.end(); ++current) {
            if (*current == &g_current) {
                g_threads.erase(current);
                break;
            }
        }
    }
    if (reference) reference->release();
}

bool scheduler_prepare_wait_object(const void* wait_owner) {
    std::lock_guard<std::mutex> guard(g_scheduler_lock);
    if (!wait_owner || !g_current.operation_reference || g_current.wait_owner) return false;
    g_current.wait_owner = wait_owner;
    g_current.notified = false;
    return true;
}

void scheduler_clear_wait_object() {
    std::lock_guard<std::mutex> guard(g_scheduler_lock);
    g_current.wait_owner = nullptr;
    g_current.notified = false;
}

void scheduler_wake_object_waiters(const void* wait_owner) {
    std::lock_guard<std::mutex> guard(g_scheduler_lock);
    for (HostThreadState* thread : g_threads) {
        if (thread->wait_owner == wait_owner) {
            thread->notified = true;
            thread->condition.notify_one();
        }
    }
}

uint32_t scheduler_count_object_waiters(const void* wait_owner) {
    std::lock_guard<std::mutex> guard(g_scheduler_lock);
    uint32_t count = 0;
    for (HostThreadState* thread : g_threads)
        if (thread->wait_owner == wait_owner) ++count;
    return count;
}

void scheduler_yield() {
    std::unique_lock<std::mutex> lock(g_scheduler_lock);
    g_current.condition.wait(lock, [] { return g_current.notified; });
    g_current.notified = false;
}

int main() {
    bool ok = true;
    ipc_test_fail_next_allocation();
    ok &= check(ipc_endpoint_create() == nullptr, "endpoint allocation failure is reported");
    ipc_test_fail_next_state_allocation();
    ok &= check(ipc_endpoint_create() == nullptr,
                "endpoint queue allocation failure is rolled back");

    IpcEndpoint* endpoint = ipc_endpoint_create();
    ok &= check(endpoint && endpoint->reference_count() == 1,
                "new endpoint starts with one caller reference");
    if (!endpoint) return 1;

    size_t received_size = 99;
    uint8_t bytes[IPC_MAX_MESSAGE_SIZE]{};
    ok &= check(endpoint->receive(bytes, sizeof(bytes), &received_size, false) ==
                    IpcResult::WouldBlock && received_size == 0,
                "empty nonblocking receive reports WouldBlock");
    ok &= check(endpoint->receive(bytes, sizeof(bytes), nullptr, false) ==
                    IpcResult::InvalidArgument,
                "receive requires a size output");
    ok &= check(endpoint->retain() &&
                    endpoint->receive_with_reference(bytes, sizeof(bytes), &received_size, false) ==
                        IpcResult::WouldBlock && endpoint->reference_count() == 1,
                "handle reference transfers to and is released by an IPC operation");
    ok &= check(endpoint->retain() &&
                    endpoint->receive_with_reference(nullptr, 1, &received_size, false) ==
                        IpcResult::InvalidArgument && endpoint->reference_count() == 1,
                "invalid retained receive releases transferred reference");
    ok &= check(endpoint->send(nullptr, 1) == IpcResult::InvalidArgument,
                "nonempty message requires data");
    ok &= check(endpoint->send(bytes, IPC_MAX_MESSAGE_SIZE + 1) == IpcResult::MessageTooLarge,
                "oversized message is rejected");

    const uint8_t first[] = {1, 2, 3};
    const uint8_t second[] = {4, 5};
    ok &= check(endpoint->send(first, sizeof(first)) == IpcResult::Success &&
                    endpoint->send(second, sizeof(second)) == IpcResult::Success &&
                    endpoint->send(nullptr, 0) == IpcResult::Success,
                "multiple and zero-length messages enqueue");
    received_size = 0;
    ok &= check(endpoint->receive(bytes, 2, &received_size, false) ==
                    IpcResult::BufferTooSmall && received_size == sizeof(first),
                "short receive buffer leaves head message queued");
    ok &= check(endpoint->receive(bytes, sizeof(bytes), &received_size, false) ==
                    IpcResult::Success && received_size == sizeof(first) &&
                    bytes[0] == 1 && bytes[2] == 3,
                "first message is received intact");
    ok &= check(endpoint->receive(bytes, sizeof(bytes), &received_size, false) ==
                    IpcResult::Success && received_size == sizeof(second) &&
                    bytes[0] == 4 && bytes[1] == 5,
                "messages preserve FIFO order");
    ok &= check(endpoint->receive(nullptr, 0, &received_size, false) ==
                    IpcResult::Success && received_size == 0,
                "zero-length message is received");

    for (uint32_t i = 0; i < IPC_QUEUE_CAPACITY; ++i)
        ok &= check(endpoint->send(&i, sizeof(i)) == IpcResult::Success,
                    "queue accepts each capacity slot");
    uint32_t extra = 99;
    ok &= check(endpoint->send(&extra, sizeof(extra)) == IpcResult::QueueFull,
                "full queue reports QueueFull without overwriting");
    for (uint32_t i = 0; i < IPC_QUEUE_CAPACITY; ++i) {
        uint32_t value = UINT32_MAX;
        ok &= check(endpoint->receive(&value, sizeof(value), &received_size, false) ==
                        IpcResult::Success && value == i,
                    "bounded queue drains in FIFO order");
    }

    std::atomic<IpcResult> blocked_result{IpcResult::InvalidArgument};
    std::atomic<size_t> blocked_size{0};
    std::atomic<uint32_t> blocked_value{0};
    std::thread blocked_receiver([&] {
        uint32_t value = 0;
        size_t size = 0;
        blocked_result.store(endpoint->receive(&value, sizeof(value), &size, true));
        blocked_size.store(size);
        blocked_value.store(value);
    });
    ok &= check(wait_until_blocked(endpoint, 1), "receiver blocks on empty queue");
    const uint32_t wake_value = 0x1234ABCD;
    ok &= check(endpoint->send(&wake_value, sizeof(wake_value)) == IpcResult::Success,
                "send enqueues and wakes blocked receiver");
    blocked_receiver.join();
    ok &= check(blocked_result.load() == IpcResult::Success &&
                    blocked_size.load() == sizeof(wake_value) &&
                    blocked_value.load() == wake_value,
                "blocked receive returns the message");

    constexpr uint32_t SenderCount = 4;
    constexpr uint32_t MessagesPerSender = 4;
    constexpr uint32_t TotalConcurrentMessages = SenderCount * MessagesPerSender;
    std::atomic<uint32_t> concurrent_received{0};
    std::atomic<bool> concurrent_failed{false};
    std::atomic<uint32_t> concurrent_seen{0};
    std::thread concurrent_receiver([&] {
        for (uint32_t i = 0; i < TotalConcurrentMessages; ++i) {
            uint32_t value = 0;
            size_t size = 0;
            if (endpoint->receive(&value, sizeof(value), &size, true) != IpcResult::Success ||
                size != sizeof(value)) concurrent_failed.store(true);
            uint32_t sender = value >> 16;
            uint32_t sequence = value & 0xFFFF;
            if (sender >= SenderCount || sequence >= MessagesPerSender)
                concurrent_failed.store(true);
            else
                concurrent_seen.fetch_or(1U << (sender * MessagesPerSender + sequence));
            concurrent_received.fetch_add(1);
        }
    });
    std::vector<std::thread> senders;
    for (uint32_t sender = 0; sender < SenderCount; ++sender) {
        senders.emplace_back([&, sender] {
            for (uint32_t sequence = 0; sequence < MessagesPerSender; ++sequence) {
                uint32_t value = (sender << 16) | sequence;
                while (endpoint->send(&value, sizeof(value)) == IpcResult::QueueFull)
                    std::this_thread::yield();
            }
        });
    }
    for (std::thread& sender : senders) sender.join();
    concurrent_receiver.join();
    ok &= check(!concurrent_failed.load() &&
                    concurrent_received.load() == TotalConcurrentMessages &&
                    concurrent_seen.load() == ((1U << TotalConcurrentMessages) - 1),
                "concurrent senders deliver all messages to a blocking receiver");

    constexpr uint32_t ReceiverCount = 4;
    std::atomic<uint32_t> receiver_successes{0};
    std::atomic<uint32_t> receiver_seen{0};
    std::vector<std::thread> receivers;
    for (uint32_t i = 0; i < ReceiverCount; ++i) {
        receivers.emplace_back([&] {
            uint32_t value = 0;
            size_t size = 0;
            if (endpoint->receive(&value, sizeof(value), &size, true) == IpcResult::Success &&
                size == sizeof(value) && value < ReceiverCount) {
                receiver_seen.fetch_or(1U << value);
                receiver_successes.fetch_add(1);
            }
        });
    }
    ok &= check(wait_until_blocked(endpoint, ReceiverCount),
                "multiple receivers may block on one endpoint");
    for (uint32_t i = 0; i < ReceiverCount; ++i)
        ok &= check(endpoint->send(&i, sizeof(i)) == IpcResult::Success,
                    "send wakes one of several receivers");
    for (std::thread& receiver : receivers) receiver.join();
    ok &= check(receiver_successes.load() == ReceiverCount &&
                    receiver_seen.load() == ((1U << ReceiverCount) - 1),
                "multiple blocked receivers receive distinct queued messages");

    std::atomic<IpcResult> close_result{IpcResult::InvalidArgument};
    std::thread close_waiter([&] {
        uint8_t message[8]{};
        size_t size = 0;
        close_result.store(endpoint->receive(message, sizeof(message), &size, true));
    });
    ok &= check(wait_until_blocked(endpoint, 1), "close test receiver is blocked");
    ok &= check(endpoint->reference_count() == 2,
                "blocked operation retains endpoint independently of owner");
    ok &= check(endpoint->close() == IpcResult::Success,
                "close marks endpoint and wakes its receivers");
    close_waiter.join();
    ok &= check(close_result.load() == IpcResult::EndpointClosed &&
                    endpoint->reference_count() == 1,
                "closed receive exits and releases its operation reference");
    ok &= check(endpoint->close() == IpcResult::AlreadyClosed &&
                    endpoint->send(first, sizeof(first)) == IpcResult::EndpointClosed,
                "repeated close and send-after-close are explicit");
    endpoint->release();
    ok &= check(true, "endpoint owner reference can be released");

    IpcEndpoint* draining = ipc_endpoint_create();
    uint32_t buffered = 0xDEADBEEF;
    ok &= check(draining && draining->send(&buffered, sizeof(buffered)) == IpcResult::Success &&
                    draining->close() == IpcResult::Success,
                "close preserves already queued messages");
    uint32_t drained = 0;
    ok &= check(draining &&
                    draining->receive(&drained, sizeof(drained), &received_size, false) ==
                        IpcResult::Success && drained == buffered &&
                    draining->receive(&drained, sizeof(drained), &received_size, false) ==
                        IpcResult::EndpointClosed,
                "closed endpoint drains then reports closure");
    if (draining) draining->release();

    if (ok) std::puts("IPC endpoint, queue, blocking, closure, and concurrency checks passed.");
    return ok ? 0 : 1;
}
