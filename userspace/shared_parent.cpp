#include <stdint.h>
#include "shared_memory.h"
#include "stdlib.h"
#include "unistd.h"

struct SharedState {
    volatile uint32_t phase;
    uint32_t value;
};

static int fail(const char* reason) {
    write(1, "SHARED_MEMORY_FAIL: ", 20);
    size_t length = 0;
    while (reason[length]) ++length;
    write(1, reason, length);
    write(1, "\n", 1);
    return 1;
}

int main() {
    constexpr size_t page = 4096;
    if (shared_memory_create(0) != -22 ||
        shared_memory_create(page + 1) != -22 ||
        shared_memory_create(SHARED_MEMORY_MAX_SIZE + page) != -22)
        return fail("invalid creation sizes");
    int handle = shared_memory_create(page);
    if (handle < 0) return fail("create");
    if (shared_memory_map(0x7FFFFFFF, 0x30000000, page, 0,
            SHARED_MEMORY_READ) != -9)
        return fail("invalid handle");
    if (shared_memory_map(handle, 0x30000000, page, page,
            SHARED_MEMORY_READ) != -22 ||
        shared_memory_map(handle, 0x30000000, page, 0,
            SHARED_MEMORY_READ | 4) != -22)
        return fail("invalid offset and permission");
    intptr_t parent_address = shared_memory_map(handle, 0x30000000, page, 0,
        SHARED_MEMORY_READ | SHARED_MEMORY_WRITE);
    if (parent_address != 0x30000000) return fail("parent map");
    auto* state = reinterpret_cast<SharedState*>(parent_address);
    state->phase = 0;
    state->value = 0;

    const char* child_argv[] = {"/sata/shmchd.elf", nullptr};
    int64_t child = spawn_with_shared_memory("/sata/shmchd.elf", child_argv,
        nullptr, handle, SHARED_MEMORY_READ | SHARED_MEMORY_WRITE);
    if (child < 0) return fail("spawn with shared capability");

    __atomic_store_n(&state->phase, 1u, __ATOMIC_RELEASE);
    bool completed = false;
    for (unsigned attempt = 0; attempt < 10000; ++attempt) {
        if (__atomic_load_n(&state->phase, __ATOMIC_ACQUIRE) == 2u) {
            completed = true;
            break;
        }
        sleep(1);
    }
    int32_t status = -1;
    if (waitpid(child, &status) != child || status != 0)
        return fail("child wait");
    if (!completed || state->value != 0xC0FFEEu)
        return fail("shared write visibility");

    // A read-only child capability cannot request a writable mapping.
    state->phase = 0;
    const char* readonly_argv[] = {"/sata/shmchd.elf", "readonly", nullptr};
    int64_t readonly_child = spawn_with_shared_memory("/sata/shmchd.elf",
        readonly_argv, nullptr, handle, SHARED_MEMORY_READ);
    if (readonly_child < 0) return fail("spawn read-only capability");
    sleep(1);
    state->value = 0x1234ABCDu;
    __atomic_store_n(&state->phase, 4u, __ATOMIC_RELEASE);
    status = -1;
    if (waitpid(readonly_child, &status) != readonly_child || status != 0)
        return fail("read-only mapping rights");

    // Let the hardware enforce the read-only leaf, not only the handle check.
    state->value = 0x5A5A1234u;
    const char* fault_argv[] = {"/sata/shmchd.elf", "fault", nullptr};
    int64_t fault_child = spawn_with_shared_memory("/sata/shmchd.elf", fault_argv,
        nullptr, handle, SHARED_MEMORY_READ);
    if (fault_child < 0) return fail("spawn read-only fault probe");
    status = -1;
    if (waitpid(fault_child, &status) != fault_child || status != 0 ||
        state->value != 0x5A5A1234u)
        return fail("read-only hardware protection");

    // Two processes repeatedly edit their own page tables at the same time.
    const char* stress_argv[] = {"/sata/shmchd.elf", "stress", nullptr};
    int64_t stress_a = spawn_with_shared_memory("/sata/shmchd.elf", stress_argv,
        nullptr, handle, SHARED_MEMORY_READ);
    int64_t stress_b = spawn_with_shared_memory("/sata/shmchd.elf", stress_argv,
        nullptr, handle, SHARED_MEMORY_READ);
    if (stress_a < 0 || stress_b < 0) return fail("spawn mapping stress children");
    int32_t stress_status_a = -1;
    int32_t stress_status_b = -1;
    if (waitpid(stress_a, &stress_status_a) != stress_a || stress_status_a != 0 ||
        waitpid(stress_b, &stress_status_b) != stress_b || stress_status_b != 0)
        return fail("concurrent map and unmap stress");

    // Terminating a process with a live mapping must release only its mapping
    // reference; the parent mapping remains usable until it is unmapped.
    state->phase = 0;
    const char* hold_argv[] = {"/sata/shmchd.elf", "hold", nullptr};
    int64_t holder = spawn_with_shared_memory("/sata/shmchd.elf", hold_argv,
        nullptr, handle, SHARED_MEMORY_READ | SHARED_MEMORY_WRITE);
    if (holder < 0) return fail("spawn active-mapping child");
    if (close(handle) != 0) return fail("close final parent handle");
    bool holder_mapped = false;
    for (unsigned attempt = 0; attempt < 10000; ++attempt) {
        if (__atomic_load_n(&state->phase, __ATOMIC_ACQUIRE) == 6u) {
            holder_mapped = true;
            break;
        }
        sleep(1);
    }
    if (!holder_mapped || terminate(holder, 77) != 0)
        return fail("terminate mapped process");
    status = -1;
    if (waitpid(holder, &status) != holder || status != 77 || state->phase != 6u)
        return fail("active mapping termination cleanup");
    if (shared_memory_unmap(parent_address, page) != 0)
        return fail("unmap after handle close");

    write(1, "SHARED_MEMORY_USERSPACE_PASS\n", 29);
    return 0;
}
