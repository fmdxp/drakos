#pragma once

#include <stddef.h>
#include <stdint.h>

#include "kernel/handle.hpp"
#include "kernel/vm_region.hpp"

constexpr size_t SHARED_MEMORY_MAX_SIZE = 16 * 1024 * 1024;

enum SharedMemoryPermission : uint8_t {
    SHM_PERMISSION_READ = 1u << 0,
    SHM_PERMISSION_WRITE = 1u << 1,
};

enum class SharedMemoryResult : uint8_t {
    Success,
    InvalidArgument,
    OutOfMemory,
    AlreadyMapped,
    InvalidAddressSpace,
    MappingFailure,
    InvalidMapping,
};

class SharedMemoryObject final : public KernelObject {
public:
    static SharedMemoryObject* create(size_t size);

    size_t size() const { return size_; }
    size_t page_count() const { return page_count_; }

    // Maps owned frames into one user address space. The mapping holds its own
    // object reference through VmRegionTable metadata.
    SharedMemoryResult map(uintptr_t root, VmRegionTable& regions,
                           uintptr_t address, size_t size, size_t offset,
                           uint8_t permissions);

    // Removes only a mapping owned by this object in this address space.
    static SharedMemoryResult unmap(uintptr_t root, VmRegionTable& regions,
                                    uintptr_t address, size_t size);

private:
    explicit SharedMemoryObject(size_t size);
    ~SharedMemoryObject() override;

    uintptr_t* frames_;
    size_t size_;
    size_t page_count_;
    bool initialized_;
};

#ifdef DRAKOS_HOST_TEST
void shared_memory_test_fail_after_frame_allocations(int successful_allocations);
#endif
