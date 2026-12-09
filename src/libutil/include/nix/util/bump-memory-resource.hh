#pragma once
///@file

#include <atomic>
#include <cstdint>
#include <memory_resource>
#include <new>

namespace nix {

/**
 * Bump allocator that tries to overcommit memory and does thread-safe bump allocation.
 * Deallocates memory on destruction.
 *
 * To avoid contention between threads, each thread bumps a pointer in its own
 * chunk of `chunkSize` bytes, and only takes a new chunk from the shared region
 * (using an atomic bump) when its current chunk is exhausted.
 */
class BumpMemoryResource : public std::pmr::memory_resource
{
private:
    void * base = nullptr;
    std::size_t capacity = 0;
    std::pmr::memory_resource * upstreamResource;

    /**
     * Unique identifier of this resource, used to tell whether the current
     * thread's chunk belongs to this resource. (We don't use the address of
     * the resource for this, since it can be reused by a later resource.)
     */
    const uint64_t id;

    /* Put on a separate cache line to avoid false sharing. */
    alignas(std::hardware_destructive_interference_size) std::atomic<std::size_t> offset{};

    /**
     * Allocate directly from the shared region. Returns `nullptr` if the
     * region is exhausted.
     */
    void * allocateShared(std::size_t bytes, std::size_t alignment);

protected:
    void * do_allocate(std::size_t bytes, std::size_t alignment) override;

    void do_deallocate(void * p, std::size_t bytes, std::size_t alignment) override;

    bool do_is_equal(const std::pmr::memory_resource & other) const noexcept override
    {
        return this == &other;
    }

public:
    /* Note that overcommit isn't done with 32 bit builds anyway. Just to avoid overflows
       in the constructor. 8GiB should be plenty enough with 64 bit address space to never
       fall back to the upstream resource and is very cheap to reserve up-front. */
    static constexpr std::size_t defaultReserveSize =
        sizeof(void *) >= 8 ? std::size_t(8) << 30 : std::size_t(64) << 20;

    /**
     * The size (and alignment) of the per-thread chunks. 128 KiB turned out to
     * be faster than 2 MiB, even though 2 MiB chunks would ensure that
     * different threads' chunks don't share page table pages. Since the region
     * is overcommitted, the unused part of a chunk costs only address space.
     */
    static constexpr std::size_t chunkSize = std::size_t(2) << 16;

    /**
     * Allocations larger than this are done directly from the shared region
     * rather than from the per-thread chunk, to avoid wasting a large part of
     * a chunk.
     */
    static constexpr std::size_t maxChunkAllocation = chunkSize / 4;

    explicit BumpMemoryResource(
        std::size_t reserveSize = defaultReserveSize,
        std::pmr::memory_resource * upstream = std::pmr::new_delete_resource(),
        bool dontDump = true);

    BumpMemoryResource(BumpMemoryResource &&) = delete;
    BumpMemoryResource(const BumpMemoryResource &) = delete;
    BumpMemoryResource & operator=(BumpMemoryResource &&) = delete;
    BumpMemoryResource & operator=(const BumpMemoryResource &) = delete;

    ~BumpMemoryResource() override;
};

} // namespace nix
