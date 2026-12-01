// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/memory.h"
#include "../../src/mem/vm_map.h"

#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

#include <algorithm>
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

const uint64_t host_page = static_cast<uint64_t>(getpagesize());
constexpr int8_t reserved = -1;

enum class Kind { Fixed, Heap, Alias, PrivateView };
struct Region {
    uint64_t size;
    std::vector<int8_t> pages;  // committed protection, one entry per host page
    Kind kind = Kind::Fixed;
    uint64_t offset = 0;
};

std::mutex lock;
std::map<uint64_t, Region> regions;
FILE* section = nullptr;
uint64_t heap_size = 0, default_heap = kHeapMax, kernel_next = kKernelBase;
uint64_t alias_window = 0;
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

void* map_exact(uint64_t addr, uint64_t size, int prot, int flags, int fd, uint64_t offset) {
    // An ordinary address hint cannot overwrite an unrelated mapping, including a
    // mapping another thread installs concurrently. Only accept an exact placement.
    auto* wanted = reinterpret_cast<void*>(addr);
#ifdef __APPLE__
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
    return true;
}

bool reserve(uint64_t addr, uint64_t size) {
    if (!addr || addr % kAllocGranularity || !size || size > UINT64_MAX - addr ||
        size > UINT64_MAX - host_page) return false;
    size = round_up(size, kPage);
    const uint64_t bytes = round_up(size, host_page);
    Region r{size, std::vector<int8_t>(bytes / host_page, reserved)};
    if (map_exact(addr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) return false;
    regions.emplace(addr, std::move(r));
    return true;
}

bool release(uint64_t addr) {
    auto it = regions.find(addr);
    if (it == regions.end() || munmap(reinterpret_cast<void*>(addr), it->second.size)) return false;
    regions.erase(it);
    return true;
}

#ifdef __APPLE__
// Locate an entire free guest window even if libmalloc or dyld has split the
// usual candidates. The subsequent fixed allocation checks the result again.
bool reserve_darwin_alias_gap() {
    constexpr uint64_t limit = kMainBase;
    uint64_t candidate = 0x0800000000ull;
    uint64_t best_addr = 0, best_size = 0;
    while (candidate <= limit - kAliasSize) {
        vm_address_t address = candidate;
        vm_size_t length = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        kern_return_t rc = vm_region_64(mach_task_self(), &address, &length,
                                        VM_REGION_BASIC_INFO_64,
                                        reinterpret_cast<vm_region_info_t>(&info), &count, &object);
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        if (rc != KERN_SUCCESS && rc != KERN_INVALID_ADDRESS) {
            std::fprintf(stderr, "nxrt: vm_region_64 at 0x%llx: %s\n",
                         (unsigned long long)candidate, mach_error_string(rc));
            break;
        }
        const uint64_t end = rc == KERN_INVALID_ADDRESS ? limit : std::min<uint64_t>(address, limit);
        if (end > candidate) {
            const uint64_t gap = end - candidate;
            if (gap >= kAliasSize &&
                map_exact(candidate, kAliasSize, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != MAP_FAILED) {
                alias_window = candidate;
                alias_guard = true;
                return true;
            }
            if (gap > best_size && gap >= kAllocGranularity) {
                best_addr = candidate;
                best_size = gap;
            }
        }
        if (rc == KERN_INVALID_ADDRESS || address >= limit || length >= limit - address) break;
        uint64_t next = round_up(address + length, kAllocGranularity);
        if (next <= candidate) break;
        candidate = next;
    }
    if (best_addr && map_exact(best_addr, kAllocGranularity, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != MAP_FAILED) {
        munmap(reinterpret_cast<void*>(best_addr), kAllocGranularity);
        alias_window = best_addr;
        return true;
    }
    std::fprintf(stderr, "nxrt: largest eligible alias gap at 0x%llx, 0x%llx bytes\n",
                 (unsigned long long)best_addr, (unsigned long long)best_size);
    return false;
}
#endif

bool choose_alias_window() {
    if (alias_window) return true;
    for (uint64_t addr : {kAliasBase, kAliasBase + kAliasSize, kAliasBase / 2}) {
        if (map_exact(addr, kAliasSize, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != MAP_FAILED) {
            alias_window = addr;
            alias_guard = true;
            return true;
        }
    }
#ifdef __APPLE__
    if (reserve_darwin_alias_gap()) return true;
#endif
    // On macOS libmalloc may already own addresses inside every preferred
    // 128 GiB span. Keep a logical guest window, and claim each requested
    // mapping separately; occupied addresses are still never overwritten.
    for (uint64_t addr : {kAliasBase, kAliasBase + kAliasSize, kAliasBase / 2}) {
        if (map_exact(addr, kAllocGranularity, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != MAP_FAILED) {
            munmap(reinterpret_cast<void*>(addr), kAllocGranularity);
            alias_window = addr;
            return true;
        }
    }
    return false;
}

void drop_guard() {
    if (alias_guard && munmap(reinterpret_cast<void*>(alias_window), kAliasSize) == 0) alias_guard = false;
}

uint64_t map_section(uint64_t addr, uint64_t offset, uint64_t size, int prot, Kind kind) {
    if (!section || !size || offset % host_page || offset > heap_size || size > heap_size - offset) return 0;
    void* got = map_exact(addr, size, prot, MAP_SHARED, fileno(section), offset);
    if (got == MAP_FAILED) return 0;
    addr = reinterpret_cast<uint64_t>(got);
    regions.emplace(addr, Region{size, std::vector<int8_t>(round_up(size, host_page) / host_page,
                    static_cast<int8_t>(kind == Kind::Heap ? reserved : prot)), kind, offset});
    return addr;
}

}  // namespace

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
    std::lock_guard guard(lock);
    if (containing(addr, size) != regions.end()) return accessible(addr, size, PROT_READ);
    return host_readable(addr, addr + size);
}

bool copy_from_guest(void* dst, uint64_t addr, size_t size) {
    std::lock_guard guard(lock);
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

bool init(const Config& cfg) {
    std::lock_guard guard(lock);
    if (ready) return true;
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
    ready = true;
    return true;
}

bool initialised() { std::lock_guard guard(lock); return ready; }

void shutdown() {
    std::lock_guard guard(lock);
    for (auto& [addr, region] : regions) munmap(reinterpret_cast<void*>(addr), region.size);
    regions.clear();
    vm_clear();
    if (section) std::fclose(section);
    section = nullptr;
    heap_size = granted = charged = 0;
    heap_grants.clear();
    ++epoch;
    drop_guard();
    alias_window = 0;
    kernel_next = kKernelBase;
    ready = false;
}

uint64_t alias_base() {
    std::lock_guard guard(lock);
    choose_alias_window();
    return alias_window;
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
    if (section) return true;
    if (!bytes) bytes = default_heap;
    if (bytes > kHeapMax) return false;
    heap_size = round_up(bytes, kAllocGranularity);
    // Anonymous temporary file. All views use the same inode; closing the final
    // view/file drops its contents. ftruncate reserves the sparse logical size.
    section = std::tmpfile();
    if (!section || ftruncate(fileno(section), static_cast<off_t>(heap_size)) != 0 ||
        !map_section(kHeapBase, 0, heap_size, PROT_NONE, Kind::Heap)) {
        std::perror("nxrt: create primary heap at 0x7800000000");
        if (section) std::fclose(section);
        section = nullptr;
        heap_size = 0;
        return false;
    }
    heap_grants.assign(heap_size / kPage, 0);
    return true;
}

bool heap_exists() { std::lock_guard guard(lock); return section != nullptr; }
bool heap_has_section() { return heap_exists(); }
uint64_t heap_reserved() { std::lock_guard guard(lock); return heap_size; }
uint64_t heap_committed() { std::lock_guard guard(lock); return charged; }
uint64_t heap_granted() { std::lock_guard guard(lock); return granted; }
uint64_t heap_epoch() { std::lock_guard guard(lock); return epoch; }

static bool set_heap_grant(uint64_t offset, uint64_t size, bool enable) {
    std::lock_guard guard(lock);
    if (!section || offset > heap_size || size > heap_size - offset) return false;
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
    std::lock_guard guard(lock);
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
    if (!size || size % kAllocGranularity || at % kAllocGranularity || offset % kAllocGranularity ||
        offset > heap_size || size > heap_size - offset || !choose_alias_window()) return 0;
    drop_guard();
    if (at) return map_section(at, offset, size, access(p), Kind::Alias);
    // Skip our existing views in one step. Exact hints also detect mappings
    // owned by other host libraries without overwriting them.
    for (uint64_t cand = alias_window; cand <= alias_window + kAliasSize - size;) {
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
    std::lock_guard guard(lock);
    for (const auto& [addr, r] : regions)
        if (r.kind == Kind::Alias) out.emplace_back(r.offset, r.size);
}

size_t heap_alias_count() {
    std::lock_guard guard(lock);
    return std::count_if(regions.begin(), regions.end(), [](const auto& item) { return item.second.kind == Kind::Alias; });
}

bool heap_offset_of(uint64_t addr, uint64_t* offset) {
    std::lock_guard guard(lock);
    auto it = containing(addr, 1);
    if (!offset || it == regions.end() || (it->second.kind != Kind::Alias && it->second.kind != Kind::Heap)) return false;
    *offset = it->second.offset + addr - it->first;
    return true;
}

}  // namespace nxrt::mem
