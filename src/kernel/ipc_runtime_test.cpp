#include "kernel/ipc_runtime_test.hpp"

#include "kernel/boot_diagnostics.hpp"
#include "kernel/ipc.hpp"
#include "kernel/thread.hpp"

namespace {
IpcEndpoint* s_test_endpoint = nullptr;
volatile bool s_receiver_done = false;
volatile IpcResult s_receiver_result = IpcResult::InvalidArgument;
volatile size_t s_receiver_size = 0;
volatile uint32_t s_receiver_value = 0;

void report(const char* label, bool passed);

void ipc_waiter_thread() {
    uint32_t value = 0;
    size_t size = 0;
    IpcResult result = s_test_endpoint->receive(&value, sizeof(value), &size, true);
    s_receiver_value = value;
    s_receiver_size = size;
    s_receiver_result = result;
    __atomic_store_n(&s_receiver_done, true, __ATOMIC_RELEASE);
    scheduler_terminate_thread(scheduler_get_current_thread());
    for (;;) asm volatile("hlt");
}

bool wait_for_waiters(IpcEndpoint* endpoint, uint32_t count) {
    for (uint32_t attempt = 0; attempt < 200000; ++attempt) {
        if (scheduler_count_object_waiters(endpoint) == count) return true;
        scheduler_yield();
    }
    return false;
}

bool wait_for_receiver(Process* process, bool expect_done) {
    for (uint32_t attempt = 0; attempt < 200000; ++attempt) {
        if (__atomic_load_n(&s_receiver_done, __ATOMIC_ACQUIRE) == expect_done &&
            scheduler_count_process_threads(process) == 0) return true;
        scheduler_yield();
    }
    return false;
}

bool wait_for_endpoint_references(IpcEndpoint* endpoint, uint32_t count) {
    for (uint32_t attempt = 0; attempt < 200000; ++attempt) {
        if (endpoint->reference_count() == count) return true;
        scheduler_yield();
    }
    return false;
}

bool wait_for_process_exit(Process* process) {
    for (uint32_t attempt = 0; attempt < 200000; ++attempt) {
        if (process->state() == ProcessState::Exited) return true;
        scheduler_yield();
    }
    return false;
}

bool start_receiver(Process** process_output, Thread** output, bool user_process = false) {
    s_receiver_done = false;
    s_receiver_result = IpcResult::InvalidArgument;
    s_receiver_size = 0;
    s_receiver_value = 0;
    Process* process = nullptr;
    if (user_process) {
        if (Process::create_user(&process) != ProcessResult::Success) return false;
    } else {
        process = new Process();
    }
    if (!process) return false;
    Thread* thread = new Thread(process, ipc_waiter_thread, false, "ipc-waiter");
    bool constructed = thread && thread->state != THREAD_DEAD;
    if (!constructed) {
        report("waiter thread construction", false);
        if (thread) delete thread;
        (void)process->release();
        return false;
    }
    SchedulerPublishResult published = scheduler_add_thread(thread);
    if (published != SchedulerPublishResult::Success) {
        report("waiter thread publication", false);
        if (thread && !thread->scheduler_enrolled) delete thread;
        (void)process->release();
        return false;
    }
    *process_output = process;
    *output = thread;
    report("waiter thread publication", true);
    return true;
}

void report(const char* label, bool passed) {
    boot_diagnostics_write("IPC ");
    boot_diagnostics_write(label);
    boot_diagnostics_write(passed ? ": PASS\n" : ": FAIL\n");
}
}

bool run_ipc_runtime_test() {
    bool ok = true;
    IpcEndpoint* endpoint = ipc_endpoint_create();
    if (!endpoint) {
        if (endpoint) endpoint->release();
        report("endpoint creation", false);
        return false;
    }

    uint32_t first = 0x11223344;
    uint32_t second = 0xAABBCCDD;
    size_t size = 0;
    uint32_t received = 0;
    ok &= endpoint->send(&first, sizeof(first)) == IpcResult::Success;
    ok &= endpoint->send(&second, sizeof(second)) == IpcResult::Success;
    ok &= endpoint->receive(&received, sizeof(received), &size, false) ==
        IpcResult::Success && received == first && size == sizeof(first);
    ok &= endpoint->receive(&received, sizeof(received), &size, false) ==
        IpcResult::Success && received == second && size == sizeof(second);
    report("basic queue and FIFO", ok);

    s_test_endpoint = endpoint;
    Process* process = nullptr;
    Thread* waiter = nullptr;
    bool wake_setup = start_receiver(&process, &waiter) && wait_for_waiters(endpoint, 1);
    uint32_t wake_value = 0xCAFEBABE;
    bool wake_sent = wake_setup && endpoint->send(&wake_value, sizeof(wake_value)) ==
        IpcResult::Success;
    bool wake_finished = wake_sent && wait_for_receiver(process, true);
    bool wake_ok = wake_finished && s_receiver_result == IpcResult::Success &&
        s_receiver_size == sizeof(wake_value) && s_receiver_value == wake_value &&
        scheduler_count_object_waiters(endpoint) == 0;
    report("blocked receiver wakeup", wake_ok);
    ok &= wake_ok;
    bool wake_process_cleanup = process && wait_for_receiver(process, true) &&
        process->state() == ProcessState::Exited &&
        process->release() == ProcessResult::Success;
    report("wake waiter process cleanup", wake_process_cleanup);
    ok &= wake_process_cleanup;

    process = nullptr;
    waiter = nullptr;
    bool close_started = start_receiver(&process, &waiter);
    bool close_blocked = close_started && wait_for_waiters(endpoint, 1);
    bool close_setup = close_started && close_blocked;
    report("close waiter reached blocked state", close_blocked);
    report("close waiter blocked", close_setup);
    bool close_called = close_setup && endpoint->close() == IpcResult::Success;
    report("close request accepted", close_called);
    bool close_finished = close_called && wait_for_receiver(process, true);
    report("close waiter retired", close_finished);
    bool close_status = close_finished && s_receiver_result == IpcResult::EndpointClosed;
    report("close result reported", close_status);
    bool close_reference = close_finished && endpoint->reference_count() == 1;
    report("close operation reference released", close_reference);
    bool close_ok = close_setup && close_called && close_finished && close_status && close_reference;
    report("close wakeup and reference cleanup", close_ok);
    ok &= close_ok;
    bool close_process_cleanup = process && wait_for_receiver(process, true) &&
        process->state() == ProcessState::Exited &&
        process->release() == ProcessResult::Success;
    report("close waiter process cleanup", close_process_cleanup);
    ok &= close_process_cleanup;
    endpoint->release();
    endpoint = ipc_endpoint_create();
    if (!endpoint) ok = false;
    s_test_endpoint = endpoint;

    process = nullptr;
    waiter = nullptr;
    bool terminate_setup = endpoint && start_receiver(&process, &waiter, true) &&
        wait_for_waiters(endpoint, 1) && endpoint->reference_count() == 2;
    report("termination waiter blocked with endpoint reference", terminate_setup);
    ProcessTerminationRequestResult terminate_requested = terminate_setup
        ? scheduler_terminate_process(process, 123)
        : ProcessTerminationRequestResult::InvalidProcess;
    terminate_setup = terminate_setup &&
        terminate_requested == ProcessTerminationRequestResult::Success;
    bool terminate_reaped = terminate_setup && wait_for_receiver(process, false);
    report("terminated waiter thread reaped", terminate_reaped);
    bool terminate_reference = terminate_reaped && wait_for_endpoint_references(endpoint, 1);
    report("terminated waiter reference released", terminate_reference);
    bool terminate_ok = terminate_setup && terminate_reaped && terminate_reference;
    report("blocked-process termination cleanup", terminate_ok);
    ok &= terminate_ok;
    bool terminate_process_cleanup = process && wait_for_process_exit(process) &&
        process->release() == ProcessResult::Success;
    report("terminated waiter process cleanup", terminate_process_cleanup);
    ok &= terminate_process_cleanup;

    if (endpoint) {
        if (endpoint->reference_count() == 1) (void)endpoint->close();
        endpoint->release();
    }
    s_test_endpoint = nullptr;
    report("endpoint and thread cleanup", ok);
    return ok;
}
