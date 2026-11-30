#pragma once
///@file

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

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
};

namespace detail {

/**
 * Register a function that flushes a counter's value for the calling
 * thread. Returns `true`.
 */
bool registerCounter(void (*flush)() noexcept);

} // namespace detail

/**
 * A statistics counter that is cheap enough to be always enabled,
 * even with multi-threaded evaluation.
 *
 * Each `Counter<"name">` is a distinct type whose state consists of a
 * thread-local value and a global total, so all instances with the
 * same name share that state (process-wide). Names must therefore be
 * unique; use `NIX_COUNTER(name)` to declare a counter.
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
     * Ensures that the counter is registered at startup if it's ever
     * read (see `load()`). Registering it more than once (e.g. once
     * per shared library that reads it) is harmless, since a second
     * flush adds 0.
     */
    static inline const bool registered = detail::registerCounter(&flush);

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

    /**
     * Return the global total plus the calling thread's value.
     */
    value_type load() const noexcept
    {
        (void) &registered;
        return global.load(std::memory_order_relaxed) + local;
    }

    operator value_type() const noexcept
    {
        return load();
    }
};

/**
 * Declare a static counter named `name`.
 */
#define NIX_COUNTER(name) \
    static constexpr ::nix::Counter<#name> name {}

/**
 * Make the calling thread add its counter values to the global totals
 * when it exits. This must be called (once is enough) by every thread
 * that increments counters and exits before they're read. It's not
 * needed for the thread that reads the counters.
 */
void flushCountersAtThreadExit();

} // namespace nix
