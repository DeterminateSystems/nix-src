#pragma once
///@file

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace nix {

/**
 * A string literal that can be used as a template argument.
 */
template<std::size_t N>
struct CounterName
{
    char s[N];

    consteval CounterName(const char (&str)[N])
    {
        std::copy_n(str, N, s);
    }

    constexpr std::string_view view() const
    {
        return {s, N - 1};
    }
};

namespace detail {

/**
 * Register a statistic (a `Counter` or `HighWaterMark`), given its
 * name and functions that flush the calling thread's value and return
 * its current value. Registering a
 * name more than once (e.g. from several shared libraries) has no
 * effect. Returns `true`.
 */
bool registerCounter(std::string_view name, void (*flush)() noexcept, uint64_t (*get)() noexcept);

} // namespace detail

/**
 * A statistics counter that is cheap enough to be always enabled,
 * even with multi-threaded evaluation.
 *
 * Each `Counter<"name">` is a distinct type whose state consists of a
 * thread-local value and a global total, so all instances with the
 * same name share that state (process-wide). Names must therefore be
 * unique. The name is the counter's path in the JSON output of
 * `NIX_SHOW_STATS`, with dots separating nested objects (e.g.
 * `"sets.number"`). Use `NIX_COUNTER(name)` or `NIX_COUNTER_AS(name,
 * path)` to declare a counter.
 *
 * Incrementing a counter only touches the thread-local value. When a
 * thread exits, its values are added to the global totals, provided
 * that it called `flushCountersAtThreadExit()`. Reading a counter
 * returns the global total plus the value of the calling thread, so
 * it's only exact once all other threads that touched the counter
 * have exited.
 *
 * @note The thread-local value is a constant-initialized, trivially
 * destructible variable, so accessing it doesn't require a guard
 * variable (which would need a call to `__tls_get_addr()`).
 */
template<CounterName Name>
struct Counter
{
    using value_type = uint64_t;

    [[gnu::tls_model("initial-exec")]] static inline constinit thread_local value_type local = 0;

    static inline constinit std::atomic<value_type> global{0};

    /**
     * Add the calling thread's value to the global total.
     */
    static void flush() noexcept
    {
        global.fetch_add(std::exchange(local, 0), std::memory_order_relaxed);
    }

    /**
     * Return the global total plus the calling thread's value.
     */
    static value_type get() noexcept
    {
        return global.load(std::memory_order_relaxed) + local;
    }

    /**
     * Registers the counter at startup. This is instantiated (and
     * thus initialized) because the constructor odr-uses it.
     */
    static inline const bool registered = detail::registerCounter(Name.view(), &flush, &get);

    constexpr Counter() noexcept
    {
        (void) &registered;
    }

    [[gnu::always_inline]] void operator++() const noexcept
    {
        ++local;
    }

    [[gnu::always_inline]] void operator++(int) const noexcept
    {
        ++local;
    }

    [[gnu::always_inline]] void operator+=(value_type n) const noexcept
    {
        local += n;
    }

    value_type load() const noexcept
    {
        (void) &registered;
        return get();
    }

    operator value_type() const noexcept
    {
        return load();
    }
};

/**
 * Declare a static counter named `name` that appears as `path` in the
 * statistics.
 */
#define NIX_COUNTER_AS(name, path) \
    static constexpr ::nix::Counter<path> name {}

/**
 * Declare a static counter named `name` that appears under the same
 * name in the statistics.
 */
#define NIX_COUNTER(name) NIX_COUNTER_AS(name, #name)

/**
 * A statistic that records the maximum of the values passed to
 * `update()`. Like `Counter`, it consists of a thread-local value (the
 * maximum seen by the calling thread) and a global value, into which
 * a thread's maximum is merged when the thread exits (see
 * `flushCountersAtThreadExit()`). So `update()` is cheap enough to be
 * used on hot paths. The name is the path in the statistics, as for
 * `Counter`. Use `NIX_HIGH_WATER_MARK(name)` to declare one.
 */
template<CounterName Name>
struct HighWaterMark
{
    using value_type = uint64_t;

    [[gnu::tls_model("initial-exec")]] static inline constinit thread_local value_type local = 0;

    static inline constinit std::atomic<value_type> global{0};

    /**
     * Merge the calling thread's maximum into the global maximum. This
     * is idempotent, so `local` doesn't need to be reset.
     */
    static void flush() noexcept
    {
        auto cur = global.load(std::memory_order_relaxed);
        while (cur < local && !global.compare_exchange_weak(cur, local, std::memory_order_relaxed))
            ;
    }

    /**
     * Return the maximum of the global maximum and the calling
     * thread's maximum.
     */
    static value_type get() noexcept
    {
        return std::max(global.load(std::memory_order_relaxed), local);
    }

    /**
     * See `Counter::registered`.
     */
    static inline const bool registered = detail::registerCounter(Name.view(), &flush, &get);

    constexpr HighWaterMark() noexcept
    {
        (void) &registered;
    }

    [[gnu::always_inline]] void update(value_type v) const noexcept
    {
        if (v > local) [[unlikely]]
            local = v;
    }

    value_type load() const noexcept
    {
        (void) &registered;
        return get();
    }

    operator value_type() const noexcept
    {
        return load();
    }
};

/**
 * Declare a static high-water mark named `name` that appears under the
 * same name in the statistics.
 */
#define NIX_HIGH_WATER_MARK(name) \
    static constexpr ::nix::HighWaterMark<#name> name {}

/**
 * Make the calling thread merge its statistics (counters and
 * high-water marks) into the global values when it exits. This must be
 * called (once is enough) by every thread that updates statistics and
 * exits before they're read. It's not needed for the thread that reads
 * the statistics.
 */
void flushCountersAtThreadExit();

/**
 * Return the name and current value (see `Counter::get()` and
 * `HighWaterMark::get()`) of every registered statistic, sorted by
 * name.
 */
std::vector<std::pair<std::string_view, uint64_t>> getCounters();

} // namespace nix
