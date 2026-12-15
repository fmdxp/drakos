#include <stdint.h>
#include "shared_memory.h"
#include "stdlib.h"
#include "unistd.h"

struct SharedState {
    volatile uint32_t phase;
    uint32_t value;
};

int main(int argc, char** argv) {
    int handle = shared_memory_take_inherited();
    if (handle < 0 || shared_memory_take_inherited() != -2) return 10;

    bool readonly = argc > 1 && argv[1][0] == 'r';
    bool hold = argc > 1 && argv[1][0] == 'h';
    bool stress = argc > 1 && argv[1][0] == 's';
    bool fault = argc > 1 && argv[1][0] == 'f';
    if (fault) {
        if (shared_memory_map(handle, 0x50000000, 4096, 0,
                SHARED_MEMORY_READ) != 0x50000000) return 30;
        auto* fault_state = reinterpret_cast<SharedState*>(0x50000000);
        fault_state->value = 0xDEADBEEFu;
        return 31; // The read-only page must fault before reaching this point.
    }
    if (readonly) {
        if (shared_memory_map(handle, 0x50000000, 4096, 0,
                SHARED_MEMORY_READ | SHARED_MEMORY_WRITE) != -9) return 15;
        if (shared_memory_map(handle, 0x50000000, 4096, 0,
                SHARED_MEMORY_READ) != 0x50000000) return 16;
        auto* readonly_state = reinterpret_cast<SharedState*>(0x50000000);
        bool observed = false;
        for (unsigned attempt = 0; attempt < 10000; ++attempt) {
            if (__atomic_load_n(&readonly_state->phase, __ATOMIC_ACQUIRE) == 4u) {
                observed = readonly_state->value == 0x1234ABCDu;
                break;
            }
            sleep(1);
        }
        if (!observed) return 17;
        if (close(handle) != 0 || shared_memory_unmap(0x50000000, 4096) != 0)
            return 18;
        return 0;
    }
    if (stress) {
        for (unsigned iteration = 0; iteration < 16; ++iteration) {
            if (shared_memory_map(handle, 0x60000000, 4096, 0,
                    SHARED_MEMORY_READ) != 0x60000000) return 20;
            if (shared_memory_unmap(0x60000000, 4096) != 0) return 21;
        }
        return close(handle) == 0 ? 0 : 22;
    }
    if (shared_memory_map(handle, 0x40000000, 4096, 0,
            SHARED_MEMORY_READ | SHARED_MEMORY_WRITE) != 0x40000000) return 11;
    auto* state = reinterpret_cast<SharedState*>(0x40000000);
    if (hold) {
        __atomic_store_n(&state->phase, 6u, __ATOMIC_RELEASE);
        for (;;) __asm__ volatile("pause");
    }
    bool started = false;
    for (unsigned attempt = 0; attempt < 10000; ++attempt) {
        if (__atomic_load_n(&state->phase, __ATOMIC_ACQUIRE) == 1u) {
            started = true;
            break;
        }
        sleep(1);
    }
    if (!started) return 12;
    state->value = 0xC0FFEEu;
    __atomic_store_n(&state->phase, 2u, __ATOMIC_RELEASE);
    if (close(handle) != 0) return 13;
    if (shared_memory_unmap(0x40000000, 4096) != 0) return 14;
    return 0;
}
