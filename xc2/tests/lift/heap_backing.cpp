// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/memory.h"
#include "../../../third_party/fefw-recomp/runtime/platform/posix/memory_copy.h"

#include <cstdio>
#include <cstdlib>
#ifdef __APPLE__
#include <fcntl.h>
#include <filesystem>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <sys/event.h>
#include <unistd.h>
#endif

namespace mem = nxrt::mem;
namespace {
constexpr auto granule = mem::kAllocGranularity;
constexpr auto base = mem::kHeapBase + granule;
constexpr auto env_key = "NXRT_MEMORY_HEAP_SECTION";
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return false; } } while (false)

volatile uint32_t& word(uint64_t addr) { return *reinterpret_cast<volatile uint32_t*>(addr); }

#ifdef __APPLE__
bool in_guest_segment(uint64_t addr, uint64_t size) {
    unsigned long length = 0;
    const auto start = reinterpret_cast<uint64_t>(
        getsegmentdata(&_mh_execute_header, "__NXRT_GUEST", &length));
    return length == 0x1000000000ull && start == 0x7000000000ull + _dyld_get_image_vmaddr_slide(0)
        && addr >= start && size <= length && addr - start <= length - size;
}

bool anonymous_mapping(uint64_t addr) {
    vm_address_t start = addr;
    vm_size_t size = 0;
    vm_region_extended_info_data_t info{};
    mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t object = MACH_PORT_NULL;
    const auto rc = vm_region_64(mach_task_self(), &start, &size, VM_REGION_EXTENDED_INFO,
                                 reinterpret_cast<vm_region_info_t>(&info), &count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    return rc == KERN_SUCCESS && start <= addr && !info.external_pager;
}
#endif

bool shared_heap() {
    CHECK(mem::heap_create(2 * granule) && mem::heap_has_section());
    const auto page = mem::protection_page_size();
    CHECK(mem::heap_commit(granule, page));
    // The remapped range includes both committed and inaccessible primary pages.
    const auto alias = mem::heap_alias(granule, granule);
    CHECK(alias && !mem::is_mapped(base + page, 1));
    auto* view = mem::heap_private_view(granule, granule);
    CHECK(view);
    const auto gpu = reinterpret_cast<uint64_t>(view);
#ifdef __APPLE__
    // Also detect a vnode-backed heap if libc chooses a temp directory of its own.
    CHECK(anonymous_mapping(base) && anonymous_mapping(alias) && anonymous_mapping(gpu));
#endif
    CHECK(word(base) == 0);
    word(base) = 11;
    CHECK(word(alias) == 11 && word(gpu) == 11);
    word(alias) = 22;
    CHECK(word(base) == 22 && word(gpu) == 22);
    word(gpu) = 33;
    CHECK(word(base) == 33 && word(alias) == 33);

    CHECK(mem::protect(base, page, mem::Prot::R));
    word(alias) = 44;
    CHECK(word(base) == 44);
    CHECK(mem::heap_decommit(granule, page) && !mem::is_mapped(base, 1));
    word(gpu) = 55;
    CHECK(word(alias) == 55);
    CHECK(mem::heap_commit(granule, granule));
    CHECK(word(base) == 55 && word(base + page) == 0);
    word(alias + page) = 66;
    CHECK(word(base + page) == 66 && word(gpu + page) == 66);

    CHECK(mem::heap_private_view_unmap(view) && mem::heap_alias_unmap(alias));
    CHECK(!mem::is_mapped(alias, 1) && !mem::is_mapped(gpu, 1));
    CHECK(mem::reserve_fixed(alias, granule, "occupied alias") && mem::commit(alias, granule));
    // A staged write straddles adjoining mappings, with one guest-owned byte
    // on either side. Revoking the second mapping must reject the whole range.
    CHECK(mem::reserve_fixed(alias + granule, granule, "adjacent pool mapping"));
    CHECK(mem::commit(alias + granule, granule));
    const auto boundary = alias + granule - 2;
    const uint8_t original[]{0, 0, 0, 0}, gpu_bytes[]{1, 0, 0, 2};
    auto* bytes = reinterpret_cast<uint8_t*>(boundary);
    bytes[1] = 3;
    bytes[2] = 4;
    CHECK(mem::guest_range_writable(boundary, 4));
    CHECK(mem::copy_changed_to_guest(boundary, original, gpu_bytes, 4));
    CHECK(bytes[0] == 1 && bytes[1] == 3 && bytes[2] == 4 && bytes[3] == 2);
    CHECK(mem::release_fixed(alias + granule));
    bytes[0] = 5;
    CHECK(!mem::guest_range_writable(boundary, 4));
    CHECK(!mem::copy_changed_to_guest(boundary, original, gpu_bytes, 4) && bytes[0] == 5);
    word(alias) = 77;
    CHECK(mem::heap_alias(0, granule, alias) == 0 && word(alias) == 77);
    CHECK(mem::release_fixed(alias));
    CHECK(mem::heap_alias(0, granule, alias) == alias);
    CHECK(mem::heap_private_view(0, granule));
    mem::shutdown(); // release the heap and its live views
    CHECK(!mem::heap_exists() && !mem::heap_has_section() && !mem::is_mapped(base, 1));
#ifdef __APPLE__
    constexpr auto size = 2 * granule;
    vm_address_t claim = mem::kHeapBase;
    const auto result = vm_allocate(mach_task_self(), &claim, size, VM_FLAGS_FIXED);
    if (in_guest_segment(mem::kHeapBase, size)) {
        CHECK(result == KERN_NO_SPACE);
    } else {
        CHECK(result == KERN_SUCCESS || result == KERN_NO_SPACE);
        if (result == KERN_SUCCESS) CHECK(vm_deallocate(mach_task_self(), claim, size) == KERN_SUCCESS);
    }
#endif
    return true;
}

#ifdef __APPLE__
bool shared_heap_without_tmpfile() {
    // tmpfile() can unlink its name immediately. Watch directory writes across the
    // entire operation, including creation and unlink between two directory scans.
    auto path = (std::filesystem::temp_directory_path() / "nxrt-heap-XXXXXX").string();
    CHECK(mkdtemp(path.data()) && setenv("TMPDIR", path.c_str(), 1) == 0);
    const int dir = open(path.c_str(), O_EVTONLY);
    const int queue = kqueue();
    CHECK(dir >= 0 && queue >= 0);
    struct kevent event;
    EV_SET(&event, dir, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, nullptr);
    CHECK(kevent(queue, &event, 1, nullptr, 0, nullptr) == 0);
    const bool ok = shared_heap();
    const timespec immediate{};
    const int events = kevent(queue, nullptr, 0, &event, 1, &immediate);
    close(queue);
    close(dir);
    CHECK(rmdir(path.c_str()) == 0 && events == 0);
    return ok;
}
#endif

bool private_heap(const mem::Config& config) {
    CHECK(mem::init(config) && mem::heap_create(granule));
    CHECK(mem::heap_exists() && !mem::heap_has_section());
    CHECK(mem::heap_alias(0, granule) == 0 && mem::heap_private_view(0, granule) == nullptr);
    CHECK(mem::heap_commit(0, granule) && word(mem::kHeapBase) == 0);
    word(mem::kHeapBase) = 17;
    CHECK(mem::heap_decommit(0, granule) && !mem::is_mapped(mem::kHeapBase, 1));
    CHECK(mem::heap_commit(0, granule) && mem::heap_granted() == granule);
    word(mem::kHeapBase) = 23;
    CHECK(word(mem::kHeapBase) == 23);
    mem::shutdown();
    return true;
}
}

int main() {
    if (unsetenv(env_key) != 0) return 1;
#ifdef __APPLE__
    if (!shared_heap_without_tmpfile()) return 1;
#else
    if (!shared_heap()) return 1;
#endif
    mem::Config config;
    config.heap_section = "0";
    if (!private_heap(config)) return 1;
    for (const char* value : {"off", "false", "0"}) {
        if (setenv(env_key, value, 1) != 0 || !private_heap({})) return 1;
    }
    return 0;
}
