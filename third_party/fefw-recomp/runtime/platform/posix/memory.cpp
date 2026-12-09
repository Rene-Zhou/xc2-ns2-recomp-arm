// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/memory.h"
#include "../../src/mem/vm_map.h"

#include <sys/mman.h>
#include <strings.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#else
#include <fcntl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "memory_copy.h"
#include <map>
#include <mutex>
#include <vector>

namespace nxrt::mem {
namespace {

std::atomic<uint64_t> fixed_epoch{1};
std::atomic<WriteWatchForgetHook> forget_hook{nullptr};
const uint64_t host_page = static_cast<uint64_t>(getpagesize());
constexpr int8_t reserved = -1;

enum class Kind { Fixed, Heap, Alias, PrivateView };
struct Region {
    uint64_t size;
    std::vector<int8_t> pages;  // committed protection, one entry per host page
    Kind kind = Kind::Fixed;
    uint64_t offset = 0;
};

std::shared_mutex lock;
std::map<uint64_t, Region> regions;
bool section_enabled = true;
#ifndef __APPLE__
int section_fd = -1;
#endif
uint64_t heap_size = 0, default_heap = kHeapMax, kernel_next = kKernelBase;
uint64_t alias_window = 0, alias_window_size = 0;
bool alias_guard = false, ready = false;
uint64_t epoch = 0, granted = 0, charged = 0;
// bit 0: granted by heap_commit; bit 1: committed at least once
std::vector<uint8_t> heap_grants;

uint64_t round_up(uint64_t n, uint64_t align) { return (n + align - 1) & ~(align - 1); }

int access(Prot p) {
    // Guest instructions execute from lifted functions in the host executable.
    // The mapped guest image supplies data bytes only.
    if (p == Prot::RW || p == Prot::RWX) return PROT_READ | PROT_WRITE;
    if (p == Prot::R || p == Prot::RX) return PROT_READ;
    return PROT_NONE;
}

#ifdef __APPLE__
struct GuestSegment {
    uint64_t start = 0;
    uint64_t length = 0;
    bool owned = false;
};

const GuestSegment& guest_segment() {
    // getsegmentdata returns the slid address in the loaded main executable.
    // Verify its identity before allowing MAP_FIXED to replace any pages.
    static const GuestSegment seg = [] {
        unsigned long length = 0;
        const auto start = reinterpret_cast<uint64_t>(
            getsegmentdata(&_mh_execute_header, "__NXRT_GUEST", &length));
        const bool owned = length == 0x1000000000ull &&
                           start == 0x7000000000ull + _dyld_get_image_vmaddr_slide(0);
        if (owned) {
            // Ensure untouched pages are PROT_NONE even when the linker emitted default rw protections.
            (void)mprotect(reinterpret_cast<void*>(start), length, PROT_NONE);
        }
        return GuestSegment{start, length, owned};
    }();
    return seg;
}

bool in_guest_segment(uint64_t addr, uint64_t bytes) {
    const auto& seg = guest_segment();
    return seg.owned && addr >= seg.start && bytes <= seg.length && addr - seg.start <= seg.length - bytes;
}

// Called under lock. Include the host-page tail of a short reservation.
bool overlaps_region(uint64_t addr, uint64_t bytes) {
    auto next = regions.lower_bound(addr);
    if (next != regions.end() && next->first - addr < bytes) return true;
    if (next == regions.begin()) return false;
    --next;
    return addr - next->first < round_up(next->second.size, host_page);
}
#endif

void* map_exact(uint64_t addr, uint64_t size, int prot, int flags, int fd, uint64_t offset) {
    // An ordinary address hint cannot overwrite an unrelated mapping, including a
    // mapping another thread installs concurrently. Only accept an exact placement.
    auto* wanted = reinterpret_cast<void*>(addr);
#ifdef __APPLE__
    if (in_guest_segment(addr, size)) {
        if (overlaps_region(addr, size)) {
            errno = EADDRINUSE;
            return MAP_FAILED;
        }
        return mmap(wanted, size, prot, flags | MAP_FIXED, fd, static_cast<off_t>(offset));
    }
    if (addr) {
        // Darwin can ignore a free address hint. Claim the range without the
        // overwrite flag before asking mmap to install a file view there.
        vm_address_t claimed = addr;
        kern_return_t rc = vm_allocate(mach_task_self(), &claimed, size, VM_FLAGS_FIXED);
        if (rc != KERN_SUCCESS) {
            errno = rc == KERN_NO_SPACE ? EADDRINUSE : ENOMEM;
            return MAP_FAILED;
        }
        if (fd == -1 && prot == PROT_NONE) {
            if (mprotect(wanted, size, PROT_NONE) == 0) return wanted;
            vm_deallocate(mach_task_self(), claimed, size);
            return MAP_FAILED;
        }
        void* view = mmap(wanted, size, prot, flags | MAP_FIXED, fd, static_cast<off_t>(offset));
        if (view == MAP_FAILED) vm_deallocate(mach_task_self(), claimed, size);
        return view;
    }
#endif
    void* got = mmap(wanted, size, prot, flags, fd, static_cast<off_t>(offset));
    if (got == MAP_FAILED || !addr || got == wanted) return got;
    munmap(got, size);
    errno = EADDRINUSE;
    return MAP_FAILED;
}

using RegionIt = std::map<uint64_t, Region>::iterator;
RegionIt containing(uint64_t addr, uint64_t size) {
    auto it = regions.upper_bound(addr);
    if (it == regions.begin()) return regions.end();
    --it;
    const uint64_t offset = addr - it->first;
    if (offset >= it->second.size || size > it->second.size - offset) return regions.end();
    return it;
}

enum class Change { Commit, Protect, Decommit };

// Called with lock held. Check both ends before changing any page. A partial
// host page can keep its existing access but cannot change it for its neighbours.
bool change(uint64_t addr, uint64_t size, Prot prot, Change op) {
    if (!size) return true;
    auto it = containing(addr, size);
    if (it == regions.end()) return false;
    auto& r = it->second;
    uint64_t start = (addr - it->first) & ~(kPage - 1);
    uint64_t end = round_up(addr - it->first + size, kPage);
    uint64_t first = start / host_page, last = (end - 1) / host_page;
    int8_t next = op == Change::Decommit ? reserved : static_cast<int8_t>(access(prot));
    if ((start % host_page && r.pages[first] != next) ||
        (end % host_page && end < r.size && r.pages[last] != next)) {
        errno = ENOTSUP;
        std::fprintf(stderr, "nxrt: cannot split %llu-byte host page at guest range 0x%llx + 0x%llx\n",
                     (unsigned long long)host_page, (unsigned long long)addr, (unsigned long long)size);
        return false;
    }
    auto begin = r.pages.begin() + first;
    auto finish = r.pages.begin() + last + 1;
    if (op == Change::Protect && std::find(begin, finish, reserved) != finish) return false;
    void* base = reinterpret_cast<void*>(it->first + first * host_page);
    const uint64_t bytes = (last - first + 1) * host_page;
    if (op == Change::Decommit && r.kind == Kind::Fixed) {
        // Replace only pages inside our locked anonymous reservation, so a later
        // commit sees zero-filled memory and nobody can race to claim the address.
        if (mmap(base, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
            return false;
    } else if (mprotect(base, bytes, next == reserved ? PROT_NONE : next) != 0) {
        return false;
    }
    std::fill(begin, finish, next);
    if (r.kind == Kind::Heap) ++epoch;
    if (r.kind == Kind::Fixed) fixed_epoch.fetch_add(1, std::memory_order_release);
    return true;
}

bool reserve(uint64_t addr, uint64_t size, Kind kind = Kind::Fixed, int fd = -1) {
    if (!addr || addr % kAllocGranularity || !size || size > UINT64_MAX - addr ||
        size > UINT64_MAX - host_page) return false;
    size = round_up(size, kPage);
    const uint64_t bytes = round_up(size, host_page);
    Region r{size, std::vector<int8_t>(bytes / host_page, reserved), kind};
    const int flags = fd < 0 ? MAP_PRIVATE | MAP_ANON : MAP_SHARED;
    if (map_exact(addr, bytes, PROT_NONE, flags, fd, 0) == MAP_FAILED) return false;
    regions.emplace(addr, std::move(r));
    return true;
}

bool release_mapping(uint64_t addr, uint64_t size) {
    void* base = reinterpret_cast<void*>(addr);
#ifdef __APPLE__
    // Keep libmalloc out between releases, including between guest sessions.
    if (in_guest_segment(addr, size))
        return mmap(base, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != MAP_FAILED;
#endif
    return munmap(base, size) == 0;
}

bool release(uint64_t addr) {
    auto it = regions.find(addr);
    if (it == regions.end() || !release_mapping(addr, it->second.size)) return false;
    if (it->second.kind == Kind::Fixed) fixed_epoch.fetch_add(1, std::memory_order_release);
    regions.erase(it);
    return true;
}

bool guard_window(uint64_t addr, uint64_t size) {
    if (!size || map_exact(addr, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) return false;
    alias_window = addr;
    alias_window_size = size;
    alias_guard = true;
    return true;
}

#ifdef __APPLE__
// Walk host mappings before claiming the largest eligible gap. vm_allocate
// without overwrite rechecks the result if a host thread wins the race.
bool reserve_darwin_alias_gap(uint64_t limit, bool bounded) {
    constexpr uint64_t headroom = 1ull << 30;
    uint64_t cursor = 0x0100000000ull;
    uint64_t best_addr = 0, best_size = 0;
    while (cursor < limit) {
        vm_address_t address = cursor;
        vm_size_t length = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        kern_return_t rc = vm_region_64(mach_task_self(), &address, &length,
                                        VM_REGION_BASIC_INFO_64,
                                        reinterpret_cast<vm_region_info_t>(&info), &count, &object);
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        if (rc != KERN_SUCCESS && rc != KERN_INVALID_ADDRESS) {
            std::fprintf(stderr, "nxrt: vm_region_64: %s\n", mach_error_string(rc));
            return false;
        }
        const uint64_t end = rc == KERN_INVALID_ADDRESS ? limit : std::min<uint64_t>(address, limit);
        const uint64_t base = round_up(cursor + (bounded ? headroom : 0), kAllocGranularity);
        if (end > base) {
            const uint64_t gap = (end - base) & ~(kAllocGranularity - 1);
            if (!bounded && gap >= kAliasSize && guard_window(base, kAliasSize)) return true;
            if (bounded && gap > best_size) {
                best_addr = base;
                best_size = gap;
            }
        }
        if (rc == KERN_INVALID_ADDRESS || address >= limit || length >= limit - address) break;
        cursor = address + length;
    }
    return bounded && guard_window(best_addr, best_size);
}
#endif

bool choose_alias_window() {
    if (alias_window) return true;
    for (uint64_t addr : {kAliasBase, kAliasBase + kAliasSize, kAliasBase / 2}) {
        if (guard_window(addr, kAliasSize)) return true;
    }
#ifdef __APPLE__
    return reserve_darwin_alias_gap(kMainBase, false) || reserve_darwin_alias_gap(0x0fc0000000ull, true);
#else
    for (uint64_t addr : {kAliasBase, kAliasBase + kAliasSize, kAliasBase / 2}) {
        if (map_exact(addr, kAllocGranularity, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != MAP_FAILED) {
            munmap(reinterpret_cast<void*>(addr), kAllocGranularity);
            alias_window = addr;
            alias_window_size = kAliasSize;
            return true;
        }
    }
    return false;
#endif
}

void drop_guard() {
    if (alias_guard && munmap(reinterpret_cast<void*>(alias_window), alias_window_size) == 0) alias_guard = false;
}

#ifndef __APPLE__
int create_section_fd() {
#ifdef __linux__
    int fd = memfd_create("nxrt_heap", MFD_CLOEXEC);
    if (fd >= 0 || errno != ENOSYS) return fd;
#endif
    FILE* file = std::tmpfile();
    if (!file) return -1;
    const int result = fcntl(fileno(file), F_DUPFD_CLOEXEC, 0);
    std::fclose(file);
    return result;
}
#endif

uint64_t map_section(uint64_t addr, uint64_t offset, uint64_t size, int prot, Kind kind) {
    if (!section_enabled || !size || offset % host_page || offset > heap_size || size > heap_size - offset) return 0;
#ifdef __APPLE__
    int flags = addr ? VM_FLAGS_FIXED : VM_FLAGS_ANYWHERE;
    if (addr && in_guest_segment(addr, size)) {
        if (overlaps_region(addr, size)) {
            errno = EADDRINUSE;
            return 0;
        }
        flags |= VM_FLAGS_OVERWRITE;
    }
    mach_vm_address_t target = addr;
    vm_prot_t current, maximum;
    const auto task = mach_task_self();
    const auto rc = mach_vm_remap(task, &target, size, 0, flags, task, kHeapBase + offset,
                                  FALSE, &current, &maximum, VM_INHERIT_NONE);
    if (rc != KERN_SUCCESS) {
        errno = rc == KERN_NO_SPACE ? EADDRINUSE : ENOMEM;
        return 0;
    }
    // A remap inherits the source's current protections, which can vary by page.
    // Set access on the new view only, even if the primary is decommitted.
    if (mprotect(reinterpret_cast<void*>(target), size, prot) != 0) {
        if (!release_mapping(target, size)) std::abort();
        return 0;
    }
    addr = target;
#else
    void* got = map_exact(addr, size, prot, MAP_SHARED, section_fd, offset);
    if (got == MAP_FAILED) return 0;
    addr = reinterpret_cast<uint64_t>(got);
#endif
    regions.emplace(addr, Region{size, std::vector<int8_t>(round_up(size, host_page) / host_page,
                    static_cast<int8_t>(prot)), kind, offset});
    return addr;
}

}  // namespace

void set_write_watch_forget_hook(WriteWatchForgetHook hook) { forget_hook.store(hook); }
void notify_write_watch_forget(uint64_t addr, uint64_t size) {
    if (auto hook = forget_hook.load()) hook(addr, size, false);
}

uint64_t protection_page_size() { return host_page; }

bool reserve_fixed(uint64_t addr, uint64_t size, const char*) {
    std::lock_guard guard(lock);
    return reserve(addr, size);
}

bool release_fixed(uint64_t addr) {
    std::lock_guard guard(lock);
    auto it = regions.find(addr);
    return it != regions.end() && it->second.kind == Kind::Fixed && release(addr);
}

bool commit(uint64_t addr, uint64_t size, Prot p) {
    std::lock_guard guard(lock);
    return change(addr, size, p, Change::Commit);
}

bool protect(uint64_t addr, uint64_t size, Prot p) {
    std::lock_guard guard(lock);
    return change(addr, size, p, Change::Protect);
}

bool decommit(uint64_t addr, uint64_t size) {
    std::lock_guard guard(lock);
    return change(addr, size, Prot::None, Change::Decommit);
}

static bool accessible(uint64_t addr, uint64_t size, int required) {
    if (!size) return true;
    auto it = containing(addr, size);
    if (it == regions.end()) return false;
    uint64_t offset = addr - it->first;
    const auto& pages = it->second.pages;
    return std::all_of(pages.begin() + offset / host_page,
                       pages.begin() + (offset + size - 1) / host_page + 1,
                       [required](int8_t p) { return p >= 0 && (p & required) == required; });
}

GuestReadSpan::GuestReadSpan(uint64_t addr, size_t bytes) : guard_(lock) {
    const auto it = containing(addr, 1);
    if (it != regions.end() && bytes) {
        const auto offset = addr - it->first;
        const auto end = offset + std::min<uint64_t>(bytes, it->second.size - offset);
        const auto& pages = it->second.pages;
        const auto first = pages.begin() + offset / host_page;
        const auto last = pages.begin() + (end - 1) / host_page + 1;
        const auto hole = std::find_if(first, last, [](int8_t p) { return p < 0 || !(p & PROT_READ); });
        const auto readable_end = hole == last ? end : (hole - pages.begin()) * host_page;
        if (readable_end > offset) bytes_ = {reinterpret_cast<const unsigned char*>(addr), readable_end - offset};
    }
    if (bytes_.empty()) guard_.unlock();
}

// The ABI also permits runtime-provided data (e.g. a host typeinfo slot).
// Like VirtualQuery on Windows, report readable mappings beyond our guest regions.
static bool host_readable(uint64_t addr, uint64_t end) {
#ifdef __APPLE__
    while (addr < end) {
        vm_address_t start = addr;
        vm_size_t length = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        auto rc = vm_region_64(mach_task_self(), &start, &length, VM_REGION_BASIC_INFO_64,
                               reinterpret_cast<vm_region_info_t>(&info), &count, &object);
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        if (rc != KERN_SUCCESS || start > addr || !(info.protection & VM_PROT_READ) ||
            length <= addr - start) return false;
        if (length >= end - start) return true;
        addr = start + length;
    }
    return true;
#else
    FILE* maps = std::fopen("/proc/self/maps", "r");
    if (!maps) return false;
    char* line = nullptr;
    size_t size = 0;
    while (addr < end && getline(&line, &size, maps) != -1) {
        unsigned long long lo, hi;
        char permissions[5];
        if (std::sscanf(line, "%llx-%llx %4s", &lo, &hi, permissions) != 3 || hi <= addr) continue;
        if (lo > addr || permissions[0] != 'r') break;
        addr = hi;
    }
    std::free(line);
    std::fclose(maps);
    return addr >= end;
#endif
}

bool is_mapped(uint64_t addr, uint64_t size) {
    if (!size) return true;
    if (!addr || size > UINT64_MAX - addr) return false;
    std::shared_lock guard(lock);
    if (containing(addr, size) != regions.end()) return accessible(addr, size, PROT_READ);
    return host_readable(addr, addr + size);
}

uint64_t fixed_mapping_epoch() { return fixed_epoch.load(std::memory_order_acquire); }

bool capture_guest_input(void* dst, uint64_t addr, size_t size, bool* private_fixed) {
    std::shared_lock guard(lock);
    const auto it = containing(addr, size);
    if (it == regions.end() || !accessible(addr, size, PROT_READ)) return false;
    *private_fixed = it->second.kind == Kind::Fixed;
    std::memcpy(dst, reinterpret_cast<const void*>(addr), size);
    return true;
}

bool guest_input_matches(uint64_t addr, const void* bytes, size_t size) {
    std::shared_lock guard(lock);
    return accessible(addr, size, PROT_READ) && !std::memcmp(reinterpret_cast<const void*>(addr), bytes, size);
}

bool copy_from_guest(void* dst, uint64_t addr, size_t size) {
    std::shared_lock guard(lock);
    if (!accessible(addr, size, PROT_READ)) return false;
    std::memcpy(dst, reinterpret_cast<const void*>(addr), size);
    return true;
}

bool copy_to_guest(uint64_t addr, const void* src, size_t size) {
    std::lock_guard guard(lock);
    if (!accessible(addr, size, PROT_WRITE)) return false;
    std::memcpy(reinterpret_cast<void*>(addr), src, size);
    return true;
}

// Pool bindings can span consecutive fixed mappings. Keep the address-space
// lock from the permission check through the final write.
static bool writable_regions(uint64_t addr, size_t size) {
    if (size > UINT64_MAX - addr) return false;
    for (size_t checked = 0; checked < size;) {
        const auto it = containing(addr + checked, 1);
        if (it == regions.end()) return false;
        const size_t part = std::min<uint64_t>(size - checked, it->second.size - (addr + checked - it->first));
        if (!accessible(addr + checked, part, PROT_WRITE)) return false;
        checked += part;
    }
    return true;
}

bool guest_range_writable(uint64_t addr, size_t size) {
    std::shared_lock guard(lock);
    return writable_regions(addr, size);
}

bool copy_changed_to_guest(uint64_t addr, const uint8_t* before, const uint8_t* after, size_t size) {
    std::lock_guard guard(lock);
    if (!writable_regions(addr, size)) return false;
    auto* dst = reinterpret_cast<uint8_t*>(addr);
    // A coherent Vulkan allocation can be uncached on a mobile GPU. Read each
    // result once in bulk, then compare cached memory without rereading the mapping.
    alignas(64) uint8_t block[4096];
    for (size_t off = 0; off < size; off += sizeof block) {
        const size_t n = std::min(sizeof block, size - off);
        std::memcpy(block, after + off, n);
        if (std::memcmp(before + off, block, n) == 0) continue;
        for (size_t i = 0; i < n; ++i) {
            if (before[off + i] != block[i]) dst[off + i] = block[i];
        }
    }
    return true;
}

bool store_guest_report_release(uint64_t addr, const uint8_t* report) {
    std::lock_guard guard(lock);
    if (addr % alignof(uint64_t) || !writable_regions(addr, 16)) return false;
    uint64_t words[2];
    std::memcpy(words, report, sizeof(words));
    auto* dst = reinterpret_cast<uint64_t*>(addr);
    // The report timestamp is the guest's completion marker.
    std::atomic_ref<uint64_t>(dst[0]).store(words[0], std::memory_order_release);
    std::atomic_ref<uint64_t>(dst[1]).store(words[1], std::memory_order_release);
    return true;
}

bool store_guest_word_release(uint64_t addr, uint32_t value) {
    std::lock_guard guard(lock);
    if (addr % alignof(uint32_t) || !accessible(addr, sizeof(value), PROT_WRITE)) return false;
    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(addr)).store(value, std::memory_order_release);
    return true;
}

bool init(const Config& cfg) {
    std::lock_guard guard(lock);
    if (ready) return true;
#ifdef __APPLE__
    (void)guest_segment();
#endif
    if (cfg.reserve_regions) {
        if (!reserve(kStackBase, kStackSize)) {
            std::perror("nxrt: reserve guest stack at 0x7c00000000");
            return false;
        }
        if (!reserve(kKernelBase, kKernelSize)) {
            std::perror("nxrt: reserve kernel at 0x7e00000000");
            release(kStackBase);
            return false;
        }
        if (!choose_alias_window()) {
            std::perror("nxrt: select guest alias window");
            release(kStackBase);
            release(kKernelBase);
            return false;
        }
    }
    default_heap = cfg.heap_reserve ? cfg.heap_reserve : kHeapMax;
    const char* mode = std::getenv("NXRT_MEMORY_HEAP_SECTION");
    if (!mode) mode = cfg.heap_section.c_str();
    section_enabled = std::strcmp(mode, "0") != 0 && strcasecmp(mode, "off") != 0 && strcasecmp(mode, "false") != 0;
    ready = true;
    return true;
}

bool initialised() { std::shared_lock guard(lock); return ready; }

void shutdown() {
    std::lock_guard guard(lock);
    for (const auto& [addr, region] : regions) {
        if (!release_mapping(addr, region.size)) {
            std::perror("nxrt: release guest mapping during shutdown");
            std::abort();
        }
    }
    regions.clear();
    fixed_epoch.fetch_add(1, std::memory_order_release);
    vm_clear();
#ifndef __APPLE__
    if (section_fd >= 0) close(section_fd);
    section_fd = -1;
#endif
    heap_size = granted = charged = 0;
    heap_grants.clear();
    ++epoch;
    drop_guard();
    alias_window = alias_window_size = 0;
    kernel_next = kKernelBase;
    ready = false;
}

uint64_t alias_base() {
    std::lock_guard guard(lock);
    choose_alias_window();
    return alias_window;
}

uint64_t alias_size() {
    std::lock_guard guard(lock);
    choose_alias_window();
    return alias_window_size;
}

void release_alias_guard() { std::lock_guard guard(lock); drop_guard(); }

uint64_t alloc_kernel(uint64_t size, uint64_t align) {
    if (!init()) return 0;
    std::lock_guard guard(lock);
    if (align && (align & (align - 1))) return 0;
    align = std::max(align, host_page);
    if (size > kKernelSize || align > kKernelBase + kKernelSize) return 0;
    const auto addr = round_up(kernel_next, align);
    size = round_up(std::max<uint64_t>(size, 1), host_page);
    if (addr > kKernelBase + kKernelSize || size > kKernelBase + kKernelSize - addr ||
        !change(addr, size, Prot::RW, Change::Commit)) return 0;
    kernel_next = addr + size;
    return addr;
}

bool heap_create(uint64_t bytes) {
    if (!init()) return false;
    std::lock_guard guard(lock);
    if (heap_size) return true;
    if (!bytes) bytes = default_heap;
    if (bytes > kHeapMax) return false;
    bytes = round_up(bytes, kAllocGranularity);
    int fd = -1;
#ifndef __APPLE__
    if (section_enabled) {
        fd = create_section_fd();
        if (fd < 0 || ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
            std::perror("nxrt: create heap section");
            if (fd >= 0) close(fd);
            return false;
        }
    }
#endif
    if (!reserve(kHeapBase, bytes, Kind::Heap, fd)) {
        std::perror("nxrt: create primary heap at 0x7800000000");
        if (fd >= 0) close(fd);
        return false;
    }
#ifndef __APPLE__
    section_fd = fd;
#endif
    heap_size = bytes;
    heap_grants.assign(heap_size / kPage, 0);
    return true;
}

bool heap_exists() { std::shared_lock guard(lock); return heap_size != 0; }
bool heap_has_section() { std::shared_lock guard(lock); return heap_size && section_enabled; }
uint64_t heap_reserved() { std::shared_lock guard(lock); return heap_size; }
uint64_t heap_committed() { std::shared_lock guard(lock); return charged; }
uint64_t heap_granted() { std::shared_lock guard(lock); return granted; }
uint64_t heap_epoch() { std::shared_lock guard(lock); return epoch; }

static bool set_heap_grant(uint64_t offset, uint64_t size, bool enable) {
    std::lock_guard guard(lock);
    if (!heap_size || offset > heap_size || size > heap_size - offset) return false;
    if (!size) return true;
    if (!change(kHeapBase + offset, size, enable ? Prot::RW : Prot::None,
                enable ? Change::Commit : Change::Decommit)) return false;
    for (uint64_t i = offset / kPage; i < round_up(offset + size, kPage) / kPage; ++i) {
        auto& bits = heap_grants[i];
        if (enable) {
            if (!(bits & 1)) granted += kPage;
            if (!(bits & 2)) charged += kPage;
            bits = 3;
        } else if (bits & 1) {
            granted -= kPage;
            bits &= ~1;
        }
    }
    return true;
}

bool heap_commit(uint64_t offset, uint64_t size) { return set_heap_grant(offset, size, true); }
bool heap_decommit(uint64_t offset, uint64_t size) { return set_heap_grant(offset, size, false); }

int heap_rw_pages(uint64_t addr, uint64_t size) {
    std::shared_lock guard(lock);
    const auto it = containing(addr, size);
    if (it == regions.end() || it->second.kind != Kind::Heap) return -1;
    if (!size) return 1;
    const auto& pages = it->second.pages;
    const auto start = addr - kHeapBase;
    return std::all_of(pages.begin() + start / host_page, pages.begin() + (start + size - 1) / host_page + 1,
                       [](int8_t p) { return p == (PROT_READ | PROT_WRITE); });
}

uint64_t heap_alias(uint64_t offset, uint64_t size, uint64_t at, Prot p) {
    std::lock_guard guard(lock);
    if (!heap_size || !section_enabled || !size || size % kAllocGranularity || at % kAllocGranularity ||
        offset % kAllocGranularity || !choose_alias_window()) return 0;
#ifdef __APPLE__
    if (alias_window_size < kAliasSize && (size > alias_window_size ||
        (at && (at < alias_window || at - alias_window > alias_window_size - size)))) {
        std::fprintf(stderr, "nxrt: heap alias 0x%llx + 0x%llx outside Darwin alias window 0x%llx + 0x%llx\n",
                     (unsigned long long)at, (unsigned long long)size,
                     (unsigned long long)alias_window, (unsigned long long)alias_window_size);
        return 0;
    }
#endif
    if (offset > heap_size || size > heap_size - offset) return 0;
    drop_guard();
    if (at) return map_section(at, offset, size, access(p), Kind::Alias);
    // Skip our existing views in one step. Exact hints also detect mappings
    // owned by other host libraries without overwriting them.
    for (uint64_t cand = alias_window; cand <= alias_window + alias_window_size - size;) {
        auto next = regions.lower_bound(cand);
        if (next != regions.end() && next->first < cand + size) {
            cand = round_up(next->first + next->second.size, kAllocGranularity);
            continue;
        }
        if (map_section(cand, offset, size, access(p), Kind::Alias)) return cand;
        if (errno != EADDRINUSE) return 0;
        cand += kAllocGranularity;
    }
    return 0;
}

void* heap_private_view(uint64_t offset, uint64_t size) {
    std::lock_guard guard(lock);
    if (offset % kAllocGranularity) return nullptr;
    return reinterpret_cast<void*>(map_section(0, offset, size, PROT_READ | PROT_WRITE, Kind::PrivateView));
}

static bool unmap_view(uint64_t addr, Kind kind) {
    std::lock_guard guard(lock);
    auto it = regions.find(addr);
    return it != regions.end() && it->second.kind == kind && release(addr);
}
bool heap_alias_unmap(uint64_t addr) { return unmap_view(addr, Kind::Alias); }
bool heap_private_view_unmap(void* ptr) { return unmap_view(reinterpret_cast<uint64_t>(ptr), Kind::PrivateView); }

void heap_alias_ranges(std::vector<std::pair<uint64_t, uint64_t>>& out) {
    std::shared_lock guard(lock);
    for (const auto& [addr, r] : regions)
        if (r.kind == Kind::Alias) out.emplace_back(r.offset, r.size);
}

size_t heap_alias_count() {
    std::shared_lock guard(lock);
    return std::count_if(regions.begin(), regions.end(), [](const auto& item) { return item.second.kind == Kind::Alias; });
}

bool heap_offset_of(uint64_t addr, uint64_t* offset) {
    std::shared_lock guard(lock);
    auto it = containing(addr, 1);
    if (!offset || it == regions.end() || (it->second.kind != Kind::Alias && it->second.kind != Kind::Heap)) return false;
    *offset = it->second.offset + addr - it->first;
    return true;
}

}  // namespace nxrt::mem
