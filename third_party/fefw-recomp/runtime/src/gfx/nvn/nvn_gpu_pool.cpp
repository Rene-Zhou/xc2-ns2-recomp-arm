// SPDX-License-Identifier: GPL-3.0-or-later
// Memory pools as Vulkan memory. A pool's storage is the game's own memory (a view of the runtime's pagefile-backed heap); it is
// imported with VK_EXT_external_memory_host and wrapped in one VkBuffer, so a GPU address (= host address) resolves to
// (buffer, offset) with no copy, and anything the GPU writes (compute, copies, queries, events) is visible to the CPU through
// the same pages. Measured on the RTX 3080 and the UHD 770 with MapViewOfFile views: imports work with 4096-byte alignment,
// and GPU writes are visible through every view of the section.
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include "../../../platform/posix/memory_copy.h"
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif
#endif

#include "nxrt/config.h"
#include "nxrt/ftrace.h"
#include "nxrt/log.h"
#include "nxrt/gauge.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/write_watch.h"
#include "vk_gauges.h"
#include "nvn_gpu_internal.h"
#include "nvn_bind_plan.h"
#include "nvn_mirror_cap.h"
#include "nvn_pool_policy.h"
#include "nvn_staged_ranges.h"

namespace nxrt::nvn::be {

namespace gpu { struct Mirror; }

// One Vulkan buffer for a range of pool bytes, imported directly or backed by a coherent shadow.
struct PoolChunk {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    void* view = nullptr;             // private small view of the heap section the import goes through (nullptr: imported at its own address)
    uint64_t off = 0;                 // pool offset (from PoolGpu::base) of byte 0 of the import
    VkDeviceSize size = 0;
    VkDeviceSize allocation_size = 0;
    bool staged = false;
    bool aliases_initialized = false;
    uint8_t* mapped = nullptr;        // persistently mapped coherent shadow, owned by mem
    bool tried = false;               // import attempted
    bool failed = false;
};

// A pool is imported whole (one chunk; the background importer does it) or, when it is larger than one chunk ([nvn] pool_import_chunk_mb), in
// chunks imported on the render thread the first time an address in them is resolved. Chunk k covers pool bytes [k*stride, k*stride + clen):
// neighbouring chunks overlap by clen - stride bytes, so any range that short lies wholly in one chunk. Each chunk goes through its own private
// view of the section (never the same host pointer twice: the spec lets a driver refuse importing the same pointer again). A longer range
// that crosses a stride boundary gets a span: one more import over the strides it touches (rare; logged).
struct PoolGpu {
    uint8_t* base = nullptr;          // aligned start of the pool's imports
    VkDeviceSize size = 0;            // aligned size
    bool failed = false;
    bool viewed = false;              // imports go through private views of the heap section (the mirror needs that)
    int flags = 0;
    uint64_t stride = 0;              // chunk k starts at k * stride (whole import: stride = size)
    uint64_t clen = 0;                // bytes per chunk (the last one may be shorter)
    std::vector<PoolChunk> chunks;
    std::deque<PoolChunk> spans;      // imports of ranges longer than the overlap that cross a stride boundary (deque: stable addresses)
    gpu::Mirror* mirror = nullptr;  // device-local copy of the pages draws read (S38, [nvn] pool_mirror); render thread
    bool has_shadow = false;          // also suppresses device-local copies of a staged pool
    bool mirror_tried = false;
};

MemoryPool::~MemoryPool() {
    if (gpu) gpu::destroy_pool_gpu(gpu);
    gpu = nullptr;
    if (PoolGpu* pf = prefetched.exchange(nullptr)) gpu::destroy_pool_gpu(pf);   // imported in the background and never used
}

namespace gpu {
// Render-thread recording state. Upload every referenced range before running any commands,
// then publish only ranges the GPU could have changed. The mapped storage outlives the
// recording through the same deferred destruction as the VkBuffer recorded in it.
struct PoolRange {
    PoolGpu* pool;
    const PoolChunk* chunk;
    uint64_t lo, hi;   // offsets from the aligned pool base
};
struct StagedPools {
    std::vector<PoolRange> uploads, readbacks, aliases;
    std::vector<PoolRange> prefix_uploads;
    std::vector<PoolRange> signals;         // query reports and event words in NVN order
    std::vector<std::pair<uint64_t, uint64_t>> signal_ranges;  // guest address intervals excluded from bulk copies
    size_t prefix_writes = 0, prefix_signals = 0;
    bool publish_changes = false;
};

namespace {

constexpr const char* kTag = "nvn.pool";

VkBuffer g_dummy = VK_NULL_HANDLE;
gfx::Buffer g_dummy_buf;
std::once_flag g_dummy_once;

std::mutex g_log_mu;
std::unordered_set<uint64_t> g_logged;
std::mutex g_live_mu;
std::unordered_set<PoolGpu*> g_live;
nxrt::GaugeCounter g_gauge_pools_live("nvn.pools_live");   // pools imported and not yet destroyed (g_live)

bool g_has_shadow_chunks = false;  // render thread only

// Only a queued guest submission leases this scratch. Its render job retires
// all writes before the next job can lease it. Nested jobs use the blocking path.
struct InputSpan {
    const PoolChunk* chunk;
    uint64_t lo, hi;
    size_t offset;
    const uint8_t* prepared;  // stable until this render job has published its writer
};
struct InputCapture {
    std::vector<InputSpan> spans;
    std::vector<uint8_t> bytes;
    size_t used = 0;
};
thread_local InputCapture g_inputs;

uint8_t* reserve_input(Frame& f, const PoolRange& r, const uint8_t* prepared) {
    if (!f.capture_staged_inputs) return nullptr;
    constexpr size_t limit = 32u << 20;
    const size_t size = r.hi - r.lo, off = g_inputs.used;
    if (size <= limit - off && g_inputs.spans.size() < 32768) {
        try {
            g_inputs.spans.push_back({r.chunk, r.lo, r.hi, off, prepared});
            if (prepared) return nullptr;
            if (g_inputs.bytes.size() < off + size) g_inputs.bytes.resize(off + size);
            g_inputs.used += size;
            return g_inputs.bytes.data() + off;
        } catch (const std::bad_alloc&) {}
    }
    f.capture_staged_inputs = false;
    return nullptr;
}

// Each chunk byte is uploaded once across the parts of a submission. A
// missing version (for example a newly created alias) requires blocking retirement.
template<class Fn>
bool visit_input(PoolRange r, Fn fn) {
    auto it = std::lower_bound(g_inputs.spans.begin(), g_inputs.spans.end(), r, [](const InputSpan& s, const PoolRange& key) {
        return s.chunk == key.chunk ? s.hi <= key.lo : std::less<>{}(s.chunk, key.chunk);
    });
    while (r.lo < r.hi) {
        if (it == g_inputs.spans.end() || it->chunk != r.chunk || it->lo > r.lo) return false;
        const uint64_t end = std::min(it->hi, r.hi);
        const uint8_t* version = it->prepared ? it->prepared : g_inputs.bytes.data() + it->offset;
        fn(r.lo, end, version + (r.lo - it->lo));
        r.lo = end;
        ++it;
    }
    return true;
}

StagedPools& staged_pools(Frame& f) {
    if (!f.staged) f.staged = std::make_shared<StagedPools>();
    return *f.staged;
}

template <typename Fn>
void each_alias(PoolGpu* pool, const PoolChunk& target, uint64_t lo, uint64_t hi, Fn fn) {
    auto visit = [&](const PoolChunk& peer) {
        if (!peer.buffer || &peer == &target || (!peer.staged && !target.staged)) return;
        const uint64_t start = std::max(lo, peer.off);
        const uint64_t end = std::min(hi, peer.off + peer.size);
        if (start < end) fn(peer, start, end);
    };
    // Chunk k extends at most one stride into its neighbour.
    const size_t first = static_cast<size_t>(lo / pool->stride);
    for (size_t k = first ? first - 1 : 0; k < pool->chunks.size() && k * pool->stride < hi; ++k)
        visit(pool->chunks[k]);
    for (const PoolChunk& span : pool->spans) visit(span);
}

void staged_note_write(Frame& f, PoolGpu* pg, const PoolChunk* c, uint64_t lo, uint64_t hi, bool signal = false) {
    const PoolRange write{pg, c, lo, hi};
    if (c->staged) {
        auto& st = staged_pools(f);
        st.readbacks.push_back(write);
        if (signal) {
            st.signals.push_back(write);
            const uint64_t base = reinterpret_cast<uint64_t>(pg->base);
            st.signal_ranges.emplace_back(base + lo, base + hi);
        }
    }
    if (pg->chunks.size() > 1) {
        g_has_shadow_chunks = true;
        staged_pools(f).aliases.push_back(write);
    }
}

void copy_alias(const PoolChunk& from, const PoolChunk& to, uint64_t lo, uint64_t hi) {
    recording_frame()->capture_staged_inputs = false;
    replay_copy_alias(*recording_frame(), from.buffer, to.buffer, {lo - from.off, lo - to.off, hi - lo});
}

// A newly used buffer may overlap an import written before the first shadow existed,
// or a shadow written before the driver allocated this chunk/span.
void resolve_aliases(const StagedPools& staged, PoolGpu* pg, const PoolChunk& c, uint64_t lo, uint64_t hi) {
    if (c.staged) {
        each_alias(pg, c, lo, hi, [&](const PoolChunk& peer, uint64_t a, uint64_t b) {
            if (!peer.staged) copy_alias(peer, c, a, b);
        });
    }
    for (const auto& w : staged.readbacks) {
        if (w.pool != pg || w.chunk == &c) continue;
        const uint64_t a = std::max(lo, w.lo), b = std::min(hi, w.hi);
        if (a < b) copy_alias(*w.chunk, c, a, b);
    }
}

// POSIX can copy registered guest mappings under the address-space lock. NVN also
// accepts host allocations. Use the OS copy for those so a hole or revoked mapping
// cannot fault the render thread between checking permissions and touching a page.
bool copy_shadow_bytes(uint8_t* guest, uint8_t* shadow, size_t size, bool readback) {
#ifdef _WIN32
    SIZE_T copied = 0;
    return (readback ? WriteProcessMemory(GetCurrentProcess(), guest, shadow, size, &copied)
                     : ReadProcessMemory(GetCurrentProcess(), guest, shadow, size, &copied)) && copied == size;
#else
    const auto addr = reinterpret_cast<uintptr_t>(guest);
    if (readback ? mem::copy_to_guest(addr, shadow, size) : mem::copy_from_guest(shadow, addr, size)) return true;
#ifdef __APPLE__
    if (readback)
        return size <= UINT32_MAX && mach_vm_write(mach_task_self(), addr, reinterpret_cast<vm_offset_t>(shadow),
                                                    static_cast<mach_msg_type_number_t>(size)) == KERN_SUCCESS;
    mach_vm_size_t copied = 0;
    return mach_vm_read_overwrite(mach_task_self(), addr, size, reinterpret_cast<mach_vm_address_t>(shadow), &copied) == KERN_SUCCESS &&
           copied == size;
#else
    iovec local{shadow, size}, remote{guest, size};
    const ssize_t copied = readback ? process_vm_writev(getpid(), &local, 1, &remote, 1, 0)
                                    : process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    return copied >= 0 && static_cast<size_t>(copied) == size;
#endif
#endif
}

void copy_range(const PoolRange& r, uint8_t* mapped, bool readback) {
    auto* guest = r.pool->base + r.lo;
    const size_t bytes = static_cast<size_t>(r.hi - r.lo);
    if (copy_shadow_bytes(guest, mapped, bytes, readback)) return;
    // Keep accessible pages of a sparse binding, including both partial end pages.
    for (size_t off = 0; off < bytes;) {
        const size_t page_left = mem::kPage - (reinterpret_cast<uintptr_t>(guest + off) % mem::kPage);
        const size_t n = std::min(page_left, bytes - off);
        if (!copy_shadow_bytes(guest + off, mapped + off, n, readback) && !readback)
            std::memset(mapped + off, 0, n);
        off += n;
    }
}

// [nvn] pool_import_granule_mb (default 32, 4..256): the granularity of a pool import and of a device-local mirror chunk. Import strides
// are a multiple of it (so a mirror chunk always lies wholly in one import chunk). Every import pins the memory it covers in the driver
// (about a quarter of a millisecond per MiB), so a 32 MiB chunk costs ~8 ms and avoids allocating 64 MiB VRAM per sparse buffer pool.
uint64_t granule_bytes() {
    static const uint64_t s = [] {
        const int64_t mb = std::clamp<int64_t>(config_get_int("nvn", "pool_import_granule_mb", 32), 4, 256);
        return static_cast<uint64_t>(mb) << 20;
    }();
    return s;
}

// [nvn] pool_import_chunk_mb (default 32, rounded up to a multiple of pool_import_granule_mb; 0 = import every pool whole). A pool larger than one chunk is imported
// in chunks of that many MiB plus a quarter of it overlapping the next chunk, each on the render thread the first time a draw, copy or texture
// touches it. vkAllocateMemory of an import pins every page of it (about a quarter of a millisecond per MiB) and a vkQueueSubmit2 running beside
// it waits: Pokopia's 3500 MiB graphics heap took ~0.9 s as one import, while draws read only a few MiB of it.
// [nvn] pool_chunk_unviewed (default auto -> on for NVIDIA, and non-NVIDIA under mirror_capture): pools imported at their own address (not in the heap's primary
// view: XC2 NS2's MapPhysicalMemory pools of 500 MiB - 2.5 GiB) are imported in chunks too. Overlapping chunks import the same host
// pages twice, which AMD's driver refused (VK_ERROR_INVALID_EXTERNAL_HANDLE on RX 9060 XT with [memory] heap_section = 0); under
// mirror_capture_on() unviewed chunks stay strictly disjoint (0 overlap), which lets an AMD card lazily import only the touched
// 32 MiB slices instead of pinning ~5.6 GiB of whole VAMM pools (fixes #162/#163). Combined with kMirrorCaptureOverlap = 12 MiB
// (covering 4K NV12 0xBDD800 SSBOs inside one mirror chunk) and cross-chunk transfer/SSBO handling, the 4K DLC film played cleanly
// on RX 6800 XT on 2026-12-02 (0 escapes, 60.0 fps); set [nvn] pool_chunk_unviewed = false to force whole-pool imports.
bool chunk_unviewed() {
    static const bool on = config_get_bool("nvn", "pool_chunk_unviewed",
                                           pool_chunk_unviewed_auto(device().properties().vendorID, mirror_capture_on()));
    return on;
}

uint64_t import_stride() {
    static const uint64_t s = [] {
        const int64_t mb = std::max<int64_t>(0, config_get_int("nvn", "pool_import_chunk_mb", 32));
        const uint64_t b = static_cast<uint64_t>(mb) << 20;
        const uint64_t gran = granule_bytes();
        return b ? (b + gran - 1) / gran * gran : uint64_t{0};
    }();
    return s;
}
uint64_t import_overlap() { return import_stride() / 4; }

void destroy_chunk(PoolChunk& c, bool published = true) {
    gfx::Device& dev = device();
    if (published && c.buffer) buffer_views_forget(c.buffer);
    if (c.buffer) { vkDestroyBuffer(dev.device(), c.buffer, nullptr); vk_gauge_buffers().sub(1); }
    if (c.mem) {
        if (c.mapped) vkUnmapMemory(dev.device(), c.mem);
        vkFreeMemory(dev.device(), c.mem, nullptr);
        vk_gauge_memory_allocs().sub(1);
        vk_gauge_memory_bytes().sub(static_cast<int64_t>(c.allocation_size));
    }
    if (c.view) mem::heap_private_view_unmap(c.view);
    c = PoolChunk{};
}

VkResult create_shadow(PoolChunk& c, VkBufferCreateInfo ci) {
    gfx::Device& dev = device();
    ci.pNext = nullptr;
    VkBuffer buffer{};
    VkResult r = vkCreateBuffer(dev.device(), &ci, nullptr, &buffer);
    if (r != VK_SUCCESS) return r;
    c.buffer = buffer;
    vk_gauge_buffers().add(1);

    VkBufferMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
    info.buffer = buffer;
    VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 req{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
    vkGetBufferMemoryRequirements2(dev.device(), &info, &req);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(dev.physical(), &props);
    constexpr auto required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < props.memoryTypeCount && (!(req.memoryRequirements.memoryTypeBits & (1u << type)) ||
           (props.memoryTypes[type].propertyFlags & required) != required)) ++type;
    if (type == props.memoryTypeCount) return VK_ERROR_FEATURE_NOT_PRESENT;

    VkMemoryDedicatedAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    allocation.buffer = buffer;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, dedicated.requiresDedicatedAllocation ? &allocation : nullptr};
    ai.allocationSize = req.memoryRequirements.size;
    ai.memoryTypeIndex = type;
    VkDeviceMemory memory{};
    r = vkAllocateMemory(dev.device(), &ai, nullptr, &memory);
    if (r != VK_SUCCESS) return r;
    c.mem = memory;
    c.allocation_size = ai.allocationSize;
    vk_gauge_memory_allocs().add(1);
    vk_gauge_memory_bytes().add(static_cast<int64_t>(ai.allocationSize));
    r = vkBindBufferMemory(dev.device(), buffer, memory, 0);
    if (r != VK_SUCCESS) return r;
    void* mapped = nullptr;
    r = vkMapMemory(dev.device(), memory, 0, VK_WHOLE_SIZE, 0, &mapped);
    if (r != VK_SUCCESS) return r;
    c.mapped = static_cast<uint8_t*>(mapped);
    c.staged = true;
    return VK_SUCCESS;
}

// On shadow-only devices the expensive chunk allocation has no guest address
// or contents until the first upload. Keep at most two equal-sized buffers
// ready, shared by all chunked pools. A miss still uses the normal allocator.
std::mutex g_pf_mu;
std::condition_variable g_pf_cv;
std::deque<Ref<MemoryPool>> g_pf_queue;
std::thread g_pf_thread;
bool g_pf_stop = false;
std::array<PoolChunk, 2> g_spare_shadows;
size_t g_spare_count = 0;
VkBufferCreateInfo g_spare_info{};
bool g_refill_shadows = false;

void prefetch_loop();

bool prefetch_shadow(VkBufferCreateInfo info, PoolChunk* take = nullptr) {
    static const bool enabled = config_get_bool("nvn", "pool_prefetch", true);
    if (!enabled || info.size > (64ull << 20)) return false;
    std::lock_guard lk(g_pf_mu);
    if (g_pf_stop) return false;
    if (!g_spare_info.size) {
        g_spare_info = info;
        g_spare_info.pNext = nullptr;
    }
    if (info.size != g_spare_info.size || info.usage != g_spare_info.usage) return false;
    const bool ready = take && g_spare_count;
    if (ready) {
        const auto offset = take->off;
        *take = std::exchange(g_spare_shadows[--g_spare_count], PoolChunk{});
        take->off = offset;
        take->size = info.size;
        take->tried = true;
#ifdef NXRT_NVN_CAPTURE_COUNTERS
        counters().prefetched_chunks.fetch_add(1, std::memory_order_relaxed);
#endif
    }
    g_refill_shadows = g_spare_count < g_spare_shadows.size();
    if (g_refill_shadows) {
        if (!g_pf_thread.joinable()) {
            try { g_pf_thread = std::thread(prefetch_loop); }
            catch (const std::system_error&) { g_refill_shadows = false; return ready; }
        }
        g_pf_cv.notify_all();
    }
    return ready;
}

VkBufferCreateInfo pool_buffer_info(uint64_t size) {
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                (device().features().transform_feedback ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT : 0u);
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    return bci;
}

// Imports pool bytes [off, off + size) of g into c. False (c.failed) when it cannot.
bool import_range(PoolGpu* g, PoolChunk& c, uint64_t off, uint64_t size, const char* what, size_t index, size_t count) {
    c.tried = true;
    c.off = off;
    c.size = size;
    ft::Scope zs(ft::zone_id("pool.import"), 0, static_cast<uint32_t>(g->flags) << 16 | static_cast<uint32_t>(std::min<uint64_t>(size >> 20, 0xffff)));
    nxrt::HitchTimer ht(nxrt::kHpPoolImport);      // the hitch line: an import running beside a slow vkQueueSubmit2 shows here
    gfx::Device& dev = device();
    const uint64_t start = reinterpret_cast<uint64_t>(g->base) + off;

    const auto tm0 = std::chrono::steady_clock::now();
    VkExternalMemoryBufferCreateInfo ebi = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ebi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    auto bci = pool_buffer_info(size);
    bci.pNext = &ebi;
    auto shadow = [&](const char* reason, VkResult import_result) {
        destroy_chunk(c, false);
        c.off = off;
        c.size = size;
        c.tried = true;
        const bool ready = !dev.features().external_memory_host && g->chunks.size() > 1 &&
                           size == g->clen && prefetch_shadow(bci, &c);
        const VkResult r = ready ? VK_SUCCESS : create_shadow(c, bci);
        if (r == VK_SUCCESS) {
            if (!g->has_shadow)
                NXLOG_I(kTag, "pool %p uses a host-visible shadow buffer (VK_EXT_external_memory_host: %s, result %d)",
                        static_cast<void*>(g->base), reason, static_cast<int>(import_result));
            g->has_shadow = true;
            return true;
        }
        NXLOG_E(kTag, "cannot allocate a coherent shadow for %s of 0x%llx bytes (%d)", what,
                static_cast<unsigned long long>(size), static_cast<int>(r));
        destroy_chunk(c, false);
        c.off = off;
        c.size = size;
        c.tried = c.failed = true;
        return false;
    };
    const uint64_t max_buffer = dev.limits_ext().max_buffer_size;
    if (!size || (max_buffer && size > max_buffer)) {
        c.failed = true;
        return false;
    }
    if (!dev.features().external_memory_host) return shadow("unavailable", VK_ERROR_EXTENSION_NOT_PRESENT);
    VkPhysicalDeviceExternalBufferInfo ext_info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    ext_info.usage = bci.usage;
    ext_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkExternalBufferProperties ext_props = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(dev.physical(), &ext_info, &ext_props);
    const auto features = ext_props.externalMemoryProperties.externalMemoryFeatures;
    if (!(features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
        return shadow("host memory unsupported for pool buffer usage", VK_ERROR_INVALID_EXTERNAL_HANDLE);

    VkBuffer buffer;
    VkResult r = vkCreateBuffer(dev.device(), &bci, nullptr, &buffer);
    if (r != VK_SUCCESS) return shadow("vkCreateBuffer", r);
    c.buffer = buffer;
    vk_gauge_buffers().add(1);
    VkBufferMemoryRequirementsInfo2 info = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
    info.buffer = buffer;
    VkMemoryDedicatedRequirements dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 req = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
    vkGetBufferMemoryRequirements2(dev.device(), &info, &req);
    const uint64_t align = dev.limits_ext().min_imported_host_alignment;
    if (!align || req.memoryRequirements.size > UINT64_MAX - (align - 1))
        return shadow("invalid host allocation alignment or size", VK_ERROR_INVALID_EXTERNAL_HANDLE);
    const VkDeviceSize bytes = (req.memoryRequirements.size + align - 1) & ~(align - 1);
    const bool needs_dedicated = dedicated.requiresDedicatedAllocation || (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
    if (off > g->size || bytes > g->size - off || (needs_dedicated && bytes != req.memoryRequirements.size))
        return shadow("buffer allocation exceeds available pool backing", VK_ERROR_INVALID_EXTERNAL_HANDLE);

    // Bind at offset zero, so VkMemoryRequirements::alignment is satisfied independently of host-pointer alignment.
    void* import_ptr = reinterpret_cast<void*>(start);
    if (g->viewed) {
        const uint64_t soff = start - mem::kHeapBase;
        const uint64_t voff = soff & ~(mem::kAllocGranularity - 1);
        const uint64_t delta = soff - voff;
        const uint64_t vsize = (delta + bytes + mem::kAllocGranularity - 1) & ~(mem::kAllocGranularity - 1);
        c.view = mem::heap_private_view(voff, std::min<uint64_t>(vsize, mem::heap_reserved() - voff));
        if (!c.view) return shadow("mapping private pool view", VK_ERROR_MEMORY_MAP_FAILED);
        import_ptr = static_cast<uint8_t*>(c.view) + delta;
    } else if (!mem::is_mapped(start, bytes)) {
        return shadow("inaccessible host memory", VK_ERROR_INVALID_EXTERNAL_HANDLE);
    }
    if (reinterpret_cast<uintptr_t>(import_ptr) % align)
        return shadow("unaligned host pointer", VK_ERROR_INVALID_EXTERNAL_HANDLE);

    VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    { NXFT("pool.hostprops"); r = vkGetMemoryHostPointerPropertiesEXT(dev.device(), ext_info.handleType, import_ptr, &hp); }
    if (r != VK_SUCCESS) return shadow("vkGetMemoryHostPointerPropertiesEXT", r);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(dev.physical(), &props);
    const auto types = req.memoryRequirements.memoryTypeBits & hp.memoryTypeBits;
    const VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t ty = 0;
    while (ty < props.memoryTypeCount && (!(types & (1u << ty)) || (props.memoryTypes[ty].propertyFlags & required) != required)) ++ty;
    if (ty == props.memoryTypeCount) return shadow("no coherent host memory type for pool buffer", VK_ERROR_INVALID_EXTERNAL_HANDLE);

    VkMemoryDedicatedAllocateInfo allocation = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    allocation.buffer = buffer;
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, needs_dedicated ? &allocation : nullptr};
    imp.handleType = ext_info.handleType;
    imp.pHostPointer = import_ptr;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
    mai.allocationSize = bytes;
    mai.memoryTypeIndex = ty;
    VkDeviceMemory mem;
    const auto tm1 = std::chrono::steady_clock::now();
    { NXFT("pool.alloc"); r = vkAllocateMemory(dev.device(), &mai, nullptr, &mem); }
    if (r == VK_ERROR_INVALID_EXTERNAL_HANDLE) {
        // A previous pool at the same VA may still own this import. Only the render
        // thread can retire it. Let the worker hand the whole pool back for retry.
        if (!on_render_thread()) return false;
        flush_deferred_destroys();
        { NXFT("pool.alloc"); r = vkAllocateMemory(dev.device(), &mai, nullptr, &mem); }
    }
    const auto tm2 = std::chrono::steady_clock::now();
    if (r != VK_SUCCESS) return shadow("vkAllocateMemory", r);
    c.mem = mem;
    c.allocation_size = bytes;
    vk_gauge_memory_allocs().add(1);
    vk_gauge_memory_bytes().add(static_cast<int64_t>(bytes));
    r = vkBindBufferMemory(dev.device(), buffer, mem, 0);
    if (r != VK_SUCCESS) return shadow("vkBindBufferMemory", r);
    counters().pools_imported.fetch_add(1);
    {
        const auto tm3 = std::chrono::steady_clock::now();
        auto msd = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        const double total = msd(tm0, tm3);
        if (total >= 20.0)
            NXLOG_I(kTag, "slow pool import: %p, %llu MiB (flags 0x%x, %s %zu of %zu, %s): %.1f ms (host buffer and requirements %.1f, vkAllocateMemory %.1f, bind %.1f) on %s",
                    reinterpret_cast<void*>(start), static_cast<unsigned long long>(size >> 20), static_cast<unsigned>(g->flags), what, index, count,
                    c.view ? "through a private view" : "at its own address", total, msd(tm0, tm1), msd(tm1, tm2), msd(tm2, tm3),
                    nxrt::hitch_on_render_thread() ? "the render thread" : "the import worker");
    }
    NXLOG_D(kTag, "pool %p %s %zu of %zu imported: offset 0x%llx, 0x%llx bytes, memory type %u", static_cast<void*>(g->base), what, index, count,
            static_cast<unsigned long long>(off), static_cast<unsigned long long>(size), ty);
    return true;
}

// The Vulkan side of a pool. A pool no larger than one chunk (every pool, with [nvn] pool_import_chunk_mb = 0) is imported here, whole; a
// larger one only gets its chunk table here, and its chunks are imported as they are touched (pool_chunk).
PoolGpu* import_pool(MemoryPool* p) {
    auto* g = new PoolGpu();
    g->flags = p->flags;
    gfx::Device& dev = device();
    if (!p->base || !p->size) {
        g->failed = true;
        NXLOG_E(kTag, "pool at %p size 0x%llx has no storage", static_cast<void*>(p->base), static_cast<unsigned long long>(p->size));
        return g;
    }
    const uint64_t align = std::max<uint64_t>(dev.limits_ext().min_imported_host_alignment, 4096);
    const uint64_t addr = reinterpret_cast<uint64_t>(p->base);
    if (addr > UINT64_MAX - (align - 1) || p->size > UINT64_MAX - addr - (align - 1)) {
        g->failed = true;
        NXLOG_E(kTag, "pool at %p exceeds the host address space", static_cast<void*>(p->base));
        return g;
    }
    const uint64_t start = addr & ~(align - 1);
    const uint64_t end = (addr + p->size + align - 1) & ~(align - 1);
    VkDeviceSize size = end - start;
    static const bool use_view = config_get_bool("nvn", "pool_view", true);      // [nvn] pool_view = 0: import the pool's own address (slow)
    const bool viewed = use_view && mem::heap_has_section() && start >= mem::kHeapBase && start + size <= mem::kHeapBase + mem::heap_reserved();
    uint64_t stride = import_stride();
    uint64_t ov = (!viewed && mirror_capture_on()) ? 0 : import_overlap();
    // Chunks overlap on viewed pools (private views); unviewed pools under mirror_capture stay disjoint (0 overlap) so two
    // chunks never import the same host virtual pages concurrently with in-flight GPU work.
    const uint64_t limit = dev.limits_ext().max_buffer_size;
    const bool exceeds_limit = limit && size > limit;
    if (exceeds_limit) {
        // Keep the tail reachable even with whole-pool imports configured.
        const uint64_t max_stride = limit & ~(align - 1);
        if (!max_stride) { g->failed = true; return g; }
        stride = stride ? std::min(stride, max_stride) : max_stride;
        ov = std::min(ov, limit - stride);
    }
    const bool chunked = exceeds_limit || ((!dev.features().external_memory_host || viewed || chunk_unviewed()) &&
                                            stride && size > stride + ov);
    g->base = reinterpret_cast<uint8_t*>(start);
    g->size = size;
    g->viewed = viewed;
    if (chunked) {
        g->stride = stride;
        g->clen = stride + ov;
        g->chunks.resize(static_cast<size_t>(1 + (size - 1) / stride));
        NXLOG_I(kTag, "pool %p, %llu MiB (flags 0x%x): imported in %zu chunks of %llu MiB (%llu MiB overlapping the next) as they are first used",
                static_cast<void*>(g->base), static_cast<unsigned long long>(size >> 20), static_cast<unsigned>(p->flags), g->chunks.size(),
                static_cast<unsigned long long>(g->clen >> 20), static_cast<unsigned long long>(ov >> 20));
    } else {
        g->stride = size;
        g->clen = size;
        g->chunks.resize(1);
        if (!import_range(g, g->chunks[0], 0, size, "whole", 0, 1)) {
            if (!on_render_thread()) {
                destroy_chunk(g->chunks[0], false);
                delete g;
                return nullptr;
            }
            g->failed = true;
            return g;
        }
    }
    { std::lock_guard<std::mutex> lk(g_live_mu); g_live.insert(g); }
    g_gauge_pools_live.add(1);
    return g;
}

// Chunk k of g, imported now if it was not tried yet (render thread). Null when it cannot be imported.
PoolChunk* pool_chunk(PoolGpu* g, uint64_t k) {
    if (k >= g->chunks.size()) return nullptr;
    PoolChunk& c = g->chunks[static_cast<size_t>(k)];
    if (!c.tried) {
        const uint64_t off = k * g->stride;
        const uint64_t len = std::min<uint64_t>(g->clen, g->size - off);
        for (PoolChunk& s : g->spans) {
            if (!s.failed && s.buffer && off >= s.off && off < s.off + s.size && len <= s.off + s.size - off)
                return &s;
        }
        import_range(g, c, off, len, "chunk", static_cast<size_t>(k), g->chunks.size());
    }
    return c.failed || !c.buffer ? nullptr : &c;
}

// An import holding pool bytes [off, off + size) when no chunk does: an existing span, or a new one over the strides the range touches.
PoolChunk* pool_span(PoolGpu* g, uint64_t off, uint64_t size) {
    for (PoolChunk& s : g->spans)
        if (off >= s.off && off < s.off + s.size && size <= s.off + s.size - off) return s.failed || !s.buffer ? nullptr : &s;   // a failed span is not tried again
    uint64_t s0 = off / g->stride * g->stride;
    const uint64_t end = off + size;
    const uint64_t rem = end % g->stride;
    uint64_t s1 = end + (rem ? std::min(g->stride - rem, g->size - end) : 0);
    const uint64_t maxb = device().limits_ext().max_buffer_size;
    if (maxb && s1 - s0 > maxb) {
        if (size > maxb) return nullptr;
        // A range can fit even when rounding both ends to import strides does not.
        const uint64_t align = std::max<uint64_t>(4096, device().limits_ext().min_imported_host_alignment);
        s0 = off & ~(align - 1);
        if (end - s0 > maxb) s0 = off;
        s1 = end;
    }
    // Coherent shadows have independent storage. Only direct imports can conflict
    // with another import of these host pages.
    if (pool_span_overlaps_disjoint_chunk(g->viewed, g->clen, g->stride, device().properties().vendorID,
            s0, s1, g->chunks.size(), [&](size_t k) {
                const auto& c = g->chunks[k];
                if (c.mem && !c.staged) return true;
                const uint64_t begin = k * g->stride;
                const uint64_t end = begin + std::min(g->stride, g->size - begin);
                for (const auto& s : g->spans)
                    if (s.mem && !s.staged && s.off < end && s.off + s.size > begin) return true;
                return false;
            })) return nullptr;
    NXLOG_I(kTag, "pool %p: a range of %llu KiB at offset 0x%llx crosses a chunk boundary: span import of %llu MiB at offset 0x%llx",
            static_cast<void*>(g->base), static_cast<unsigned long long>(size >> 10), static_cast<unsigned long long>(off),
            static_cast<unsigned long long>((s1 - s0) >> 20), static_cast<unsigned long long>(s0));
    g->spans.emplace_back();
    PoolChunk& s = g->spans.back();
    if (!import_range(g, s, s0, s1 - s0, "span", g->spans.size() - 1, g->spans.size())) {
        destroy_chunk(s);              // keeps nothing but the range, so the same range is not tried again
        s.off = s0;
        s.size = s1 - s0;
        s.tried = s.failed = true;
        return nullptr;
    }
    return &s;
}

// Choose the same backing for a command and for its subsequent staged writeback.
PoolChunk* pool_range(PoolGpu* g, uint64_t off, uint64_t size) {
    if (off >= g->size) return nullptr;
    for (PoolChunk& s : g->spans)
        if (s.buffer && off >= s.off && off < s.off + s.size && size <= s.off + s.size - off) return &s;
    if (pool_range_crosses_chunk(off, size, g->stride, g->clen, g->size))
        if (auto* span = pool_span(g, off, size)) return span;
    return pool_chunk(g, off / g->stride);
}

// ---- background import --------------------------------------------------------------------------------------------------
// One worker thread imports pools as they are created. The pool is kept alive by a reference while it is queued or running; the render
// thread, when it needs a pool that is still in flight, waits for it instead of importing a second time.
void prefetch_loop() {
    log_set_thread_name("nvn-pool-import");
    for (;;) {
        Ref<MemoryPool> p;
        VkBufferCreateInfo spare{};
        {
            std::unique_lock<std::mutex> lk(g_pf_mu);
            g_pf_cv.wait(lk, [] { return g_pf_stop || !g_pf_queue.empty() || g_refill_shadows; });
            if (g_pf_stop) return;
            // Refill an empty chunk reserve before walking the whole-pool queue.
            if (!g_pf_queue.empty() && (!g_refill_shadows || g_spare_count)) {
                p = std::move(g_pf_queue.front());
                g_pf_queue.pop_front();
            } else {
                spare = g_spare_info;
            }
        }
        if (spare.size) {
            PoolChunk chunk;
            const VkResult result = create_shadow(chunk, spare);
            if (result != VK_SUCCESS) destroy_chunk(chunk, false);
            std::lock_guard lk(g_pf_mu);
            if (result == VK_SUCCESS) g_spare_shadows[g_spare_count++] = chunk;
            g_refill_shadows = result == VK_SUCCESS && g_spare_count < g_spare_shadows.size();
            continue;
        }
        int expect = 1;
        if (!p->prefetch.compare_exchange_strong(expect, 3)) continue;   // the render thread needed it first and imports it itself
        PoolGpu* g = nullptr;
        if (!p->dead.load()) g = import_pool(p.get());
        {
            std::lock_guard<std::mutex> lk(g_pf_mu);
            p->prefetched.store(g);
            p->prefetch.store(2);
        }
        g_pf_cv.notify_all();
    }
}

void make_dummy() {
    gfx::Device& dev = device();
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                     VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    if (dev.create_buffer(65536, usage, gfx::MemoryUse::Upload, &g_dummy_buf, "nvn dummy buffer") == VK_SUCCESS) {
        std::memset(g_dummy_buf.mapped, 0, 65536);
        // What the console delivers for a vertex attribute the game did not set up: (0, 0, 0, 1) in the shader's own type.
        const float f1[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const uint32_t i1[4] = {0, 0, 0, 1};
        std::memcpy(static_cast<uint8_t*>(g_dummy_buf.mapped) + kDummyAttrFloatOffset, f1, 16);
        std::memcpy(static_cast<uint8_t*>(g_dummy_buf.mapped) + kDummyAttrIntOffset, i1, 16);
        g_dummy = g_dummy_buf.buffer;
    }
}

}  // namespace

size_t ready_shadow_chunks_for_test() {
    std::lock_guard lk(g_pf_mu);
    return g_spare_count;
}

void prefetch_pool(MemoryPool* p) {
    static const bool enabled = config_get_bool("nvn", "pool_prefetch", true);   // [nvn] pool_prefetch = false: import on first use only
    if (!enabled || !p || p->is_virtual || !p->base || !p->size || !active()) return;
    // Seed a blank shadow at pool registration, before the first draw needs it.
    {
        static const bool use_view = config_get_bool("nvn", "pool_view", true);
        const uint64_t b = reinterpret_cast<uint64_t>(p->base);
        const bool viewed = use_view && mem::heap_has_section() && b >= mem::kHeapBase && b + p->size <= mem::kHeapBase + mem::heap_reserved();
        const uint64_t ov = (!viewed && mirror_capture_on()) ? 0 : import_overlap();
        const auto stride = import_stride();
        const auto chunk_bytes = stride + ov;
        const bool shadow_only = !device().features().external_memory_host;
        if ((shadow_only || viewed || chunk_unviewed()) && stride && p->size > chunk_bytes) {
            const auto limit = device().limits_ext().max_buffer_size;
            if (shadow_only && (!limit || chunk_bytes <= limit)) prefetch_shadow(pool_buffer_info(chunk_bytes));
            return;
        }
    }
    std::lock_guard<std::mutex> lk(g_pf_mu);
    if (g_pf_stop) return;
    int expect = 0;
    if (!p->prefetch.compare_exchange_strong(expect, 1)) return;
    if (!g_pf_thread.joinable()) g_pf_thread = std::thread(prefetch_loop);
    g_pf_queue.push_back(Ref<MemoryPool>::share(p));
    g_pf_cv.notify_all();
}

VkBuffer dummy_buffer() {
    std::call_once(g_dummy_once, make_dummy);
    return g_dummy;
}

namespace {
BufRef resolve_in_pool(uint64_t gpu_address, uint64_t size, MemoryPool** pool_out, PoolGpu** gpu_out, uint64_t* pool_off_out = nullptr, bool need_import = true);
bool g_pool_shutting_down = false;
}

BufRef resolve_buffer(uint64_t gpu_address, uint64_t size) { return resolve_in_pool(gpu_address, size, nullptr, nullptr); }

namespace {
// out.buffer / out.offset name the chunk (or span) import holding the range; *pool_off_out receives the offset from the pool's aligned base
// (what the mirror's pages count from). out.avail is what is left of that import, at least the chunk overlap for a chunked pool.
// When need_import is false (mirror_capture_bind/update fast path), skips host-pointer vkAllocateMemory chunk imports completely.
BufRef resolve_in_pool(uint64_t gpu_address, uint64_t size, MemoryPool** pool_out, PoolGpu** gpu_out, uint64_t* pool_off_out, bool need_import) {
    BufRef out;
    const PoolHit hit = pool_lookup(gpu_address);
    PoolGpu* pg = nullptr;
    if (hit.pool) {
        if (!hit.pool->gpu) {
            MemoryPool* mp = hit.pool;
            int expect = 1;
            if (mp->prefetch.load() == 1 && mp->prefetch.compare_exchange_strong(expect, 4)) {
                // still queued: import it here and now rather than behind the pools queued before it
            } else if (mp->prefetch.load() == 3) {
                NXFT("pool.wait");
                nxrt::HitchTimer ht(nxrt::kHpRenderLockWait);
                std::unique_lock<std::mutex> lk(g_pf_mu);
                g_pf_cv.wait(lk, [mp] { return mp->prefetch.load() == 2 || g_pf_stop; });
            }
            if (mp->prefetch.load() == 2) mp->gpu = mp->prefetched.exchange(nullptr);
            if (!mp->gpu) mp->gpu = import_pool(mp);
            ft::mark("pool.used", static_cast<uint32_t>(mp->flags) << 16 | static_cast<uint32_t>(std::min<uint64_t>(mp->size >> 20, 0xffff)));
        }
        pg = hit.pool->gpu;
    }
    // the import starts at the aligned base, which may be below the pool's own base
    const uint64_t off = pg ? gpu_address - reinterpret_cast<uint64_t>(pg->base) : 0;
    if (!need_import) {
        if (!pg || pg->failed || off >= pg->size) return out;
        out.offset = off;
        out.avail = pg->size - off;
        out.ok = size <= out.avail;
        if (pool_out) *pool_out = hit.pool;
        if (gpu_out) *gpu_out = pg;
        if (pool_off_out) *pool_off_out = off;
        return out;
    }
    PoolChunk* c = pg && !pg->failed ? pool_range(pg, off, size) : nullptr;
    if (!pg || pg->failed || (off < pg->size && !c)) {
        counters().unresolved_addresses.fetch_add(1);
        std::lock_guard<std::mutex> lk(g_log_mu);
        if (g_logged.insert(gpu_address >> 12).second)
            NXLOG_W(kTag, "GPU address 0x%llx (+0x%llx) is not in an importable memory pool: the dummy buffer is bound", static_cast<unsigned long long>(gpu_address),
                    static_cast<unsigned long long>(size));
        out.buffer = dummy_buffer();
        out.avail = 65536;
        return out;
    }
    if (off >= pg->size) {
        counters().unresolved_addresses.fetch_add(1);
        out.buffer = dummy_buffer();
        out.avail = 65536;
        return out;
    }
    out.buffer = c->buffer;
    out.offset = off - c->off;
    out.avail = c->off + c->size - off;
    out.ok = size <= out.avail;
    if (pg->has_shadow) {
        Frame* frame = recording_frame();
        if (c->staged) {
            out.avail = std::min(out.avail, hit.pool->size - hit.offset);
            out.ok = size <= out.avail;
            const uint64_t bytes = std::min(size ? size : out.avail, out.avail);
            if (frame && bytes) append_pool_range(staged_pools(*frame).uploads, PoolRange{pg, c, off, off + bytes});
        }
        if (frame && pg->chunks.size() > 1) {
            g_has_shadow_chunks = true;
            if (!c->aliases_initialized) {
                c->aliases_initialized = true;
                resolve_aliases(staged_pools(*frame), pg, *c, c->off, c->off + c->size);
            }
        }
    }
    if (pool_out) *pool_out = hit.pool;
    if (gpu_out) *gpu_out = pg;
    if (pool_off_out) *pool_off_out = off;
    return out;
}
}  // namespace

bool staged_publish_aliases(Frame& f) {
    const bool written = !f.staged->aliases.empty();
    for (const auto& w : f.staged->aliases) {
        each_alias(w.pool, *w.chunk, w.lo, w.hi, [&](const PoolChunk& peer, uint64_t lo, uint64_t hi) {
            copy_alias(*w.chunk, peer, lo, hi);
        });
    }
    f.staged->aliases.clear();
    return written;
}

bool staged_writes(const Frame& f) {
    return f.staged && !f.staged->readbacks.empty();
}

void begin_staged_input_capture(Frame& f) {
    g_inputs.spans.clear();
    g_inputs.used = 0;
    f.capture_staged_inputs = true;
}

bool finish_staged_input_capture(Frame& f) {
    if (!f.capture_staged_inputs || !staged_writes(f)) return false;
    std::sort(g_inputs.spans.begin(), g_inputs.spans.end(), [](const InputSpan& a, const InputSpan& b) {
        return a.chunk == b.chunk ? a.lo < b.lo : std::less<>{}(a.chunk, b.chunk);
    });
    for (size_t i = 1; i < g_inputs.spans.size(); ++i) {
        const auto& prev = g_inputs.spans[i - 1];
        const auto& cur = g_inputs.spans[i];
        if (prev.chunk == cur.chunk && prev.hi > cur.lo) return false;
    }
    size_t external_bytes = 0;
    for (const auto& r : f.staged->readbacks) {
        const uint64_t base = reinterpret_cast<uint64_t>(r.pool->base);
        f.writer_begin = std::min(f.writer_begin, base + r.lo);
        f.writer_end = std::max(f.writer_end, base + r.hi);
        // Sparse or external mappings need OS-mediated writes. Bound the
        // worst-case number of disjoint byte runs before releasing the caller.
#ifndef _WIN32
        if (!mem::guest_range_writable(reinterpret_cast<uint64_t>(r.pool->base) + r.lo, r.hi - r.lo))
#endif
        {
            external_bytes += r.hi - r.lo;
            if (external_bytes > mem::kPage) return false;
        }
        if (!visit_input(r, [](uint64_t, uint64_t, const uint8_t*) {})) return false;
    }
    f.staged->publish_changes = true;
    return true;
}

VkDeviceSize staged_upload_size(Frame& f) {
    auto& ranges = f.staged->uploads;
    coalesce_pool_ranges(ranges);
    VkDeviceSize bytes = 0;
    each_new_pool_range(ranges, f.staged->prefix_uploads, [&](const PoolRange& r) { bytes += r.hi - r.lo; });
    return bytes;
}

void staged_upload(Frame& f, const gfx::Buffer* snapshot, VkCommandBuffer cb) {
    VkDeviceSize offset = 0;
    std::array<VkBufferCopy, 128> copies;
    uint32_t count = 0;
    VkBuffer dst = VK_NULL_HANDLE;
    auto flush = [&] {
        if (count) vkCmdCopyBuffer(cb, snapshot->buffer, dst, count, copies.data());
        count = 0;
    };
    if (snapshot) memory_barrier(cb);  // previous uses of the shared shadows before this version
    each_new_pool_range(f.staged->uploads, f.staged->prefix_uploads, [&](const PoolRange& r) {
        const VkDeviceSize dst_offset = r.lo - r.chunk->off;
        auto* mapped = snapshot ? static_cast<uint8_t*>(snapshot->mapped) + offset : r.chunk->mapped + dst_offset;
        const size_t size = r.hi - r.lo;
        const uint64_t address = reinterpret_cast<uint64_t>(r.pool->base) + r.lo;
        const auto* prepared = f.prepared_inputs ? prepared_source(*f.prepared_inputs, address, size) : nullptr;
        auto* original = reserve_input(f, r, prepared);
        if (prepared) {
            std::memcpy(mapped, prepared, size);
#ifdef NXRT_NVN_CAPTURE_COUNTERS
            counters().reused_input_bytes.fetch_add(size, std::memory_order_relaxed);
#endif
        } else {
            copy_range(r, original ? original : mapped, false);
        }
        if (original) std::memcpy(mapped, original, size);
        if (!snapshot) return;
        if (r.chunk->buffer != dst || count == copies.size()) {
            flush();
            dst = r.chunk->buffer;
        }
        copies[count++] = {offset, dst_offset, r.hi - r.lo};
        offset += r.hi - r.lo;
    });
    if (snapshot) {
        flush();
        device().flush_buffer(*snapshot);
        memory_barrier(cb);  // includes texture prologue, graphics, compute and transfer consumers
    }
}

void staged_begin_tail(Frame& f) {
    auto& st = *f.staged;
    st.prefix_uploads.insert(st.prefix_uploads.end(), st.uploads.begin(), st.uploads.end());
    st.uploads.clear();
    // A newly resolved alias can now contain writes from any earlier part.
    for (const auto& w : st.readbacks) {
        st.prefix_uploads.push_back(w);
        each_alias(w.pool, *w.chunk, w.lo, w.hi, [&](const PoolChunk& peer, uint64_t lo, uint64_t hi) {
            st.prefix_uploads.push_back({w.pool, &peer, lo, hi});
        });
    }
    coalesce_pool_ranges(st.prefix_uploads);
}

void staged_commit_prefix(Frame& f) {
    f.staged->prefix_writes = f.staged->readbacks.size();
    f.staged->prefix_signals = f.staged->signals.size();
}

void staged_readback(Frame& f, bool prefix_only) {
    auto& st = *f.staged;
    if (prefix_only) {
        st.readbacks.resize(st.prefix_writes);
        st.signals.resize(st.prefix_signals);
        st.signal_ranges.resize(st.prefix_signals);
    }
    // Withhold reports and event words even within a larger storage write.
    // A guest thread can poll them through a second mapping without a fence.
    auto publish = [&](PoolRange r) {
        auto* mapped = r.chunk->mapped + (r.lo - r.chunk->off);
        if (!st.publish_changes) {
            copy_range(r, mapped, true);
            return;
        }
        // A shader may write only a few bytes of a large storage binding.
        // Once the submitter resumes, unrelated guest stores inside that
        // binding must survive. Compare against the exact version sent to the GPU.
        visit_input(r, [&](uint64_t lo, uint64_t hi, const uint8_t* before) {
            auto* after = mapped + (lo - r.lo);
            const size_t size = hi - lo;
#ifndef _WIN32
            if (mem::copy_changed_to_guest(reinterpret_cast<uint64_t>(r.pool->base) + lo, before, after, size)) return;
#endif
            for (size_t i = 0; i < size;) {
                const size_t block = std::min<size_t>(256, size - i);
                if (std::memcmp(before + i, after + i, block) == 0) {
                    i += block;
                    continue;
                }
                while (i < size && before[i] == after[i]) ++i;
                const size_t first = i;
                while (i < size && before[i] != after[i]) ++i;
                if (first < i) copy_range({r.pool, r.chunk, lo + first, lo + i}, after + first, true);
            }
        });
    };
    coalesce_pool_ranges(st.readbacks);
    std::sort(st.signal_ranges.begin(), st.signal_ranges.end());
    // A report can overlap another report or an event. Merge these intervals
    // before binary search so their end addresses also increase monotonically.
    size_t n = 0;
    for (const auto range : st.signal_ranges) {
        if (n && range.first <= st.signal_ranges[n - 1].second)
            st.signal_ranges[n - 1].second = std::max(st.signal_ranges[n - 1].second, range.second);
        else st.signal_ranges[n++] = range;
    }
    st.signal_ranges.resize(n);
    for (auto r : st.readbacks) {
        const uint64_t base = reinterpret_cast<uint64_t>(r.pool->base);
        auto it = std::lower_bound(st.signal_ranges.begin(), st.signal_ranges.end(), base + r.lo,
            [](const auto& range, uint64_t address) { return range.second <= address; });
        for (; it != st.signal_ranges.end() && it->first < base + r.hi; ++it) {
            if (it->first > base + r.lo) publish({r.pool, r.chunk, r.lo, it->first - base});
            r.lo = std::max(r.lo, it->second - base);
        }
        if (r.lo < r.hi) publish(r);
    }
    for (const auto& signal : st.signals) {
        const uint64_t addr = reinterpret_cast<uint64_t>(signal.pool->base) + signal.lo;
        uint8_t* src = signal.chunk->mapped + (signal.lo - signal.chunk->off);
        const size_t size = signal.hi - signal.lo;
#ifndef _WIN32
        if (size == 4) {
            uint32_t value;
            std::memcpy(&value, src, sizeof(value));
            if (mem::store_guest_word_release(addr, value)) continue;
        }
        if (size == 16 && mem::store_guest_report_release(addr, src)) continue;
#endif
        std::atomic_thread_fence(std::memory_order_release);
        copy_range(signal, src, true);
    }
}

void pool_shutdown() {
    {   // stop the importer first: a pool it is working on finishes, queued ones are dropped
        std::unique_lock<std::mutex> lk(g_pf_mu);
        g_pf_stop = true;
        g_pf_queue.clear();
    }
    g_pf_cv.notify_all();
    if (g_pf_thread.joinable()) g_pf_thread.join();
    {
        std::lock_guard<std::mutex> lk(g_pf_mu);
        for (auto& chunk : g_spare_shadows) destroy_chunk(chunk, false);
        g_spare_count = 0;
        g_spare_info = {};
        g_refill_shadows = false;
        g_pf_stop = false;           // a later back end (tests bring it up and down) starts clean
    }
    std::vector<PoolGpu*> left;
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        left.assign(g_live.begin(), g_live.end());
    }
    g_has_shadow_chunks = false;
    g_pool_shutting_down = true;
    for (PoolGpu* p : left) pool_gpu_destroy(p);
    g_pool_shutting_down = false;
    if (g_dummy_buf.buffer) buffer_views_forget(g_dummy_buf.buffer);
    if (g_dummy_buf.buffer) device().destroy_buffer(g_dummy_buf);
    g_dummy = VK_NULL_HANDLE;
    g_dummy_buf = gfx::Buffer();
    new (&g_dummy_once) std::once_flag();
}

uint64_t pool_imports() { return counters().pools_imported.load(); }

void pool_gpu_destroy(PoolGpu* p) {
    if (!p) return;
    bool was_live = false;
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        was_live = g_live.erase(p) != 0;
    }
    if (!was_live) { delete p; return; }   // import failed, or shutdown already released its Vulkan resources
    g_gauge_pools_live.sub(1);
    if (p->mirror) mirror_destroy(p);
    const bool spread = pool_destroy_should_spread(g_pool_shutting_down, active(), p->chunks.size(), p->spans.size());
    for (PoolChunk& c : p->chunks) {
        if (spread && (c.buffer || c.mem || c.view)) {
            PoolChunk moved = c;
            c = PoolChunk{};
            defer_destroy([moved]() mutable { destroy_chunk(moved); });
        } else {
            destroy_chunk(c);
        }
    }
    for (PoolChunk& c : p->spans) {
        if (spread && (c.buffer || c.mem || c.view)) {
            PoolChunk moved = c;
            c = PoolChunk{};
            defer_destroy([moved]() mutable { destroy_chunk(moved); });
        } else {
            destroy_chunk(c);
        }
    }
    // The owning MemoryPool may outlive the backend. Its destructor releases the
    // shell once, independently of when shutdown had to release the Vulkan objects.
    if (!g_pool_shutting_down) delete p;
}


// ---- device-local copies of pool pages (S38) ---------------------------------------------------------------------
// The game's vertex, index and uniform data live in its memory pools, which are host memory: every draw read them over PCIe (S34). A pool
// that draws read from gets a device-local buffer of the same size (the mirror). A page is copied into it, in a transfer at the start of a
// submission, after some draw wanted it; from then on draws whose whole range is in valid pages read the mirror. A page stops being valid
// when the CPU writes it (the write tracker made it read-only when it was copied, nxrt/write_watch.h) or when the GPU writes it (copies,
// UpdateUniformBuffer, reports, storage buffers: the replay calls note_gpu_write). Until it is copied again, draws that touch it read the
// pool itself, as before. A page written again soon after every copy (a ring buffer the game refills each frame) is "hot": it is left in
// host memory for a while instead of faulting and being copied every frame.
//
// The copy is made of 64 MiB chunks, each created the first time a draw wants one of its pages, so a pool of gigabytes (Pokopia's 3.5 GiB
// graphics heap) costs video memory only for the parts draws read. A bind that spans two chunks reads the pool.
//
// [nvn] pool_mirror = on (default) | off.
// The copy is made of pool_import_granule_mb chunks (64 MiB by default), each created the first time a draw wants one of its pages.
struct VbRange {
    uint64_t lo = 0, hi = 0;         // byte range [lo, hi) bound as a vertex buffer (kReadVertex)
    uint64_t last_seen = 0;          // submission serial when last bound as a vertex buffer
};
struct Mirror {
    std::vector<gfx::Buffer> chunks;    // the copy, granule_bytes() each (plus overlap when mirror_capture is on); empty until a draw wants a page in it
    std::vector<uint8_t> chunk_host;    // 1 when chunks[i] is backed by host upload memory (VRAM budget fallback)
    PoolGpu* pg = nullptr;              // the pool (the copies read its chunk imports, mirror_src)
    mem::ww::Region* ww = nullptr;      // the CPU's writes to the pool's pages
    uint64_t npages = 0;
    std::vector<uint64_t> want;         // bitmap: a draw wanted the page while it was not valid
    std::vector<uint32_t> copied_at;    // present of last regular copy or first capture fill (0: untracked)
    std::vector<uint32_t> capture_used_at; // most recent binding of each capture page
    std::vector<uint64_t> used;         // bitmap: a draw read the page from the copy since it was copied
    std::vector<uint8_t> score;         // copies in a row that the CPU overwrote before any draw read them
    std::vector<uint8_t> backoff;       // how often the page has been hot in a row (the hold doubles each time)
    std::vector<uint32_t> hot_until;    // present count until which the page is not copied
    bool any_want = false;
    int pool_flags = 0;
    int64_t st_written = 0, st_copied = 0;   // pages the CPU wrote after a copy, pages copied (summary line)
    uint64_t pool_bytes = 0;
    // compute out (below): pages where a compute result in the copy is newer than the pool, and pages the CPU has read compute results
    // from (any thread sets them; atomics)
    std::unique_ptr<std::atomic<uint64_t>[]> gpu_new, cpu_read;
    std::vector<uint32_t> cpu_wr_at;    // present count when a CPU write to the page was last seen (0: never): dynamic data, snapshot it
    std::vector<uint64_t> gpu_wr;       // serial of the submission that last wrote the page on the GPU (0: never): CPU snapshots wait for it
    uint64_t cap_id = 0;                // [nvn] mirror_capture: unique id (a game-thread capture names its mirror by pointer and id)
    // [nvn] mirror_gfx_subpage: render-thread index of live vertex buffer ranges (bucketed by 1 MiB) so graphics-stage
    // written SSBOs that overlap a VB (e.g. XC2 facial morph vertex buffers) write back their unaligned < 4 KiB head/tail
    // boundary sub-pages even when [nvn] mirror_gfx_storage_writeback = 0.
    std::unordered_map<uint64_t, std::vector<VbRange>> vb_by_mb;
};
namespace { std::mutex g_cap_mu; uint64_t g_cap_next_id = 0; }   // [nvn] mirror_capture: g_mirrors changes vs game-thread captures

namespace {

enum class MirrorMode { Off, On };
constexpr uint64_t kPageBytes = 4096;
constexpr uint64_t kMaxBindPages = (64ull << 20) / kPageBytes;      // a binding over more than 64 MiB stays in the pool
constexpr uint64_t kCopyBudget = 64ull << 20;                        // bytes copied per submission at most (an area load can want hundreds of MiB)
constexpr uint8_t kHotHits = 2;                                      // two copies in a row overwritten before any draw read them: the page is hot ...
constexpr uint32_t kHotHold = 600;                                   // ... and is not copied for 600 presents, twice that the next time, ...
constexpr uint8_t kHotMaxShift = 4;                                  // ... up to 16 times
constexpr uint32_t kHotWindow = 4;                                   // a write this many presents or fewer after the copy counts even when draws read it

// [nvn] mirror_cpu_snapshot (default on): copies into the mirror, and reads that stay in the pool (up to kSnapMax bytes), take the CPU's
// bytes at replay time (memcpy into this submission's upload memory) instead of having the GPU read the pool when the copy runs. A GPU
// copy from the pool reads what the CPU wrote after the draw was recorded: XC2 NS2 rewrites its per-frame data (double-buffered, one
// frame later) while the GPU still runs the frame that reads it, which made draws read the next frame's bytes (garbage indices, device
// lost). Pages a GPU submission wrote that has not completed yet keep the GPU copy (their bytes are not in memory yet).
constexpr uint64_t kSnapMax = 512ull << 10;
constexpr uint64_t kSnapBudget = 128ull << 20;                        // CPU-snapshot bytes per submission at most (the rest reads the pool)
bool cpu_snapshot_on() {
    static const bool on = config_get_bool("nvn", "mirror_cpu_snapshot", true);
    return on;
}
Frame* g_cur_frame = nullptr;           // the submission being recorded (mirror_begin_submit)
uint64_t g_snap_used = 0;               // its CPU-snapshot bytes so far
// Zero-allocation generation-stamped flat hash table for per-submission CPU snapshots (replaces std::unordered_map heap churn)
struct SnapMap {
    struct Entry { uint64_t key = 0, gen = 0; BufRef val; };
    std::vector<Entry> slots = std::vector<Entry>(1024);
    uint64_t gen = 1;
    size_t count = 0;
    void clear() { ++gen; count = 0; }
    static size_t h(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return static_cast<size_t>(k); }
    const BufRef* find(uint64_t key) const {
        const size_t mask = slots.size() - 1;
        for (size_t i = h(key) & mask; ; i = (i + 1) & mask) {
            const Entry& e = slots[i];
            if (e.gen != gen) return nullptr;
            if (e.key == key) return &e.val;
        }
    }
    const BufRef& put(uint64_t key, const BufRef& val) {
        if (count * 2 >= slots.size()) {
            std::vector<Entry> old = std::move(slots);
            slots.assign(old.size() * 2, Entry{});
            const size_t mask = slots.size() - 1;
            for (const Entry& oe : old) {
                if (oe.gen != gen) continue;
                for (size_t i = h(oe.key) & mask; ; i = (i + 1) & mask) {
                    if (slots[i].gen != gen) { slots[i] = oe; break; }
                }
            }
        }
        const size_t mask = slots.size() - 1;
        for (size_t i = h(key) & mask; ; i = (i + 1) & mask) {
            Entry& e = slots[i];
            if (e.gen != gen) {
                e.key = key; e.gen = gen; e.val = val; ++count;
                return e.val;
            }
            if (e.key == key) { e.val = val; return e.val; }
        }
    }
};
SnapMap g_snap_cache;   // (address ^ size << 40) -> the snapshot made this submission
SnapMap g_snap_blk;     // host address of a 512 KiB pool block (VB/IB) -> its snapshot this submission (ok false: none)
SnapMap g_snap_ubo_blk; // host address of a 4 KiB pool page (UBO, NS1 vk_usnap-style low bandwidth) -> its snapshot this submission
struct SnapBlkMru { uint64_t bkey = 0; BufRef val; uint64_t gen = 0; };
constexpr size_t kSnapVbMruSlots = 32;
constexpr size_t kSnapUboMruSlots = 64;
SnapBlkMru g_snap_mru[kSnapVbMruSlots];
SnapBlkMru g_snap_ubo_mru[kSnapUboMruSlots];
int64_t g_st_snap_fill = 0, g_st_snap_bind = 0, g_st_snap_gpuwr = 0, g_st_snap_over = 0, g_st_snap_static = 0, g_st_snap_blocks = 0, g_st_snap_ubo_blocks = 0;
constexpr uint32_t kSnapRecent = 16;                   // presents: a page the CPU wrote this recently is dynamic
constexpr uint64_t kSnapBlock = 512ull << 10;          // 512 KiB blocks for dynamic VB/IB (matches kSnapMax so fits_blk is always true)
constexpr uint64_t kSnapBlockUbo = 4ull << 10;         // 4 KiB page blocks for UBOs (NS1 vk_usnap-style minimal WC copy bandwidth)
bool gpu_wr_done(const Mirror& m, uint64_t first, uint64_t last) {   // no page of [first, last] has a GPU write still in flight
    const uint64_t done = completed_serial();
    for (uint64_t p = first; p <= last; ++p)
        if (m.gpu_wr[static_cast<size_t>(p)] > done) return false;
    return true;
}

// [nvn] mirror_hot_used (default on): a page the CPU rewrites within kHotWindow presents of its copy, kHotHits times in a row, goes hot even
// when draws read it (per-frame vertices, uniforms and texels). Each such rewrite was a write fault on the game's thread (a vectored exception
// and a VirtualProtect, tens of microseconds) and a copy; hot, the page stays writable and draws read it from the pool, like data the console
// streams, while geometry the game writes once stays in the device-local copy. It is tried again after the hold, like any hot page.
bool hot_used_on() {
    static const bool on = config_get_bool("nvn", "mirror_hot_used", true);
    return on;
}

std::vector<Mirror*> g_mirrors;      // render thread
uint64_t g_mirror_bytes = 0;         // video memory of the chunks made
bool g_mirror_on = false;            // this submission reads mirrors (mode on and, with [nvn] gpuperf_ab, an "on" window)
std::vector<uint64_t> g_written_tmp;
std::vector<VkBufferCopy> g_copy_tmp;

// Arming budget of one submission ([nvn] mirror_arm_ms, default 3; 0 = no limit). Each arm is a VirtualQuery walk and a VirtualProtect; while
// the game streams an area they took the render thread up to 490 ms a frame (hitch line "write-watch arming"). Past the budget no page is
// armed or copied in this submission: draws read those pages from the pool itself (always current), and the copies wait for the next
// submissions. Render thread.
int64_t g_arm_spent_ns = 0;
std::atomic<uint64_t> g_st_arm_deferred{0};
std::atomic<uint64_t> g_st_chunk_bytes_made{0};   // video memory of the copy chunks made, ever (the hitch line: new chunks during a slow frame)

int64_t arm_budget_ns() {
    static const int64_t ns = std::max<int64_t>(0, config_get_int("nvn", "mirror_arm_ms", 3)) * 1000000;
    return ns;
}

bool arm_in_budget() {
    const int64_t b = arm_budget_ns();
    if (!b || g_arm_spent_ns < b) return true;
    g_st_arm_deferred.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool arm_timed(mem::ww::Region* r, uint64_t first, uint64_t count) {
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = mem::ww::arm(r, first, count);
    g_arm_spent_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    return ok;
}

std::atomic<int64_t> g_st_dev_binds{0}, g_st_host_binds{0}, g_st_copied{0}, g_st_hot{0}, g_st_live_bytes{0};
int64_t g_sub_dev_binds = 0, g_sub_host_binds = 0;   // render-thread batch flushed per submission (avoids ~25k LOCK XADD/frame)
// statistics for the summary line (render thread): binds by use (to the copy / to the pool / not eligible), pages made stale by GPU writes by use
int64_t g_use_dev[3] = {}, g_use_host[3] = {}, g_use_skip[3] = {};
int64_t g_skip_why[5] = {};          // binds not eligible: outside a pool (or past its end), over 64 MiB, pool without a copy, two chunks, no chunk
int64_t g_wr_pages[6] = {}, g_wr_calls[6] = {};

MirrorMode mirror_mode() {
    static const MirrorMode m = [] {
        const std::string v = config_get_str("nvn", "pool_mirror", "on");
        if (v == "on" || v == "1" || v == "true") return MirrorMode::On;
        return MirrorMode::Off;
    }();
    return m;
}

// The largest device-local heap, cached: the UI asks for it to say whether a preset fits next to the copies, and the
// budget below needs the same number.
std::atomic<uint64_t> g_device_vram{0};

uint64_t device_vram_bytes_now() {
    uint64_t vram = 0;
    if (VkPhysicalDevice pd = device().physical()) {
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties(pd, &mp);
        for (uint32_t h = 0; h < mp.memoryHeapCount; ++h)
            if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram = std::max<uint64_t>(vram, mp.memoryHeaps[h].size);
    }
    g_device_vram.store(vram, std::memory_order_relaxed);
    return vram;
}


// The cap of the copies ([nvn] pool_mirror_mb, or from the card's video memory when it is not set; nvn_mirror_cap.h), logged once.
uint64_t mirror_budget() {
    uint64_t vram = 0;
    bool shared = false, cpu = false;
    if (VkPhysicalDevice pd = device().physical()) {
        VkPhysicalDeviceProperties pp{};
        vkGetPhysicalDeviceProperties(pd, &pp);
        shared = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        cpu = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        vram = device_vram_bytes_now();
    }
    const int64_t set_mb = config_has("nvn", "pool_mirror_mb") ? std::max<int64_t>(0, config_get_int("nvn", "pool_mirror_mb", 0)) : -1;
    const MirrorCap c = mirror_cap(vram, set_mb, shared, cpu);
    NXLOG_I(kTag, "pool copies: cap %llu MiB (%s; largest device-local heap %llu MiB)%s", static_cast<unsigned long long>(c.bytes >> 20), c.why,
            static_cast<unsigned long long>(vram >> 20), c.bytes ? "" : ": no device-local copies");
    return c.bytes;
}

uint64_t mirror_cap_bytes() {
    static const uint64_t b = mirror_budget();
    return b;
}

uint32_t presents_now() { return static_cast<uint32_t>(counters().presents.load(std::memory_order_relaxed)); }

bool bit_get(const std::vector<uint64_t>& v, uint64_t i) { return (v[static_cast<size_t>(i >> 6)] >> (i & 63)) & 1; }
void bit_put(std::vector<uint64_t>& v, uint64_t i, bool on) {
    if (on) v[static_cast<size_t>(i >> 6)] |= uint64_t{1} << (i & 63);
    else v[static_cast<size_t>(i >> 6)] &= ~(uint64_t{1} << (i & 63));
}
inline void bit_set_range(std::vector<uint64_t>& v, uint64_t first, uint64_t last) {
    const uint64_t w0 = first >> 6, w1 = last >> 6;
    if (w0 == w1) {
        const uint64_t cnt = last - first + 1;
        const uint64_t mask = (cnt == 64) ? ~uint64_t{0} : (((uint64_t{1} << cnt) - 1) << (first & 63));
        v[static_cast<size_t>(w0)] |= mask;
        return;
    }
    v[static_cast<size_t>(w0)] |= (~uint64_t{0}) << (first & 63);
    for (uint64_t w = w0 + 1; w < w1; ++w) v[static_cast<size_t>(w)] = ~uint64_t{0};
    const uint64_t hi = last & 63;
    v[static_cast<size_t>(w1)] |= (hi == 63) ? ~uint64_t{0} : ((uint64_t{1} << (hi + 1)) - 1);
}

bool page_valid(const Mirror& m, uint64_t p) { return mem::ww::page_valid(m.ww, p); }
void out_register(Mirror* m);
bool new_servable(const Mirror& m, uint64_t first, uint64_t last);

bool range_valid(const Mirror& m, uint64_t first, uint64_t count) { return mem::ww::all_valid(m.ww, first, count); }

// The copy belongs to this submission. Re-reading a guest page during a bind
// can pick up a later frame and overwrite bytes already used by earlier draws.
bool cap_valid(const Mirror& m, uint64_t first, uint64_t count) {
#ifdef _WIN32
    return range_valid(m, first, count);
#else
    return g_cur_frame ? mem::ww::capture_valid(m.ww, first, count) : range_valid(m, first, count);
#endif
}

Mirror* mirror_for(PoolGpu* pg, MemoryPool* mp) {
    if (pg->has_shadow || !device().features().external_memory_host) return nullptr;
    if (pg->mirror || pg->mirror_tried) return pg->mirror;
    pg->mirror_tried = true;
    // [nvn] pool_mirror_shader_code (default on): pools flagged SHADER_CODE get a copy too. XC2 NS2 keeps its mesh vertex and index data
    // in SHADER_CODE | GPU_CACHED | CPU_CACHED pools of 500-640 MiB; without a copy every vertex fetch of the depth and G-buffer passes
    // crossed PCIe (16 of 20 GPU ms per frame on an RTX 5090).
    static const bool code_ok = config_get_bool("nvn", "pool_mirror_shader_code", true);
    if (!mp || mp->is_virtual || (mp->is_shader_code && !code_ok) || mp->dead.load() || pg->failed) return nullptr;
    // Tracked copies change the protection of the CPU's view of the pages. With [nvn] pool_view = false the GPU import is that same view;
    // that combination is not tried: no copy.
    // [nvn] pool_mirror_vamm (default on): a pool imported at its own address in the alias window (MapPhysicalMemory pages: XC2 NS2's
    // big vertex/index pools) gets a copy too. Its pages are tracked by their write-watch record (write_watch.cpp), never by protection.
    static const bool vamm = config_get_bool("nvn", "pool_mirror_vamm", true);
    const uint64_t b0 = reinterpret_cast<uint64_t>(pg->base);
    const uint64_t ab = mem::alias_base();
    const uint64_t span = mem::alias_size();
    const bool in_alias = b0 >= ab && pg->size <= span && b0 - ab <= span - pg->size;
    if (!pg->viewed && !(vamm && in_alias)) return nullptr;
    const uint64_t budget = mirror_cap_bytes();
    if (budget == 0) return nullptr;

    auto m = std::make_unique<Mirror>();
    // Without tracking of the CPU's writes there is no copy: a copy that misses a write serves old vertices and indices, and after an area
    // load those can point anywhere (an untracked experiment lost the Vulkan device at the first load).
    m->ww = mem::ww::region_create(reinterpret_cast<uint64_t>(pg->base), pg->size);
    if (!m->ww) {
        NXLOG_I(kTag, "pool %p (%llu KiB) gets no device-local copy: its writes cannot be tracked (not in the heap's primary view)",
                static_cast<void*>(pg->base), static_cast<unsigned long long>(pg->size >> 10));
        return nullptr;
    }
    const size_t nchunks = static_cast<size_t>((pg->size + granule_bytes() - 1) / granule_bytes());
    m->chunks.resize(nchunks);
    m->chunk_host.assign(nchunks, 0);
    m->pg = pg;
    m->pool_flags = mp->flags;
    m->npages = pg->size / kPageBytes;
    const size_t words = static_cast<size_t>((m->npages + 63) / 64);
    m->want.assign(words, 0);
    m->copied_at.assign(static_cast<size_t>(m->npages), 0);
    m->used.assign(words, 0);
    if (mirror_capture_on()) m->capture_used_at.resize(m->npages);
    m->score.assign(static_cast<size_t>(m->npages), 0);
    m->backoff.assign(static_cast<size_t>(m->npages), 0);
    m->hot_until.assign(static_cast<size_t>(m->npages), 0);
    m->pool_bytes = pg->size;
    m->gpu_wr.assign(static_cast<size_t>(m->npages), 0);
    m->cpu_wr_at.assign(static_cast<size_t>(m->npages), 0);
    m->gpu_new.reset(new std::atomic<uint64_t>[words]);
    m->cpu_read.reset(new std::atomic<uint64_t>[words]);
    for (size_t i = 0; i < words; ++i) { m->gpu_new[i].store(0, std::memory_order_relaxed); m->cpu_read[i].store(0, std::memory_order_relaxed); }
    out_register(m.get());
    NXLOG_I(kTag, "pool %p: device-local copy (%llu KiB in %zu chunks made on demand, pool flags 0x%x, %s)", static_cast<void*>(pg->base),
            static_cast<unsigned long long>(pg->size >> 10), m->chunks.size(), static_cast<unsigned>(mp->flags), "writes tracked");
    std::lock_guard<std::mutex> cap_lk(g_cap_mu);
    m->cap_id = ++g_cap_next_id;
    pg->mirror = m.release();
    g_mirrors.push_back(pg->mirror);
    return pg->mirror;
}

// The CPU wrote these pages since their copy: they wait for the next draw that wants them. A copy the CPU overwrote before any draw read it
// was wasted (data the game writes for one frame, a ring buffer): after kHotHits of those in a row the page is hot and stays in the pool for
// a hold that doubles every time it comes back.
void absorb_writes(Mirror& m, uint32_t now) {
    g_written_tmp.clear();
    mem::ww::take_written(m.ww, g_written_tmp);
    m.st_written += static_cast<int64_t>(g_written_tmp.size());
    for (uint64_t p : g_written_tmp) {
        const size_t i = static_cast<size_t>(p);
        m.cpu_wr_at[i] = now ? now : 1;
        bit_put(m.want, p, false);
        if (m.copied_at[i] == 0) continue;                     // never copied: nothing was wasted
        const bool soon = hot_used_on() && now - m.copied_at[i] <= kHotWindow;   // rewritten right after its copy: per-frame data
        if (bit_get(m.used, p) && !soon) {
            m.score[i] = 0;
            m.backoff[i] = 0;
            continue;
        }
        if (++m.score[i] >= kHotHits) {
            if (m.hot_until[i] <= now) g_st_hot.fetch_add(1, std::memory_order_relaxed);
            m.hot_until[i] = now + (kHotHold << m.backoff[i]);
            if (m.backoff[i] < kHotMaxShift) ++m.backoff[i];
            m.score[i] = 0;
        }
    }
}

bool new_get(const Mirror& m, uint64_t p) { return (m.gpu_new[static_cast<size_t>(p >> 6)].load(std::memory_order_acquire) >> (p & 63)) & 1; }

bool copyable(const Mirror& m, uint64_t i, uint32_t now) {
    return bit_get(m.want, i) && !page_valid(m, i) && !new_get(m, i) && m.hot_until[static_cast<size_t>(i)] <= now && !mem::ww::page_banned(m.ww, i);
}

// [nvn] mirror_valid_s (default 60; 0 = off): age since the last capture bind or regular mirror copy.
//
// A valid page is armed, so every write-watch poll walks it. Nothing ever released one: the pages the game uploads once (textures,
// meshes, static buffers) stay armed for the whole session, and in a long one the poll grew from 0.7 ms to 11-15 ms a frame while the
// frame rate fell from 60 to 36 (issue #115, measured over 113 minutes: "valid" went 201 MiB -> 1068 MiB with the mirror count flat at
// 15, so it was not a leak). Releasing a page costs nothing but one copy the next time a draw binds it, so the armed set follows the
// working set instead of everything ever touched. The sweep is bounded per submission so a big pool cannot stall one frame.
constexpr int64_t kSweepBudgetNs = 1000000;    // 1 ms of releases per sweep: each is a VirtualProtect, and this runs at a submit

uint32_t valid_age_presents() {
    static const uint32_t v = [] {
        const int64_t s = config_get_int("nvn", "mirror_valid_s", 60);
        const int64_t presents = s > 0 ? s * 60 : 0;   // the counter is presents; 60 fps is the target this pool code already assumes
        return static_cast<uint32_t>(presents > 0x7fffffff ? 0x7fffffff : presents);
    }();
    return v;
}

void sweep_stale_pages(uint32_t now) {
    const uint32_t age = valid_age_presents();
    if (!age) return;
    static uint32_t last = 0;
    if (now - last < 60) return;                   // once a second at 60 fps: a millisecond at a time drains a big pool in minutes
    last = now;
    const auto t0 = std::chrono::steady_clock::now();
    uint64_t released = 0, scanned = 0, old = 0, valid = 0, used = 0;
    std::lock_guard<std::mutex> lk(g_cap_mu);      // a game-thread capture holds this while it names pages
    // Resume where the budget expired, including when most pages are still young.
    static size_t mirror_index = 0;
    static uint64_t page = 0;
    const bool capture = mirror_capture_on();
    const uint64_t done = completed_serial();
    for (size_t finished = 0; finished < g_mirrors.size();) {
        if (mirror_index >= g_mirrors.size()) { mirror_index = 0; page = 0; }
        Mirror& m = *g_mirrors[mirror_index];
        if (!m.ww || page >= m.npages) {
            ++mirror_index;
            page = 0;
            ++finished;
            continue;
        }
        if (scanned && (scanned % 64) == 0 && std::chrono::steady_clock::now() - t0 >= std::chrono::nanoseconds(kSweepBudgetNs)) break;
        const uint64_t p = page++;
        ++scanned;
        if (!m.copied_at[p]) continue;
        const uint32_t last_use = capture ? m.capture_used_at[p] : m.copied_at[p];
        if (now - last_use <= age || (capture && m.gpu_wr[p] > done)) continue;
        ++old;
        if (!(capture ? cap_valid(m, p, 1) : page_valid(m, p))) continue;
        ++valid;
        if (!bit_get(m.used, p)) continue;      // never read from the copy: the normal path already handles it
        ++used;
        mem::ww::release_written(m.ww, p);      // not armed, not valid, written: the next bind copies it once more
        m.copied_at[static_cast<size_t>(p)] = 0;
        if (!capture) bit_put(m.used, p, false);
        ++released;
    }
    if (released || std::getenv("NXRT_MIRROR_SWEEP_DIAG")) {
        NXLOG_I(kTag, "pool sweep: mirrors %zu, scanned %llu, older %llu, valid %llu, used %llu, released %llu (age %u presents)",
                g_mirrors.size(), static_cast<unsigned long long>(scanned), static_cast<unsigned long long>(old),
                static_cast<unsigned long long>(valid), static_cast<unsigned long long>(used),
                static_cast<unsigned long long>(released), age);
    }
}

void log_summary(uint32_t now) {
    static uint32_t last = 0;
    if (now - last < 1200) return;
    last = now;
    uint64_t valid = 0, hot = 0;
    struct Summary { const Mirror* mirror; uint64_t valid; };
    std::vector<Summary> top;
    top.reserve(g_mirrors.size());
    for (const Mirror* m : g_mirrors) {
        const uint64_t pages = mem::ww::count_valid(m->ww);
        top.push_back({m, pages});
        valid += pages;
        hot += std::count_if(m->hot_until.begin(), m->hot_until.end(), [now](uint32_t until) { return until > now; });
    }
    NXLOG_I(kTag, "pool mirrors: %zu, %llu MiB, valid %llu MiB, hot %llu KiB; binds to mirrors %lld, to pools %lld; copied %lld MiB; write faults %llu",
            g_mirrors.size(), static_cast<unsigned long long>(g_mirror_bytes >> 20), static_cast<unsigned long long>(valid * kPageBytes >> 20),
            static_cast<unsigned long long>(hot * kPageBytes >> 10), static_cast<long long>(g_st_dev_binds.load()), static_cast<long long>(g_st_host_binds.load()),
            static_cast<long long>(g_st_copied.load() >> 20), static_cast<unsigned long long>(mem::ww::faults()));
    NXLOG_I(kTag, "pool mirror binds (copy/pool/not eligible): vertex %lld/%lld/%lld index %lld/%lld/%lld uniform %lld/%lld/%lld; GPU writes (calls/pages): storage %lld/%lld "
            "stream-out %lld/%lld image copy %lld/%lld update %lld/%lld fill %lld/%lld copy %lld/%lld",
            (long long)g_use_dev[0], (long long)g_use_host[0], (long long)g_use_skip[0], (long long)g_use_dev[1], (long long)g_use_host[1], (long long)g_use_skip[1],
            (long long)g_use_dev[2], (long long)g_use_host[2], (long long)g_use_skip[2], (long long)g_wr_calls[0], (long long)g_wr_pages[0], (long long)g_wr_calls[1],
            (long long)g_wr_pages[1], (long long)g_wr_calls[2], (long long)g_wr_pages[2], (long long)g_wr_calls[3], (long long)g_wr_pages[3], (long long)g_wr_calls[4],
            (long long)g_wr_pages[4], (long long)g_wr_calls[5], (long long)g_wr_pages[5]);
    NXLOG_I(kTag, "pool mirror binds not eligible: outside a pool %lld, over 64 MiB %lld, pool without a copy %lld, across two chunks %lld, no chunk %lld",
            (long long)g_skip_why[0], (long long)g_skip_why[1], (long long)g_skip_why[2], (long long)g_skip_why[3], (long long)g_skip_why[4]);
    std::sort(top.begin(), top.end(), [](const Summary& a, const Summary& b) { return a.mirror->st_copied > b.mirror->st_copied; });
    for (size_t i = 0; i < top.size() && i < 6; ++i) {
        const auto [m, pages] = top[i];
        NXLOG_I(kTag, "  mirror of %llu KiB (flags 0x%x): valid %llu KiB, copied %lld KiB, written by the CPU after a copy %lld KiB", (unsigned long long)(m->npages * 4),
                m->pool_flags, (unsigned long long)(pages * 4), (long long)(m->st_copied * 4), (long long)(m->st_written * 4));
    }
}

struct MirrorGauges {
    MirrorGauges() {
        nxrt::gauge_register("nvn.mirror.bytes", [] { return g_st_live_bytes.load(std::memory_order_relaxed); });
        nxrt::gauge_register("nvn.mirror.copied_mb", [] { return g_st_copied.load(std::memory_order_relaxed) >> 20; });
        nxrt::gauge_register("nvn.mirror.dev_binds", [] { return g_st_dev_binds.load(std::memory_order_relaxed); });
        nxrt::gauge_register("nvn.mirror.host_binds", [] { return g_st_host_binds.load(std::memory_order_relaxed); });
        nxrt::gauge_register("nvn.mirror.hot_pages", [] { return g_st_hot.load(std::memory_order_relaxed); });
        // the hitch log (nxrt/gauge.h): growth during a slow frame
        nxrt::hitch_add_counter("pool_mirror_copied_kb", []() -> uint64_t { return static_cast<uint64_t>(g_st_copied.load(std::memory_order_relaxed)) >> 10; });
        nxrt::hitch_add_counter("write_faults", []() -> uint64_t { return mem::ww::faults(); });
        nxrt::hitch_add_counter("mirror_arms_deferred", []() -> uint64_t { return g_st_arm_deferred.load(std::memory_order_relaxed); });
        nxrt::hitch_add_counter("pool_mirror_chunks_mb", []() -> uint64_t { return g_st_chunk_bytes_made.load(std::memory_order_relaxed) >> 20; });
        nxrt::hitch_add_counter("pools_imported", []() -> uint64_t { Counters* c = counters_if(); return c ? c->pools_imported.load(std::memory_order_relaxed) : 0; });
    }
    ~MirrorGauges() {
        for (const char* n : {"nvn.mirror.bytes", "nvn.mirror.copied_mb", "nvn.mirror.dev_binds", "nvn.mirror.host_binds", "nvn.mirror.hot_pages"}) nxrt::gauge_unregister(n);
    }
};
MirrorGauges g_mirror_gauges;

}  // namespace

uint64_t device_vram_cached() {
    const uint64_t cached = g_device_vram.load(std::memory_order_relaxed);
    if (cached) return cached;
    return device_vram_bytes_now();
}

void out_unregister(Mirror* m);
void out_retire();
void out_log();

bool mirror_enabled() { return mirror_mode() != MirrorMode::Off; }

// 12 MiB tail overlap: 4K NV12 video frames (3840x2160x1.5 = 12,441,600 B = 0xBDD800, bound as a read-only fragment SSBO)
// cross 32 MiB granules by up to 11.87 MiB and must stay inside one mirror chunk instead of escaping to disjoint host chunks.

// File-local: both callers below want the same number, and it is the one thing that must not drift
// between the bounds the plan checks and the bounds the copy is actually laid out with.
static uint64_t mirror_capture_overlap() { return mirror_capture_on() ? std::max(kMirrorCaptureOverlap, import_overlap()) : 0; }

void mirror_chunk_bounds(const Mirror& m, size_t ci, uint64_t* lo, uint64_t* hi) {
    bind_chunk_bounds(ci, granule_bytes(), m.pool_bytes, mirror_capture_overlap(), lo, hi);
}

// A chunk can extend past the start of one or more later chunks. Visit only
// resident copies containing bytes of [lo, hi), including all those tails.
template<class Visit>
void visit_mirror_chunks(const Mirror& m, uint64_t lo, uint64_t hi, Visit visit) {
    if (lo >= hi) return;
    const uint64_t granule = granule_bytes(), overlap = mirror_capture_overlap();
    const size_t first = (lo - std::min(lo, overlap)) / granule;
    const size_t end = std::min<uint64_t>(m.chunks.size(), (hi - 1) / granule + 1);
    for (size_t ci = first; ci < end; ++ci) {
        if (!m.chunks[ci].buffer) continue;
        uint64_t chunk_lo, chunk_hi;
        bind_chunk_bounds(ci, granule, m.pool_bytes, overlap, &chunk_lo, &chunk_hi);
        if (chunk_hi > lo) visit(m.chunks[ci].buffer, chunk_lo, chunk_hi);
    }
}

bool mirror_has_any_chunk(const Mirror& m) {
    for (const gfx::Buffer& c : m.chunks)
        if (c.buffer) return true;
    return false;
}

// The chunk of the copy that holds page `page`, made now if it is not yet (null: over the budget or out of video memory).
VkBuffer mirror_chunk(Mirror& m, uint64_t page) {
    const size_t ci = static_cast<size_t>(page * kPageBytes / granule_bytes());
    if (ci >= m.chunks.size()) return VK_NULL_HANDLE;
    gfx::Buffer& c = m.chunks[ci];
    if (c.buffer) return c.buffer;
    const uint64_t budget = mirror_cap_bytes();
    uint64_t c_lo = 0, c_hi = 0;
    mirror_chunk_bounds(m, ci, &c_lo, &c_hi);
    const uint64_t bytes = c_hi - c_lo;
    bool use_host = false;
    if (g_mirror_bytes + bytes > budget) {
        if (!mirror_capture_on()) {
            static bool logged = false;
            if (!logged) { logged = true; NXLOG_I(kTag, "pool copies: the budget is used up (%llu MiB): further chunks stay in the pools", static_cast<unsigned long long>(g_mirror_bytes >> 20)); }
            return VK_NULL_HANDLE;
        }
        use_host = true;
    }
    // texel buffer and transfer source usage: compute dispatches bind the copy directly as storage and texel buffers, and their results go
    // back to the pool from it (nvn_replay.cpp, compute shadows)
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    const gfx::MemoryUse mem_use = use_host ? gfx::MemoryUse::Upload : gfx::MemoryUse::GpuOnly;
    if (device().create_buffer(bytes, usage, mem_use, &c, "nvn pool mirror") != VK_SUCCESS) {
        if (!use_host && mirror_capture_on() && device().create_buffer(bytes, usage, gfx::MemoryUse::Upload, &c, "nvn pool mirror (host)") == VK_SUCCESS) {
            use_host = true;
        } else {
            c = gfx::Buffer{};
            static bool logged = false;
            if (!logged) { logged = true; NXLOG_W(kTag, "a device-local chunk of %llu MiB could not be made: those pages stay in the pool", static_cast<unsigned long long>(bytes >> 20)); }
            return VK_NULL_HANDLE;
        }
    }
    if (ci < m.chunk_host.size()) m.chunk_host[ci] = use_host ? 1 : 0;
    if (mirror_capture_on()) {
        // Invalidate any pages in [c_lo, c_hi) that were already validated in a neighboring overlapping chunk so cap_ensure populates this chunk too.
        const uint64_t p0 = c_lo / kPageBytes, p1 = std::min<uint64_t>(c_hi / kPageBytes, m.npages);
        if (p1 > p0) mem::ww::invalidate(m.ww, p0, p1 - p0);
    }
    if (!use_host) {
        g_mirror_bytes += bytes;
        g_st_chunk_bytes_made.fetch_add(bytes, std::memory_order_relaxed);
        g_st_live_bytes.store(static_cast<int64_t>(g_mirror_bytes), std::memory_order_relaxed);
    }
    return c.buffer;
}

// The pool import the copies of mirror chunk `page` belongs to read from (imported now if it is not yet), and in *base the pool offset of its
// byte 0. A mirror chunk lies wholly in one import chunk: import strides are multiples of granule_bytes(). Null: the pool part cannot be imported.
VkBuffer mirror_src(Mirror& m, uint64_t page, uint64_t* base) {
    const PoolChunk* c = pool_chunk(m.pg, page * kPageBytes / m.pg->stride);
    if (!c || c->staged) return VK_NULL_HANDLE;
    *base = c->off;
    return c->buffer;
}

// ---- [nvn] mirror_capture: every GPU access to a mirrored pool goes through its copy --------------------------------------------------
// The model of the Switch 1 recomp of this game (github.com/AksharDP/xc2-recomp, MIT, runtime/vk_memory.c "VRAM mirror of buffer-bound
// pools"). The game rewrites per-frame data (vertices, uniforms, storage) with no fence while the GPU may still run a frame that reads it;
// any GPU read of the pool's live bytes can see the next frame's data (flashes, flicker). With the capture on:
// - a mirrored pool's copy is one buffer for the whole pool (no binding spans two chunks);
// - every read and write binding of a mirrored pool uses the copy; a page's first use arms its write tracking, reads its bytes and copies
//   them into the copy in the part's prologue;
// - the pages the CPU wrote since are found at the start of each submission (the write-watch poll, pages stay tracked) and copied into the
//   copy before anything of that submission runs: from then on the GPU reads the bytes of that moment, whatever the CPU writes later;
// - what the GPU writes into the copy goes back to the pool at the end of its submission (exact bound ranges), and the captures leave out
//   the bytes of such write-backs still in flight (the copy has the newer bytes there).
bool mirror_capture_on() {
    static const bool on = [] {
        // auto (XC2 NS2's default, xc2_boot.cpp): on when the copies' budget can hold whole-pool copies (kCaptureMinBudget), else off
        const std::string s = config_get_str("nvn", "mirror_capture", "0");
        const bool is_auto = s == "auto";
        const uint64_t budget = is_auto ? mirror_cap_bytes() : 0;
        const bool v = is_auto ? budget >= kCaptureMinBudget : config_get_bool("nvn", "mirror_capture", false);
        if (v) mem::ww::set_capture_owns_vamm(true);
        if (is_auto)
            NXLOG_I(kTag, "mirror_capture: %s (auto: the copies may take %llu MiB, %llu needed)", v ? "on" : "off",
                    static_cast<unsigned long long>(budget >> 20), static_cast<unsigned long long>(kCaptureMinBudget >> 20));
        // Lowering kCaptureMinBudget to 1536 MiB lets 8 GB NVIDIA cards (~1989 MiB quarter-VRAM budget) enable capture by default;
        // 4060 Laptop testing (2026-11-22) passed all cutscenes with capture on and no OOM.
        if (is_auto && !v)
            NXLOG_W(kTag, "mirror_capture: off - this device offers %llu MiB and the copies need %llu, so the flicker fix is not active;"
                          " [nvn] mirror_capture = 1 forces it (it may then run out of memory)",
                    static_cast<unsigned long long>(budget >> 20), static_cast<unsigned long long>(kCaptureMinBudget >> 20));
        else
            NXLOG_I(kTag, "mirror_capture: %s", v ? "on (every GPU access to a mirrored pool goes through its copy)" : "off");
        return v;
    }();
    return on;
}

namespace {
struct CapWrite { Mirror* m; uint64_t lo, hi, serial; };     // pool offsets [lo, hi) the GPU writes in the copy
std::vector<CapWrite> g_cap_wr;          // render thread: writes not known to be complete (their write-back may not have run)
std::vector<CapWrite> g_cap_wb;          // render thread: the submission's writes, copied back to the pool at its end
VkCommandBuffer g_cap_pc = VK_NULL_HANDLE;   // the prologue the last first-use copy went into
enum CapEsc { kEscNoPool, kEscBig, kEscNoMirror, kEscNoChunk, kEscUntracked, kEscNoFrame, kEscUpload, kEscCount };
int64_t g_cap_esc[kEscCount] = {};       // render thread: bindings served from the pool's live bytes, by reason
int64_t g_cap_pool_writes = 0;
int64_t g_cap_again = 0;
std::atomic<int64_t> g_cap_take_ns{0}, g_cap_take_poll_ns{0}, g_cap_take_copy_ns{0}, g_cap_take_n{0}, g_cap_take_bytes{0};   // game thread (mirror_capture_take)
int64_t g_cap_apply_ns = 0, g_cap_ensure_ns = 0;                                // render thread                 // render thread: first-use bytes of pages that had been in the copy before          // render thread: GPU writes into a mirrored pool that did not go through the copy
int64_t g_cap_binds = 0, g_cap_wbinds = 0, g_cap_first = 0, g_cap_poll = 0, g_cap_excl = 0, g_cap_wbb = 0, g_cap_wbn = 0, g_cap_vb_subpage_wb = 0;

void cap_log() {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    last = now;
    NXLOG_I(kTag, "mirror_capture, last 10 s: binds %lld (writes %lld); first-use copies %lld KiB; CPU writes captured %lld KiB, in-flight GPU bytes left out %lld KiB; "
            "written back %lld KiB in %lld ranges (vb-subpage %lld KiB); GPU writes to the pool itself %lld; LIVE reads (escapes): no pool %lld, >64 MiB %lld, no mirror %lld, no chunk %lld, untracked %lld, no frame %lld, no upload %lld",
            (long long)g_cap_binds, (long long)g_cap_wbinds, (long long)(g_cap_first >> 10), (long long)(g_cap_poll >> 10), (long long)(g_cap_excl >> 10),
            (long long)(g_cap_wbb >> 10), (long long)g_cap_wbn, (long long)(g_cap_vb_subpage_wb >> 10), (long long)g_cap_pool_writes, (long long)g_cap_esc[0], (long long)g_cap_esc[1], (long long)g_cap_esc[2], (long long)g_cap_esc[3],
            (long long)g_cap_esc[4], (long long)g_cap_esc[5], (long long)g_cap_esc[6]);
    uint64_t forgot = 0, pollfail = 0;
    mem::ww::capture_stats(&forgot, &pollfail);
    NXLOG_I(kTag, "mirror_capture diag: first-use pages copied again %lld KiB (new %lld KiB); tracked pages dropped by Map/UnmapPhysicalMemory %llu KiB; "
            "write-watch queries failed %llu", (long long)(g_cap_again >> 10), (long long)((g_cap_first - g_cap_again) >> 10),
            (unsigned long long)(forgot * 4), (unsigned long long)pollfail);
    std::vector<Mirror*> top(g_mirrors.begin(), g_mirrors.end());
    std::sort(top.begin(), top.end(), [](const Mirror* a, const Mirror* b) { return a->st_copied > b->st_copied; });
    for (size_t i = 0; i < top.size() && i < 4 && top[i]->st_copied; ++i)
        NXLOG_I(kTag, "  pool %p (%llu KiB, flags 0x%x): copied again %lld KiB, new %lld KiB", static_cast<void*>(top[i]->pg->base),
                (unsigned long long)(top[i]->pool_bytes >> 10), top[i]->pool_flags, (long long)(top[i]->st_copied * 4), (long long)(top[i]->st_written * 4));
    for (Mirror* m : g_mirrors) m->st_copied = m->st_written = 0;
    const int64_t tn = g_cap_take_n.exchange(0), tns = g_cap_take_ns.exchange(0),
                  tpns = g_cap_take_poll_ns.exchange(0), tcns = g_cap_take_copy_ns.exchange(0),
                  tb = g_cap_take_bytes.exchange(0);
    NXLOG_I(kTag, "mirror_capture time, last 10 s: at submit (game thread) %lld captures, %.1f ms (%.3f ms each: poll %.3f + copy %.3f), %lld KiB; at replay start %.1f ms; first uses %.1f ms",
            (long long)tn, tns / 1e6, tn ? tns / 1e6 / tn : 0.0, tn ? tpns / 1e6 / tn : 0.0, tn ? tcns / 1e6 / tn : 0.0,
            (long long)(tb >> 10), g_cap_apply_ns / 1e6, g_cap_ensure_ns / 1e6);
    g_cap_apply_ns = g_cap_ensure_ns = 0;
    g_cap_again = 0;
    g_cap_pool_writes = 0;
    g_cap_binds = g_cap_wbinds = g_cap_first = g_cap_poll = g_cap_excl = g_cap_wbb = g_cap_wbn = g_cap_vb_subpage_wb = 0;
    for (int64_t& e : g_cap_esc) e = 0;
}

bool cap_arm_copy(Mirror& m, uint64_t first, uint64_t count, void* dst) {
#ifdef _WIN32
    if (!arm_timed(m.ww, first, count)) return false;
    std::memcpy(dst, m.pg->base + first * kPageBytes, count * kPageBytes);
    return true;
#else
    return mem::ww::arm_copy(m.ww, first, count, dst);
#endif
}

// Render thread: pages [first, last] of m current in the copy. Pages not tracked yet are armed first (a CPU write from then on is seen by
// the next poll). First copies go into the prologue. Refills follow earlier uses of those bytes.
bool cap_ensure_slow(Mirror& m, uint64_t first, uint64_t last);
bool cap_ensure(Mirror& m, uint64_t first, uint64_t last) {
    if (cap_valid(m, first, last - first + 1)) return true;
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = cap_ensure_slow(m, first, last);
    g_cap_ensure_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    return ok;
}
bool cap_ensure_slow(Mirror& m, uint64_t first, uint64_t last) {
    if (!g_cur_frame) { g_cap_esc[kEscNoFrame]++; return false; }
    const uint32_t now = presents_now();
    bool any_copied = false;
    uint64_t p = first;
    while (p <= last) {
        if (cap_valid(m, p, 1)) { ++p; continue; }
        uint64_t q = p + 1;
        while (q <= last && !cap_valid(m, q, 1)) ++q;
        if (mem::ww::page_banned(m.ww, p)) { g_cap_esc[kEscUntracked]++; break; }
        const uint64_t len = (q - p) * kPageBytes;
        UploadAlloc u = g_cur_frame->upload(len, 256);
        // A mapping change can rearm a page while this submission is being
        // recorded. A replacement copy in the prologue would also change
        // draws recorded before the remap. Refill such ranges in command order.
        bool refill = false;
        for (uint64_t i = p; i < q && !refill; ++i) refill = bit_get(m.used, i);
        const VkCommandBuffer pc = u && !refill ? g_cur_frame->prologue() : VK_NULL_HANDLE;
        if (!u || (!refill && !pc)) { mem::ww::invalidate(m.ww, p, q - p); g_cap_esc[kEscUpload]++; break; }
        if (!cap_arm_copy(m, p, q - p, u.ptr)) { g_cap_esc[kEscUntracked]++; break; }
        if (pc && pc != g_cap_pc) { memory_barrier(pc); g_cap_pc = pc; }   // earlier work on the copy (previous parts) first
        const uint64_t copy_lo = p * kPageBytes, copy_hi = q * kPageBytes;
        visit_mirror_chunks(m, copy_lo, copy_hi, [&](VkBuffer dst, uint64_t c_lo, uint64_t c_hi) {
            const uint64_t sub_lo = std::max(copy_lo, c_lo), sub_hi = std::min(copy_hi, c_hi);
            const VkBufferCopy c{u.offset + (sub_lo - copy_lo), sub_lo - c_lo, sub_hi - sub_lo};
            if (refill) replay_copy_alias(*g_cur_frame, u.buffer, dst, c);
            else vkCmdCopyBuffer(pc, u.buffer, dst, 1, &c);
        });
        any_copied |= pc != VK_NULL_HANDLE;
        g_cap_first += static_cast<int64_t>(len);
        for (uint64_t i = p; i < q; ++i) {   // diag: [nvn] mirror_capture reuses `used` as "was in the copy once", st_* as page counts
            m.copied_at[i] = now ? now : 1;
            m.gpu_wr[i] = 0;
            if (bit_get(m.used, i)) { g_cap_again += static_cast<int64_t>(kPageBytes); ++m.st_copied; }
            else { bit_put(m.used, i, true); ++m.st_written; }
        }
        p = q;
    }
    if (any_copied && g_cap_pc) memory_barrier(g_cap_pc);         // one barrier covering all copied runs before the part's commands
    return p > last;
}

bool cap_note_write(Mirror* m, uint64_t lo, uint64_t hi) {
    const uint64_t ser = current_serial();
    for (size_t i = g_cap_wb.size(), k = 0; i-- > 0 && k < 32; ++k)   // draws bind the same ranges again and again
        if (g_cap_wb[i].m == m && g_cap_wb[i].lo <= lo && g_cap_wb[i].hi >= hi) return false;
    g_cap_wb.push_back({m, lo, hi, ser});
    g_cap_wr.push_back({m, lo, hi, ser});
    return true;
}

// [nvn] mirror_gfx_subpage (default on): when [nvn] mirror_gfx_storage_writeback = 0 (XC2 NS2 default), graphics-stage
// SSBO writes stay in the device-local mirror without host write-back to avoid 47 MB/s write-back and CPU+GPU races on
// ~300 KiB particle buffers (4b4ac1c47435416a). However, pure-GPU facial morph vertex buffers (e.g. Mythra's 59,904 B VB)
// share their unaligned < 4 KiB head/tail pages with neighbouring per-frame CPU UBOs: CPU writes to those UBOs dirty the
// whole 4 KiB page and capture overwrites the morph vertices with stale rest-pose host memory.
// Rather than skipping capture via memcmp (which breaks CPU same-value resets such as movie draw-once gate 1c5c6103b8077dba
// resetting 16 B from 100000.0f back to 0.0f), track live per-vertex VB ranges (kReadVertex, divisor == 0) on the render thread
// and emit normal write-back + in-flight exclusion (cap_note_write) ONLY for the unaligned < 4 KiB head/tail boundary sub-pages
// of graphics-written SSBOs that overlap a live per-vertex VB and have no actively CPU-written interior full pages.
// Excluding instanced streams (kReadVertexInst, divisor > 0) and active CPU-written interior pages keeps CPU+GPU particle
// buffers (4b4ac1c47435416a, bound as instanced billboard VBs in Fonsett sky clouds) out of write-back.
struct PendingGfxSub { Mirror* m; uint64_t cap_id, lo, hi; };
uint64_t g_sub_gfx_ser = 0;
std::vector<PendingGfxSub> g_sub_gfx_partials;   // render thread: current submission's partial SSBO boundaries not yet matched to a VB
constexpr uint64_t kVbBucketShift = 20;          // 1 MiB buckets
constexpr uint64_t kVbMaxBytes = 16ull << 20;    // ignore whole-pool / huge VB binds
constexpr uint64_t kVbStaleSerials = 512;        // ~8 s at 60 fps
constexpr uint32_t kSubpageInteriorCpuWindow = 8; // presents: skip write-back if any interior full page was CPU-written recently

bool gfx_subpage_enabled() {
    static const bool on = nxrt::config_get_bool("nvn", "mirror_gfx_subpage", true);
    return on;
}

void cap_note_vb(Mirror* m, uint64_t lo, uint64_t hi) {
    if (lo >= hi || (hi - lo) > kVbMaxBytes) return;
    struct SeenKey { uint64_t cap_id, lo, hi; };
    static uint64_t seen_ser = 0;
    static std::vector<SeenKey> seen;
    const uint64_t ser = current_serial();
    if (ser != seen_ser) { seen_ser = ser; seen.clear(); }
    for (const SeenKey& k : seen)
        if (k.cap_id == m->cap_id && k.lo == lo && k.hi == hi) return;
    seen.push_back({m->cap_id, lo, hi});

    const uint64_t b_first = lo >> kVbBucketShift, b_last = (hi - 1) >> kVbBucketShift;
    const uint64_t cutoff = ser > kVbStaleSerials ? ser - kVbStaleSerials : 0;
    for (uint64_t b = b_first; b <= b_last; ++b) {
        auto& vec = m->vb_by_mb[b];
        if (cutoff) {
            vec.erase(std::remove_if(vec.begin(), vec.end(),
                [cutoff](const VbRange& r) { return r.last_seen < cutoff; }), vec.end());
        }
        bool covered = false;
        for (VbRange& r : vec) {
            if (r.lo <= lo && r.hi >= hi) { r.last_seen = ser; covered = true; break; }
            if (r.lo == lo && r.hi < hi) { r.hi = hi; r.last_seen = ser; covered = true; break; }
        }
        if (!covered) vec.push_back({lo, hi, ser});
    }

    // Frame-1 ordering: if a morph SSBO already ran earlier in this submission before this VB draw, schedule its
    // boundary sub-page write-back now so even the first frame is written back cleanly.
    if (g_sub_gfx_ser == ser && !g_sub_gfx_partials.empty()) {
        for (size_t i = 0; i < g_sub_gfx_partials.size();) {
            const PendingGfxSub& p = g_sub_gfx_partials[i];
            if (p.m == m && p.cap_id == m->cap_id && lo < p.hi && p.lo < hi) {
                if (cap_note_write(m, p.lo, p.hi))
                    g_cap_vb_subpage_wb += static_cast<int64_t>(p.hi - p.lo);
                g_sub_gfx_partials.erase(g_sub_gfx_partials.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
}

bool vb_overlaps(Mirror& m, uint64_t sub_lo, uint64_t sub_hi, uint64_t ser) {
    auto it = m.vb_by_mb.find(sub_lo >> kVbBucketShift);
    if (it == m.vb_by_mb.end()) return false;
    auto& vec = it->second;
    const uint64_t cutoff = ser > kVbStaleSerials ? ser - kVbStaleSerials : 0;
    bool hit = false;
    for (size_t i = 0; i < vec.size();) {
        if (cutoff && vec[i].last_seen < cutoff) {
            vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
            continue;
        }
        if (vec[i].lo < sub_hi && sub_lo < vec[i].hi) hit = true;
        ++i;
    }
    if (vec.empty()) m.vb_by_mb.erase(it);
    return hit;
}

void cap_note_gfx_vb_subpage(Mirror* m, uint64_t lo, uint64_t hi) {
    if (lo >= hi) return;
    const uint64_t p_first = lo / kPageBytes, p_last = (hi - 1) / kPageBytes;
    const bool head_partial = (lo % kPageBytes != 0) || (p_first == p_last && (hi - lo) < kPageBytes);
    const bool tail_partial = (p_last > p_first) && (hi % kPageBytes != 0);
    if (!head_partial && !tail_partial) return;

    struct SeenKey { uint64_t cap_id, lo, hi; };
    static uint64_t seen_ser = 0;
    static std::vector<SeenKey> seen;
    const uint64_t ser = current_serial();
    if (ser != seen_ser) { seen_ser = ser; seen.clear(); }
    for (const SeenKey& k : seen)
        if (k.cap_id == m->cap_id && k.lo == lo && k.hi == hi) return;
    seen.push_back({m->cap_id, lo, hi});

    // Skip CPU+GPU hybrid buffers whose interior full pages are actively written by the CPU (e.g. particle spawn rings).
    if (p_last >= p_first + 2) {
        const uint32_t now = presents_now();
        const uint32_t cpu_stamp = now ? now : 1;
        for (uint64_t p = p_first + 1; p < p_last; ++p) {
            const uint32_t w = m->cpu_wr_at[static_cast<size_t>(p)];
            if (w != 0 && cpu_stamp >= w && cpu_stamp - w <= kSubpageInteriorCpuWindow) return;
        }
    }

    if (g_sub_gfx_ser != ser) { g_sub_gfx_ser = ser; g_sub_gfx_partials.clear(); }

    auto handle_sub = [&](uint64_t sub_lo, uint64_t sub_hi) {
        if (sub_lo >= sub_hi || (sub_hi - sub_lo) >= kPageBytes) return;
        if (vb_overlaps(*m, sub_lo, sub_hi, ser)) {
            if (cap_note_write(m, sub_lo, sub_hi))
                g_cap_vb_subpage_wb += static_cast<int64_t>(sub_hi - sub_lo);
        } else if (g_sub_gfx_partials.size() < 256) {
            g_sub_gfx_partials.push_back({m, m->cap_id, sub_lo, sub_hi});
        }
    };
    if (p_first == p_last) {
        handle_sub(lo, hi);
    } else {
        if (lo % kPageBytes != 0) handle_sub(lo, (p_first + 1) * kPageBytes);
        if (hi % kPageBytes != 0) handle_sub(p_last * kPageBytes, hi);
    }
}
}  // namespace

BufRef mirror_capture_bind(uint64_t gpu_address, uint64_t size, bool write, bool gfx_no_wb, bool is_vertex) {
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const uint64_t req_size = size;
    BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff, /*need_import=*/false);
    if (!out.ok || !pg) { g_cap_esc[kEscNoPool]++; return resolve_in_pool(gpu_address, req_size, nullptr, nullptr, nullptr, true); }
    Mirror* m = mirror_for(pg, mp);
    // A pool without a copy reports no pages, so plan_bind() lands on NoMirror in the same place the
    // hand-written chain did: after the page cap, before the chunk lookup.
    VkBuffer cb = VK_NULL_HANDLE;
    const BindPlan plan = plan_bind(poff, size, out.avail, m ? m->pool_bytes : 0, m ? m->npages : 0, kPageBytes,
                                    granule_bytes(), mirror_capture_overlap(), kMaxBindPages,
                                    [&](uint64_t first) { cb = mirror_chunk(*m, first); return cb != VK_NULL_HANDLE; });
    if (!plan.ok()) {
        switch (plan.escape) {
            case BindEscape::NoPool: g_cap_esc[kEscNoPool]++; break;
            case BindEscape::NoMirror: g_cap_esc[kEscNoMirror]++; break;
            case BindEscape::NoChunk: g_cap_esc[kEscNoChunk]++; break;
            case BindEscape::TooBig: g_cap_esc[kEscBig]++; break;
            case BindEscape::None: break;
        }
        return resolve_in_pool(gpu_address, req_size, nullptr, nullptr, nullptr, true);
    }
    if (!cap_ensure(*m, plan.first_page, plan.last_page)) return resolve_in_pool(gpu_address, req_size, nullptr, nullptr, nullptr, true);
    const uint32_t now = presents_now();
    std::fill_n(m->capture_used_at.begin() + plan.first_page, plan.last_page - plan.first_page + 1, now ? now : 1);
    // A writable binding may leave the only current bytes on the GPU. Keep those
    // pages through write-back, or until destruction for bindings without write-back.
    if (write || gfx_no_wb) {
        const uint64_t serial = gfx_no_wb ? UINT64_MAX : current_serial();
        for (uint64_t p = plan.first_page; p <= plan.last_page; ++p) m->gpu_wr[p] = std::max(m->gpu_wr[p], serial);
    }
    ++g_cap_binds;
    const uint64_t end_off = std::min<uint64_t>(poff + plan.size, m->npages * kPageBytes);
    if (write) { ++g_cap_wbinds; cap_note_write(m, poff, end_off); }
    else if (gfx_no_wb && gfx_subpage_enabled()) { cap_note_gfx_vb_subpage(m, poff, end_off); }
    else if (is_vertex && gfx_subpage_enabled()) { cap_note_vb(m, poff, end_off); }
    out.buffer = cb;
    out.offset = plan.offset;
    out.avail = plan.avail;
    out.snapped = true;
    return out;
}

// do_write_memory (UpdateUniformBuffer, counters, events) wrote these bytes into the pool: the same into the copy, in queue order.
void mirror_capture_update(VkCommandBuffer cb, uint64_t gpu_address, const void* data, uint32_t size) {
    if (!mirror_capture_on() || !size) return;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff, /*need_import=*/false);
    if (!out.ok || !pg || pg->has_shadow || !pg->mirror) return;
    Mirror& m = *pg->mirror;
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    if (last >= m.npages || !cap_valid(m, first, last - first + 1)) return;   // not in the copy: its first use reads the pool
    const uint64_t serial = current_serial();
    for (uint64_t p = first; p <= last; ++p) m.gpu_wr[p] = std::max(m.gpu_wr[p], serial);
    const uint64_t end_off = poff + size;
    visit_mirror_chunks(m, poff, end_off, [&](VkBuffer dst, uint64_t c_lo, uint64_t c_hi) {
        const uint64_t begin = std::max(poff, c_lo), end = std::min(end_off, c_hi);
        vkCmdUpdateBuffer(cb, dst, begin - c_lo, end - begin, static_cast<const uint8_t*>(data) + (begin - poff));
    });
}

uint64_t mirror_capture_no_chunk_escapes() { return static_cast<uint64_t>(g_cap_esc[kEscNoChunk]); }

// ---- the capture itself ------------------------------------------------------------------------------------------------------------
// [nvn] mirror_capture_at = submit (default) | replay. submit: the game's submit call (its own thread, in queue order, before it can
// write the next frame) polls the write tracking and copies the written pages into host-visible arenas the submission owns; the replay
// copies them into the mirrors when it starts that submission. replay: both at the start of the submission on the render thread (only
// correct while the game waits for the replay, [nvn] present_ahead = 0).
namespace {
bool cap_at_submit() {
    static const bool on = config_get_str("nvn", "mirror_capture_at", "submit") != "replay";
    return on;
}
constexpr uint64_t kArenaBytes = 8ull << 20;
struct CapArena { gfx::Buffer buf; uint64_t used = 0; };
std::mutex g_arena_mu;
std::vector<CapArena*> g_arena_free;     // g_arena_mu: kArenaBytes arenas no submission uses any more
CapArena* arena_get(uint64_t need) {
    if (need <= kArenaBytes) {
        std::lock_guard<std::mutex> lk(g_arena_mu);
        if (!g_arena_free.empty()) { CapArena* a = g_arena_free.back(); g_arena_free.pop_back(); a->used = 0; return a; }
    }
    auto* a = new CapArena;
    const uint64_t size = std::max(need, kArenaBytes);
    if (device().create_buffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &a->buf, "nvn mirror capture") != VK_SUCCESS || !a->buf.mapped) {
        delete a;
        return nullptr;
    }
    return a;
}
void arena_put(CapArena* a) {
    if (a->buf.size == kArenaBytes && !device().device_lost()) {
        std::lock_guard<std::mutex> lk(g_arena_mu);
        if (g_arena_free.size() < 64) { g_arena_free.push_back(a); return; }
    }
    device().destroy_buffer(a->buf);
    delete a;
}
struct CapRun { Mirror* m; uint64_t id, lo, hi; CapArena* a; uint64_t src; };
struct MirrorCapture {
    uint64_t done = 0;                   // completed_serial() before the copies: GPU writes of later submissions are not in the bytes
    std::vector<CapArena*> arenas;
    std::vector<CapRun> runs;
    std::vector<std::pair<Mirror*, uint64_t>> lost;   // pages that did not fit: no longer current in the copy
    int64_t ns = 0;
    ~MirrorCapture() {
        for (CapArena* a : arenas) arena_put(a);
    }
};
std::shared_ptr<MirrorCapture> g_cap_next;   // render thread: the capture of the submission about to start (mirror_capture_set)
}  // namespace

std::shared_ptr<void> mirror_capture_take() {
    if (!mirror_capture_on() || !cap_at_submit() || device().device_lost()) return nullptr;
    NXFT_MIN("mirror.take", 500000);
    const auto t0 = std::chrono::steady_clock::now();
    auto cap = std::make_shared<MirrorCapture>();
    cap->done = completed_serial();
    static thread_local std::vector<uint64_t> pages;
    std::lock_guard<std::mutex> lk(g_cap_mu);
    CapArena* a = nullptr;
    int64_t poll_ns = 0, copy_ns = 0;
    for (Mirror* mp : g_mirrors) {
        Mirror& m = *mp;
        if (!m.ww || !mem::ww::region_is_vamm(m.ww)) continue;   // heap pools: the replay (their pages must be armed again)
        pages.clear();
        const auto tp0 = std::chrono::steady_clock::now();
        mem::ww::capture_poll(m.ww, pages);
        const auto tp1 = std::chrono::steady_clock::now();
        poll_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(tp1 - tp0).count();
        if (pages.empty()) continue;
        if (!std::is_sorted(pages.begin(), pages.end())) std::sort(pages.begin(), pages.end());
        for (size_t i = 0; i < pages.size();) {
            size_t j = i + 1;
            while (j < pages.size() && pages[j] == pages[j - 1] + 1) ++j;
            const uint64_t lo = pages[i] * kPageBytes, hi = (pages[j - 1] + 1) * kPageBytes, len = hi - lo;
            if (!a || a->used + len > a->buf.size) {
                a = arena_get(len);
                if (a) cap->arenas.push_back(a);
            }
            if (!a) {
                for (size_t k = i; k < j; ++k) cap->lost.emplace_back(mp, pages[k]);
                i = j;
                continue;
            }
            std::memcpy(static_cast<uint8_t*>(a->buf.mapped) + a->used, m.pg->base + lo, static_cast<size_t>(len));
            cap->runs.push_back({mp, m.cap_id, lo, hi, a, a->used});
            a->used += (len + 255) & ~uint64_t{255};
            g_cap_take_bytes.fetch_add(static_cast<int64_t>(len), std::memory_order_relaxed);
            i = j;
        }
        copy_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tp1).count();
    }
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    g_cap_take_ns.fetch_add(ns, std::memory_order_relaxed);
    g_cap_take_poll_ns.fetch_add(poll_ns, std::memory_order_relaxed);
    g_cap_take_copy_ns.fetch_add(copy_ns, std::memory_order_relaxed);
    g_cap_take_n.fetch_add(1, std::memory_order_relaxed);
    return cap;
}

void mirror_capture_set(std::shared_ptr<void> cap) { g_cap_next = std::static_pointer_cast<MirrorCapture>(std::move(cap)); }

namespace {
bool mirror_alive(const Mirror* m, uint64_t id) {
    for (const Mirror* x : g_mirrors)
        if (x == m) return x->cap_id == id;
    return false;
}

// Dirty pages arrive in address order within each mirror. Keep successive
// disjoint ranges in a single copy command, including across upload runs.
struct CaptureUploads {
    VkCommandBuffer cb;
    VkBuffer src = VK_NULL_HANDLE, dst = VK_NULL_HANDLE;
    std::array<VkBufferCopy, 64> regions;
    uint32_t count = 0;
    bool started = false;

    void flush() {
        if (!count) return;
        if (!started) { transfer_pre_barrier(cb); started = true; }
        vkCmdCopyBuffer(cb, src, dst, count, regions.data());
        count = 0;
    }

    void add(VkBuffer from, VkBuffer to, VkBufferCopy copy) {
        if (count) {
            auto& prev = regions[count - 1];
            if (from == src && to == dst && prev.srcOffset + prev.size == copy.srcOffset &&
                prev.dstOffset + prev.size == copy.dstOffset) {
                prev.size += copy.size;
                return;
            }
            if (from != src || to != dst || copy.dstOffset < prev.dstOffset + prev.size || count == regions.size()) flush();
        }
        src = from;
        dst = to;
        regions[count++] = copy;
    }
};

// Records the copy of pool bytes [lo, hi) of m, at src of buf, into its copy chunks, without the bytes of GPU writes recorded after `done`.
void cap_put(CaptureUploads& uploads, Mirror& m, VkBuffer buf, uint64_t src, uint64_t lo, uint64_t hi,
             const std::vector<std::pair<uint64_t, uint64_t>>& excl) {
    static std::vector<std::pair<uint64_t, uint64_t>> spans;
    spans.clear();
    uint64_t a = lo;
    for (const auto& e : excl) {
        if (e.second <= a || e.first >= hi) continue;
        if (e.first > a) spans.emplace_back(a, e.first);
        g_cap_excl += static_cast<int64_t>(std::min(e.second, hi) - std::max(e.first, a));
        a = std::max(a, e.second);
        if (a >= hi) break;
    }
    if (a < hi) spans.emplace_back(a, hi);
    if (spans.empty()) return;
    // A complete CPU refill supersedes any older GPU-only contents. Partial
    // refills must retain the pages containing excluded GPU writes.
    for (const auto& [begin, end] : spans) {
        const auto first = (begin + kPageBytes - 1) / kPageBytes;
        const auto past = end / kPageBytes;
        if (first < past) std::fill(m.gpu_wr.begin() + first, m.gpu_wr.begin() + past, 0);
    }
    visit_mirror_chunks(m, lo, hi, [&](VkBuffer dst, uint64_t c_lo, uint64_t c_hi) {
        for (const auto& sp : spans) {
            const uint64_t sub_lo = std::max(sp.first, c_lo), sub_hi = std::min(sp.second, c_hi);
            if (sub_lo < sub_hi)
                uploads.add(buf, dst, {src + (sub_lo - lo), sub_lo - c_lo, sub_hi - sub_lo});
        }
    });
}

void excl_for(const Mirror* mp, uint64_t done, std::vector<std::pair<uint64_t, uint64_t>>& excl) {
    excl.clear();
    for (const CapWrite& w : g_cap_wr)
        if (w.m == mp && w.serial > done) excl.emplace_back(w.lo, w.hi);
    std::sort(excl.begin(), excl.end());
}
}  // namespace

// Start of a submission: the pages the CPU wrote (captured at its submit call, or polled now), copied into the copies before anything of it.
void mirror_capture_begin(Frame& f) {
    NXFT_MIN("mirror.capture", 1000000);
    const auto t0 = std::chrono::steady_clock::now();
    g_cap_pc = VK_NULL_HANDLE;
    std::shared_ptr<MirrorCapture> cap = std::move(g_cap_next);
    g_cap_next.reset();
    const uint64_t done_now = poll_completed();
    const uint64_t done = cap ? std::min(cap->done, done_now) : done_now;
    const uint32_t now_p = presents_now();
    const uint32_t cpu_stamp = now_p ? now_p : 1;
    const bool track_cpu_wr = gfx_subpage_enabled();
    static std::vector<uint64_t> pages;
    static std::vector<std::pair<uint64_t, uint64_t>> excl;
    CaptureUploads uploads{f.cb};
    if (cap) {
        const Mirror* last = nullptr;
        bool alive = false;
        for (const CapRun& r : cap->runs) {
            if (r.m != last) { last = r.m; alive = mirror_alive(r.m, r.id) && mirror_has_any_chunk(*r.m); if (alive) excl_for(r.m, cap->done, excl); }
            if (!alive) continue;
            const uint64_t p0 = r.lo / kPageBytes, p1 = std::min<uint64_t>((r.hi + kPageBytes - 1) / kPageBytes, r.m->npages);
            if (track_cpu_wr) std::fill_n(r.m->cpu_wr_at.begin() + p0, p1 - p0, cpu_stamp);
            // An earlier submission may have swept pages after this run was captured.
            for (uint64_t p = p0; p < p1;) {
                while (p < p1 && !r.m->copied_at[p]) ++p;
                const uint64_t first = p;
                while (p < p1 && r.m->copied_at[p]) ++p;
                if (first == p) break;
                const uint64_t lo = first * kPageBytes, hi = p * kPageBytes;
                cap_put(uploads, *r.m, r.a->buf.buffer, r.src + (lo - r.lo), lo, hi, excl);
                g_cap_poll += static_cast<int64_t>(hi - lo);
            }
        }
        for (const auto& l : cap->lost)
            if (mirror_alive(l.first, l.first->cap_id)) mem::ww::release_written(l.first->ww, l.second);
        if (!cap->arenas.empty()) {
            auto arenas = std::make_shared<std::vector<CapArena*>>(std::move(cap->arenas));
            defer_destroy([arenas] { for (CapArena* a : *arenas) arena_put(a); });
        }
    }
    g_cap_wr.erase(std::remove_if(g_cap_wr.begin(), g_cap_wr.end(), [done](const CapWrite& w) { return w.serial <= done; }), g_cap_wr.end());
    for (Mirror* mp : g_mirrors) {   // polled here: every pool without a submit-time capture, heap pools always
        Mirror& m = *mp;
        const bool vamm = mem::ww::region_is_vamm(m.ww);
        if (vamm && cap_at_submit()) continue;
        pages.clear();
        if (vamm) mem::ww::capture_poll(m.ww, pages);
        else mem::ww::take_written(m.ww, pages);
        if (pages.empty() || !mirror_has_any_chunk(m)) continue;
        std::sort(pages.begin(), pages.end());
        pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
        excl_for(mp, done_now, excl);
        // Keep scratch bounded even when a whole pool changes. Failed reads
        // split a run, so neither a hole nor an unmap drops readable neighbours.
        constexpr size_t batch_pages = 64;
        alignas(64) static uint8_t captured[batch_pages * kPageBytes];
        for (size_t i = 0; i < pages.size();) {
            const uint64_t first = pages[i];
            size_t count = 0;
            do {
                const uint64_t page = pages[i++];
                // release_written also reports intentional evictions. They stay cold until the next bind.
                if (!m.copied_at[page]) break;
                if (!vamm && !cap_arm_copy(m, page, 1, captured + count * kPageBytes)) break;
                ++count;
            } while (i < pages.size() && pages[i] == first + count && (vamm || count < batch_pages));
            if (!count) continue;
            const uint64_t lo = first * kPageBytes, bytes = count * kPageBytes;
            UploadAlloc u = f.upload(bytes, 256);
            if (!u) {
                for (uint64_t p = first; p < first + count; ++p) mem::ww::release_written(m.ww, p);
                continue;
            }
            std::memcpy(u.ptr, vamm ? m.pg->base + lo : captured, bytes);
            if (track_cpu_wr) std::fill_n(m.cpu_wr_at.begin() + first, count, cpu_stamp);
            g_cap_poll += static_cast<int64_t>(bytes);
            cap_put(uploads, m, u.buffer, u.offset, lo, lo + bytes, excl);
        }
    }
    uploads.flush();
    if (uploads.started) memory_barrier(f.cb);
    g_cap_apply_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

// End of a submission (no pass open): what its commands wrote into the copies goes back to the pools before its serial signals.
void mirror_capture_end(VkCommandBuffer cb) {
    if (g_cap_wb.empty()) return;
    std::sort(g_cap_wb.begin(), g_cap_wb.end(), [](const CapWrite& a, const CapWrite& b) { return a.m != b.m ? a.m < b.m : a.lo < b.lo; });
    memory_barrier(cb);
    static std::vector<VkBufferCopy> wb_batch;
    wb_batch.clear();
    VkBuffer cur_src = VK_NULL_HANDLE, cur_dst = VK_NULL_HANDLE;
    auto emit_batch = [&] {
        for (size_t off = 0; off < wb_batch.size(); off += 64) {
            const uint32_t take = static_cast<uint32_t>(std::min<size_t>(64, wb_batch.size() - off));
            vkCmdCopyBuffer(cb, cur_src, cur_dst, take, wb_batch.data() + off);
        }
        wb_batch.clear();
    };
    for (size_t i = 0; i < g_cap_wb.size();) {
        Mirror* m = g_cap_wb[i].m;
        auto flush = [&](uint64_t a, uint64_t b) {   // [a, b) of the pool, split at its mirror chunks and import chunks
            while (a < b) {
                const size_t ci = static_cast<size_t>(a / granule_bytes());
                if (ci >= m->chunks.size() || !m->chunks[ci].buffer) break;
                uint64_t c_lo = 0, c_hi = 0;
                mirror_chunk_bounds(*m, ci, &c_lo, &c_hi);
                if (a < c_lo || a >= c_hi) break;
                const PoolChunk* c = pool_chunk(m->pg, a / m->pg->stride);
                if (!c || !c->buffer || a < c->off || a >= c->off + c->size) break;
                const uint64_t e = std::min<uint64_t>({b, c_hi, c->off + c->size});
                const VkBuffer src = m->chunks[ci].buffer, dst = c->buffer;
                if (src != cur_src || dst != cur_dst) {
                    emit_batch();
                    cur_src = src;
                    cur_dst = dst;
                }
                if (m->pg->has_shadow) staged_note_write(*recording_frame(), m->pg, c, a, e);
                wb_batch.push_back(VkBufferCopy{a - c_lo, a - c->off, e - a});
                g_cap_wbb += static_cast<int64_t>(e - a);
                ++g_cap_wbn;
                a = e;
            }
        };
        uint64_t lo = g_cap_wb[i].lo, hi = g_cap_wb[i].hi;
        size_t j = i + 1;
        for (; j < g_cap_wb.size() && g_cap_wb[j].m == m; ++j) {
            if (g_cap_wb[j].lo <= hi) { hi = std::max(hi, g_cap_wb[j].hi); continue; }
            flush(lo, hi);
            lo = g_cap_wb[j].lo;
            hi = g_cap_wb[j].hi;
        }
        flush(lo, hi);
        i = j;
    }
    emit_batch();
    g_cap_wb.clear();
    memory_barrier(cb);
}

BufRef resolve_read(uint64_t gpu_address, uint64_t size, int use) {
    const bool capture = g_mirror_on && mirror_capture_on();
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    BufRef out = capture ? mirror_capture_bind(gpu_address, size, false, false, use == kReadVertex)
                         : resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    Frame* frame = recording_frame();
    if (use == kReadUniform && frame && frame->staged && !frame->staged->uploads.empty()) {
        auto& upload = frame->staged->uploads.back();
        if (upload.chunk->buffer == out.buffer && upload.lo - upload.chunk->off == out.offset)
            upload.hi = std::max(upload.hi, upload.lo + std::min(out.avail, uniform_binding_bytes(size)));
    }
    if (capture || !g_mirror_on) return out;
    if (!out.ok || !pg || !size) { g_use_skip[use % 3]++; g_skip_why[0]++; return out; }
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    if (last - first + 1 > kMaxBindPages) { g_use_skip[use % 3]++; g_skip_why[1]++; return out; }
    Mirror* m = mirror_for(pg, mp);
    if (!m || last >= m->npages) { g_use_skip[use % 3]++; g_skip_why[2]++; return out; }
    const uint64_t chunk_pages = granule_bytes() / kPageBytes;
    if (first / chunk_pages != last / chunk_pages) { g_use_skip[use % 3]++; g_skip_why[3]++; return out; }
    const VkBuffer cb = mirror_chunk(*m, first);
    if (!cb) { g_use_skip[use % 3]++; g_skip_why[4]++; return out; }
    if (range_valid(*m, first, last - first + 1) || (out_lazy() && new_servable(*m, first, last))) {
        out.buffer = cb;
        out.offset = poff - (first / chunk_pages) * granule_bytes();
        out.avail = std::min<uint64_t>(granule_bytes(), m->pool_bytes - (first / chunk_pages) * granule_bytes()) - out.offset;
        out.snapped = true;
        bit_set_range(m->used, first, last);
        ++g_sub_dev_binds;
        g_use_dev[use % 3]++;
        return out;
    }
    g_use_host[use % 3]++;
    bit_set_range(m->want, first, last);
    m->any_want = true;
    ++g_sub_host_binds;
    if (cpu_snapshot_on() && g_cur_frame && size <= kSnapMax) {   // the CPU's bytes now, not when the GPU gets to the draw
        const bool is_ubo = (use == kReadUniform);
        const uint64_t blk_sz = is_ubo ? kSnapBlockUbo : kSnapBlock;
        SnapMap& blk_map = is_ubo ? g_snap_ubo_blk : g_snap_blk;
        const uint64_t blk = poff & ~(blk_sz - 1);
        const bool fits_blk = (poff + size <= blk + blk_sz);
        const uint64_t bkey = fits_blk ? (reinterpret_cast<uint64_t>(m->pg->base) + blk) : 0;
        SnapBlkMru* mru_slot = nullptr;
        if (fits_blk) {
            const uint64_t bgen = blk_map.gen;
            mru_slot = is_ubo ? &g_snap_ubo_mru[(bkey >> 12) & (kSnapUboMruSlots - 1)]
                              : &g_snap_mru[(bkey >> 19) & (kSnapVbMruSlots - 1)];
            if (mru_slot->gen == bgen && mru_slot->bkey == bkey) {
                if (mru_slot->val.ok) {
                    g_st_snap_bind++;
                    const uint64_t d = poff - blk;
                    return BufRef{mru_slot->val.buffer, mru_slot->val.offset + d, mru_slot->val.avail - d, true, true};
                }
                goto snap_blk_failed;
            }
            if (const BufRef* bt = blk_map.find(bkey)) {
                *mru_slot = {bkey, *bt, bgen};
                if (bt->ok) {
                    g_st_snap_bind++;
                    const uint64_t d = poff - blk;
                    return BufRef{bt->buffer, bt->offset + d, bt->avail - d, true, true};
                }
                goto snap_blk_failed;
            }
        }
        snap_blk_failed:
        const uint64_t key = gpu_address ^ (size << 40);
        if (const BufRef* it = g_snap_cache.find(key)) { g_st_snap_bind++; return *it; }
        bool dynamic = false;   // only data the CPU rewrites can race; static data (not copied yet) is read in place
        const uint32_t now = presents_now();
        for (uint64_t p = first; p <= last && !dynamic; ++p)
            dynamic = m->hot_until[static_cast<size_t>(p)] > now || (m->cpu_wr_at[static_cast<size_t>(p)] && now - m->cpu_wr_at[static_cast<size_t>(p)] <= kSnapRecent);
        if (!dynamic) { g_st_snap_static++; return out; }
        // 4 KiB page for UBOs, 512 KiB block for dynamic VB/IB (larger VBs fall through to exact-size snapshot below)
        if (fits_blk && !blk_map.find(bkey)) {
            const uint64_t blen = std::min<uint64_t>(blk_sz, m->pg->size - blk);
            const uint64_t bf = blk / kPageBytes, bl = std::min<uint64_t>((blk + blen - 1) / kPageBytes, m->npages - 1);
            BufRef bref;
            if (gpu_wr_done(*m, bf, bl) && g_snap_used + blen <= kSnapBudget) {
                NXFT_MIN("snap.block", 1000000);
                UploadAlloc u = g_cur_frame->upload(blen, 256);
                if (u) {
                    std::memcpy(u.ptr, m->pg->base + blk, static_cast<size_t>(blen));
                    g_snap_used += blen;
                    if (is_ubo) g_st_snap_ubo_blocks++;
                    else g_st_snap_blocks++;
                    bref = BufRef{u.buffer, u.offset, blen, true, true};
                }
            }
            const BufRef& stored = blk_map.put(bkey, bref);   // a failed block (GPU writes in flight, budget) is not tried again this submission
            if (mru_slot) *mru_slot = {bkey, stored, blk_map.gen};
            if (stored.ok) {
                g_st_snap_bind++;
                const uint64_t d = poff - blk;
                return BufRef{stored.buffer, stored.offset + d, stored.avail - d, true, true};
            }
        }
        if (!gpu_wr_done(*m, first, last)) { g_st_snap_gpuwr++; return out; }
        if (g_snap_used + size > kSnapBudget) { g_st_snap_over++; return out; }
        UploadAlloc u = g_cur_frame->upload(size, 256);
        if (!u) return out;
        std::memcpy(u.ptr, m->pg->base + poff, static_cast<size_t>(size));
        g_snap_used += size;
        g_st_snap_bind++;
        BufRef sb{u.buffer, u.offset, size, true, true};
        g_snap_cache.put(key, sb);
        return sb;
    }
    return out;
}

MirrorSpan mirror_span(uint64_t gpu_address, uint64_t size) {
    MirrorSpan s;
    if (!g_mirror_on || !size) return s;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    if (!out.ok || !pg) return s;
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    if (last - first + 1 > kMaxBindPages) return s;
    Mirror* m = mirror_for(pg, mp);
    if (!m || last >= m->npages) return s;
    const uint64_t chunk_pages = granule_bytes() / kPageBytes;
    const size_t ci = static_cast<size_t>(first / chunk_pages);
    uint64_t c_lo = 0, c_hi = 0;
    mirror_chunk_bounds(*m, ci, &c_lo, &c_hi);
    if (poff < c_lo || poff + size > c_hi) return s;
    const VkBuffer cb = mirror_chunk(*m, first);
    if (!cb) return s;
    s.buf = cb;
    s.offset = poff - c_lo;
    s.valid = range_valid(*m, first, last - first + 1) || (out_lazy() && new_servable(*m, first, last));
    s.avail = c_hi - poff;
    return s;
}

void mirror_span_written(uint64_t gpu_address, uint64_t size) {
    if (!g_mirror_on || !size) return;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    if (!out.ok || !pg || pg->has_shadow || !pg->mirror) return;
    Mirror& m = *pg->mirror;
    const uint64_t first = (poff + kPageBytes - 1) / kPageBytes, end = (poff + size) / kPageBytes;   // pages wholly inside
    if (first >= end || end > m.npages) return;
    const uint32_t now = presents_now();
    for (uint64_t p = first; p < end; ++p)
        if (m.hot_until[static_cast<size_t>(p)] > now || mem::ww::page_banned(m.ww, p)) return;     // per-frame CPU data: leave it untracked
    if (!arm_in_budget() || !arm_timed(m.ww, first, end - first)) return;   // not armed: the pages stay invalid and are read from the pool
    for (uint64_t p = first; p < end; ++p) {
        m.copied_at[static_cast<size_t>(p)] = now ? now : 1;
        bit_put(m.want, p, false);
    }
}

bool mirror_fill(VkCommandBuffer cb, uint64_t gpu_address, uint64_t size, uint64_t* bytes) {
    if (bytes) *bytes = 0;
    if (!g_mirror_on || !size) return false;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef out = resolve_in_pool(gpu_address, size, &mp, &pg, &poff);
    if (!out.ok || !pg || pg->has_shadow || !pg->mirror) return false;
    Mirror& m = *pg->mirror;
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    const uint64_t chunk_pages = granule_bytes() / kPageBytes;
    if (last >= m.npages || last - first + 1 > kMaxBindPages || first / chunk_pages != last / chunk_pages) return false;
    const VkBuffer chunk = mirror_chunk(m, first);
    if (!chunk) return false;
    uint64_t src_base = 0;
    const VkBuffer src = mirror_src(m, first, &src_base);
    if (!src) return false;
    const uint32_t now = presents_now();
    for (uint64_t p = first; p <= last; ++p)      // per-frame CPU data (hot) or pages with another view (banned) stay in the pool
        if (!page_valid(m, p) && (m.hot_until[static_cast<size_t>(p)] > now || mem::ww::page_banned(m.ww, p))) return false;
    static std::vector<VkBufferCopy> copies;
    copies.clear();
    const uint64_t base = (first / chunk_pages) * granule_bytes();
    bool ok = true;
    for (uint64_t p = first; p <= last;) {
        if (page_valid(m, p) || new_get(m, p)) { ++p; continue; }
        uint64_t q = p + 1;
        while (q <= last && !page_valid(m, q) && !new_get(m, q)) ++q;
        if (arm_in_budget() && arm_timed(m.ww, p, q - p)) {   // valid from now until the CPU writes a page; the copy below reads the pool when it runs
            for (uint64_t i = p; i < q; ++i) {
                m.copied_at[static_cast<size_t>(i)] = now ? now : 1;
                bit_put(m.used, i, true);
                bit_put(m.want, i, false);
            }
            const uint64_t len = (q - p) * kPageBytes;
            UploadAlloc su;
            if (cpu_snapshot_on() && g_cur_frame && gpu_wr_done(m, p, q - 1) && g_snap_used + len <= kSnapBudget) su = g_cur_frame->upload(len, 256);
            if (su) {   // [nvn] mirror_cpu_snapshot: the CPU's bytes now (armed above, so a later write invalidates the page)
                std::memcpy(su.ptr, m.pg->base + p * kPageBytes, static_cast<size_t>(len));
                g_snap_used += len;
                g_st_snap_fill++;
                const VkBufferCopy c{su.offset, p * kPageBytes - base, len};
                vkCmdCopyBuffer(cb, su.buffer, chunk, 1, &c);
            } else {
                copies.push_back(VkBufferCopy{p * kPageBytes - src_base, p * kPageBytes - base, (q - p) * kPageBytes});
            }
            m.st_copied += static_cast<int64_t>(q - p);
            g_st_copied.fetch_add(static_cast<int64_t>((q - p) * kPageBytes), std::memory_order_relaxed);
            if (bytes) *bytes += (q - p) * kPageBytes;
        } else {
            ok = false;
        }
        p = q;
    }
    if (!copies.empty()) vkCmdCopyBuffer(cb, src, chunk, static_cast<uint32_t>(copies.size()), copies.data());
    return ok && (range_valid(m, first, last - first + 1) || new_servable(m, first, last));
}

bool note_gpu_write(uint64_t gpu_address, uint64_t size, int use) {
    Frame* frame = recording_frame();
    if (size && frame && (g_has_shadow_chunks || frame->staged)) {
        const PoolHit hit = pool_lookup(gpu_address);
        PoolGpu* pg = hit.pool ? hit.pool->gpu : nullptr;
        if (pg && pg->has_shadow) {
            const uint64_t lo = gpu_address - reinterpret_cast<uint64_t>(pg->base);
            const PoolChunk* c = pool_range(pg, lo, size);
            if (c && size <= c->off + c->size - lo) staged_note_write(*frame, pg, c, lo, lo + size, use == kWriteEvent || use == kWriteReport);
        }
    }
    if (g_mirrors.empty() || !size) return false;
    if (use == kWriteEvent || use == kWriteReport) use = kWriteUpdate;
    if (mirror_capture_on()) {
        if (use == kWriteUpdate) return false;   // do_write_memory writes the copy too (mirror_capture_update)
        g_cap_pool_writes++;
    }   // a GPU write that went to the pool, not the copy: its pages are copied again on next use
    const PoolHit hit = pool_lookup(gpu_address);
    if (!hit.pool || !hit.pool->gpu || !hit.pool->gpu->mirror) return false;
    PoolGpu* pg = hit.pool->gpu;
    Mirror& m = *pg->mirror;
    const uint64_t off = gpu_address - reinterpret_cast<uint64_t>(pg->base);
    if (off >= pg->size) return false;
    const uint64_t first = off / kPageBytes, last = std::min<uint64_t>((off + size - 1) / kPageBytes, m.npages - 1);
    g_wr_calls[use % 6]++;
    g_wr_pages[use % 6] += static_cast<int64_t>(last - first + 1);
    // word by word (page by page this was ~3.5 % of the render thread: draws note their storage buffers, MiBs each; notes/rt.md)
    const bool stale = mem::ww::any_valid(m.ww, first, last - first + 1);
    if (stale && !mirror_capture_on()) {
        // Pages repeatedly invalidated by GPU writes (e.g. per-frame skinning / dynamic storage outputs) cool off via the same
        // hot-page hold as CPU-written rings, instead of re-arming, barrier-flushing and copying hundreds of KiB every frame forever.
        const uint32_t now = presents_now();
        for (uint64_t p = first; p <= last;) {
            const uint64_t block = std::min<uint64_t>(64, last + 1 - p);
            if (!mem::ww::any_valid(m.ww, p, block)) { p += block; continue; }
            for (uint64_t q = p; q < p + block; ++q) {
                if (!page_valid(m, q)) continue;
                const size_t i = static_cast<size_t>(q);
                if (m.copied_at[i] == 0) continue;
                const bool soon = hot_used_on() && now - m.copied_at[i] <= kHotWindow;
                if (bit_get(m.used, q) && !soon) {
                    m.score[i] = 0;
                    m.backoff[i] = 0;
                    continue;
                }
                if (++m.score[i] >= kHotHits) {
                    if (m.hot_until[i] <= now) g_st_hot.fetch_add(1, std::memory_order_relaxed);
                    m.hot_until[i] = now + (kHotHold << m.backoff[i]);
                    if (m.backoff[i] < kHotMaxShift) ++m.backoff[i];
                    m.score[i] = 0;
                }
            }
            p += block;
        }
    }
    mem::ww::invalidate(m.ww, first, last - first + 1);
    {
        const uint64_t ser = current_serial();
        for (uint64_t p = first; p <= last; ++p) m.gpu_wr[static_cast<size_t>(p)] = ser;
    }
    for (uint64_t p = first; p <= last;) {
        const uint64_t lo = p & 63, hi = std::min<uint64_t>(64, lo + (last + 1 - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        m.want[static_cast<size_t>(p >> 6)] &= ~mask;
        p += hi - lo;
    }
    return stale;
}

void mirror_end_submit() {
    if (g_sub_dev_binds) { g_st_dev_binds.fetch_add(g_sub_dev_binds, std::memory_order_relaxed); g_sub_dev_binds = 0; }
    if (g_sub_host_binds) { g_st_host_binds.fetch_add(g_sub_host_binds, std::memory_order_relaxed); g_sub_host_binds = 0; }
    g_cur_frame = nullptr;
    g_snap_cache.clear();
    g_snap_blk.clear();
    g_snap_ubo_blk.clear();
}

void mirror_begin_submit(Frame& f, bool on) {
    NXFT_MIN("mirror.begin", 2000000);   // [prof] trace: only the submissions where the copies and the write-watch poll took 2 ms or more
    g_cur_frame = nullptr;
    g_mirror_on = on && mirror_mode() != MirrorMode::Off;
    out_retire();
    out_log();
    if (!g_mirror_on) {
        if (out_any()) out_flush(f.cb, 0, UINT64_MAX, kOutMirrorOff);   // draws of this submission read the pools: results go back first
        return;
    }
    const uint32_t now = presents_now();
    g_cur_frame = &f;
    g_snap_used = 0;
    g_snap_cache.clear();
    g_snap_blk.clear();
    g_snap_ubo_blk.clear();
    if (mirror_capture_on()) {
        mirror_capture_begin(f);
        log_summary(now); // count the validity bits after this submission has polled
        cap_log();
        sweep_stale_pages(now);
        return;
    }
    sweep_stale_pages(now);
    {
        static uint32_t last = 0;
        if (now - last >= 1200 && cpu_snapshot_on()) {
            last = now;
            NXLOG_I(kTag, "mirror_cpu_snapshot (512KiB-VB+4KiB-UBO): vb_blocks %lld, ubo_blocks %lld, fills %lld runs, binds %lld, static %lld, kept_gpu %lld, over_budget %lld, staging_overflows %llu",
                    (long long)g_st_snap_blocks, (long long)g_st_snap_ubo_blocks, (long long)g_st_snap_fill, (long long)g_st_snap_bind, (long long)g_st_snap_static, (long long)g_st_snap_gpuwr, (long long)g_st_snap_over,
                    static_cast<unsigned long long>(staging_overflow_count()));
        }
    }
    uint64_t budget = kCopyBudget;
    bool barrier_done = false;
    struct Staged { VkBuffer src; VkDeviceSize soff; VkBuffer dst; VkDeviceSize doff, len; };
    static std::vector<Staged> staged;
    staged.clear();
    g_arm_spent_ns = 0;          // the arming budget is per submission (mirror_fill and mirror_span_written during recording count too)
    for (Mirror* mp : g_mirrors) {
        Mirror& m = *mp;
        absorb_writes(m, now);
        if (!m.any_want) continue;
        if (!arm_in_budget()) continue;   // the wanted pages wait (any_want stays set)
        m.any_want = false;
        g_copy_tmp.clear();
        uint64_t p = 0;
        while (p < m.npages) {
            if (!m.want[static_cast<size_t>(p >> 6)]) { p = (p | 63) + 1; continue; }     // a word with nothing wanted
            if (!bit_get(m.want, p)) { ++p; continue; }
            if (!copyable(m, p, now)) { bit_put(m.want, p, false); ++p; continue; }     // valid already, hot or banned: the next draw asks again
            if (budget < kPageBytes) { m.any_want = true; break; }                      // the rest waits for the next submission
            if (!arm_in_budget()) { m.any_want = true; break; }                         // arming took its time for this submission: the same
            const uint64_t chunk_pages = granule_bytes() / kPageBytes;
            const uint64_t chunk_end = (p / chunk_pages + 1) * chunk_pages;
            uint64_t src_base = 0;
            if (!mirror_chunk(m, p) || !mirror_src(m, p, &src_base)) { bit_put(m.want, p, false); ++p; continue; }
            uint64_t q = p + 1;
            while (q < m.npages && q < chunk_end && copyable(m, q, now) && (q - p + 1) * kPageBytes <= budget) ++q;
            const bool armed = arm_timed(m.ww, p, q - p);
            for (uint64_t i = p; i < q; ++i) {
                bit_put(m.want, i, false);
                if (!armed) continue;
                m.copied_at[static_cast<size_t>(i)] = now ? now : 1;
                bit_put(m.used, i, false);
            }
            const uint64_t len = (q - p) * kPageBytes;
            UploadAlloc su;
            if (armed && cpu_snapshot_on() && gpu_wr_done(m, p, q - 1) && g_snap_used + len <= kSnapBudget) su = f.upload(len, 256);
            if (armed && su) {   // armed first, then read: a CPU write after the arm faults and invalidates the page again
                std::memcpy(su.ptr, m.pg->base + p * kPageBytes, static_cast<size_t>(len));
                g_snap_used += len;
                g_st_snap_fill++;
                const uint64_t base = (p / chunk_pages) * granule_bytes();
                staged.push_back(Staged{su.buffer, su.offset, m.chunks[static_cast<size_t>(p / chunk_pages)].buffer, p * kPageBytes - base, len});
                budget -= len;
                m.st_copied += static_cast<int64_t>(q - p);
                g_st_copied.fetch_add(static_cast<int64_t>(len), std::memory_order_relaxed);
            } else if (armed) {
                const uint64_t base = (p / chunk_pages) * granule_bytes();
                g_copy_tmp.push_back(VkBufferCopy{p * kPageBytes, p * kPageBytes - base, (q - p) * kPageBytes});
                budget -= (q - p) * kPageBytes;
                m.st_copied += static_cast<int64_t>(q - p);
                g_st_copied.fetch_add(static_cast<int64_t>((q - p) * kPageBytes), std::memory_order_relaxed);
            }
            p = q;
        }
        if (g_copy_tmp.empty()) continue;
        if (!barrier_done) {
            memory_barrier(f.cb);      // earlier GPU writes into the pools, and draws still reading the mirrors, come first
            barrier_done = true;
        }
        // the source is the pool's own buffer: the copy reads what the CPU and earlier GPU work left in the pages. The runs are in pool
        // order and never span two chunks: one copy command per chunk.
        for (size_t i = 0; i < g_copy_tmp.size();) {
            const size_t ci = static_cast<size_t>(g_copy_tmp[i].srcOffset / granule_bytes());
            size_t j = i + 1;
            while (j < g_copy_tmp.size() && g_copy_tmp[j].srcOffset / granule_bytes() == ci) ++j;
            uint64_t src_base = 0;
            const VkBuffer src = mirror_src(m, g_copy_tmp[i].srcOffset / kPageBytes, &src_base);   // imported when the run was made
            for (size_t k = i; k < j; ++k) g_copy_tmp[k].srcOffset -= src_base;
            if (src) vkCmdCopyBuffer(f.cb, src, m.chunks[ci].buffer, static_cast<uint32_t>(j - i), g_copy_tmp.data() + i);
            i = j;
        }
    }
    log_summary(now);
    if (!staged.empty()) {   // [nvn] mirror_cpu_snapshot: the runs read at replay
        if (!barrier_done) {
            memory_barrier(f.cb);
            barrier_done = true;
        }
        for (const Staged& st : staged) {
            const VkBufferCopy c{st.soff, st.doff, st.len};
            vkCmdCopyBuffer(f.cb, st.src, st.dst, 1, &c);
        }
    }
    if (barrier_done) {
        VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(f.cb, &di);
        if (gpass_on()) gpass_stamp(f, "mirror", 0);      // GPU pass profiler: the copies of this submission
    }
}

void mirror_destroy(PoolGpu* p) {
    Mirror* m = p->mirror;
    if (!m) return;
    p->mirror = nullptr;
    out_unregister(m);
    std::unique_lock<std::mutex> cap_lk(g_cap_mu);
    g_mirrors.erase(std::remove(g_mirrors.begin(), g_mirrors.end(), m), g_mirrors.end());
    if (m->ww) mem::ww::region_destroy(m->ww);
    m->ww = nullptr;
    cap_lk.unlock();
    const bool spread = !g_pool_shutting_down && active();
    for (size_t ci = 0; ci < m->chunks.size(); ++ci) {
        gfx::Buffer& c = m->chunks[ci];
        if (c.buffer) {
            forget_buffer_views(c.buffer);     // compute texel buffers bound to the copy
            if (ci >= m->chunk_host.size() || !m->chunk_host[ci])
                g_mirror_bytes -= std::min<uint64_t>(g_mirror_bytes, c.size);
            if (spread) {
                gfx::Buffer moved = c;
                c = gfx::Buffer{};
                defer_destroy([moved]() mutable { device().destroy_buffer(moved); });
            } else {
                device().destroy_buffer(c);
            }
        }
    }
    g_st_live_bytes.store(static_cast<int64_t>(g_mirror_bytes), std::memory_order_relaxed);
    delete m;
}


// ---- compute out: results of direct compute bindings held in the copy (nvn_gpu_internal.h) ---------------------------------------
// The copy-back of compute results to the pool streamed ~0.8 GB/s over PCIe, while most results are only read by later GPU work. With
// [nvn] compute_out_lazy (default on) a result stays in the copy after its submission: its pages are marked newer-in-the-copy (gpu_new)
// and guarded (PAGE_NOACCESS, mem::ww::guard). Draws bind the copy for them (resolve_read); a GPU reader of the pool gets them copied back
// first, in queue order (out_flush, called by the replay before such a command); the CPU's first touch of a guarded page faults, and the
// handler waits for the submission that wrote the result and copies it back on its own small submission (out_fetch, also called for
// nvnMemoryPool/BufferInvalidateMappedRange). A page the CPU read once (cpu_read) has its later results copied back at the end of their
// submission, as before, so a result the game reads every frame costs one wait, not one per frame.
namespace {

struct OutEntry {
    uint64_t addr = 0;
    VkDeviceSize size = 0;
    Mirror* m = nullptr;
    uint64_t first = 0, last = 0;       // pool pages it touches
    VkBuffer mbuf = VK_NULL_HANDLE;     // its place in the copy
    VkDeviceSize moff = 0;
    VkBuffer hbuf = VK_NULL_HANDLE;     // its place in the pool's own buffer
    VkDeviceSize hoff = 0;
    bool pending = false;               // written by the submission being recorded
    bool guarded = false;               // its pages are guarded
    uint64_t serial = 0;                // the submission whose result the copy holds (0: only the one being recorded)
    uint64_t flushed = 0;               // a copy-back is recorded in this submission: the guard goes when it completes
};

std::mutex g_out_mu;                    // g_out, g_out_mirrors; never held while touching guest memory
std::vector<OutEntry> g_out;
std::vector<Mirror*> g_out_mirrors;
std::atomic<size_t> g_out_n{0};
std::atomic<uint64_t> g_out_lo{UINT64_MAX}, g_out_hi{0};   // address bounds of the entries (render thread; a quick filter)
// Bumped (under g_out_mu, before it is released) by every function that adds, removes or re-flags entries: out_overlaps rebuilds its
// index when it moved (read without the lock).
std::atomic<uint64_t> g_out_gen{0};
struct OutChanged { ~OutChanged() { ++g_out_gen; } };
// out_add's growth of the live entries, by the generation it made (out_clear_since). Every other change of g_out keeps or drops live
// entries (copy-backs, retirement, fetches, the end of a submission), so a range clear at some generation stays clear until a range
// logged here after it overlaps it. Render thread (out_add's callers), under g_out_mu.
struct OutGrow { uint64_t gen, lo, hi; };
constexpr size_t kOutGrowLog = 256;
OutGrow g_out_grow[kOutGrowLog];
uint64_t g_out_grow_n = 0;
void out_grew(uint64_t addr, uint64_t size) {
    g_out_grow[g_out_grow_n++ % kOutGrowLog] = {g_out_gen.load(std::memory_order_relaxed), addr & ~(kPageBytes - 1),
                                                (addr + size + kPageBytes - 1) & ~(kPageBytes - 1)};
}

// statistics (bytes and counts; the 10 s line)
std::atomic<uint64_t> g_ob_end{0}, g_ob_gpu{0}, g_ob_fault{0}, g_ob_inval{0};
std::atomic<uint64_t> g_why_bytes[kOutWhyCount], g_why_n[kOutWhyCount];   // GPU-reader copy-backs by reason
std::atomic<uint64_t> g_on_fault{0}, g_on_inval{0}, g_on_deferred{0}, g_on_eager_read{0}, g_on_eager_noguard{0}, g_on_gpu_flush{0};

// A word (64 pages) at a time: page by page, one locked RMW each, it was ~6 % of the render thread in Dagsion crowds (out_add on every
// draw binding a storage buffer of hundreds of pages). A word already in the wanted state is left alone (no RMW, no cache-line write).
void bits_set(std::atomic<uint64_t>* bm, uint64_t first, uint64_t last, bool on) {
    if (first > last) return;
    for (uint64_t w = first >> 6, wl = last >> 6; w <= wl; ++w) {
        const uint64_t lo = w == (first >> 6) ? (first & 63) : 0, hi = w == wl ? (last & 63) : 63;
        const uint64_t mask = (hi == 63 ? ~uint64_t{0} : ((uint64_t{1} << (hi + 1)) - 1)) & ~((uint64_t{1} << lo) - 1);
        const uint64_t cur = bm[w].load(std::memory_order_acquire);
        if (on) {
            if ((cur & mask) != mask) bm[w].fetch_or(mask, std::memory_order_acq_rel);
        } else {
            if (cur & mask) bm[w].fetch_and(~mask, std::memory_order_acq_rel);
        }
    }
}
bool bits_any(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t last) {
    if (first > last) return false;
    for (uint64_t w = first >> 6, wl = last >> 6; w <= wl; ++w) {
        const uint64_t lo = w == (first >> 6) ? (first & 63) : 0, hi = w == wl ? (last & 63) : 63;
        const uint64_t mask = (hi == 63 ? ~uint64_t{0} : ((uint64_t{1} << (hi + 1)) - 1)) & ~((uint64_t{1} << lo) - 1);
        if (bm[w].load(std::memory_order_acquire) & mask) return true;
    }
    return false;
}

void out_register(Mirror* m) {
    std::lock_guard<std::mutex> lk(g_out_mu);
    g_out_mirrors.push_back(m);
    static std::once_flag once;
    std::call_once(once, [] { mem::ww::set_guard_handler([](uint64_t addr) { out_fetch(addr, kPageBytes, true); }); });
}

// every page current in the copy, or newer there (a GPU result) and armed: the CPU has not written it since. 64 pages at a time: page by page
// it was a third of the render thread in Dagsion (notes/pacing.md)
bool new_servable(const Mirror& m, uint64_t first, uint64_t last) {
    return mem::ww::all_valid_or_armed(m.ww, first, last - first + 1, m.gpu_new.get());
}

bool overlaps(const OutEntry& e, uint64_t lo, uint64_t hi) {      // page granular: [lo, hi) of addresses
    const uint64_t a0 = e.addr & ~(kPageBytes - 1), a1 = (e.addr + e.size + kPageBytes - 1) & ~(kPageBytes - 1);
    return a0 < hi && lo < a1;
}

// After entries of m covering [first, last] were removed or changed (lock held): pages no entry covers any more are not newer in the
// copy; pages no guarded entry covers lose their guard.
void settle(Mirror* m, uint64_t first, uint64_t last) {
    const uint64_t n = last - first + 1;
    std::vector<uint8_t> cov(static_cast<size_t>(n), 0);     // 1: some entry, 2: some guarded entry
    for (const OutEntry& e : g_out) {
        if (e.m != m || e.last < first || e.first > last) continue;
        const uint64_t a = std::max(e.first, first), b = std::min(e.last, last);
        for (uint64_t p = a; p <= b; ++p) cov[static_cast<size_t>(p - first)] |= static_cast<uint8_t>(1 | (e.guarded ? 2 : 0));
    }
    for (uint64_t p = first; p <= last;) {
        const uint8_t c = cov[static_cast<size_t>(p - first)];
        if (c & 2) { ++p; continue; }
        if (!(c & 1)) bits_set(m->gpu_new.get(), p, p, false);
        uint64_t q = p + 1;
        while (q <= last && !(cov[static_cast<size_t>(q - first)] & 2)) {
            if (!(cov[static_cast<size_t>(q - first)] & 1)) bits_set(m->gpu_new.get(), q, q, false);
            ++q;
        }
        mem::ww::unguard(m->ww, p, q - p);
        p = q;
    }
}

void recompute_bounds() {
    uint64_t lo = UINT64_MAX, hi = 0;
    for (const OutEntry& e : g_out) { lo = std::min(lo, e.addr); hi = std::max(hi, e.addr + e.size); }
    g_out_lo.store(lo, std::memory_order_relaxed);
    g_out_hi.store(hi, std::memory_order_relaxed);
    g_out_n.store(g_out.size(), std::memory_order_release);
}

void copy_barrier_in(VkCommandBuffer cb) { memory_barrier(cb); }   // the writes of the results (and anything earlier) before the copies

void copy_barrier_host(VkCommandBuffer cb) {                         // the copies before everything after, the host's reads included
    VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}

uint64_t record_copies(VkCommandBuffer cb, const std::vector<size_t>& idx) {
    if (idx.empty()) return 0;
    copy_barrier_in(cb);
    uint64_t bytes = 0;
    for (size_t i : idx) {
        const OutEntry& e = g_out[i];
        VkBufferCopy c = {e.moff, e.hoff, e.size};
        vkCmdCopyBuffer(cb, e.mbuf, e.hbuf, 1, &c);
        bytes += e.size;
    }
    copy_barrier_host(cb);
    return bytes;
}

// Removes the entries at idx (ascending or not) and settles their pages. Lock held.
void remove_entries(std::vector<size_t> idx) {
    if (idx.empty()) return;
    std::sort(idx.begin(), idx.end());
    struct Span { Mirror* m; uint64_t first, last; };
    std::vector<Span> spans;
    for (size_t k = idx.size(); k-- > 0;) {
        const OutEntry& e = g_out[idx[k]];
        spans.push_back({e.m, e.first, e.last});
        g_out.erase(g_out.begin() + static_cast<std::ptrdiff_t>(idx[k]));
    }
    for (const Span& s : spans) settle(s.m, s.first, s.last);
    recompute_bounds();
}

uint64_t page_size_kb(uint64_t bytes) { return bytes >> 10; }

}  // namespace

bool out_lazy() {
    static const bool on = config_get_bool("nvn", "compute_out_lazy", true);
    return on;
}

bool out_any() { return g_out_n.load(std::memory_order_acquire) != 0; }

uint64_t out_bytes_total() {
    return g_ob_end.load(std::memory_order_relaxed) + g_ob_gpu.load(std::memory_order_relaxed) + g_ob_fault.load(std::memory_order_relaxed) +
           g_ob_inval.load(std::memory_order_relaxed);
}

bool out_add(uint64_t addr, VkDeviceSize size, VkBuffer mbuf, VkDeviceSize moff, const BufRef& host) {
    if (!size || !host.ok) return false;
    const PoolHit hit = pool_lookup(addr);
    Mirror* m = hit.pool && hit.pool->gpu ? hit.pool->gpu->mirror : nullptr;
    std::lock_guard<std::mutex> lk(g_out_mu);
    // Entries are unique by (addr, size, m) (only this function adds them), so a remembered index that still matches is the entry the walk
    // would find. Draws add the same ranges again and again; the walk over ~160 entries was ~3 % of the render thread (notes/rt.md).
    static size_t recent[64];                                            // direct mapped by the range
    static bool recent_init = false;
    if (!recent_init) { std::fill(std::begin(recent), std::end(recent), SIZE_MAX); recent_init = true; }
    size_t& memo = recent[((addr >> 8) ^ (size * 0x9e3779b97f4a7c15ull >> 40)) % 64];
    auto again = [&](OutEntry& e) {
        if (e.flushed && !e.pending) { ++g_out_gen; out_grew(e.addr, e.size); }   // live again (out_overlaps); a result written again changes nothing there
        e.pending = true;
        e.mbuf = mbuf; e.moff = moff; e.hbuf = host.buffer; e.hoff = host.offset;
        if (m) bits_set(m->gpu_new.get(), e.first, e.last, true);        // a copy-back recorded earlier in this submission cleared them
        return true;
    };
    if (memo < g_out.size() && g_out[memo].addr == addr && g_out[memo].size == size && g_out[memo].m == m) return again(g_out[memo]);
    for (size_t i = 0; i < g_out.size(); ++i) {
        OutEntry& e = g_out[i];
        if (e.addr == addr && e.size == size && e.m == m) {
            memo = i;
            return again(e);
        }
    }
    OutEntry e;
    e.addr = addr; e.size = size; e.m = m;
    e.mbuf = mbuf; e.moff = moff; e.hbuf = host.buffer; e.hoff = host.offset;
    e.pending = true;
    if (m) {
        const uint64_t base = reinterpret_cast<uint64_t>(m->pg->base);
        e.first = (addr - base) / kPageBytes;
        e.last = std::min<uint64_t>((addr + size - 1 - base) / kPageBytes, m->npages - 1);
        bits_set(m->gpu_new.get(), e.first, e.last, true);
    }
    g_out.push_back(e);
    memo = g_out.size() - 1;
    ++g_out_gen;
    out_grew(addr, size);
    g_out_lo.store(std::min(g_out_lo.load(std::memory_order_relaxed), addr), std::memory_order_relaxed);
    g_out_hi.store(std::max(g_out_hi.load(std::memory_order_relaxed), addr + size), std::memory_order_relaxed);
    g_out_n.store(g_out.size(), std::memory_order_release);
    return false;
}

bool out_exact(uint64_t addr, VkDeviceSize size, VkBuffer* buf, VkDeviceSize* off) {
    if (!out_any()) return false;
    std::lock_guard<std::mutex> lk(g_out_mu);
    for (const OutEntry& e : g_out)
        if (e.addr == addr && e.size == size && e.mbuf) {
            // a copy-back recorded in this submission (flushed) leaves the copy as current as the pool: still the right place
            *buf = e.mbuf;
            *off = e.moff;
            return true;
        }
    return false;
}

bool out_overlaps(uint64_t addr, uint64_t size) {
    if (!out_any() || !size) return false;
    const uint64_t lo = addr & ~(kPageBytes - 1), hi = size >= UINT64_MAX - addr ? UINT64_MAX : (addr + size + kPageBytes - 1) & ~(kPageBytes - 1);
    if (hi <= (g_out_lo.load(std::memory_order_relaxed) & ~(kPageBytes - 1)) || lo >= g_out_hi.load(std::memory_order_relaxed) + kPageBytes) return false;
    // The live entries (not copied back, or written again) as page ranges sorted by start, with the running maximum of their ends: a binary
    // search instead of a walk over every held result for every buffer a draw binds (the walk was 15 % of the render thread in Dagsion
    // with about 160 results held, notes/pacing.md). Rebuilt when g_out_gen moved. The index is per thread and searched without the lock
    // (the lock on every query was ~3 % of the render thread, notes/perf.md); a change right after the check is the same as one right after
    // the lock was released.
    thread_local uint64_t gen = ~0ull;
    thread_local std::vector<uint64_t> a0, a1max;
    thread_local std::vector<std::pair<uint64_t, uint64_t>> iv;
    // The live pages hashed into 2^15 bits: a query of a few pages whose bits are all clear holds no result (the common answer; rt agent,
    // notes/rt.md). Empty when the live entries span too many pages to say anything.
    constexpr size_t kBloomWords = 512;
    constexpr uint64_t kBloomMaxPages = 8192;
    thread_local std::vector<uint64_t> bloom;
    auto bloom_bit = [](uint64_t page_addr) { return static_cast<size_t>(((page_addr >> 12) * 0x9e3779b97f4a7c15ull) >> 49); };
    if (gen != g_out_gen.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(g_out_mu);
        iv.clear();
        for (const OutEntry& e : g_out)
            if (!e.flushed || e.pending) iv.emplace_back(e.addr & ~(kPageBytes - 1), (e.addr + e.size + kPageBytes - 1) & ~(kPageBytes - 1));
        std::sort(iv.begin(), iv.end());
        a0.resize(iv.size());
        a1max.resize(iv.size());
        uint64_t m = 0;
        for (size_t i = 0; i < iv.size(); ++i) {
            a0[i] = iv[i].first;
            m = std::max(m, iv[i].second);
            a1max[i] = m;
        }
        bloom.assign(kBloomWords, 0);
        uint64_t pages = 0;
        for (const auto& r : iv) {
            pages += (r.second - r.first) / kPageBytes;
            if (pages > kBloomMaxPages) { bloom.clear(); break; }
            for (uint64_t pa = r.first; pa < r.second; pa += kPageBytes) {
                const size_t h = bloom_bit(pa);
                bloom[h >> 6] |= uint64_t{1} << (h & 63);
            }
        }
        gen = g_out_gen.load(std::memory_order_relaxed);
    }
    if (!bloom.empty() && hi - lo <= 16 * kPageBytes) {
        bool any = false;
        for (uint64_t pa = lo; pa < hi && !any; pa += kPageBytes) {
            const size_t h = bloom_bit(pa);
            any = (bloom[h >> 6] >> (h & 63)) & 1;
        }
        if (!any) return false;
    }
    const size_t k = static_cast<size_t>(std::lower_bound(a0.begin(), a0.end(), hi) - a0.begin());   // the entries that start below hi
    return k > 0 && a1max[k - 1] > lo;
}

uint64_t out_gen() { return g_out_gen.load(std::memory_order_acquire); }

bool out_clear_since(uint64_t addr, uint64_t size, uint64_t gen) {
    const uint64_t lo = addr & ~(kPageBytes - 1), hi = (addr + size + kPageBytes - 1) & ~(kPageBytes - 1);
    std::lock_guard<std::mutex> lk(g_out_mu);
    const uint64_t n = g_out_grow_n;
    for (uint64_t k = 0; k < n; ++k) {
        if (k >= kOutGrowLog) return false;                  // the log does not reach back that far
        const OutGrow& g = g_out_grow[(n - 1 - k) % kOutGrowLog];
        if (g.gen <= gen) return true;                       // every growth after `gen` was looked at
        if (g.lo < hi && lo < g.hi) return false;
    }
    return true;
}

bool out_servable(uint64_t addr, uint64_t size) {
    if (!out_lazy() || !g_mirror_on || !size) return false;
    MemoryPool* mp = nullptr;
    PoolGpu* pg = nullptr;
    uint64_t poff = 0;
    const BufRef r = resolve_in_pool(addr, size, &mp, &pg, &poff);
    if (!r.ok || !pg || !pg->mirror) return false;
    const Mirror& m = *pg->mirror;
    const uint64_t first = poff / kPageBytes, last = (poff + size - 1) / kPageBytes;
    const uint64_t chunk_pages = granule_bytes() / kPageBytes;
    if (last >= m.npages || last - first + 1 > kMaxBindPages || first / chunk_pages != last / chunk_pages) return false;
    if (!m.chunks[static_cast<size_t>(first / chunk_pages)].buffer) return false;
    return range_valid(m, first, last - first + 1) || new_servable(m, first, last);
}

uint64_t out_flush(VkCommandBuffer cb, uint64_t addr, uint64_t size, int why) {
    if (!out_any()) return 0;
    const uint64_t lo = size == UINT64_MAX ? 0 : addr & ~(kPageBytes - 1);
    const uint64_t hi = size == UINT64_MAX || size >= UINT64_MAX - addr ? UINT64_MAX : (addr + size + kPageBytes - 1) & ~(kPageBytes - 1);
    const uint64_t cur = current_serial();
    std::vector<std::pair<uint64_t, uint64_t>> rearm;     // results copied back in queue order: tracked again (mirror_span_written)
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        const OutChanged changed;
        std::vector<size_t> idx, gone;
        for (size_t i = 0; i < g_out.size(); ++i) {
            const OutEntry& e = g_out[i];
            if (e.flushed && !e.pending) continue;          // copied back already in this submission, nothing newer since
            if (overlaps(e, lo, hi)) idx.push_back(i);
        }
        if (idx.empty()) return 0;
        bytes = record_copies(cb, idx);
        for (size_t i : idx) {
            OutEntry& e = g_out[i];
            if (e.guarded) {                                // the CPU may still read old bytes until the copy has run: guarded until then;
                e.pending = false;                          // the copy stays as current as the pool for it (gpu_new kept until retired)
                e.flushed = cur;
            } else {
                rearm.emplace_back(e.addr, e.size);
                gone.push_back(i);
            }
        }
        remove_entries(gone);
    }
    for (const auto& r : rearm) mirror_span_written(r.first, r.second);
    (why == kOutSubmitEnd ? g_ob_end : g_ob_gpu).fetch_add(bytes, std::memory_order_relaxed);
    if (why != kOutSubmitEnd) g_on_gpu_flush.fetch_add(1, std::memory_order_relaxed);
    const int w = why >= 0 && why < kOutWhyCount ? why : kOutGpuReader;
    g_why_bytes[w].fetch_add(bytes, std::memory_order_relaxed);
    g_why_n[w].fetch_add(1, std::memory_order_relaxed);
    return bytes;
}

void out_end_submit(VkCommandBuffer cb, uint64_t serial) {
    if (!out_any()) return;
    std::vector<std::pair<uint64_t, uint64_t>> rearm;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        const OutChanged changed;
        std::vector<size_t> eager, gone;
        for (size_t i = 0; i < g_out.size(); ++i) {
            OutEntry& e = g_out[i];
            if (!e.pending) continue;
            bool hold = out_lazy() && e.m && e.m->ww;
            if (hold && bits_any(e.m->cpu_read.get(), e.first, e.last)) { hold = false; g_on_eager_read.fetch_add(1, std::memory_order_relaxed); }
            else if (hold && !e.guarded && !mem::ww::guard(e.m->ww, e.first, e.last - e.first + 1)) { hold = false; g_on_eager_noguard.fetch_add(1, std::memory_order_relaxed); }
            if (hold) {
                e.guarded = true;
                e.pending = false;
                e.serial = serial;
                e.flushed = 0;
                g_on_deferred.fetch_add(1, std::memory_order_relaxed);
            } else {
                eager.push_back(i);
            }
        }
        const uint64_t bytes = record_copies(cb, eager);
        g_ob_end.fetch_add(bytes, std::memory_order_relaxed);
        for (size_t i : eager) {
            OutEntry& e = g_out[i];
            e.pending = false;
            if (e.guarded) { e.flushed = serial; e.serial = serial; }   // guarded from before: the guard goes when this submission is done
            else { rearm.emplace_back(e.addr, e.size); gone.push_back(i); }
        }
        remove_entries(gone);
    }
    for (const auto& r : rearm) mirror_span_written(r.first, r.second);
}

void out_retire() {
    if (!out_any()) return;
    const uint64_t done = poll_completed();
    std::vector<std::pair<uint64_t, uint64_t>> rearm;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        const OutChanged changed;
        std::vector<size_t> gone;
        for (size_t i = 0; i < g_out.size(); ++i) {
            OutEntry& e = g_out[i];
            if (!e.flushed || e.pending || e.flushed > done) continue;
            e.guarded = false;
            rearm.emplace_back(e.addr, e.size);
            gone.push_back(i);
        }
        remove_entries(gone);
    }
    for (const auto& r : rearm) mirror_span_written(r.first, r.second);
}

void out_fetch(uint64_t addr, uint64_t size, bool by_fault) {
    if (!size || (!by_fault && !out_lazy())) return;
    const uint64_t lo = addr & ~(kPageBytes - 1), hi = (addr + size + kPageBytes - 1) & ~(kPageBytes - 1);
    std::unique_lock<std::mutex> lk(g_out_mu);
    const OutChanged changed;
    // later results in these pages go back at the end of their submission
    for (Mirror* m : g_out_mirrors) {
        const uint64_t base = reinterpret_cast<uint64_t>(m->pg->base), end = base + m->npages * kPageBytes;
        if (hi <= base || lo >= end) continue;
        bits_set(m->cpu_read.get(), (std::max(lo, base) - base) / kPageBytes, (std::min(hi, end) - 1 - base) / kPageBytes, true);
    }
    for (int waits = 0;; ) {
        // rebuilt after every wait: entries may have changed or gone while the lock was free
        std::vector<size_t> idx, copy;
        uint64_t need = 0;
        const bool rt = on_render_thread();
        const uint64_t cur = rt ? current_serial() : 0;
        for (size_t i = 0; i < g_out.size(); ++i) {
            const OutEntry& e = g_out[i];
            if (!overlaps(e, lo, hi) || !(e.guarded || e.serial)) continue;   // only in the submission being recorded: it goes back at its end
            idx.push_back(i);
            // a copy-back is recorded already (flushed): once that submission is done the pool is current, and later pool writes there
            // (a clear, a copy, an update) must not be overwritten with the held result. Only when this thread is the one recording it
            // (the render thread) can it not wait: then the result is copied now, before those later writes run.
            if (e.flushed && !e.pending && !(rt && e.flushed >= cur)) need = std::max(need, e.flushed);
            else { copy.push_back(i); need = std::max(need, e.serial); }
        }
        if (idx.empty()) return;
        if (need && !serial_done(need) && !(rt && need >= cur) && waits < 8) {
            lk.unlock();
            if (!wait_serial(need, 5ull * 1000 * 1000 * 1000)) NXLOG_W(kTag, "compute out: waited 5 s for submission %llu to read its result", static_cast<unsigned long long>(need));
            lk.lock();
            ++waits;
            continue;
        }
        uint64_t bytes = 0;
        if (!copy.empty()) device().submit_once([&](VkCommandBuffer cb) { bytes = record_copies(cb, copy); });
        (by_fault ? g_ob_fault : g_ob_inval).fetch_add(bytes, std::memory_order_relaxed);
        (by_fault ? g_on_fault : g_on_inval).fetch_add(1, std::memory_order_relaxed);
        std::vector<size_t> gone;
        struct Span { Mirror* m; uint64_t first, last; };
        std::vector<Span> spans;
        for (size_t i : idx) {
            OutEntry& e = g_out[i];
            if (e.pending) {                               // written again by the submission being recorded: it stays out, unguarded
                e.guarded = false;
                e.flushed = 0;
                e.serial = 0;
                if (e.m) spans.push_back({e.m, e.first, e.last});
            } else {
                gone.push_back(i);
            }
        }
        for (const Span& s : spans) settle(s.m, s.first, s.last);
        remove_entries(gone);
        return;
    }
}

void out_unregister(Mirror* m) {
    std::lock_guard<std::mutex> lk(g_out_mu);
    const OutChanged changed;
    g_out_mirrors.erase(std::remove(g_out_mirrors.begin(), g_out_mirrors.end(), m), g_out_mirrors.end());
    // the pool is going away: its held results with it (the region's destruction makes every page writable again)
    g_out.erase(std::remove_if(g_out.begin(), g_out.end(), [m](const OutEntry& e) { return e.m == m; }), g_out.end());
    recompute_bounds();
}

void out_reset() {
    std::lock_guard<std::mutex> lk(g_out_mu);
    const OutChanged changed;
    std::vector<size_t> all(g_out.size());
    for (size_t i = 0; i < all.size(); ++i) { all[i] = i; g_out[i].guarded = false; }
    remove_entries(all);
}

// One line every 10 s: what went back to game memory and why, and what the copies hold.
void out_log() {
    static auto last = std::chrono::steady_clock::now();
    static uint64_t p_end = 0, p_gpu = 0, p_fault = 0, p_inval = 0, pn_fault = 0, pn_inval = 0, pn_def = 0, pn_read = 0, pn_ng = 0, pn_gf = 0, p_gfaults = 0;
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - last).count();
    if (secs < 10.0) return;
    last = now;
    const uint64_t end = g_ob_end.load(), gpu = g_ob_gpu.load(), fault = g_ob_fault.load(), inval = g_ob_inval.load();
    const uint64_t nf = g_on_fault.load(), ni = g_on_inval.load(), nd = g_on_deferred.load(), nr = g_on_eager_read.load(), ng = g_on_eager_noguard.load(),
                   ngf = g_on_gpu_flush.load(), gfaults = mem::ww::guard_faults();
    const uint64_t total = (end - p_end) + (gpu - p_gpu) + (fault - p_fault) + (inval - p_inval);
    size_t held = 0;
    uint64_t held_bytes = 0;
    {
        std::lock_guard<std::mutex> lk(g_out_mu);
        for (const OutEntry& e : g_out)
            if (e.guarded && !e.flushed) { ++held; held_bytes += e.size; }
    }
    NXLOG_I(kTag, "compute out (%s): copied back %.0f KB/s over %.1f s (end of submission %llu KiB, for GPU readers %llu KiB in %llu flushes, on demand: "
            "CPU touches %llu KiB in %llu copies, invalidates %llu KiB in %llu copies; guard faults %llu); held in the copy %zu results, %llu KiB "
            "(held %llu, sent back at once %llu: CPU-read pages, %llu: not guardable)",
            out_lazy() ? "lazy" : "always", total / 1000.0 / secs, secs, (unsigned long long)page_size_kb(end - p_end), (unsigned long long)page_size_kb(gpu - p_gpu),
            (unsigned long long)(ngf - pn_gf), (unsigned long long)page_size_kb(fault - p_fault), (unsigned long long)(nf - pn_fault),
            (unsigned long long)page_size_kb(inval - p_inval), (unsigned long long)(ni - pn_inval), (unsigned long long)(gfaults - p_gfaults), held,
            (unsigned long long)(held_bytes >> 10), (unsigned long long)(nd - pn_def), (unsigned long long)(nr - pn_read), (unsigned long long)(ng - pn_ng));
    static uint64_t pw_b[kOutWhyCount] = {}, pw_n[kOutWhyCount] = {};
    static const char* const kWhyName[kOutWhyCount] = {"reader", "submit end", "copies off", "dispatch", "draw vertex/index/uniform", "draw storage/xfb",
                                                       "indirect", "buffer write", "buffer read", "texture upload", "event", "other"};
    std::string why;
    for (int w = 0; w < kOutWhyCount; ++w) {
        const uint64_t b = g_why_bytes[w].load(), n = g_why_n[w].load();
        if (b != pw_b[w] || n != pw_n[w]) {
            char t[96];
            snprintf(t, sizeof t, "%s%s %llu KiB/%llu", why.empty() ? "" : ", ", kWhyName[w], (unsigned long long)((b - pw_b[w]) >> 10), (unsigned long long)(n - pw_n[w]));
            why += t;
        }
        pw_b[w] = b; pw_n[w] = n;
    }
    if (!why.empty()) NXLOG_I(kTag, "compute out: copy-backs by reason (KiB/flushes over %.1f s): %s", secs, why.c_str());
    p_end = end; p_gpu = gpu; p_fault = fault; p_inval = inval; pn_fault = nf; pn_inval = ni; pn_def = nd; pn_read = nr; pn_ng = ng; pn_gf = ngf; p_gfaults = gfaults;
}

VramLiveInfo vram_live_info_impl() {
    VramLiveInfo out;
    if (!counters_if()) return out;
    const gfx::Device& dev = device();
    out.pool_copy_mb = static_cast<uint64_t>(std::max<int64_t>(0, g_st_live_bytes.load(std::memory_order_relaxed))) >> 20;
    out.pool_cap_mb = mirror_cap_bytes() >> 20;
    out.capture_on = mirror_capture_on();
    if (VkPhysicalDevice pd = dev.physical()) {
        if (dev.features().memory_budget) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
            VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
            props.pNext = &budget;
            vkGetPhysicalDeviceMemoryProperties2(pd, &props);
            uint64_t total = 0, used = 0;
            for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
                if (props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    total += props.memoryProperties.memoryHeaps[i].size;
                    used += budget.heapUsage[i];
                }
            }
            if (total > 0) {
                out.vram_total_mb = total >> 20;
                out.vram_used_mb = used >> 20;
                out.budget_live = true;
            }
        }
        if (out.vram_total_mb == 0) {
            out.vram_total_mb = dev.gpu().vram_bytes >> 20;
        }
    }
    return out;
}

void vram_log_periodic() {
    if (!counters_if()) return;
    static std::atomic<int64_t> next_log_ns{0};
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    int64_t due = next_log_ns.load(std::memory_order_relaxed);
    if (due == 0) {
        // First report 30 s after first present (after startup allocations settle), then every 60 s.
        int64_t expected = 0;
        next_log_ns.compare_exchange_strong(expected, now_ns + 30'000'000'000LL, std::memory_order_relaxed);
        return;
    }
    if (now_ns < due) return;
    if (!next_log_ns.compare_exchange_strong(due, now_ns + 60'000'000'000LL, std::memory_order_relaxed)) return;
    const VramLiveInfo vi = vram_live_info_impl();
    NXLOG_I(kTag, "vram: %s%llu / %llu MiB (pool copies %llu / %llu MiB, capture %s)",
            vi.budget_live ? "" : "heap ",
            static_cast<unsigned long long>(vi.vram_used_mb),
            static_cast<unsigned long long>(vi.vram_total_mb),
            static_cast<unsigned long long>(vi.pool_copy_mb),
            static_cast<unsigned long long>(vi.pool_cap_mb),
            vi.capture_on ? "on" : "off");
}

}  // namespace gpu
}  // namespace nxrt::nvn::be

namespace nxrt::nvn {
// The UI's view of the device's video memory (nvn_mirror_cap.h): the same number the capture budget is sized from.
uint64_t mirror_device_vram() { return be::gpu::device_vram_cached(); }

VramLiveInfo vram_live_info() { return be::gpu::vram_live_info_impl(); }
}  // namespace nxrt::nvn

