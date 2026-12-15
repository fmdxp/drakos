#include "kernel/shared_memory.hpp"

#include "kernel/panic.hpp"
#include "cpu.hpp"
#include "memory/pmm.hpp"
#include "memory/vmm.hpp"

namespace {
#ifdef DRAKOS_HOST_TEST
volatile int s_fail_after_frame_allocations = -1;

bool should_fail_frame_allocation() {
    int remaining = __atomic_load_n(&s_fail_after_frame_allocations, __ATOMIC_ACQUIRE);
    if (remaining < 0) return false;
    if (remaining == 0) {
        __atomic_store_n(&s_fail_after_frame_allocations, -1, __ATOMIC_RELEASE);
        return true;
    }
    __atomic_sub_fetch(&s_fail_after_frame_allocations, 1, __ATOMIC_ACQ_REL);
    return false;
}
#else
bool should_fail_frame_allocation() { return false; }
#endif

bool valid_user_range(uintptr_t address, size_t size) {
    constexpr uintptr_t USER_LIMIT = 1ULL << 47;
    return address && address < USER_LIMIT && size && size <= USER_LIMIT - address;
}
}

SharedMemoryObject::SharedMemoryObject(size_t size)
    : KernelObject(KernelObjectType::SharedMemory), frames_(nullptr), size_(size),
      page_count_(size / PAGE_SIZE), initialized_(false) {}

SharedMemoryObject::~SharedMemoryObject() {
    if (frames_) {
        for (size_t i = 0; i < page_count_; ++i)
            if (frames_[i]) pmm_free_page(frames_[i]);
        delete[] frames_;
    }
    frames_ = nullptr;
}

SharedMemoryObject* SharedMemoryObject::create(size_t size) {
    if (!size || size > SHARED_MEMORY_MAX_SIZE || (size & (PAGE_SIZE - 1))) return nullptr;
    SharedMemoryObject* object = new SharedMemoryObject(size);
    if (!object) return nullptr;
    object->frames_ = new uintptr_t[object->page_count_];
    if (!object->frames_) {
        object->release();
        return nullptr;
    }
    for (size_t i = 0; i < object->page_count_; ++i) object->frames_[i] = 0;

    for (size_t i = 0; i < object->page_count_; ++i) {
        if (should_fail_frame_allocation()) break;
        uintptr_t frame = pmm_alloc_page();
        if (!frame) break;
        object->frames_[i] = frame;
        auto* bytes = reinterpret_cast<volatile uint8_t*>(frame + pmm_hhdm_offset());
        for (size_t byte = 0; byte < PAGE_SIZE; ++byte) bytes[byte] = 0;
    }
    for (size_t i = 0; i < object->page_count_; ++i) {
        if (!object->frames_[i]) {
            object->release();
            return nullptr;
        }
    }
    object->initialized_ = true;
    return object;
}

SharedMemoryResult SharedMemoryObject::map(uintptr_t root, VmRegionTable& regions,
                                           uintptr_t address, size_t size,
                                           size_t offset, uint8_t permissions) {
    if (!retain()) return SharedMemoryResult::InvalidMapping;
    struct ObjectReference {
        SharedMemoryObject* object;
        ~ObjectReference() { object->release(); }
    } reference{this};

    if (!initialized_ || !root || !address || !size ||
        (address & (PAGE_SIZE - 1)) || (size & (PAGE_SIZE - 1)) ||
        (offset & (PAGE_SIZE - 1)) ||
        (permissions & ~(SHM_PERMISSION_READ | SHM_PERMISSION_WRITE)) ||
        !(permissions & SHM_PERMISSION_READ) ||
        offset > size_ || size > size_ - offset || !valid_user_range(address, size) ||
        !nx_enabled())
        return SharedMemoryResult::InvalidArgument;

    VmRegion region{static_cast<uint8_t>(VM_PERM_READ |
            ((permissions & SHM_PERMISSION_WRITE) ? VM_PERM_WRITE : 0)),
        VmRegionType::SharedMemory, VmRegionSharing::Shared, 0, address,
        address + size, offset, this};
    size_t mapped = 0;
    uint64_t flags = VMM_PRESENT | VMM_USER;
    if (permissions & SHM_PERMISSION_WRITE) flags |= VMM_WRITE;
    if (nx_enabled()) flags |= VMM_NX;
    for (; mapped < size / PAGE_SIZE; ++mapped) {
        uintptr_t virtual_page = address + mapped * PAGE_SIZE;
        uintptr_t physical_page = frames_[offset / PAGE_SIZE + mapped];
        VmmMapResult result = vmm_map_page(root, virtual_page, physical_page, flags);
        if (result == VmmMapResult::Success) continue;

        while (mapped) {
            --mapped;
            if (vmm_unmap_page(root, address + mapped * PAGE_SIZE) !=
                VmmUnmapResult::Success)
                panic("Shared memory mapping rollback could not unmap a mapped frame");
        }
        return result == VmmMapResult::MappingExists ? SharedMemoryResult::AlreadyMapped :
               result == VmmMapResult::PageTableOutOfMemory
                   ? SharedMemoryResult::OutOfMemory : SharedMemoryResult::MappingFailure;
    }

    VmRegionResult inserted = regions.insert(region);
    if (inserted != VmRegionResult::Success) {
        while (mapped) {
            --mapped;
            if (vmm_unmap_page(root, address + mapped * PAGE_SIZE) !=
                VmmUnmapResult::Success)
                panic("Shared memory metadata rollback could not unmap a mapped frame");
        }
        return inserted == VmRegionResult::Overlap ? SharedMemoryResult::AlreadyMapped :
               inserted == VmRegionResult::CapacityExceeded ? SharedMemoryResult::OutOfMemory :
               SharedMemoryResult::InvalidArgument;
    }
    return SharedMemoryResult::Success;
}

SharedMemoryResult SharedMemoryObject::unmap(uintptr_t root, VmRegionTable& regions,
                                             uintptr_t address, size_t size) {
    if (!root || !address || !size || (address & (PAGE_SIZE - 1)) ||
        (size & (PAGE_SIZE - 1)) || !valid_user_range(address, size))
        return SharedMemoryResult::InvalidArgument;
    if (address > UINTPTR_MAX - size) return SharedMemoryResult::InvalidArgument;

    VmRegion region{};
    if (!regions.find(address, &region)) return SharedMemoryResult::InvalidMapping;
    if (region.type != VmRegionType::SharedMemory || !region.backing ||
        region.start > address || region.end < address + size ||
        (address - region.start) > SIZE_MAX - region.file_offset) {
        VmRegionTable::release_snapshot(region);
        return SharedMemoryResult::InvalidMapping;
    }
    auto* object = static_cast<SharedMemoryObject*>(region.backing);
    if (object->type() != KernelObjectType::SharedMemory || !object->retain()) {
        VmRegionTable::release_snapshot(region);
        return SharedMemoryResult::InvalidMapping;
    }
    struct References {
        SharedMemoryObject* object;
        VmRegion* region;
        ~References() {
            object->release();
            VmRegionTable::release_snapshot(*region);
        }
    } references{object, &region};

    size_t object_offset = static_cast<size_t>(region.file_offset + address - region.start);
    if (object_offset > object->size_ || size > object->size_ - object_offset)
        return SharedMemoryResult::InvalidMapping;

    // Validate every leaf before changing either the page tables or metadata.
    for (size_t page = 0; page < size / PAGE_SIZE; ++page) {
        VmmMappingInfo mapping{};
        uintptr_t virtual_page = address + page * PAGE_SIZE;
        if (!vmm_query_mapping_page(root, virtual_page, &mapping) ||
            mapping.page_size != PAGE_SIZE ||
            mapping.ownership != VmmMappingInfo::Ownership::Borrowed ||
            mapping.physical_page != object->frames_[object_offset / PAGE_SIZE + page])
            return SharedMemoryResult::InvalidMapping;
    }

    // The mapping's region reference remains live until every TLB-invalidated
    // PTE is gone. The extra references above protect against concurrent close.
    for (size_t page = 0; page < size / PAGE_SIZE; ++page) {
        VmmUnmapResult result = vmm_unmap_page(root, address + page * PAGE_SIZE);
        if (result != VmmUnmapResult::Success)
            panic("Validated shared memory mapping failed during unmap");
    }
    if (regions.remove(address, address + size) != VmRegionResult::Success)
        panic("Shared memory unmap could not remove region metadata");
    return SharedMemoryResult::Success;
}

#ifdef DRAKOS_HOST_TEST
void shared_memory_test_fail_after_frame_allocations(int successful_allocations) {
    __atomic_store_n(&s_fail_after_frame_allocations, successful_allocations,
                     __ATOMIC_RELEASE);
}
#endif
