/*
 * drakos - An x64 UEFI gaming OS inspired by the architecture and user experience of modern consoles.
 * Copyright (C) 2026 fmdxp
 * 
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */


#include "syscalls.hpp"
#include "msr.hpp"
#include "vfs.hpp"
#include "vga.hpp"
#include "thread.hpp"
#include "vmm.hpp"
#include "pmm.hpp"
#include "kernel/panic.hpp"
#include "kernel/smp.hpp"
#include "kernel/user_process.hpp"
#include "kernel/ipc.hpp"
#include "kernel/shared_memory.hpp"
#include "kernel/user_stack.hpp"
#include "cpu.hpp"
#include <stddef.h>

#define EPIPE 32
#define EMSGSIZE 90
#define EALREADY 114

extern volatile uint64_t g_system_ticks;

static bool user_range_access(uintptr_t address, uint64_t length, bool write) {
    if (!length) return true;
    constexpr uintptr_t USER_LIMIT = 1ULL << 47;
    if (!address || address >= USER_LIMIT || length > USER_LIMIT - address) return false;
    Thread* thread = scheduler_get_current_thread();
    if (!thread || !thread->parent_process || !thread->parent_process->is_user) return false;
    uint64_t end = address + length;
    uintptr_t page = address & ~(PAGE_SIZE - 1);
    while (page < end) {
        VmmMappingInfo mapping = {};
        if (!vmm_query_mapping(page, &mapping) || !(mapping.flags & VMM_USER) ||
            (write && !(mapping.flags & VMM_WRITE))) return false;
        if (page > UINTPTR_MAX - PAGE_SIZE) return false;
        page += PAGE_SIZE;
    }
    return true;
}

static bool copy_user_string(uintptr_t address, char* output, size_t capacity) {
    if (!output || !capacity) return false;
    for (size_t i = 0; i < capacity; ++i) {
        if (address > UINTPTR_MAX - i || !user_range_access(address + i, 1, false)) return false;
        output[i] = *reinterpret_cast<const char*>(address + i);
        if (!output[i]) return true;
    }
    output[capacity - 1] = 0;
    return false;
}

struct SpawnArgumentCopy {
    char executable[256];
    char strings[USER_PROCESS_MAX_STRINGS_SIZE];
    const char* argv[USER_PROCESS_MAX_ARGUMENTS + 1];
    const char* envp[USER_PROCESS_MAX_ENVIRONMENT + 1];
    size_t string_bytes;
    size_t argc;
    size_t envc;
};

static bool copy_user_vector(uintptr_t vector, const char** output, size_t capacity,
                             char* storage, size_t storage_capacity,
                             size_t& storage_used, size_t& output_count) {
    output_count = 0;
    if (!vector) return true;
    for (size_t i = 0; i <= capacity; ++i) {
        if (vector > UINTPTR_MAX - i * sizeof(uintptr_t) ||
            !user_range_access(vector + i * sizeof(uintptr_t), sizeof(uintptr_t), false))
            return false;
        uintptr_t string_address = reinterpret_cast<const uintptr_t*>(vector)[i];
        if (!string_address) return true;
        if (i == capacity || storage_used >= storage_capacity) return false;
        size_t remaining = storage_capacity - storage_used;
        char* destination = storage + storage_used;
        if (!copy_user_string(string_address, destination, remaining)) return false;
        size_t length = 0;
        while (destination[length]) ++length;
        ++length;
        output[i] = destination;
        output_count = i + 1;
        storage_used += length;
    }
    return false;
}

static int64_t spawn_user_process(uintptr_t path_address, uintptr_t argv_address,
                                  uintptr_t envp_address,
                                  uint8_t inheritance_kind = 0,
                                  uint64_t inherited_handle = 0,
                                  uint64_t inherited_shared_rights = 0);

static Process* current_user_process() {
    Thread* current = scheduler_get_current_thread();
    if (!current || !current->parent_process || !current->parent_process->is_user)
        return nullptr;
    return current->parent_process;
}

class UserMappingGuard {
public:
    explicit UserMappingGuard(Process* process) : process_(process) {
        if (process_) process_->lock_user_mappings();
    }
    ~UserMappingGuard() {
        if (process_) process_->unlock_user_mappings();
    }
    UserMappingGuard(const UserMappingGuard&) = delete;
    UserMappingGuard& operator=(const UserMappingGuard&) = delete;
private:
    Process* process_;
};

class KernelObjectGuard {
public:
    explicit KernelObjectGuard(KernelObject* object = nullptr) : object_(object) {}
    ~KernelObjectGuard() { if (object_) object_->release(); }
    KernelObject* get() const { return object_; }
    void reset(KernelObject* object) { if (object_) object_->release(); object_ = object; }
    KernelObjectGuard(const KernelObjectGuard&) = delete;
    KernelObjectGuard& operator=(const KernelObjectGuard&) = delete;
private:
    KernelObject* object_;
};

static bool write_user_console(uintptr_t address, size_t length) {
    Process* process = current_user_process();
    UserMappingGuard mapping_guard(process);
    if (!user_range_access(address, length, false)) return false;
    char chunk[512];
    while (length) {
        size_t count = length < sizeof(chunk) - 1 ? length : sizeof(chunk) - 1;
        for (size_t i = 0; i < count; ++i)
            chunk[i] = reinterpret_cast<const char*>(address)[i];
        chunk[count] = 0;
        if (g_vga) g_vga->write(chunk);
        address += count;
        length -= count;
    }
    return true;
}

static int64_t spawn_user_process(uintptr_t path_address, uintptr_t argv_address,
                                  uintptr_t envp_address,
                                  uint8_t inheritance_kind,
                                  uint64_t inherited_handle,
                                  uint64_t inherited_shared_rights) {
    Process* parent = current_user_process();
    if (!parent) return -EPERM;
    KernelObjectGuard inherited_capability;
    uint32_t child_rights = 0;
    if (inheritance_kind) {
        if (inherited_handle > INT32_MAX) return -EBADF;
        KernelObjectType type = KernelObjectType::Any;
        uint32_t required = HANDLE_RIGHT_DUPLICATE;
        if (inheritance_kind == 1) {
            type = KernelObjectType::IpcEndpoint;
            required |= HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE;
        } else if (inheritance_kind == 2) {
            constexpr uint32_t allowed = SHM_PERMISSION_READ | SHM_PERMISSION_WRITE;
            if ((inherited_shared_rights & ~allowed) ||
                !(inherited_shared_rights & SHM_PERMISSION_READ)) return -EINVAL;
            type = KernelObjectType::SharedMemory;
            child_rights = HANDLE_RIGHT_MAP | HANDLE_RIGHT_READ;
            required |= child_rights;
            if (inherited_shared_rights & SHM_PERMISSION_WRITE) {
                child_rights |= HANDLE_RIGHT_WRITE;
                required |= HANDLE_RIGHT_WRITE;
            }
        } else {
            return -EINVAL;
        }
        KernelObject* capability = parent->handles.acquire(
            static_cast<int32_t>(inherited_handle), type, required);
        if (!capability) return -EBADF;
        inherited_capability.reset(capability);
    }
    SpawnArgumentCopy copy{};
    {
        UserMappingGuard mapping_guard(parent);
        if (!copy_user_string(path_address, copy.executable, sizeof(copy.executable)))
            return -EFAULT;
        if (copy.executable[0] != '/') return -EINVAL;
        if (!copy_user_vector(argv_address, copy.argv, USER_PROCESS_MAX_ARGUMENTS,
                              copy.strings, sizeof(copy.strings), copy.string_bytes, copy.argc) ||
            !copy_user_vector(envp_address, copy.envp, USER_PROCESS_MAX_ENVIRONMENT,
                              copy.strings, sizeof(copy.strings), copy.string_bytes, copy.envc))
            return -EINVAL;
    }

    VFS::FileObject* file = vfs_open_file(copy.executable, VFS_O_READ);
    if (!file) return -ENOENT;
    uint64_t file_size = file->size();
    if (!file_size || file_size > UINT32_MAX) {
        file->release();
        return -ENOEXEC;
    }
    const UserProcessArguments arguments{copy.argv, copy.argc, copy.envp, copy.envc};
    UserProcessImage image{};
    UserProcessCreateResult result = user_process_create_from_elf(
        *file, 0, file_size, &image, &arguments, parent,
        inheritance_kind == 1 ? inherited_capability.get() : nullptr,
        inheritance_kind == 2 ? inherited_capability.get() : nullptr, child_rights);
    file->release();
    if (result.error != UserProcessCreateError::Success || !image.process) {
        switch (result.error) {
            case UserProcessCreateError::InvalidArgument:
            case UserProcessCreateError::InvalidParent:
            case UserProcessCreateError::InvalidArguments:
                return -EINVAL;
            case UserProcessCreateError::ElfLoadFailed:
                return -ENOEXEC;
            case UserProcessCreateError::ProcessCreationFailed:
            case UserProcessCreateError::ThreadAllocationFailed:
                return -ENOMEM;
            case UserProcessCreateError::InheritedHandleInstallFailed:
                return -EMFILE;
            case UserProcessCreateError::SchedulerPublicationFailed:
                return -EAGAIN;
            case UserProcessCreateError::CleanupFailed:
                return -EIO;
            case UserProcessCreateError::ThreadInitializationFailed:
            case UserProcessCreateError::InvalidThreadContext:
            case UserProcessCreateError::ArgumentLimitExceeded:
            case UserProcessCreateError::ArgumentStorageExceeded:
                return -EINVAL;
            case UserProcessCreateError::Success:
                break;
        }
        return -EIO;
    }
    uint64_t child_pid = image.process->pid;
    if (image.process->release() != ProcessResult::Success)
        panic("Spawned process creator reference could not be released");
    return static_cast<int64_t>(child_pid);
}

static int64_t ipc_create_user_endpoint() {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    IpcEndpoint* endpoint = ipc_endpoint_create();
    if (!endpoint) return -ENOMEM;
    constexpr uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE |
        HANDLE_RIGHT_DUPLICATE | HANDLE_RIGHT_ADMIN;
    int32_t handle = process->handles.install(endpoint, rights);
    endpoint->release();
    return handle < 0 ? -EMFILE : handle;
}

static int64_t ipc_send_user_message(uint64_t raw_handle, uintptr_t user_message,
                                     uint64_t size) {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    if (raw_handle > INT32_MAX) return -EBADF;
    if (size > IPC_MAX_MESSAGE_SIZE) return -EMSGSIZE;
    KernelObjectGuard object(process->handles.acquire(static_cast<int32_t>(raw_handle),
        KernelObjectType::IpcEndpoint, HANDLE_RIGHT_WRITE));
    if (!object.get()) return -EBADF;

    uint8_t message[IPC_MAX_MESSAGE_SIZE];
    if (size) {
        UserMappingGuard mapping_guard(process);
        if (!user_range_access(user_message, size, false)) return -EFAULT;
        const auto* source = reinterpret_cast<const uint8_t*>(user_message);
        for (uint64_t i = 0; i < size; ++i) message[i] = source[i];
    }
    IpcResult result = static_cast<IpcEndpoint*>(object.get())->send(message, size);
    switch (result) {
        case IpcResult::Success: return 0;
        case IpcResult::MessageTooLarge: return -EMSGSIZE;
        case IpcResult::QueueFull: return -EAGAIN;
        case IpcResult::EndpointClosed:
        case IpcResult::AlreadyClosed: return -EPIPE;
        case IpcResult::SchedulerUnavailable: return -EAGAIN;
        case IpcResult::InvalidArgument: return -EINVAL;
        case IpcResult::BufferTooSmall:
        case IpcResult::WouldBlock: return -EIO;
    }
    return -EIO;
}

static int64_t ipc_receive_user_message(uint64_t raw_handle, uintptr_t user_buffer,
                                        uint64_t capacity, uintptr_t user_size_out) {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    if (raw_handle > INT32_MAX) return -EBADF;
    if (capacity > IPC_MAX_MESSAGE_SIZE) return -EINVAL;
    if (!user_size_out) return -EFAULT;
    {
        UserMappingGuard mapping_guard(process);
        if (!user_range_access(user_size_out, sizeof(size_t), true) ||
            !user_range_access(user_buffer, capacity, true)) return -EFAULT;
        if (capacity && user_buffer < user_size_out + sizeof(size_t) &&
            user_size_out < user_buffer + capacity) return -EINVAL;
    }
    KernelObject* object = process->handles.acquire(static_cast<int32_t>(raw_handle),
        KernelObjectType::IpcEndpoint, HANDLE_RIGHT_READ);
    if (!object) return -EBADF;

    uint8_t message[IPC_MAX_MESSAGE_SIZE];
    size_t message_size = 0;
    IpcResult result = static_cast<IpcEndpoint*>(object)->receive_with_reference(
        message, capacity, &message_size, true);
    {
        UserMappingGuard mapping_guard(process);
        if (!user_range_access(user_size_out, sizeof(size_t), true) ||
            ((result == IpcResult::Success || result == IpcResult::BufferTooSmall) &&
             !user_range_access(user_buffer,
                 result == IpcResult::Success ? message_size : 0, true)))
            return -EFAULT;
        *reinterpret_cast<size_t*>(user_size_out) = message_size;
        if (result == IpcResult::Success) {
            auto* destination = reinterpret_cast<uint8_t*>(user_buffer);
            for (size_t i = 0; i < message_size; ++i) destination[i] = message[i];
            return static_cast<int64_t>(message_size);
        }
    }
    switch (result) {
        case IpcResult::BufferTooSmall: return -EMSGSIZE;
        case IpcResult::WouldBlock: return -EAGAIN;
        case IpcResult::EndpointClosed: return -EPIPE;
        case IpcResult::SchedulerUnavailable: return -EAGAIN;
        case IpcResult::InvalidArgument: return -EINVAL;
        case IpcResult::MessageTooLarge:
        case IpcResult::QueueFull:
        case IpcResult::AlreadyClosed: return -EIO;
        case IpcResult::Success: return static_cast<int64_t>(message_size);
    }
    return -EIO;
}

static int64_t ipc_shutdown_user_endpoint(uint64_t raw_handle) {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    if (raw_handle > INT32_MAX) return -EBADF;
    KernelObjectGuard object(process->handles.acquire(static_cast<int32_t>(raw_handle),
        KernelObjectType::IpcEndpoint, HANDLE_RIGHT_ADMIN));
    if (!object.get()) return -EBADF;
    IpcResult result = static_cast<IpcEndpoint*>(object.get())->close();
    switch (result) {
        case IpcResult::Success: return 0;
        case IpcResult::AlreadyClosed: return -EALREADY;
        case IpcResult::EndpointClosed: return -EPIPE;
        default: return -EINVAL;
    }
}

static int64_t shared_memory_create_user_object(uint64_t size) {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    if (!size || size > SHARED_MEMORY_MAX_SIZE || (size & (PAGE_SIZE - 1)))
        return -EINVAL;
    SharedMemoryObject* object = SharedMemoryObject::create(static_cast<size_t>(size));
    if (!object) return -ENOMEM;
    constexpr uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE |
        HANDLE_RIGHT_MAP | HANDLE_RIGHT_DUPLICATE;
    int32_t handle = process->handles.install(object, rights);
    object->release();
    return handle < 0 ? -EMFILE : handle;
}

static int64_t shared_memory_map_user(uint64_t raw_handle, uintptr_t address,
                                      uint64_t size, uint64_t offset,
                                      uint64_t permissions) {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    if (raw_handle > INT32_MAX) return -EBADF;
    if (size > SIZE_MAX || offset > SIZE_MAX ||
        permissions > UINT8_MAX || !size || (size & (PAGE_SIZE - 1)) ||
        (offset & (PAGE_SIZE - 1)) ||
        (permissions & ~(SHM_PERMISSION_READ | SHM_PERMISSION_WRITE)) ||
        !(permissions & SHM_PERMISSION_READ)) return -EINVAL;
    uint32_t required = HANDLE_RIGHT_MAP | HANDLE_RIGHT_READ;
    if (permissions & SHM_PERMISSION_WRITE) required |= HANDLE_RIGHT_WRITE;
    KernelObjectGuard object(process->handles.acquire(static_cast<int32_t>(raw_handle),
        KernelObjectType::SharedMemory, required));
    if (!object.get()) return -EBADF;

    UserMappingGuard mapping_guard(process);
    if (!address) {
        uintptr_t next = __atomic_load_n(&process->next_mmap_address, __ATOMIC_RELAXED);
        for (;;) {
            constexpr uintptr_t USER_LIMIT = 1ULL << 47;
            if (size > USER_LIMIT) return -EINVAL;
            if (next > USER_LIMIT - size) return -ENOMEM;
            uintptr_t following = next + size;
            if (__atomic_compare_exchange_n(&process->next_mmap_address, &next, following,
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                address = next;
                break;
            }
        }
    }
    SharedMemoryResult result = static_cast<SharedMemoryObject*>(object.get())->map(
        process->page_table_phys, process->vm_regions, address,
        static_cast<size_t>(size), static_cast<size_t>(offset),
        static_cast<uint8_t>(permissions));
    switch (result) {
        case SharedMemoryResult::Success: return static_cast<int64_t>(address);
        case SharedMemoryResult::OutOfMemory: return -ENOMEM;
        case SharedMemoryResult::InvalidArgument: return -EINVAL;
        case SharedMemoryResult::AlreadyMapped: return -EINVAL;
        case SharedMemoryResult::InvalidAddressSpace: return -EINVAL;
        case SharedMemoryResult::MappingFailure: return -EIO;
        case SharedMemoryResult::InvalidMapping: return -EINVAL;
    }
    return -EIO;
}

static int64_t shared_memory_unmap_user(uintptr_t address, uint64_t size) {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    if (size > SIZE_MAX) return -EINVAL;
    UserMappingGuard mapping_guard(process);
    SharedMemoryResult result = SharedMemoryObject::unmap(
        process->page_table_phys, process->vm_regions, address,
        static_cast<size_t>(size));
    switch (result) {
        case SharedMemoryResult::Success: return 0;
        case SharedMemoryResult::OutOfMemory: return -ENOMEM;
        case SharedMemoryResult::InvalidArgument:
        case SharedMemoryResult::AlreadyMapped:
        case SharedMemoryResult::InvalidAddressSpace:
        case SharedMemoryResult::MappingFailure:
        case SharedMemoryResult::InvalidMapping: return -EINVAL;
    }
    return -EINVAL;
}

static int64_t shared_memory_take_inherited() {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    int32_t handle = __atomic_exchange_n(&process->inherited_shared_memory_handle, -1,
                                         __ATOMIC_ACQ_REL);
    return handle < 0 ? -ENOENT : handle;
}

static int64_t ipc_take_inherited_user_endpoint() {
    Process* process = current_user_process();
    if (!process) return -EPERM;
    int32_t handle = __atomic_exchange_n(&process->inherited_ipc_handle, -1,
                                         __ATOMIC_ACQ_REL);
    return handle < 0 ? -ENOENT : handle;
}

static VFS::FileObject* acquire_user_file(uint64_t handle, uint32_t rights) {
    if (handle > INT32_MAX) return nullptr;
    Process* process = current_user_process();
    if (!process) return nullptr;
    KernelObject* object = process->handles.acquire(static_cast<int32_t>(handle),
        KernelObjectType::File, rights);
    return static_cast<VFS::FileObject*>(object);
}

void enable_syscalls() {
    uint64_t efer = rdmsr(0xC0000080);
    efer |= 1;
    wrmsr(0xC0000080, efer);

    uint64_t star = ((uint64_t)0x10 << 48) | ((uint64_t)0x08 << 32);
    wrmsr(0xC0000081, star);
    wrmsr(0xC0000082, (uint64_t)syscall_entry);
    wrmsr(0xC0000084, 0x200); 
}

extern "C" void syscall_handler(SyscallFrame* frame) {
    smp_note_syscall();
    int64_t ret = -ENOSYS;
    
    switch (frame->num) {
        case 59: // spawn (absolute executable path, NULL-terminated argv, envp)
            ret = spawn_user_process(frame->rdi, frame->rsi, frame->rdx);
            break;

        case 200: // ipc_endpoint_create()
            ret = ipc_create_user_endpoint();
            break;

        case 201: // ipc_send(handle, message, size)
            ret = ipc_send_user_message(frame->rdi, frame->rsi, frame->rdx);
            break;

        case 202: // ipc_receive(handle, buffer, capacity, size_out)
            ret = ipc_receive_user_message(frame->rdi, frame->rsi, frame->rdx,
                                           frame->r10);
            break;

        case 203: // ipc_shutdown(handle), restricted to endpoint administrator
            ret = ipc_shutdown_user_endpoint(frame->rdi);
            break;

        case 204: // spawn_with_ipc(path, argv, envp, endpoint_handle)
            ret = spawn_user_process(frame->rdi, frame->rsi, frame->rdx,
                                     1, frame->r10);
            break;

        case 205: // ipc_take_inherited_endpoint()
            ret = ipc_take_inherited_user_endpoint();
            break;

        case 206: // spawn_with_shared_memory(path, argv, envp, handle, rights)
            ret = spawn_user_process(frame->rdi, frame->rsi, frame->rdx,
                                     2, frame->r10, frame->r8);
            break;

        case 207: // shared_memory_take_inherited()
            ret = shared_memory_take_inherited();
            break;

        case 208: // shared_memory_create(size)
            ret = shared_memory_create_user_object(frame->rdi);
            break;

        case 209: // shared_memory_map(handle, address, size, offset, permissions)
            ret = shared_memory_map_user(frame->rdi, frame->rsi, frame->rdx,
                                         frame->r10, frame->r8);
            break;

        case 210: // shared_memory_unmap(address, size)
            ret = shared_memory_unmap_user(frame->rdi, frame->rsi);
            break;

        case 0: // read (fd, buf, count)
            if (frame->rdx > UINT32_MAX || !user_range_access(frame->rsi, frame->rdx, true)) ret = -EFAULT;
            else if (frame->rdi == 0) ret = 0; // EOF on stdin
            else if (frame->rdi > 2) {
                VFS::FileObject* file = acquire_user_file(frame->rdi, HANDLE_RIGHT_READ);
                if (!file) ret = -EBADF;
                else { ret = file->read((void*)frame->rsi, (uint32_t)frame->rdx); file->release(); }
            } else ret = -EBADF;
            break;

        case 1: // write (fd, buf, count)
            if (frame->rdx > UINT32_MAX || !user_range_access(frame->rsi, frame->rdx, false)) ret = -EFAULT;
            else if (frame->rdi == 1 || frame->rdi == 2) {
                ret = write_user_console(frame->rsi, static_cast<size_t>(frame->rdx))
                    ? static_cast<int64_t>(frame->rdx) : -EFAULT;
            } else if (frame->rdi > 2) {
                VFS::FileObject* file = acquire_user_file(frame->rdi, HANDLE_RIGHT_WRITE);
                if (!file) ret = -EBADF;
                else { ret = file->write((const void*)frame->rsi, (uint32_t)frame->rdx); file->release(); }
            } else {
                ret = -EBADF;
            }
            break;

        case 2: // open (filename, flags, mode)
        {
            char filename[256];
            if (!copy_user_string(frame->rdi, filename, sizeof(filename))) { ret = -EFAULT; break; }
            if (frame->rsi > INT32_MAX) { ret = -EINVAL; break; }
            Process* process = current_user_process();
            if (!process) { ret = -EPERM; break; }
            constexpr uint64_t O_ACCMODE = 3;
            constexpr uint64_t O_CREAT = 0x40;
            uint64_t raw_flags = frame->rsi;
            uint64_t supported = O_ACCMODE | O_CREAT;
            if (raw_flags & ~supported) { ret = -ENOSYS; break; }
            uint64_t access = raw_flags & O_ACCMODE;
            if (access == O_ACCMODE) { ret = -EINVAL; break; }
            int open_flags = access == 0 ? VFS_O_READ :
                             access == 1 ? VFS_O_WRITE : VFS_O_RDWR;
            if (raw_flags & O_CREAT) open_flags |= VFS_O_CREATE;
            VFS::FileObject* file = vfs_open_file(filename, open_flags);
            if (!file) { ret = -ENOENT; break; }
            uint32_t rights = HANDLE_RIGHT_DUPLICATE;
            if (file->open_flags() & VFS_O_READ) rights |= HANDLE_RIGHT_READ;
            if (file->open_flags() & VFS_O_WRITE) rights |= HANDLE_RIGHT_WRITE;
            ret = process->handles.install(file, rights);
            file->release();
            if (ret < 0) ret = -EMFILE;
            break;
        }

        case 3: // close (fd)
            if (frame->rdi > 2 && frame->rdi <= INT32_MAX) {
                Process* process = current_user_process();
                ret = process && process->handles.close(static_cast<int32_t>(frame->rdi)) ? 0 : -EBADF;
            }
            else if (frame->rdi > INT32_MAX) ret = -EBADF;
            else ret = 0; // close stdout/stderr does nothing for now
            break;

        case 8: // lseek (fd, offset, whence)
            if (frame->rdi > 2) {
                VFS::FileObject* file = acquire_user_file(frame->rdi, 0);
                if (!file) ret = -EBADF;
                else {
                    int64_t offset = static_cast<int64_t>(frame->rsi);
                    if (offset < INT32_MIN || offset > INT32_MAX || frame->rdx > INT32_MAX)
                        ret = -EINVAL;
                    else ret = file->seek(static_cast<int32_t>(offset), static_cast<int>(frame->rdx));
                    file->release();
                }
            }
            else ret = -ESPIPE;
            break;

        case 9: { // mmap (addr, length, prot, flags, fd, offset)
            uint64_t addr = frame->rdi;
            uint64_t length = frame->rsi;
            uint64_t prot = frame->rdx;
            uint64_t flags = frame->r10;

            // Only support MAP_ANONYMOUS | MAP_PRIVATE (typically 0x22 in Linux) for now
            if ((flags & 0x20) == 0 || (flags & ~0x22ULL) != 0) {
                ret = -ENOSYS; // File mapping not supported yet
                break;
            }
            if ((frame->r8 != UINT64_MAX && frame->r8 != UINT32_MAX) || frame->r9 != 0) {
                ret = -EINVAL;
                break;
            }
            if ((prot & ~0x7) != 0 || prot == 0 || (prot & 0x6) == 0x6) {
                ret = -EINVAL;
                break;
            }

            if (!length || length > UINT64_MAX - (PAGE_SIZE - 1)) {
                ret = -EINVAL;
                break;
            }
            uint64_t rounded_length = (length + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
            constexpr uintptr_t USER_LIMIT = 1ULL << 47;
            if (rounded_length >= USER_LIMIT) { ret = -EINVAL; break; }
            Process* process = current_user_process();
            if (!process) { ret = -EPERM; break; }
            if (addr == 0) {
                uintptr_t next = __atomic_load_n(&process->next_mmap_address, __ATOMIC_RELAXED);
                for (;;) {
                    if (next > USER_LIMIT - rounded_length) { ret = -ENOMEM; break; }
                    uintptr_t following = next + rounded_length;
                    if (__atomic_compare_exchange_n(&process->next_mmap_address, &next, following,
                                                    false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                        addr = next;
                        break;
                    }
                }
                if (ret == -ENOMEM) break;
            }
            if ((addr & (PAGE_SIZE - 1)) || addr >= USER_LIMIT ||
                rounded_length > USER_LIMIT - addr) {
                ret = -EINVAL;
                break;
            }

            uint8_t permissions = 0;
            if (prot & 0x1) permissions |= VM_PERM_READ;
            if (prot & 0x2) permissions |= VM_PERM_READ | VM_PERM_WRITE;
            if (prot & 0x4) permissions |= VM_PERM_EXECUTE;
            VmRegion region{permissions, VmRegionType::Anonymous, VmRegionSharing::Private, 0,
                            static_cast<uintptr_t>(addr), static_cast<uintptr_t>(addr + rounded_length),
                            0, nullptr};
            UserMappingGuard mapping_guard(process);
            VmRegionResult added = process->vm_regions.insert(region);
            ret = added == VmRegionResult::Success ? static_cast<int64_t>(addr) :
                  (added == VmRegionResult::CapacityExceeded ? -ENOMEM : -EINVAL);
            break;
        }

        case 10: // mprotect
            ret = -ENOSYS;
            break;

        case 11: { // munmap
            uintptr_t addr = frame->rdi;
            uint64_t length = frame->rsi;
            if (!length || (addr & (PAGE_SIZE - 1)) || length > UINT64_MAX - (PAGE_SIZE - 1)) {
                ret = -EINVAL;
                break;
            }
            uint64_t pages = (length + PAGE_SIZE - 1) / PAGE_SIZE;
            constexpr uintptr_t USER_LIMIT = 1ULL << 47;
            if (pages > (UINT64_MAX - addr) / PAGE_SIZE || addr >= USER_LIMIT ||
                pages > (USER_LIMIT - addr) / PAGE_SIZE) { ret = -EINVAL; break; }
            Process* process = current_user_process();
            if (!process) {
                ret = -EPERM;
                break;
            }
            UserMappingGuard mapping_guard(process);
            uintptr_t end = addr + pages * PAGE_SIZE;
            VmRegion shared_region{};
            if (process->vm_regions.find(addr, &shared_region)) {
                bool is_shared = shared_region.type == VmRegionType::SharedMemory;
                VmRegionTable::release_snapshot(shared_region);
                if (is_shared) {
                    SharedMemoryResult shared_result = SharedMemoryObject::unmap(
                        process->page_table_phys, process->vm_regions, addr,
                        static_cast<size_t>(pages * PAGE_SIZE));
                    ret = shared_result == SharedMemoryResult::Success ? 0 : -EINVAL;
                    break;
                }
            }
            if (!process->vm_regions.covers(addr, end) ||
                process->vm_regions.remove(addr, end) != VmRegionResult::Success) {
                ret = -EINVAL;
                break;
            }
            ret = 0;
            for (uint64_t i = 0; i < pages; ++i) {
                uintptr_t page = addr + i * PAGE_SIZE;
                VmmMappingInfo mapping = {};
                if (!vmm_query_mapping(page, &mapping)) continue;
                if (!(mapping.flags & VMM_USER) ||
                    mapping.ownership != VmmMappingInfo::Ownership::Owned) {
                    panic("anonymous munmap found a non-owned page");
                }
                VmmUnmapResult result = vmm_unmap_page(process->page_table_phys, page);
                if (result != VmmUnmapResult::Success) {
                    panic("munmap failed after region removal");
                }
            }
            break;
        }

        case 12: // brk
            // If brk is 0, return current "break". For now just return 0 to force malloc to use mmap
            ret = 0;
            break;

        case 4: // stat
        case 5: { // fstat
            // struct stat *buf = frame->rsi;
            // Minimal stub to satisfy libc. 
            // 0x2180 is S_IFCHR, 0x8180 is S_IFREG.
            if (!user_range_access(frame->rsi, 56, true)) { ret = -EFAULT; break; }
            uint32_t* st_mode = (uint32_t*)(frame->rsi + 24); // approx offset for st_mode in linux stat
            uint64_t* st_size = (uint64_t*)(frame->rsi + 48); // approx offset for st_size
            
            if (frame->num == 5 && (frame->rdi == 1 || frame->rdi == 2)) {
                *st_mode = 0x21B6; // S_IFCHR | 0666
                *st_size = 0;
            } else {
                *st_mode = 0x81B6; // S_IFREG | 0666
                if (frame->num == 5 && frame->rdi > 2 && frame->rdi <= INT32_MAX) {
                    VFS::FileObject* file = acquire_user_file(frame->rdi, 0);
                    if (!file) { ret = -EBADF; break; }
                    *st_size = file->size();
                    file->release();
                } else if (frame->num == 5 && frame->rdi > INT32_MAX) {
                    ret = -EBADF;
                    break;
                } else {
                    *st_size = 0;
                }
            }
            ret = 0;
            break;
        }

        case 21: // access
        {
            char filename[256];
            ret = copy_user_string(frame->rdi, filename, sizeof(filename)) ? 0 : -EFAULT;
            break;
        }

        case 24: // sched_yield
            scheduler_yield();
            ret = 0;
            break;

        case 35: { // nanosleep
            // struct timespec *req = frame->rdi
            if (frame->rdi) {
                if (!user_range_access(frame->rdi, 16, false)) { ret = -EFAULT; break; }
                uint64_t* req = (uint64_t*)frame->rdi;
                uint64_t sec = req[0];
                uint64_t nsec = req[1];
                
                // roughly 16ms per tick in QEMU APIC timer with 1000000 count divider 16
                uint64_t total_ms = (sec * 1000) + (nsec / 1000000);
                uint64_t target_ticks = g_system_ticks + (total_ms / 16) + 1;
                
                while (g_system_ticks < target_ticks) {
                    scheduler_yield();
                }
            }
            ret = 0;
            break;
        }

        case 39: // getpid
            if (scheduler_get_current_thread() && scheduler_get_current_thread()->parent_process) {
                ret = scheduler_get_current_thread()->parent_process->pid;
            } else {
                ret = 1;
            }
            break;

        case 60: { // exit (status)
            ProcessExitRequestResult result = scheduler_exit_current_process(
                static_cast<int32_t>(static_cast<uint32_t>(frame->rdi)));
            if (result == ProcessExitRequestResult::Success ||
                result == ProcessExitRequestResult::AlreadyTerminating) {
                scheduler_yield();
                panic("Process exit syscall returned to an exiting thread");
            }
            ret = -EPERM;
            break;
        }

        case 61: { // waitpid (pid, status*) -- pid -1 waits for any child
            int64_t requested_pid = static_cast<int64_t>(frame->rdi);
            if (frame->rsi && !user_range_access(frame->rsi, sizeof(int32_t), true)) {
                ret = -EFAULT;
                break;
            }
            Process* parent = current_user_process();
            if (!parent) { ret = -EPERM; break; }
            uint64_t child_pid = 0;
            int32_t status = 0;
            ProcessWaitResult result = process_wait_child(parent, requested_pid,
                &child_pid, frame->rsi ? &status : nullptr);
            switch (result) {
                case ProcessWaitResult::Success:
                    if (frame->rsi) {
                        UserMappingGuard mapping_guard(parent);
                        if (!user_range_access(frame->rsi, sizeof(int32_t), true)) ret = -EFAULT;
                        else {
                            *reinterpret_cast<int32_t*>(frame->rsi) = status;
                            ret = static_cast<int64_t>(child_pid);
                        }
                    } else ret = static_cast<int64_t>(child_pid);
                    break;
                case ProcessWaitResult::NoChild:
                    ret = -ECHILD;
                    break;
                case ProcessWaitResult::InvalidPid:
                    ret = -EINVAL;
                    break;
                case ProcessWaitResult::InvalidParent:
                    ret = -EPERM;
                    break;
                case ProcessWaitResult::SchedulerUnavailable:
                    ret = -EAGAIN;
                    break;
            }
            break;
        }

        case 62: { // terminate (direct-child pid, requested exit status)
            Process* requester = current_user_process();
            if (!requester) { ret = -EPERM; break; }
            ProcessTerminationRequestResult result = process_terminate_child(requester,
                frame->rdi, static_cast<int32_t>(static_cast<uint32_t>(frame->rsi)));
            switch (result) {
                case ProcessTerminationRequestResult::Success:
                case ProcessTerminationRequestResult::AlreadyTerminating:
                    ret = 0;
                    break;
                case ProcessTerminationRequestResult::InvalidPid:
                    ret = -EINVAL;
                    break;
                case ProcessTerminationRequestResult::NoSuchProcess:
                case ProcessTerminationRequestResult::InvalidState:
                    ret = -ESRCH;
                    break;
                case ProcessTerminationRequestResult::InvalidProcess:
                    ret = -EPERM;
                    break;
            }
            break;
        }

        case 63: { // uname
            char* buf = (char*)frame->rdi;
            // struct utsname has 6 strings of 65 chars (sysname, nodename, release, version, machine, domainname)
            if (buf) {
                if (!user_range_access(frame->rdi, 390, true)) { ret = -EFAULT; break; }
                const char* sysname = "DrakOS";
                for (int i=0; i<65; i++) buf[i] = (i < 7) ? sysname[i] : 0;
                const char* nodename = "drakos-machine";
                for (int i=0; i<65; i++) buf[65 + i] = (i < 15) ? nodename[i] : 0;
                const char* release = "0.1";
                for (int i=0; i<65; i++) buf[130 + i] = (i < 4) ? release[i] : 0;
                const char* version = "1";
                for (int i=0; i<65; i++) buf[195 + i] = (i < 2) ? version[i] : 0;
                const char* machine = "x86_64";
                for (int i=0; i<65; i++) buf[260 + i] = (i < 7) ? machine[i] : 0;
            }
            ret = 0;
            break;
        }

        case 72: // fcntl
            ret = 0; // Stub
            break;

        case 79: { // getcwd
            char* buf = (char*)frame->rdi;
            if (!buf || frame->rsi < 2 || !user_range_access(frame->rdi, 2, true)) {
                ret = -EFAULT;
            } else {
                buf[0] = '/';
                buf[1] = 0;
                ret = 2;
            }
            break;
        }
        
        case 78: // getdents
        case 80: // chdir
        case 83: // mkdir
        case 84: // rmdir
        case 33: // dup2
            ret = -ENOSYS; // Not implemented yet
            break;

        case 32: { // dup
            Process* process = current_user_process();
            if (!process || frame->rdi > INT32_MAX) ret = -EBADF;
            else {
                ret = process->handles.duplicate(static_cast<int32_t>(frame->rdi));
                if (ret < 0) ret = -EBADF;
            }
            break;
        }

        case 95: // umask
            ret = 022;
            break;

        case 96: // gettimeofday
            // struct timeval *tv
            if (frame->rdi) {
                if (!user_range_access(frame->rdi, 16, true)) { ret = -EFAULT; break; }
                uint64_t* tv_sec = (uint64_t*)frame->rdi;
                uint64_t* tv_usec = (uint64_t*)(frame->rdi + 8);
                *tv_sec = 0;
                *tv_usec = 0;
            }
            ret = 0;
            break;

        case 102: // getuid
        case 104: // getgid
        case 107: // geteuid
        case 108: // getegid
            ret = 0; // We are always root
            break;

        default:
            // Unknown syscall
            break;
    }
    
    Thread* current = scheduler_get_current_thread();
    if (current && current->parent_process && current->parent_process->is_user &&
        (current->parent_process->state() == ProcessState::Terminating ||
         current->parent_process->state() == ProcessState::Exited)) {
        scheduler_terminate_thread(current);
        scheduler_yield();
        panic("Terminating process thread returned from a syscall");
    }
    frame->num = (uint64_t)ret;
}
