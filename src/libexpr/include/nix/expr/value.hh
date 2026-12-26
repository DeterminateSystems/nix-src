#pragma once
///@file

#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <exception>
#include <span>
#include <utility>
#include <string_view>
#include <type_traits>
#include <concepts>

#include "nix/expr/eval-gc.hh"
#include "nix/expr/value/context.hh"
#include "nix/util/source-path.hh"
#include "nix/expr/print-options.hh"
#include "nix/util/checked-arithmetic.hh"
#include "nix/util/pos-idx.hh"

#include <boost/unordered/unordered_flat_map_fwd.hpp>
#include <nlohmann/json_fwd.hpp>

namespace nix {

struct Value;
class BindingsBuilder;

static constexpr int discriminatorBits = 3;

enum PrimaryDiscriminator : int {
    pdSingleDWord = 0,
    pdThunk = 1,
    pdPending = 2,
    pdAwaited = 3,
    pdPairOfPointers = 4,
    pdListN = 5, // FIXME: get rid of this by putting the size in the first word
    pdString = 6,
    pdPath = 7, // FIXME: get rid of this by ditching the `accessor` field
};

/**
 * Internal type discriminator, which is more detailed than `ValueType`, as
 * it specifies the exact representation used (for types that have multiple
 * possible representations).
 *
 * @warning The ordering is very significant. See ValueStorage::getInternalType() for details
 * about how this is mapped into the alignment bits to save significant memory.
 * This also restricts the number of internal types represented with distinct memory layouts.
 */
typedef enum {
    /* Values that have more type bits in the first word, and the
       payload (a single word) in the second word. */
    tUninitialized = PrimaryDiscriminator::pdSingleDWord | (0 << discriminatorBits),
    tInt = PrimaryDiscriminator::pdSingleDWord | (1 << discriminatorBits),
    tFloat = PrimaryDiscriminator::pdSingleDWord | (2 << discriminatorBits),
    tBool = PrimaryDiscriminator::pdSingleDWord | (3 << discriminatorBits),
    tNull = PrimaryDiscriminator::pdSingleDWord | (4 << discriminatorBits),
    tAttrs = PrimaryDiscriminator::pdSingleDWord | (5 << discriminatorBits),
    tPrimOp = PrimaryDiscriminator::pdSingleDWord | (6 << discriminatorBits),
    tFailed = PrimaryDiscriminator::pdSingleDWord | (7 << discriminatorBits),
    tExternal = PrimaryDiscriminator::pdSingleDWord | (8 << discriminatorBits),

    /* Thunks. */
    tThunk = PrimaryDiscriminator::pdThunk | (0 << discriminatorBits),
    tApp = PrimaryDiscriminator::pdThunk | (1 << discriminatorBits),

    tPending = PrimaryDiscriminator::pdPending,
    tAwaited = PrimaryDiscriminator::pdAwaited,

    /* Values that consist of two pointers. The second word contains
       more type bits in its alignment niche. */
    tListSmall = PrimaryDiscriminator::pdPairOfPointers | (0 << discriminatorBits),
    tPrimOpApp = PrimaryDiscriminator::pdPairOfPointers | (1 << discriminatorBits),
    tLambda = PrimaryDiscriminator::pdPairOfPointers | (2 << discriminatorBits),

    /* Special values. */
    tListN = PrimaryDiscriminator::pdListN,
    tString = PrimaryDiscriminator::pdString,
    tPath = PrimaryDiscriminator::pdPath,
} InternalType;

/**
 * Return true if `type` denotes a "finished" value, i.e. a weak-head
 * normal form.
 *
 * Note that tPrimOpApp is considered "finished" because it represents
 * a primop call with an incomplete number of arguments, and therefore
 * cannot be evaluated further.
 */
inline bool isFinished(InternalType t)
{
    return t != tUninitialized && t != tThunk && t != tApp && t != tPending && t != tAwaited;
}

/**
 * This type abstracts over all actual value types in the language,
 * grouping together implementation details like tList*, different function
 * types, and types in non-normal form (so thunks and co.)
 */
typedef enum {
    nThunk,
    nFailed,
    nInt,
    nFloat,
    nBool,
    nString,
    nPath,
    nNull,
    nAttrs,
    nList,
    nFunction,
    nExternal,
} ValueType;

class Bindings;
struct Env;
struct Expr;
struct ExprLambda;
struct PrimOp;
class Symbol;
class SymbolStr;
struct Pos;
class PosTable;
class StorePath;
class EvalState;
class EvalMemory;
class XMLWriter;
class Printer;

using NixInt = checked::Checked<int64_t>;
using NixFloat = double;

/**
 * External values must descend from ExternalValueBase, so that
 * type-agnostic nix functions (e.g. showType) can be implemented
 */
class ExternalValueBase
{
    friend std::ostream & operator<<(std::ostream & str, const ExternalValueBase & v);
    friend class Printer;
protected:
    /**
     * Print out the value
     */
    virtual std::ostream & print(std::ostream & str) const = 0;

public:
    /**
     * Return a simple string describing the type
     */
    virtual std::string showType() const = 0;

    /**
     * Return a string to be used in builtins.typeOf
     */
    virtual std::string typeOf() const = 0;

    /**
     * Coerce the value to a string. Defaults to uncoercable, i.e. throws an
     * error.
     */
    virtual std::string coerceToString(
        EvalState & state, const PosIdx & pos, NixStringContext & context, bool copyMore, bool copyToStore) const;

    /**
     * Compare to another value of the same type. Defaults to uncomparable,
     * i.e. always false.
     */
    virtual bool operator==(const ExternalValueBase & b) const noexcept;

    /**
     * Print the value as JSON. Defaults to unconvertible, i.e. throws an error
     */
    virtual nlohmann::json
    printValueAsJSON(EvalState & state, bool strict, NixStringContext & context, bool copyToStore = true) const;

    /**
     * Print the value as XML. Defaults to unevaluated
     */
    virtual void printValueAsXML(
        EvalState & state,
        bool strict,
        bool location,
        XMLWriter & doc,
        NixStringContext & context,
        StringSet & drvsSeen,
        const PosIdx pos) const;

    virtual ~ExternalValueBase() {};
};

std::ostream & operator<<(std::ostream & str, const ExternalValueBase & v);

class ListBuilder
{
    const size_t size;
    Value * inlineElems[2] = {nullptr, nullptr};
public:
    Value ** elems;
    ListBuilder(EvalMemory & mem, size_t size);

    ListBuilder(ListBuilder && x) noexcept
        : size(x.size)
        , inlineElems{x.inlineElems[0], x.inlineElems[1]}
        , elems(size <= 2 ? inlineElems : x.elems)
    {
    }

    ListBuilder(const ListBuilder &) = delete;
    ListBuilder & operator=(ListBuilder &&) = delete;
    ListBuilder & operator=(const ListBuilder &) = delete;
    ~ListBuilder() = default;

    Value *& operator[](size_t n)
    {
        return elems[n];
    }

    typedef Value ** iterator;

    iterator begin()
    {
        return &elems[0];
    }

    iterator end()
    {
        return &elems[size];
    }

    friend struct Value;
};

class StringData
{
public:
    using size_type = std::size_t;

    size_type size_;
    char data_[];

    /*
     * This in particular ensures that we cannot have a `StringData`
     * that we use by value, which is just what we want!
     *
     * Dynamically sized types aren't a thing in C++ and even flexible array
     * members are a language extension and beyond the realm of standard C++.
     * Technically, sizeof data_ member is 0 and the intended way to use flexible
     * array members is to allocate sizeof(StrindData) + count * sizeof(char) bytes
     * and the compiler will consider alignment restrictions for the FAM.
     *
     */

    StringData(StringData &&) = delete;
    StringData & operator=(StringData &&) = delete;
    StringData(const StringData &) = delete;
    StringData & operator=(const StringData &) = delete;
    ~StringData() = default;

private:
    StringData() = delete;

    explicit StringData(size_type size)
        : size_(size)
    {
    }

public:
    /**
     * Allocate StringData on the (possibly) GC-managed heap and copy
     * the contents of s to it.
     */
    static const StringData & make(EvalMemory & mem, std::string_view s);

    /**
     * Allocate StringData on the (possibly) GC-managed heap.
     * @param size Length of the string (without the NUL terminator).
     */
    static StringData & alloc(EvalMemory & mem, size_t size);

    size_t size() const
    {
        return size_;
    }

    char * data() noexcept
    {
        return data_;
    }

    const char * data() const noexcept
    {
        return data_;
    }

    const char * c_str() const noexcept
    {
        return data_;
    }

    constexpr std::string_view view() const noexcept
    {
        return std::string_view(data_, size_);
    }

    template<size_t N>
    struct Static;

    static StringData & make(std::pmr::memory_resource & resource, std::string_view s)
    {
        auto & res =
            *new (resource.allocate(sizeof(StringData) + s.size() + 1, alignof(StringData))) StringData(s.size());
        std::memcpy(res.data_, s.data(), s.size());
        res.data_[s.size()] = '\0';
        return res;
    }
};

namespace detail {

/**
 * Implementation mixin class for defining the public types
 * In can be inherited by the actual ValueStorage implementations
 * for free due to Empty Base Class Optimization (EBCO).
 */
struct ValueBase
{
    /**
     * Strings in the evaluator carry a so-called `context` which
     * is a list of strings representing store paths.  This is to
     * allow users to write things like
     *
     *   "--with-freetype2-library=" + freetype + "/lib"
     *
     * where `freetype` is a derivation (or a source to be copied
     * to the store).  If we just concatenated the strings without
     * keeping track of the referenced store paths, then if the
     * string is used as a derivation attribute, the derivation
     * will not have the correct dependencies in its inputDrvs and
     * inputSrcs.

     * The semantics of the context is as follows: when a string
     * with context C is used as a derivation attribute, then the
     * derivations in C will be added to the inputDrvs of the
     * derivation, and the other store paths in C will be added to
     * the inputSrcs of the derivations.

     * For canonicity, the store paths should be in sorted order.
     */
    struct StringWithContext
    {
        const StringData * str;

        /**
         * The type of the context itself.
         *
         * Currently, it is length-prefixed array of pointers to
         * null-terminated strings. The strings are specially formatted
         * to represent a flattening of the recursive sum type that is a
         * context element.
         *
         * @see NixStringContext for an more easily understood type,
         * that of the "builder" for this data structure.
         */
        struct Context
        {
            using value_type = const StringData *;
            using size_type = std::size_t;
            using iterator = const value_type *;

            Context(size_type size)
                : size_(size)
            {
            }

        private:
            /**
             * Number of items in the array
             */
            size_type size_;

            /**
             * @pre must be in sorted order
             */
            value_type elems[];

        public:
            iterator begin() const
            {
                return elems;
            }

            iterator end() const
            {
                return elems + size();
            }

            size_type size() const
            {
                return size_;
            }

            /**
             * @return null pointer when context.empty()
             */
            static Context * fromBuilder(const NixStringContext & context, EvalMemory & mem);
        };

        /**
         * May be null for a string without context.
         */
        const Context * context;
    };

    struct Path
    {
        SourceAccessor * accessor;
        const StringData * path;
    };

    struct Null
    {};

    struct Thunk
    {
        Env * env;
        Expr * expr;
    };

    struct App
    {
        Value *left, *right;
    };

    /**
     * Like App, but must be a distinct type in order to
     * resolve overloads to `tPrimOpApp` instead of `tApp`.
     * This type helps with the efficient implementation of arity>=2 primop calls.
     */
    struct PrimOpApp
    {
        Value *left, *right;
    };

    struct Lambda
    {
        Env * env;
        ExprLambda * fun;
    };

    using SmallList = std::array<Value *, 2>;

    struct List
    {
        size_t size;
        Value * const * elems;
    };

    struct Failed : gc
    {
        std::exception_ptr ex;
    };
};

template<typename T>
struct PayloadTypeToInternalType
{};

/**
 * All stored types must be distinct (not type aliases) for the purposes of
 * overload resolution in setStorage. This ensures there's a bijection from
 * InternalType <-> C++ type.
 */
#define NIX_VALUE_STORAGE_FOR_EACH_FIELD(MACRO)          \
    MACRO(NixInt, integer, tInt)                         \
    MACRO(bool, boolean, tBool)                          \
    MACRO(ValueBase::StringWithContext, string, tString) \
    MACRO(ValueBase::Path, path, tPath)                  \
    MACRO(ValueBase::Null, null_, tNull)                 \
    MACRO(const Bindings *, attrs, tAttrs)               \
    MACRO(ValueBase::List, bigList, tListN)              \
    MACRO(ValueBase::SmallList, smallList, tListSmall)   \
    MACRO(ValueBase::Thunk, thunk, tThunk)               \
    MACRO(ValueBase::App, app, tApp)                     \
    MACRO(ValueBase::Lambda, lambda, tLambda)            \
    MACRO(PrimOp *, primOp, tPrimOp)                     \
    MACRO(ValueBase::PrimOpApp, primOpApp, tPrimOpApp)   \
    MACRO(ExternalValueBase *, external, tExternal)      \
    MACRO(ValueBase::Failed *, failed, tFailed)          \
    MACRO(NixFloat, fpoint, tFloat)

#define NIX_VALUE_PAYLOAD_TYPE(T, FIELD_NAME, DISCRIMINATOR) \
    template<>                                               \
    struct PayloadTypeToInternalType<T>                      \
    {                                                        \
        static constexpr InternalType value = DISCRIMINATOR; \
    };

NIX_VALUE_STORAGE_FOR_EACH_FIELD(NIX_VALUE_PAYLOAD_TYPE)

#undef NIX_VALUE_PAYLOAD_TYPE

template<typename T>
inline constexpr InternalType payloadTypeToInternalType = PayloadTypeToInternalType<T>::value;

/**
 * A type that can be stored in a value, e.g. `NixInt` or
 * `ValueBase::Lambda`. This only matches the exact types listed in
 * `NIX_VALUE_STORAGE_FOR_EACH_FIELD`, not types that are convertible
 * to them.
 */
template<typename T>
concept ValuePayload = requires { PayloadTypeToInternalType<T>::value; };

} // namespace detail

/**
 * Discriminated union of types stored in the value.
 * The union discriminator is @ref InternalType enumeration.
 *
 * This class can be specialized with a non-type template parameter
 * of pointer size for more optimized data layouts on when pointer alignment
 * bits can be used for storing the discriminator.
 *
 * All specializations of this type need to implement getStorage, setStorage and
 * getInternalType methods.
 */
template<std::size_t ptrSize, typename Enable = void>
class ValueStorage : public detail::ValueBase
{
protected:
    using Payload = union
    {
#define NIX_VALUE_STORAGE_DEFINE_FIELD(T, FIELD_NAME, DISCRIMINATOR) T FIELD_NAME;
        NIX_VALUE_STORAGE_FOR_EACH_FIELD(NIX_VALUE_STORAGE_DEFINE_FIELD)
#undef NIX_VALUE_STORAGE_DEFINE_FIELD
    };

private:
    InternalType internalType = tUninitialized;
    Payload payload;

protected:
#define NIX_VALUE_STORAGE_GET_IMPL(K, FIELD_NAME, DISCRIMINATOR) \
    void getStorage(K & val) const noexcept                      \
    {                                                            \
        assert(internalType == DISCRIMINATOR);                   \
        val = payload.FIELD_NAME;                                \
    }

#define NIX_VALUE_STORAGE_SET_IMPL(K, FIELD_NAME, DISCRIMINATOR) \
    void setStorage(K val) noexcept                              \
    {                                                            \
        payload.FIELD_NAME = val;                                \
        internalType = DISCRIMINATOR;                            \
    }

    NIX_VALUE_STORAGE_FOR_EACH_FIELD(NIX_VALUE_STORAGE_GET_IMPL)
    NIX_VALUE_STORAGE_FOR_EACH_FIELD(NIX_VALUE_STORAGE_SET_IMPL)

#undef NIX_VALUE_STORAGE_SET_IMPL
#undef NIX_VALUE_STORAGE_GET_IMPL
#undef NIX_VALUE_STORAGE_FOR_EACH_FIELD

    ValueStorage() = default;

    /**
     * Initialize a value from a payload, e.g. `NixInt` or `Lambda`.
     */
    template<detail::ValuePayload T>
    explicit ValueStorage(T payload) noexcept
    {
        setStorage(payload);
    }

    /** Get internal type currently occupying the storage. */
    InternalType getInternalType() const noexcept
    {
        return internalType;
    }

public:

    /* See the bit-packed implementation below for documentation.
       This storage doesn't support multithreaded evaluation, so these
       don't need to be atomic. */

    bool isFinished() const noexcept
    {
        return nix::isFinished(internalType);
    }

    bool isBlackhole() const noexcept
    {
        return internalType == tPending || internalType == tAwaited;
    }

    bool isValid() const noexcept
    {
        return internalType != tUninitialized;
    }
};

namespace detail {

/* Whether to use a specialization of ValueStorage that does bitpacking into
   alignment niches. */
template<std::size_t ptrSize>
inline constexpr bool useBitPackedValueStorage = (ptrSize == 8) && (__STDCPP_DEFAULT_NEW_ALIGNMENT__ >= 16);

} // namespace detail

/**
 * Value storage that is optimized for 64 bit systems.
 * Packs discriminator bits into the pointer alignment niches.
 */
template<std::size_t ptrSize>
class alignas(16)
    ValueStorage<ptrSize, std::enable_if_t<detail::useBitPackedValueStorage<ptrSize>>> : public detail::ValueBase
{
    /* Needs a dependent type name in order for member functions (and
     * potentially ill-formed bit casts) to be SFINAE'd out.
     *
     * Otherwise some member functions could possibly be instantiated for 32 bit
     * systems and fail due to an unsatisfied constraint.
     */
    template<std::size_t size>
    struct PackedPointerTypeStruct
    {
        using type = std::uint64_t;
    };

    using PackedPointer = typename PackedPointerTypeStruct<ptrSize>::type;

    /**
     * For multithreaded evaluation, we have to make sure that thunks/apps
     * (the only mutable types of values) are updated in a safe way. A
     * value can have the following states (see `force()`):
     *
     * * "thunk"/"app". When forced, this value transitions to
     *   "pending". The current thread will evaluate the
     *   thunk/app. When done, it will override the value with the
     *   result. If the value is at that point in the "awaited" state,
     *   the thread will wake up any waiting threads.
     *
     * * "pending". This means it's currently being evaluated. If
     *   another thread forces this value, it transitions to "awaited"
     *   and the thread will wait for the value to be updated (see
     *   `waitOnThunk()`).
     *
     * * "awaited". Like pending, only it means that there already are
     *   one or more threads waiting for this thunk.
     *
     * To ensure race-free access, the non-atomic word `p1` must
     * always be updated before `p0`. Writes to `p0` that may be
     * observed by other threads use *release* semantics (so that `p1`
     * and any referenced values become visible to threads that read
     * `p0`), and reads from `p0` that may race with such writes use
     * *acquire* semantics.
     *
     * However, `p0` is not a `std::atomic`. Atomic accesses go
     * through `p0Atomic()`, which is only used where values are
     * forced and updated (`force()`, `finish()`, `waitOnThunk()`) and
     * in the predicates that may be applied to values that other
     * threads may be forcing (`isFinished()` etc.). All other
     * reads are plain reads. These are only allowed if no other thread
     * can modify the value concurrently, i.e. if the value is
     * finished and the current thread has observed that using an
     * acquire load (e.g. in `force()` or `isFinished()`), or if
     * the value is owned by the current thread. A finished value is
     * immutable, so plain reads are safe and allow the compiler to
     * optimize them (e.g. to eliminate redundant loads after
     * `force()`).
     *
     * Note: at some point, we may want to switch to 128-bit atomics
     * so that `p0` and `p1` can be updated together
     * atomically. However, 128-bit atomics are a bit problematic at
     * present on x86_64 (see
     * e.g. https://ibraheem.ca/posts/128-bit-atomics/).
     */
    alignas(std::atomic_ref<PackedPointer>::required_alignment) PackedPointer p0{0};

    std::atomic_ref<PackedPointer> p0Atomic() const noexcept
    {
        return std::atomic_ref<PackedPointer>(const_cast<PackedPointer &>(p0));
    }

    PackedPointer p1{0};

    /**
     * `p1` of a thunk is read speculatively (`force()`,
     * `isTrivial()`) while another thread may be finishing the
     * value. Those reads and every store to `p1` are atomic
     * accesses. The other reads stay plain: they follow an acquire
     * load of `p0` that saw a finished value, and a finished value's
     * `p1` is not written again. (This includes `getInternalType()`,
     * which may only be used on values that no other thread is
     * modifying; see the note on `p0` above.)
     *
     * `finish()` stores `p1` with release, so a reader that loads the
     * new `p1` with acquire also sees the pending `p0` that the
     * forcing thread wrote before it. `isTrivial()` depends on this.
     */
    [[gnu::always_inline]] void storeP1(PackedPointer v, std::memory_order order = std::memory_order_relaxed) noexcept
    {
        std::atomic_ref(p1).store(v, order);
    }

    [[gnu::always_inline]] PackedPointer
    loadP1Speculative(std::memory_order order = std::memory_order_relaxed) const noexcept
    {
        return std::atomic_ref(const_cast<PackedPointer &>(p1)).load(order);
    }

    static constexpr PackedPointer discriminatorMask = (PackedPointer(1) << discriminatorBits) - 1;

    // FIXME: move/update
    /**
     * The value is stored as a pair of 8-byte double words. All pointers are assumed
     * to be 8-byte aligned. This gives us at most 6 bits of discriminator bits
     * of free storage. In some cases when one double word can't be tagged the whole
     * discriminator is stored in the first double word.
     *
     * The layout of discriminator bits is determined by the 3 bits of PrimaryDiscriminator,
     * which are always stored in the lower 3 bits of the first dword of the payload.
     * The memory layout has 3 types depending on the PrimaryDiscriminator value.
     *
     * PrimaryDiscriminator::pdSingleDWord - Only the second dword carries the data.
     * That leaves the first 8 bytes free for storing the InternalType in the upper
     * bits.
     *
     * PrimaryDiscriminator::pdListN - pdPath - Only has 3 available padding bits
     * because:
     * - tListN needs a size, whose lower bits we can't borrow.
     * - tString and tPath have C-string fields, which don't necessarily need to
     * be aligned.
     *
     * In this case we reserve their discriminators directly in the PrimaryDiscriminator
     * bits stored in payload[0].
     *
     * PrimaryDiscriminator::pdPairOfPointers - Payloads that consist of a pair of pointers.
     * In this case the 3 lower bits of payload[1] can be tagged.
     *
     * The primary discriminator with value 0 is reserved for uninitialized Values,
     * which are useful for diagnostics in C bindings.
     */

    template<typename T>
        requires std::is_pointer_v<T>
    static T untagPointer(PackedPointer val) noexcept
    {
        return std::bit_cast<T>(val & ~discriminatorMask);
    }

    [[gnu::always_inline]]
    PrimaryDiscriminator getPrimaryDiscriminator() const noexcept
    {
        return static_cast<PrimaryDiscriminator>(p0 & discriminatorMask);
    }

public:

    /**
     * Whether this value is in weak head normal form, i.e. not
     * uninitialized, a thunk or a thunk that is being evaluated.
     *
     * Unlike most other accessors, this is safe to call on a value
     * that another thread may be forcing, since it only does an
     * acquire load of `p0`. If it returns `true`, the value is
     * immutable and its contents are visible to the current thread,
     * so the other accessors can be used afterwards.
     */
    bool isFinished() const noexcept
    {
        auto p0_ = p0Atomic().load(std::memory_order_acquire);
        auto pd = static_cast<PrimaryDiscriminator>(p0_ & discriminatorMask);
        // Note: uninitialized values have a zero first byte.
        return (p0_ & 0xff) != 0 && pd != pdThunk && pd != pdPending && pd != pdAwaited;
    }

    /**
     * Whether this value is currently being evaluated (i.e. is
     * pending or awaited). This is safe to call on a value that
     * another thread may be forcing.
     */
    bool isBlackhole() const noexcept
    {
        auto pd = static_cast<PrimaryDiscriminator>(p0Atomic().load(std::memory_order_relaxed) & discriminatorMask);
        return pd == pdPending || pd == pdAwaited;
    }

    /**
     * A value becomes valid when it is initialized. We don't use this
     * in the evaluator; only in the bindings, where the slight extra
     * cost is warranted because of inexperienced callers. This is safe
     * to call on a value that another thread may be forcing.
     */
    bool isValid() const noexcept
    {
        return (p0Atomic().load(std::memory_order_relaxed) & 0xff) != tUninitialized;
    }

private:

    static void assertAligned(PackedPointer val) noexcept
    {
        assert((val & discriminatorMask) == 0 && "Pointer is not 8 bytes aligned");
    }

    [[gnu::always_inline]]
    void finish(PackedPointer p0_, PackedPointer p1_)
    {
        // Note: p1 *must* be updated before p0.
        storeP1(p1_, std::memory_order_release);
        p0_ = p0Atomic().exchange(p0_, std::memory_order_release);

        auto pd = static_cast<PrimaryDiscriminator>(p0_ & discriminatorMask);
        if (pd == pdPending)
            // Nothing to do; no thread is waiting on this thunk.
            ;
        else if (pd == pdAwaited)
            // Slow path: wake up the threads that are waiting on this
            // thunk.
            notifyWaiters();
        else if (pd == pdThunk)
            unreachable();
    }

    /**
     * The representation of a value, i.e. the contents of `p0` and
     * `p1`. The `encode*()` functions below compute this for a
     * payload without writing it anywhere, so that it can be used
     * both to update an existing value (see `setStorage()`) and to
     * initialize a new one (see the constructors).
     */
    struct Words
    {
        PackedPointer p0, p1;
    };

    template<InternalType type>
    static Words encodeSingleDWord(PackedPointer untaggedVal) noexcept
    {
        /* There's plenty of free upper bits in the first byte, which
           is used only for the discriminator. */
        return {static_cast<uint8_t>(type), untaggedVal};
    }

    template<PrimaryDiscriminator discriminator, typename T, typename U>
    static Words encodeUntaggable(T * firstPtrField, U untaggableField) noexcept
    {
        static_assert(discriminator >= pdListN && discriminator <= pdPath);
        auto firstFieldPayload = std::bit_cast<PackedPointer>(firstPtrField);
        assertAligned(firstFieldPayload);
        return {static_cast<int>(discriminator) | firstFieldPayload, std::bit_cast<PackedPointer>(untaggableField)};
    }

    template<InternalType type, typename T, typename U>
    static Words encodePairOfPointers(T * firstPtrField, U * secondPtrField) noexcept
    {
        static_assert(type >= tListSmall && type <= tLambda);
        auto firstFieldPayload = std::bit_cast<PackedPointer>(firstPtrField);
        assertAligned(firstFieldPayload);
        auto secondFieldPayload = std::bit_cast<PackedPointer>(secondPtrField);
        assertAligned(secondFieldPayload);
        return {
            static_cast<int>(pdPairOfPointers) | firstFieldPayload,
            ((type - tListSmall) >> discriminatorBits) | secondFieldPayload};
    }

    template<InternalType type, typename T, typename U>
    static Words encodeThunk(T * firstPtrField, U * secondPtrField) noexcept
    {
        static_assert(type >= tThunk && type <= tApp);
        auto firstFieldPayload = std::bit_cast<PackedPointer>(firstPtrField);
        assertAligned(firstFieldPayload);
        auto secondFieldPayload = std::bit_cast<PackedPointer>(secondPtrField);
        assertAligned(secondFieldPayload);
        return {
            static_cast<int>(pdThunk) | firstFieldPayload, ((type - tThunk) >> discriminatorBits) | secondFieldPayload};
    }

    template<typename T, typename U>
        requires std::is_pointer_v<T> && std::is_pointer_v<U>
    void getPairOfPointersPayload(T & firstPtrField, U & secondPtrField) const noexcept
    {
        firstPtrField = untagPointer<T>(p0);
        secondPtrField = untagPointer<U>(p1);
    }

protected:
    /** Get internal type currently occupying the storage. */
    [[gnu::always_inline]]
    InternalType getInternalType() const noexcept
    {
        switch (auto pd = getPrimaryDiscriminator()) {
        case pdSingleDWord:
            /* Payloads that only use up a single double word store
               the full InternalType in the first byte. */
            return InternalType(p0 & 0xff);
        case pdThunk:
            return static_cast<InternalType>(tThunk + ((p1 & discriminatorMask) << discriminatorBits));
        case pdPending:
            return tPending;
        case pdAwaited:
            return tAwaited;
        case pdPairOfPointers:
            return static_cast<InternalType>(tListSmall + ((p1 & discriminatorMask) << discriminatorBits));
        /* The order must match that of the enumerations defined in InternalType. */
        case pdListN:
        case pdString:
        case pdPath:
            return static_cast<InternalType>(tListN + (pd - pdListN));
        [[unlikely]] default:
            nixUnreachableWhenHardened();
        }
    }

#define NIX_VALUE_STORAGE_DEF_PAIR_OF_PTRS(TYPE, ENCODE, MEMBER_A, MEMBER_B)                \
                                                                                            \
    void getStorage(TYPE & val) const noexcept                                              \
    {                                                                                       \
        getPairOfPointersPayload(val MEMBER_A, val MEMBER_B);                               \
    }                                                                                       \
                                                                                            \
    static Words encode(TYPE val) noexcept                                                  \
    {                                                                                       \
        return ENCODE<detail::payloadTypeToInternalType<TYPE>>(val MEMBER_A, val MEMBER_B); \
    }

    NIX_VALUE_STORAGE_DEF_PAIR_OF_PTRS(SmallList, encodePairOfPointers, [0], [1])
    NIX_VALUE_STORAGE_DEF_PAIR_OF_PTRS(PrimOpApp, encodePairOfPointers, .left, .right)
    NIX_VALUE_STORAGE_DEF_PAIR_OF_PTRS(Lambda, encodePairOfPointers, .env, .fun)
    NIX_VALUE_STORAGE_DEF_PAIR_OF_PTRS(App, encodeThunk, .left, .right)
    NIX_VALUE_STORAGE_DEF_PAIR_OF_PTRS(Thunk, encodeThunk, .env, .expr)

#undef NIX_VALUE_STORAGE_DEF_PAIR_OF_PTRS

    void getStorage(NixInt & integer) const noexcept
    {
        /* PackedPointerType -> int64_t here is well-formed, since the standard requires
           this conversion to follow 2's complement rules. This is just a no-op. */
        integer = NixInt(p1);
    }

    void getStorage(bool & boolean) const noexcept
    {
        boolean = p1;
    }

    void getStorage(Null & null) const noexcept {}

    void getStorage(NixFloat & fpoint) const noexcept
    {
        fpoint = std::bit_cast<NixFloat>(p1);
    }

    void getStorage(ExternalValueBase *& external) const noexcept
    {
        external = std::bit_cast<ExternalValueBase *>(p1);
    }

    void getStorage(PrimOp *& primOp) const noexcept
    {
        primOp = std::bit_cast<PrimOp *>(p1);
    }

    void getStorage(const Bindings *& attrs) const noexcept
    {
        attrs = std::bit_cast<Bindings *>(p1);
    }

    void getStorage(List & list) const noexcept
    {
        list.elems = untagPointer<decltype(list.elems)>(p0);
        list.size = p1;
    }

    void getStorage(StringWithContext & string) const noexcept
    {
        string.context = untagPointer<decltype(string.context)>(p0);
        string.str = std::bit_cast<const StringData *>(p1);
    }

    void getStorage(Path & path) const noexcept
    {
        path.accessor = untagPointer<decltype(path.accessor)>(p0);
        path.path = std::bit_cast<const StringData *>(p1);
    }

    void getStorage(Failed *& failed) const noexcept
    {
        failed = std::bit_cast<Failed *>(p1);
    }

    static Words encode(NixInt integer) noexcept
    {
        return encodeSingleDWord<tInt>(integer.value);
    }

    static Words encode(bool boolean) noexcept
    {
        return encodeSingleDWord<tBool>(boolean);
    }

    static Words encode(Null null) noexcept
    {
        return encodeSingleDWord<tNull>(0);
    }

    static Words encode(NixFloat fpoint) noexcept
    {
        return encodeSingleDWord<tFloat>(std::bit_cast<PackedPointer>(fpoint));
    }

    static Words encode(ExternalValueBase * external) noexcept
    {
        return encodeSingleDWord<tExternal>(std::bit_cast<PackedPointer>(external));
    }

    static Words encode(PrimOp * primOp) noexcept
    {
        return encodeSingleDWord<tPrimOp>(std::bit_cast<PackedPointer>(primOp));
    }

    static Words encode(const Bindings * bindings) noexcept
    {
        return encodeSingleDWord<tAttrs>(std::bit_cast<PackedPointer>(bindings));
    }

    static Words encode(List list) noexcept
    {
        return encodeUntaggable<pdListN>(list.elems, list.size);
    }

    static Words encode(StringWithContext string) noexcept
    {
        return encodeUntaggable<pdString>(string.context, string.str);
    }

    static Words encode(Path path) noexcept
    {
        return encodeUntaggable<pdPath>(path.accessor, path.path);
    }

    static Words encode(Failed * failed) noexcept
    {
        return encodeSingleDWord<tFailed>(std::bit_cast<PackedPointer>(failed));
    }

    /**
     * Update this value. Since it may be a pending or awaited thunk
     * that other threads are looking at, this uses an atomic
     * operation. To initialize a new value, use a constructor
     * instead.
     */
    template<detail::ValuePayload T>
    void setStorage(T payload) noexcept
    {
        auto w = encode(payload);
        if constexpr (std::same_as<T, Thunk> || std::same_as<T, App>) {
            storeP1(w.p1);
            // Note: awaited values can never become a thunk, so no need
            // to check for waiters.
            p0Atomic().store(w.p0, std::memory_order_release);
        } else
            finish(w.p0, w.p1);
    }

    /**
     * Get the representation of a value for the purpose of copying
     * it. It's not allowed to be a thunk to avoid accidental work
     * duplication. Since the value must be finished (typically
     * because the caller has forced it), it's immutable, so we don't
     * need atomic loads.
     */
    Words getFinished() const
    {
        auto p0_ = p0;
        auto p1_ = p1;
        auto pd = static_cast<PrimaryDiscriminator>(p0_ & discriminatorMask);
        if (pd == pdThunk || pd == pdPending || pd == pdAwaited)
            unreachable();
        return {p0_, p1_};
    }

    /* Note: the constructors below don't use atomic operations to
       initialize the value, unlike `setStorage()` and `operator =`.
       This is safe because an object under construction is not
       visible to other threads. It only becomes visible when a
       pointer to it is published, e.g. by storing it in an
       environment, attribute set or list that is reachable from a
       value that is then updated using `finish()`, whose *release*
       store also makes the contents of this value visible. */

    explicit ValueStorage(Words w) noexcept
        : p0(w.p0)
        , p1(w.p1)
    {
    }

    ValueStorage() {}

    /**
     * Initialize a value from a payload, e.g. `NixInt` or `Lambda`.
     */
    template<detail::ValuePayload T>
    explicit ValueStorage(T payload) noexcept
        : ValueStorage(encode(payload))
    {
    }

    /**
     * Initialize a value as a copy of `v`, which is not allowed to
     * be a thunk.
     */
    ValueStorage(const ValueStorage & v)
        : ValueStorage(v.getFinished())
    {
    }

    /**
     * Copy a value. This is not allowed to be a thunk to avoid
     * accidental work duplication.
     */
    [[gnu::always_inline]]
    ValueStorage & operator=(const ValueStorage & v)
    {
        auto w = v.getFinished();
        finish(w.p0, w.p1);
        return *this;
    }

public:

    /**
     * Check whether forcing this value requires a trivial amount of
     * computation. A value is trivial if it's finished or if it's a
     * thunk whose expression is an attrset with no dynamic
     * attributes, a lambda or a list. Note that it's up to the caller
     * to check whether the members of those attrsets or lists must be
     * trivial.
     */
    bool isTrivial() const;

    inline void reset()
    {
        storeP1(0);
        p0Atomic().store(0, std::memory_order_relaxed);
    }

    /// Only used for testing.
    inline void mkBlackhole()
    {
        p0Atomic().store(pdPending, std::memory_order_relaxed);
    }

    [[gnu::always_inline]]
    inline void force(EvalState & state, PosIdx pos);

    [[gnu::noinline]]
    void forceSlow(EvalState & state, PosIdx pos);

private:

    /**
     * Given a thunk that was observed to be in the pending or awaited
     * state, wait for it to finish. Returns the first word of the
     * value.
     */
    PackedPointer waitOnThunk(EvalState & state, PackedPointer p0);

    /**
     * Wake up any threads that are waiting on this value.
     */
    void notifyWaiters();
};

template<>
void ValueStorage<sizeof(void *)>::notifyWaiters();

template<>
ValueStorage<sizeof(void *)>::PackedPointer
ValueStorage<sizeof(void *)>::waitOnThunk(EvalState & state, PackedPointer p0);

template<>
bool ValueStorage<sizeof(void *)>::isTrivial() const;

/**
 * View into a list of Value * that is itself immutable.
 *
 * Since not all representations of ValueStorage can provide
 * a pointer to a const array of Value * this proxy class either
 * stores the small list inline or points to the big list.
 */
class ListView
{
    using SpanType = std::span<Value * const>;
    using SmallList = detail::ValueBase::SmallList;
    using List = detail::ValueBase::List;

    std::variant<SmallList, List> raw;

public:
    ListView(SmallList list)
        : raw(list)
    {
    }

    ListView(List list)
        : raw(list)
    {
    }

    Value * const * data() const & noexcept
    {
        return std::visit(
            overloaded{
                [](const SmallList & list) { return list.data(); }, [](const List & list) { return list.elems; }},
            raw);
    }

    std::size_t size() const noexcept
    {
        return std::visit(
            overloaded{
                [](const SmallList & list) -> std::size_t { return list.back() == nullptr ? 1 : 2; },
                [](const List & list) -> std::size_t { return list.size; }},
            raw);
    }

    Value * operator[](std::size_t i) const noexcept
    {
        return data()[i];
    }

    SpanType span() const &
    {
        return SpanType(data(), size());
    }

    /* Ensure that no dangling views can be created accidentally, as that
       would lead to hard to diagnose bugs that only affect small lists. */
    SpanType span() && = delete;
    Value * const * data() && noexcept = delete;

    /**
     * Random-access iterator that only allows iterating over a constant range
     * of mutable Value pointers.
     *
     * @note Not a pointer to minimize potential misuses and implicitly relying
     * on the iterator being a pointer.
     **/
    class iterator
    {
    public:
        using value_type = Value *;
        using pointer = const value_type *;
        using reference = const value_type &;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::random_access_iterator_tag;

    private:
        pointer ptr = nullptr;

        friend class ListView;

        iterator(pointer ptr)
            : ptr(ptr)
        {
        }

    public:
        iterator() = default;

        reference operator*() const
        {
            return *ptr;
        }

        const value_type * operator->() const
        {
            return ptr;
        }

        reference operator[](difference_type diff) const
        {
            return ptr[diff];
        }

        iterator & operator++()
        {
            ++ptr;
            return *this;
        }

        iterator operator++(int)
        {
            pointer tmp = ptr;
            ++*this;
            return iterator(tmp);
        }

        iterator & operator--()
        {
            --ptr;
            return *this;
        }

        iterator operator--(int)
        {
            pointer tmp = ptr;
            --*this;
            return iterator(tmp);
        }

        iterator & operator+=(difference_type diff)
        {
            ptr += diff;
            return *this;
        }

        iterator operator+(difference_type diff) const
        {
            return iterator(ptr + diff);
        }

        friend iterator operator+(difference_type diff, const iterator & rhs)
        {
            return iterator(diff + rhs.ptr);
        }

        iterator & operator-=(difference_type diff)
        {
            ptr -= diff;
            return *this;
        }

        iterator operator-(difference_type diff) const
        {
            return iterator(ptr - diff);
        }

        difference_type operator-(const iterator & rhs) const
        {
            return ptr - rhs.ptr;
        }

        std::strong_ordering operator<=>(const iterator & rhs) const = default;
    };

    using const_iterator = iterator;

    iterator begin() const &
    {
        return data();
    }

    iterator end() const &
    {
        return data() + size();
    }

    /* Ensure that no dangling iterators can be created accidentally, as that
       would lead to hard to diagnose bugs that only affect small lists. */
    iterator begin() && = delete;
    iterator end() && = delete;
};

static_assert(std::random_access_iterator<ListView::iterator>);

/**
 * A Nix value.
 *
 * Note on thread safety: with parallel evaluation, a thunk may be
 * forced (and then overwritten with its result) by another thread at
 * any time. Therefore most accessors (e.g. `type()`, `attrs()` or
 * `integer()`) may only be used if no other thread can modify the
 * value concurrently, i.e. if the current thread has forced the value
 * (e.g. using `EvalState::forceValue()`) or has otherwise observed it
 * to be finished using `isFinished()`, or if the value has been
 * created by the current thread and not yet shared. These accessors
 * don't use atomic operations. To inspect a value that may not have
 * been forced and that may be shared with other threads, use
 * `isFinished()`, `isBlackhole()`, `peekType()` or `isValid()`, which
 * are safe in that case.
 */
struct Value : public ValueStorage<sizeof(void *)>
{
    friend std::string showType(const Value & v);

    Value(const Value &) = default;

    [[gnu::always_inline]]
    Value & operator=(const Value & v)
    {
        ValueStorage::operator=(v);
        return *this;
    }

    /**
     * Empty list constant.
     *
     * This is _not_ a singleton. Pointer equality is _not_ sufficient.
     */
    static Value vEmptyList;

    /**
     * `null` constant.
     *
     * This is _not_ a singleton. Pointer equality is _not_ sufficient.
     */
    static Value vNull;

    /**
     * `true` constant.
     *
     * This is _not_ a singleton. Pointer equality is _not_ sufficient.
     */
    static Value vTrue;

    /**
     * `true` constant.
     *
     * This is _not_ a singleton. Pointer equality is _not_ sufficient.
     */
    static Value vFalse;

private:
    template<InternalType... discriminator>
    bool isa() const noexcept
    {
        return ((getInternalType() == discriminator) || ...);
    }

    template<typename T>
    T getStorage() const noexcept
    {
        if (getInternalType() != detail::payloadTypeToInternalType<T>) [[unlikely]]
            nixUnreachableWhenHardened();
        T out;
        ValueStorage::getStorage(out);
        return out;
    }

    static Value fromListBuilder(const ListBuilder & builder) noexcept
    {
        switch (builder.size) {
        case 0:
            return Value(List{.size = 0, .elems = nullptr});
        case 1:
            return Value(SmallList{builder.inlineElems[0], nullptr});
        case 2:
            return Value(SmallList{builder.inlineElems[0], builder.inlineElems[1]});
        default:
            return Value(List{.size = builder.size, .elems = builder.elems});
        }
    }

public:

    /* Constructors. Unlike the `mk*()` methods, which update a value
       that may be a thunk that other threads are waiting for, these
       initialize a new value and therefore don't need any atomic
       operations. They're typically used via `allocValue()`,
       e.g. `state.allocValue(NixInt(123))`. */

    /**
     * Create an uninitialized value.
     */
    Value() = default;

    /**
     * Create a value from a payload such as `NixInt`, `bool`, `Null`,
     * `Bindings *`, `Lambda` or `Thunk` (see
     * `NIX_VALUE_STORAGE_FOR_EACH_FIELD` for the full list). The
     * argument must have exactly that type, e.g. `Value(NixInt(1))`
     * rather than `Value(1)`.
     */
    template<detail::ValuePayload T>
    explicit Value(T payload) noexcept
        : ValueStorage(payload)
    {
    }

    /**
     * Create a list value. Like `mkList()`.
     */
    explicit Value(const ListBuilder & builder) noexcept
        : Value(fromListBuilder(builder))
    {
    }

    /**
     * Create an attribute set value. Like `mkAttrs()`, this calls
     * `bindings.finish()`.
     */
    explicit Value(BindingsBuilder & bindings);

    /**
     * Create a string value without context. Like `mkString()`.
     */
    Value(std::string_view s, EvalMemory & mem);

    /**
     * Create a string value with context. Like `mkString()`.
     */
    Value(std::string_view s, const NixStringContext & context, EvalMemory & mem);

    /**
     * Create a string value that refers to `s`. Like
     * `mkStringNoCopy()`.
     */
    explicit Value(const StringData & s, const StringWithContext::Context * context = nullptr) noexcept
        : Value(StringWithContext{.str = &s, .context = context})
    {
    }

    /**
     * Create a path value. Like `mkPath()`.
     */
    Value(const SourcePath & path, EvalMemory & mem);

    /**
     * Never modify the backing `Value` object!
     */
    static Value * toPtr(SymbolStr str) noexcept;

    void print(EvalState & state, std::ostream & str, PrintOptions options = PrintOptions{});

    // Functions needed to distinguish the type
    // These should be removed eventually, by putting the functionality that's
    // needed by callers into methods of this type

    // FIXME: this is racy if another thread may be forcing this value.
    inline bool isThunk() const
    {
        return isa<tThunk>();
    }

    // FIXME: this is racy if another thread may be forcing this value.
    inline bool isApp() const
    {
        return isa<tApp>();
    }

    // type() == nFunction
    inline bool isLambda() const
    {
        return isa<tLambda>();
    }

    inline bool isPrimOp() const
    {
        return isa<tPrimOp>();
    }

    inline bool isPrimOpApp() const
    {
        return isa<tPrimOpApp>();
    }

    inline bool isFailed() const
    {
        return isa<tFailed>();
    }

    /**
     * Returns the normal type of a Value. This only returns nThunk if
     * the Value hasn't been forceValue'd.
     *
     * This must not be called on a value that another thread may be
     * forcing; use `peekType()` for that.
     */
    [[gnu::always_inline]]
    inline ValueType type() const
    {
        /* Explicit lookup table. switch() might compile down (and it does at least with GCC 14)
           to a jump table. Let's help the compiler a bit here. */
        static constexpr auto table = [] {
            std::array<ValueType, 72> t{};
            t[tUninitialized] = nThunk;
            t[tInt] = nInt;
            t[tBool] = nBool;
            t[tNull] = nNull;
            t[tFloat] = nFloat;
            t[tFailed] = nFailed;
            t[tExternal] = nExternal;
            t[tAttrs] = nAttrs;
            t[tPrimOp] = nFunction;
            t[tLambda] = nFunction;
            t[tPrimOpApp] = nFunction;
            t[tApp] = nThunk;
            t[tThunk] = nThunk;
            t[tListSmall] = nList;
            t[tListN] = nList;
            t[tString] = nString;
            t[tPath] = nPath;
            return t;
        }();

        return table[getInternalType()];
    }

    /**
     * Like `type()`, but safe to call on a value that is not forced
     * and that another thread may be forcing. Returns `nThunk` if the
     * value is not finished.
     */
    inline ValueType peekType() const noexcept
    {
        return isFinished() ? type() : nThunk;
    }

    /**
     * Whether the value has been evaluated to WHNF, i.e. non-deep successful
     * evaluation result, or successful "root of a value".
     * See https://nix.dev/manual/nix/latest/language/evaluation.html?highlight=whnf#values
     */
    inline bool isWHNF() const noexcept
    {
        switch (getInternalType()) {
        case tUninitialized:
            panic("attempt to use uninitialized Value");
        case tFailed:
        case tApp:
        case tThunk:
        case tPending:
        case tAwaited:
            return false;
        case tInt:
        case tBool:
        case tNull:
        case tFloat:
        case tExternal:
        case tPrimOp:
        case tAttrs:
        case tListSmall:
        case tPrimOpApp: // primop-app is known to be a function, which is WHNF
        case tLambda:
        case tListN:
        case tString:
        case tPath:
            return true;
        }
        unreachable();
    }

    inline void mkInt(NixInt::Inner n) noexcept
    {
        mkInt(NixInt{n});
    }

    inline void mkInt(NixInt n) noexcept
    {
        setStorage(NixInt{n});
    }

    inline void mkBool(bool b) noexcept
    {
        setStorage(b);
    }

    void mkStringNoCopy(const StringData & s, const Value::StringWithContext::Context * context = nullptr) noexcept
    {
        setStorage(StringWithContext{.str = &s, .context = context});
    }

    void mkString(std::string_view s, EvalMemory & mem);

    void mkString(std::string_view s, const NixStringContext & context, EvalMemory & mem);

    void mkStringMove(const StringData & s, const NixStringContext & context, EvalMemory & mem);

    void mkPath(const SourcePath & path, EvalMemory & mem);

    inline void mkPath(SourceAccessor * accessor, const StringData & path) noexcept
    {
        setStorage(Path{.accessor = accessor, .path = &path});
    }

    inline void mkNull() noexcept
    {
        setStorage(Null{});
    }

    inline void mkAttrs(const Bindings * a) noexcept
    {
        setStorage(a);
    }

    void mkAttrs(BindingsBuilder & bindings);

    void mkList(const ListBuilder & builder) noexcept
    {
        switch (builder.size) {
        case 0:
            setStorage(List{.size = 0, .elems = nullptr});
            break;
        case 1:
            setStorage(std::array<Value *, 2>{builder.inlineElems[0], nullptr});
            break;
        case 2:
            setStorage(std::array<Value *, 2>{builder.inlineElems[0], builder.inlineElems[1]});
            break;
        default:
            setStorage(List{.size = builder.size, .elems = builder.elems});
            break;
        }
    }

    inline void mkThunk(Env * e, Expr * ex) noexcept
    {
        setStorage(Thunk{.env = e, .expr = ex});
    }

    inline void mkApp(Value * l, Value * r) noexcept
    {
        setStorage(App{.left = l, .right = r});
    }

    inline void mkLambda(Env * e, ExprLambda * f) noexcept
    {
        setStorage(Lambda{.env = e, .fun = f});
    }

    void mkPrimOp(PrimOp * p);

    inline void mkPrimOpApp(Value * l, Value * r) noexcept
    {
        setStorage(PrimOpApp{.left = l, .right = r});
    }

    /**
     * For a `tPrimOpApp` value, get the original `PrimOp` value.
     */
    const PrimOp * primOpAppPrimOp() const;

    inline void mkExternal(ExternalValueBase * e) noexcept
    {
        setStorage(e);
    }

    inline void mkFloat(NixFloat n) noexcept
    {
        setStorage(n);
    }

    inline void mkFailed() noexcept
    {
        setStorage(new Value::Failed{.ex = std::current_exception()});
    }

    bool isList() const noexcept
    {
        return isa<tListSmall, tListN>();
    }

    ListView listView() const noexcept
    {
        return isa<tListSmall>() ? ListView(getStorage<SmallList>()) : ListView(getStorage<List>());
    }

    size_t listSize() const noexcept
    {
        return isa<tListSmall>() ? (getStorage<SmallList>()[1] == nullptr ? 1 : 2) : getStorage<List>().size;
    }

    PosIdx determinePos(const PosIdx pos) const;

    SourcePath path() const
    {
        return SourcePath(
            ref(pathAccessor()->shared_from_this()), CanonPath(CanonPath::unchecked_t(), std::string(pathStrView())));
    }

    const StringData & string_data() const noexcept
    {
        return *getStorage<StringWithContext>().str;
    }

    const char * c_str() const noexcept
    {
        return getStorage<StringWithContext>().str->data();
    }

    std::string_view string_view() const noexcept
    {
        return string_data().view();
    }

    const Value::StringWithContext::Context * context() const noexcept
    {
        return getStorage<StringWithContext>().context;
    }

    ExternalValueBase * external() const noexcept
    {
        return getStorage<ExternalValueBase *>();
    }

    const Bindings * attrs() const noexcept
    {
        return getStorage<const Bindings *>();
    }

    const PrimOp * primOp() const noexcept
    {
        return getStorage<PrimOp *>();
    }

    bool boolean() const noexcept
    {
        return getStorage<bool>();
    }

    NixInt integer() const noexcept
    {
        return getStorage<NixInt>();
    }

    NixFloat fpoint() const noexcept
    {
        return getStorage<NixFloat>();
    }

    Lambda lambda() const noexcept
    {
        return getStorage<Lambda>();
    }

    // FIXME: remove this since reading it is racy.
    Thunk thunk() const noexcept
    {
        return getStorage<Thunk>();
    }

    PrimOpApp primOpApp() const noexcept
    {
        return getStorage<PrimOpApp>();
    }

    // FIXME: remove this since reading it is racy.
    App app() const noexcept
    {
        return getStorage<App>();
    }

    const char * pathStr() const noexcept
    {
        return getStorage<Path>().path->c_str();
    }

    std::string_view pathStrView() const noexcept
    {
        return getStorage<Path>().path->view();
    }

    SourceAccessor * pathAccessor() const noexcept
    {
        return getStorage<Path>().accessor;
    }

    Failed * failed() const noexcept
    {
        return getStorage<Failed *>();
    }
};

typedef std::vector<Value *, traceable_allocator<Value *>> ValueVector;

/**
 * Throws the error for a string that contains null bytes. If @p positions is
 * given, the error points at @p pos.
 */
[[noreturn, gnu::cold, gnu::noinline]] void
throwNullByteError(std::string_view s, const PosTable * positions = nullptr, PosIdx pos = noPos);

/**
 * Throws if @p s contains a null byte, which is not supported by the whole codebase yet.
 * If @p positions is given, the error points at @p pos. The position is only
 * resolved if the check fails.
 */
inline void forceNoNullByte(std::string_view s, const PosTable * positions = nullptr, PosIdx pos = noPos)
{
    if (s.find('\0') != s.npos) [[unlikely]]
        throwNullByteError(s, positions, pos);
}
} // namespace nix
