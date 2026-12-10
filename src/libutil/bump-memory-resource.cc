#include "nix/util/bump-memory-resource.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/error.hh"
#include "nix/util/system-error.hh"
#include "nix/util/file-system.hh"
#include "nix/util/alignment.hh"
#include "nix/util/logging.hh"

#ifndef _WIN32
#  include <charconv>

#  include <sys/resource.h>
#  include <sys/mman.h>
#endif

namespace nix {

#ifndef _WIN32

#  ifdef __linux__
static bool canOvercommitLinux()
try {
    auto policyS = readFile("/proc/sys/vm/overcommit_memory");
    int policy = -1;
    auto res = std::from_chars(policyS.data(), policyS.data() + policyS.size(), policy, /*base=*/10);
    if (res.ec != std::errc()) /* Got garbage somehow. */
        return false;
    return policy != 2;
} catch (SystemError & e) {
    debug("could not read /proc/sys/vm/overcommit_memory: %s", e.message());
    return false;
}

#  endif

static bool checkRlimit(std::size_t reserveSize)
{
    struct rlimit rl;
    if (::getrlimit(RLIMIT_AS, &rl) != 0)
        return true;
    if (rl.rlim_cur == RLIM_INFINITY)
        return true;
    return reserveSize <= static_cast<std::size_t>(rl.rlim_cur) / 16; /* Have some headroom too. */
}

static bool canOvercommit(std::size_t reserveSize)
{
    /* Don't bother with 32 bit address space. */
    if constexpr (sizeof(void *) < 8)
        return false;

#  ifdef __linux__
    static bool overcommitPossible = canOvercommitLinux();
    if (!overcommitPossible)
        return false;
#  endif

    return checkRlimit(reserveSize);
}

#endif // _WIN32

static std::atomic<uint64_t> nextResourceId{1};

namespace {

/**
 * The chunk that the current thread is bump-allocating from. Note that
 * allocations never suspend a fiber, so it's safe for all fibers running on a
 * thread to share this.
 */
struct ThreadChunk
{
    /**
     * The `id` of the resource that this chunk belongs to, or 0 if none. If a
     * thread switches to another resource, the remainder of its previous chunk
     * is abandoned, which wastes only address space.
     *
     * FIXME: a thread that alternates allocations between several live
     * resources (e.g. multiple `EvalState`s used from one thread via the C API)
     * starts a new chunk on every allocation, exhausting the region after a few
     * thousand allocations, after which everything goes to the upstream
     * resource. This doesn't happen with a single `EvalState`. If it becomes a
     * problem, keep a small per-thread cache of chunks for different owners.
     */
    uint64_t owner = 0;
    std::uintptr_t cur = 0, end = 0;
};

} // namespace

[[gnu::tls_model("initial-exec")]] static thread_local ThreadChunk threadChunk;

BumpMemoryResource::BumpMemoryResource(std::size_t reserveSize, std::pmr::memory_resource * upstream, bool dontDump)
    : upstreamResource(upstream)
    , id(nextResourceId++)
{
#ifndef _WIN32
    if (!canOvercommit(reserveSize))
        return;

    int flags = MAP_PRIVATE;

#  ifdef MAP_ANON /* macOS might not have MAP_ANONYMOUS */
    flags |= MAP_ANON;
#  else
    flags |= MAP_ANONYMOUS;
#  endif

#  ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#  endif

    void * p = ::mmap(/*addr=*/nullptr, reserveSize, PROT_READ | PROT_WRITE, flags, /*fd=*/-1, /*offset=*/0);
    if (p == MAP_FAILED)
        /* Will fall back to the upstream resource. */
        return;

    base = p;
    capacity = reserveSize;

#  ifdef MADV_DONTDUMP
    static const bool dumpEverything = getEnv("_NIX_CORE_DUMP_EVERYTHING").value_or("0") == "1";
    if (!dumpEverything && dontDump && ::madvise(p, reserveSize, MADV_DONTDUMP))
        throw SysError("calling madvise");
#  endif

    /* Note: we don't `madvise(MADV_HUGEPAGE)` the region, unlike upstream
       Nix. With the common kernel setting
       `transparent_hugepage/defrag=madvise`, that hint makes the first
       touch of every 2 MiB of the region attempt a huge page allocation
       with synchronous direct compaction. On a machine with fragmented
       physical memory this fails every time and is very expensive, in
       particular when many evaluator threads are faulting at once: it
       nearly doubled the wall time (and added 25 s of system time) to
       `nix search` on Nixpkgs with 24 threads. */
#endif
}

BumpMemoryResource::~BumpMemoryResource()
{
#ifndef _WIN32
    if (base)
        ::munmap(base, capacity);
#endif
}

void * BumpMemoryResource::allocateShared(std::size_t bytes, std::size_t alignment)
{
    /* Align the address rather than the offset, since the region is only
       page-aligned. */
    auto baseAddr = reinterpret_cast<std::uintptr_t>(base);

    auto current = offset.load(std::memory_order_relaxed);
    for (;;) { /* CAS loop to bump the offset pointer. */
        auto aligned = alignUp(baseAddr + current, alignment) - baseAddr;
        /* Check using subtraction to prevent `aligned + bytes` from wrapping. */
        if (aligned > capacity || bytes > capacity - aligned)
            return nullptr;
        auto next = aligned + bytes;

        /* Try to bump the pointer. */
        if (offset.compare_exchange_weak(current, next, std::memory_order_relaxed))
            return static_cast<char *>(base) + aligned;
    }
}

void * BumpMemoryResource::do_allocate(std::size_t bytes, std::size_t alignment)
{
    if (!base)
        return upstreamResource->allocate(bytes, alignment);

    if (bytes <= maxChunkAllocation && alignment <= maxChunkAllocation) {
        auto & chunk = threadChunk;

        /* Fast path: bump the pointer in this thread's chunk. */
        if (chunk.owner == id) {
            auto p = alignUp(chunk.cur, alignment);
            if (p + bytes <= chunk.end) {
                chunk.cur = p + bytes;
                return reinterpret_cast<void *>(p);
            }
        }

        /* Start a new chunk. Since chunks are aligned to `chunkSize`, the
           allocation itself is suitably aligned. */
        if (auto p = allocateShared(chunkSize, chunkSize)) {
            auto start = reinterpret_cast<std::uintptr_t>(p);
            chunk = {.owner = id, .cur = start + bytes, .end = start + chunkSize};
            return p;
        }
    }

    if (auto p = allocateShared(bytes, alignment))
        return p;

    /* Fall back to the upstream resource. */
    return upstreamResource->allocate(bytes, alignment);
}

void BumpMemoryResource::do_deallocate(void * p, std::size_t bytes, std::size_t alignment)
{
    /* Does nothing. Deallocate at destruction time. Upstream resource should also deallocate
       at destruction time. */
}

} // namespace nix
