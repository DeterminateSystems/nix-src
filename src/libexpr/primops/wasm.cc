#include "nix/expr/primops.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/expr/parallel-eval.hh"
#include "nix/util/users.hh"
#include "nix/util/file-system.hh"

#include <wasmtime.hh>
#include <boost/unordered/concurrent_flat_map.hpp>
#include <nlohmann/json.hpp>

#include <mutex>

using namespace wasmtime;

namespace nix {

using ValueId = uint32_t;

template<typename T, typename E = Error>
T unwrap(wasmtime::Result<T, E> && res)
{
    if (res)
        return res.ok();
    throw Error(res.err().message());
}

/**
 * Enable wasmtime's compilation cache, so that a module is only compiled
 * once per machine rather than once per process. The cache lives in Nix's
 * cache directory; wasmtime is configured through a TOML file, which we
 * write there as well.
 */
static void enableCompilationCache(wasmtime::Config & config)
{
    try {
        auto cacheDir = getCacheDir() / "wasmtime";
        createDirs(cacheDir);

        // TOML literal strings cannot contain single quotes.
        auto dir = cacheDir.string();
        if (dir.find('\'') != std::string::npos)
            throw Error("cache directory '%s' contains a single quote", dir);

        auto configFile = cacheDir / "config.toml";
        auto contents = fmt("[cache]\ndirectory = '%s'\n", dir);
        writeFile(configFile, contents);

        unwrap(config.cache_load(configFile.string()));
    } catch (Error & e) {
        // Not being able to cache is not fatal.
        warn("unable to enable the Wasm compilation cache: %s", e.msg());
    }
}

static Engine makeEngine()
{
    wasmtime::Config config;
    config.pooling_allocation_strategy(PoolAllocationConfig());
    config.memory_init_cow(true);
    enableCompilationCache(config);
    return Engine(std::move(config));
}

static std::span<uint8_t> string2span(std::string_view s)
{
    return std::span<uint8_t>((uint8_t *) s.data(), s.size());
}

static std::string_view span2string(std::span<uint8_t> s)
{
    return std::string_view((char *) s.data(), s.size());
}

// FIXME: move to wasmtime C++ wrapper.
class InstancePre
{
    WASMTIME_OWN_WRAPPER(InstancePre, wasmtime_instance_pre);

public:
    TrapResult<Instance> instantiate(wasmtime::Store::Context cx)
    {
        wasmtime_instance_t instance;
        wasm_trap_t * trap = nullptr;
        auto * error = wasmtime_instance_pre_instantiate(ptr.get(), cx.capi(), &instance, &trap);
        if (error != nullptr) {
            return TrapError(wasmtime::Error(error));
        }
        if (trap != nullptr) {
            return TrapError(Trap(trap));
        }
        return Instance(instance);
    }
};

TrapResult<InstancePre> instantiate_pre(Linker & linker, const Module & m)
{
    wasmtime_instance_pre_t * instance_pre;
    auto * error = wasmtime_linker_instantiate_pre(linker.capi(), m.capi(), &instance_pre);
    if (error != nullptr) {
        return TrapError(wasmtime::Error(error));
    }
    return InstancePre(instance_pre);
}

static void regFuns(Linker & linker, bool useWasi);

struct NixWasmInstancePre
{
    Engine & engine;
    std::string name;
    bool useWasi = false;
    InstancePre instancePre;

    InstancePre compile(std::span<uint8_t> bytes)
    {
        // Compile the module
        auto module = unwrap(Module::compile(engine, bytes));

        // Auto-detect WASI by checking for wasi_snapshot_preview1 imports.
        for (const auto & ref : module.imports())
            if (const_cast<std::decay_t<decltype(ref)> &>(ref).module() == "wasi_snapshot_preview1") {
                useWasi = true;
                break;
            }

        // Create linker with appropriate WASI support
        Linker linker(engine);
        if (useWasi)
            unwrap(linker.define_wasi());
        regFuns(linker, useWasi);

        return unwrap(instantiate_pre(linker, module));
    }

    NixWasmInstancePre(Engine & engine, SourcePath wasmPath)
        : engine(engine)
        , name(wasmPath.baseName())
        , instancePre(compile(string2span(wasmPath.readFile())))
    {
    }

    NixWasmInstancePre(Engine & engine, std::string_view wat)
        : engine(engine)
        , name("<inline wat>")
        , instancePre([&] {
            auto wasm = unwrap(wat2wasm(wat));
            return compile(std::span<uint8_t>(wasm));
        }())
    {
    }
};

template<typename T>
struct LazyMakeRef
{
    ref<T> p;

    template<typename... Args>
    LazyMakeRef(Args &&... args)
        : p(make_ref<T>(std::forward<Args>(args)...))
    {
    }
};

namespace {

/**
 * Per-`EvalState` Wasm state.
 */
struct WasmState : EvalState::Extension
{
    /**
     * Buffers allocated in Wasm guests on behalf of host functions
     * (e.g. `read_file_v2`).
     */
    Counter nrGuestAllocs;
    Counter guestAllocBytes;

    /**
     * Return the wasmtime engine, creating it on first use. We don't
     * create it eagerly because that's not free (e.g. the pooling
     * allocator reserves a lot of address space), and most
     * evaluations don't use Wasm.
     */
    Engine & getEngine()
    {
        std::call_once(engineCreated, [&] { engine.emplace(makeEngine()); });
        return *engine;
    }

    /**
     * Return the compiled module for `wasmPath`, compiling it if it's
     * not in the cache yet.
     */
    ref<NixWasmInstancePre> getInstancePre(const SourcePath & wasmPath)
    {
        std::shared_ptr<NixWasmInstancePre> instancePre;

        instancesPre.try_emplace_and_cvisit(
            wasmPath,
            getEngine(),
            wasmPath,
            [&](auto & i) { instancePre = i.second.p; },
            [&](auto & i) { instancePre = i.second.p; });

        return ref(instancePre);
    }

    void addStatistics(nlohmann::json & topObj) override
    {
        topObj["nrWasmGuestAllocs"] = nrGuestAllocs.load();
        topObj["wasmGuestAllocBytes"] = guestAllocBytes.load();
    }

    /**
     * Forget the compiled modules, so that modified Wasm files are
     * picked up (e.g. after `:reload` in the REPL).
     */
    void resetFileCache() override
    {
        instancesPre.clear();
    }

private:

    std::once_flag engineCreated;

    /**
     * Note: this must come before `instancesPre` so that it's
     * destroyed after it.
     */
    std::optional<Engine> engine;

    // FIXME: make this a weak Boehm GC pointer so that it can be freed during GC.
    // Note: InstancePre in Rust is Send+Sync so it should be safe to share between threads.
    boost::concurrent_flat_map<SourcePath, LazyMakeRef<NixWasmInstancePre>> instancesPre;
};

} // namespace

static EvalState::RegisterExtension<WasmState> rWasmState;

struct NixWasmInstance
{
    EvalState & state;
    ref<NixWasmInstancePre> pre;
    wasmtime::Store wasmStore;
    wasmtime::Store::Context wasmCtx;
    Instance instance;
    Memory memory_;
    // The guest's allocator, if it exports one (see `allocInGuest`).
    std::optional<Func> allocFn;

    ValueVector values;
    std::exception_ptr ex;

    std::optional<std::string> functionName;

    ValueId resultId = 0;

    std::string logPrefix;

    NixWasmInstance(EvalState & _state, ref<NixWasmInstancePre> _pre)
        : state(_state)
        , pre(_pre)
        , wasmStore(pre->engine)
        , wasmCtx(wasmStore)
        , instance(unwrap(pre->instancePre.instantiate(wasmCtx)))
        , memory_(getExport<Memory>("memory"))
        , logPrefix(pre->name)
    {
        wasmCtx.set_data(this);

        if (auto ext = instance.get(wasmCtx, "nix_wasm_alloc")) {
            auto fun = std::get_if<Func>(&*ext);
            if (!fun)
                throw Error("export 'nix_wasm_alloc' of Wasm module '%s' is not a function", pre->name);
            auto type = fun->type(wasmCtx);
            auto params = type->params().begin();
            auto results = type->results().begin();
            auto i32Type = ValType::i32();
            ValType::Ref i32(i32Type);
            if (type->params().size() != 2 || type->results().size() != 1 || params[0] != i32 || params[1] != i32
                || results[0] != i32)
                throw Error(
                    "export 'nix_wasm_alloc' of Wasm module '%s' does not have type '(size: i32, align: i32) -> i32'",
                    pre->name);
            allocFn = *fun;
        }

        /* Reserve value ID 0 so it can be used in functions like get_attr() to denote a missing attribute. */
        values.push_back(nullptr);
    }

    ValueId addValue(Value * v)
    {
        auto id = values.size();
        values.emplace_back(v);
        return id;
    }

    /**
     * Allocate an uninitialized value, to be initialized using one of
     * the `Value::mk*()` methods. If the contents of the value are
     * already known, prefer the overload below.
     */
    std::pair<ValueId, Value &> allocValue()
    {
        auto v = state.allocValue();
        auto id = addValue(v);
        return {id, *v};
    }

    /**
     * Allocate a value and initialize it by passing `args` to a
     * constructor of `Value`. See `EvalMemory::allocValue()`.
     */
    template<typename... Args>
        requires(sizeof...(Args) > 0)
    ValueId allocValue(Args &&... args)
    {
        return addValue(state.allocValue(std::forward<Args>(args)...));
    }

    Value & getValue(ValueId id)
    {
        if (id >= values.size() || id == 0)
            throw Error("invalid ValueId %d", id);
        return *values[id];
    }

    template<typename T>
    T getExport(std::string_view name)
    {
        auto ext = instance.get(wasmCtx, name);
        if (!ext)
            throw Error("Wasm module '%s' does not export '%s'", pre->name, name);
        auto res = std::get_if<T>(&*ext);
        if (!res)
            throw Error("export '%s' of Wasm module '%s' does not have the right type", name, pre->name);
        return *res;
    }

    std::vector<Val> runFunction(std::string_view name, const std::vector<Val> & args)
    {
        functionName = name;
        return unwrap(getExport<Func>(name).call(wasmCtx, args));
    }

    auto memory()
    {
        return memory_.data(wasmCtx);
    }

    /**
     * A view of `len` bytes of guest memory at `ptr`, checked against the current size of the memory. All accesses
     * to guest memory with guest-supplied offsets must go through this, since `std::span::subspan` does not check
     * bounds. The memory is fetched afresh each time, since it may have grown (e.g. by `allocInGuest`).
     */
    std::span<uint8_t> guestSpan(uint32_t ptr, size_t len)
    {
        auto mem = memory();
        if (ptr > mem.size() || len > mem.size() - ptr)
            throw Error(
                "Wasm memory access out of bounds (offset %d, length %d, memory size %d)", ptr, len, mem.size());
        return mem.subspan(ptr, len);
    }

    /**
     * Like `guestSpan`, for an array of `count` values of type `T`.
     */
    template<typename T>
    std::span<T> guestSpan(uint32_t ptr, size_t count)
    {
        if (count > std::numeric_limits<size_t>::max() / sizeof(T))
            throw Error("Wasm memory access out of bounds (offset %d, count %d)", ptr, count);
        auto s = guestSpan(ptr, count * sizeof(T));
        return std::span((T *) s.data(), count);
    }

    std::monostate panic(uint32_t ptr, uint32_t len)
    {
        throw Error("Wasm panic: %s", Uncolored(span2string(guestSpan(ptr, len))));
    }

    std::monostate warn(uint32_t ptr, uint32_t len)
    {
        doWarn(span2string(guestSpan(ptr, len)));
        return {};
    }

    void doWarn(std::string_view s)
    {
        if (functionName)
            nix::warn("'%s' function '%s': %s", logPrefix, functionName.value_or("<unknown>"), s);
        else
            nix::warn("'%s': %s", logPrefix, s);
    }

    uint32_t get_type(ValueId valueId)
    {
        auto & value = getValue(valueId);
        state.forceValue(value, noPos);
        auto t = value.type();
        return t == nInt        ? 1
               : t == nFloat    ? 2
               : t == nBool     ? 3
               : t == nString   ? 4
               : t == nPath     ? 5
               : t == nNull     ? 6
               : t == nAttrs    ? 7
               : t == nList     ? 8
               : t == nFunction ? 9
                                : []() -> int { throw Error("unsupported type"); }();
    }

    ValueId make_int(int64_t n)
    {
        return allocValue(NixInt(n));
    }

    int64_t get_int(ValueId valueId)
    {
        return state.forceInt(getValue(valueId), noPos, "while evaluating a value from Wasm").value;
    }

    ValueId make_float(double x)
    {
        return allocValue(NixFloat(x));
    }

    double get_float(ValueId valueId)
    {
        return state.forceFloat(getValue(valueId), noPos, "while evaluating a value from Wasm");
    }

    ValueId make_string(uint32_t ptr, uint32_t len)
    {
        return allocValue(span2string(guestSpan(ptr, len)), state.mem);
    }

    uint32_t copy_string(ValueId valueId, uint32_t ptr, uint32_t maxLen)
    {
        auto s = state.forceString(getValue(valueId), noPos, "while evaluating a value from Wasm");
        if (s.size() <= maxLen) {
            auto buf = guestSpan(ptr, maxLen);
            memcpy(buf.data(), s.data(), s.size());
        }
        return s.size();
    }

    ValueId make_path(ValueId baseId, uint32_t ptr, uint32_t len)
    {
        auto & baseValue = getValue(baseId);
        state.forceValue(baseValue, noPos);
        if (baseValue.type() != nPath)
            throw Error("make_path expects a path value");
        auto base = baseValue.path();

        return allocValue(SourcePath{base.accessor, CanonPath(span2string(guestSpan(ptr, len)), base.path)}, state.mem);
    }

    uint32_t copy_path(ValueId valueId, uint32_t ptr, uint32_t maxLen)
    {
        auto & v = getValue(valueId);
        state.forceValue(v, noPos);
        if (v.type() != nPath)
            throw Error("copy_path expects a path value");
        auto path = v.path().path;
        auto s = path.abs();
        if (s.size() <= maxLen) {
            auto buf = guestSpan(ptr, maxLen);
            memcpy(buf.data(), s.data(), s.size());
        }
        return s.size();
    }

    ValueId make_bool(int32_t b)
    {
        return addValue(state.getBool(b));
    }

    int32_t get_bool(ValueId valueId)
    {
        return state.forceBool(getValue(valueId), noPos, "while evaluating a value from Wasm");
    }

    ValueId make_null()
    {
        return addValue(&Value::vNull);
    }

    ValueId make_list(uint32_t ptr, uint32_t len)
    {
        auto vs = guestSpan<ValueId>(ptr, len);

        auto list = state.buildList(len);
        for (const auto & [n, v] : enumerate(list))
            v = &getValue(vs[n]); // FIXME: endianness

        return allocValue(list);
    }

    uint32_t copy_list(ValueId valueId, uint32_t ptr, uint32_t maxLen)
    {
        auto & value = getValue(valueId);
        state.forceList(value, noPos, "while getting a list from Wasm");

        if (value.listSize() <= maxLen) {
            auto out = guestSpan<ValueId>(ptr, value.listSize());

            for (const auto & [n, elem] : enumerate(value.listView()))
                out[n] = addValue(elem);
        }

        return value.listSize();
    }

    ValueId make_attrset(uint32_t ptr, uint32_t len)
    {
        struct Attr
        {
            // FIXME: endianness
            uint32_t attrNamePtr;
            uint32_t attrNameLen;
            ValueId value;
        };

        auto attrs = guestSpan<Attr>(ptr, len);

        auto builder = state.buildBindings(len);
        for (auto & attr : attrs)
            builder.insert(
                state.symbols.create(span2string(guestSpan(attr.attrNamePtr, attr.attrNameLen))),
                &getValue(attr.value));

        return allocValue(builder);
    }

    /**
     * Deprecated: requires a `copy_attrname` call per attribute and does not return the attributes in
     * lexicographically sorted order. Use `get_attrset`.
     */
    uint32_t copy_attrset(ValueId valueId, uint32_t ptr, uint32_t maxLen)
    {
        auto & value = getValue(valueId);
        state.forceAttrs(value, noPos, "while copying an attrset into Wasm");

        if (value.attrs()->size() <= maxLen) {
            // FIXME: endianness.
            struct Attr
            {
                ValueId value;
                uint32_t nameLen;
            };

            auto buf = guestSpan<Attr>(ptr, maxLen);

            for (const auto & [n, attr] : enumerate(*value.attrs())) {
                buf[n].value = addValue(attr.value);
                buf[n].nameLen = state.symbols[attr.name].size();
            }
        }

        return value.attrs()->size();
    }

    std::monostate copy_attrname(ValueId valueId, uint32_t attrIdx, uint32_t ptr, uint32_t len)
    {
        auto & value = getValue(valueId);
        state.forceAttrs(value, noPos, "while copying an attr name into Wasm");

        auto & attrs = *value.attrs();

        if ((size_t) attrIdx >= attrs.size())
            throw Error("copy_attrname: attribute index out of bounds");

        /* Note: `Bindings::operator[]` is not supported for layered
           bindings (e.g. the result of `//`), so iterate instead. This
           has to match the iteration order used by `copy_attrset`.

           Deprecated: since this function is called once per attribute,
           copying an attrset is O(n^2) (and n host calls). Use
           `get_attrset`. */
        std::string_view name = state.symbols[std::next(attrs.begin(), attrIdx)->name];

        if ((size_t) len != name.size())
            throw Error("copy_attrname: buffer length does not match attribute name length");

        memcpy(guestSpan(ptr, len).data(), name.data(), name.size());

        return {};
    }

    /**
     * Copy an attrset into Wasm memory in one go. The buffer consists of the number of attributes `n` (a `u32`), the
     * `n` `ValueId`s of the attributes in lexicographically sorted order of their names, and the `n` attribute names
     * in the same order, each terminated by a null byte. The buffer is aligned to 4 bytes.
     *
     * If this fits in the `len` bytes at `ptr`, that buffer is used; otherwise a buffer is allocated in the guest via
     * `nix_wasm_alloc`. Returns the pointer of the buffer that was used in the low 32 bits and the number of bytes
     * written in the high 32 bits (see `read_file_v2`).
     */
    uint64_t get_attrset(ValueId valueId, uint32_t ptr, uint32_t len)
    {
        if (ptr % alignof(uint32_t))
            throw Error("get_attrset: buffer is not aligned to %d bytes", alignof(uint32_t));

        auto & value = getValue(valueId);
        state.forceAttrs(value, noPos, "while copying an attrset into Wasm");

        auto attrs = value.attrs()->lexicographicOrder(state.symbols);

        size_t namesOffset = (1 + attrs.size()) * sizeof(uint32_t);
        size_t size = namesOffset;
        for (auto attr : attrs)
            size += state.symbols[attr->name].size() + 1;

        if (size > std::numeric_limits<uint32_t>::max())
            throw Error("attrset is too large to process in Wasm (size: %d)", size);

        auto bufPtr = size <= len ? ptr : allocInGuest(size, alignof(uint32_t));

        // Note: the allocation may have grown the memory; `guestSpan` fetches it afresh.
        auto buf = guestSpan(bufPtr, size);

        // FIXME: endianness.
        auto ints = guestSpan<uint32_t>(bufPtr, 1 + attrs.size());
        ints[0] = attrs.size();
        for (const auto & [n, attr] : enumerate(attrs))
            ints[n + 1] = addValue(attr->value);

        auto out = buf.data() + namesOffset;
        for (auto attr : attrs) {
            std::string_view name = state.symbols[attr->name];
            memcpy(out, name.data(), name.size());
            out += name.size();
            *out++ = 0;
        }

        return ((uint64_t) size << 32) | bufPtr;
    }

    ValueId get_attr(ValueId valueId, uint32_t ptr, uint32_t len)
    {
        auto attrName = span2string(guestSpan(ptr, len));

        auto & value = getValue(valueId);
        state.forceAttrs(value, noPos, "while getting an attribute from Wasm");

        auto attr = value.attrs()->get(state.symbols.create(attrName));

        return attr ? addValue(attr->value) : 0;
    }

    ValueId call_function(ValueId funId, uint32_t ptr, uint32_t len)
    {
        auto & fun = getValue(funId);
        state.forceFunction(fun, noPos, "while calling a function from Wasm");

        ValueVector args;
        for (auto argId : guestSpan<ValueId>(ptr, len))
            args.push_back(&getValue(argId));

        auto [valueId, value] = allocValue();

        state.callFunction(fun, args, value, noPos);

        return valueId;
    }

    ValueId make_app(ValueId funId, uint32_t ptr, uint32_t len)
    {
        if (!len)
            return funId;

        auto args = guestSpan<ValueId>(ptr, len);

        auto res = &getValue(funId);

        while (!args.empty()) {
            auto arg = &getValue(args[0]);
            res = state.allocValue(Value::App{.left = res, .right = arg});
            args = args.subspan(1);
        }

        return addValue(res);
    }

    /**
     * Allocate `size` bytes with alignment `align` (a power of two) in the guest by calling its `nix_wasm_alloc`
     * export. The guest is responsible for freeing the buffer (e.g. by reconstructing a `Vec` with that size and
     * alignment from it).
     */
    uint32_t allocInGuest(uint32_t size, uint32_t align)
    {
        if (!allocFn)
            throw Error("Wasm module '%s' does not export 'nix_wasm_alloc'", pre->name);
        auto res = unwrap(allocFn->call(wasmCtx, {(int32_t) size, (int32_t) align}));
        if (res.size() != 1 || res[0].kind() != ValKind::I32)
            throw Error("'nix_wasm_alloc' of Wasm module '%s' did not return an i32", pre->name);
        auto ptr = (uint32_t) res[0].i32();
        if (ptr % align)
            throw Error("'nix_wasm_alloc' of Wasm module '%s' returned a misaligned pointer", pre->name);
        auto & wasmState = state.getExtension(rWasmState);
        wasmState.nrGuestAllocs++;
        wasmState.guestAllocBytes += size;
        return ptr;
    }

    /**
     * Read the contents of a file into Wasm memory. This is like calling `builtins.readFile`, except that it can handle
     * binary files that cannot be represented as Nix strings.
     *
     * Deprecated: the guest has to guess the buffer size, so the file may be read twice. Use `read_file_v2`.
     */
    uint32_t read_file(ValueId pathId, uint32_t ptr, uint32_t len)
    {
        auto & pathValue = getValue(pathId);
        auto path = state.realisePath(noPos, pathValue);

        auto contents = path.readFile();

        if (contents.size() > std::numeric_limits<uint32_t>::max())
            throw Error("file '%s' is too large to process in Wasm (size: %d)", path, contents.size());

        if (contents.size() <= len) {
            auto buf = guestSpan(ptr, len);
            memcpy(buf.data(), contents.data(), contents.size());
        }

        return contents.size();
    }

    /**
     * Read the contents of a file into a buffer allocated in the guest via `nix_wasm_alloc`, so that the file is read
     * and copied only once. Returns the buffer pointer in the low 32 bits and its length in the high 32 bits (Rust's
     * C ABI cannot express Wasm multi-value returns, so pack both into one `u64`).
     */
    uint64_t read_file_v2(ValueId pathId)
    {
        auto & pathValue = getValue(pathId);
        auto path = state.realisePath(noPos, pathValue);

        auto contents = path.readFile();

        if (contents.size() > std::numeric_limits<uint32_t>::max())
            throw Error("file '%s' is too large to process in Wasm (size: %d)", path, contents.size());

        auto ptr = allocInGuest(contents.size(), 1);

        // Note: the allocation may have grown the memory; `guestSpan` fetches it afresh.
        memcpy(guestSpan(ptr, contents.size()).data(), contents.data(), contents.size());

        return ((uint64_t) contents.size() << 32) | ptr;
    }
};

template<typename R, typename... Args>
static void regFun(Linker & linker, std::string_view name, R (NixWasmInstance::*f)(Args...))
{
    unwrap(linker.func_wrap("env", name, [f](Caller caller, Args... args) -> wasmtime::Result<R, Trap> {
        try {
            auto instance = std::any_cast<NixWasmInstance *>(caller.context().get_data());
            return (*instance.*f)(args...);
        } catch (std::exception & e) {
            return Trap(e.what());
        } catch (...) {
            return Trap("unknown exception");
        }
    }));
}

static void regFuns(Linker & linker, bool useWasi)
{
    regFun(linker, "panic", &NixWasmInstance::panic);
    regFun(linker, "warn", &NixWasmInstance::warn);
    regFun(linker, "get_type", &NixWasmInstance::get_type);
    regFun(linker, "make_int", &NixWasmInstance::make_int);
    regFun(linker, "get_int", &NixWasmInstance::get_int);
    regFun(linker, "make_float", &NixWasmInstance::make_float);
    regFun(linker, "get_float", &NixWasmInstance::get_float);
    regFun(linker, "make_string", &NixWasmInstance::make_string);
    regFun(linker, "copy_string", &NixWasmInstance::copy_string);
    regFun(linker, "make_path", &NixWasmInstance::make_path);
    regFun(linker, "copy_path", &NixWasmInstance::copy_path);
    regFun(linker, "make_bool", &NixWasmInstance::make_bool);
    regFun(linker, "get_bool", &NixWasmInstance::get_bool);
    regFun(linker, "make_null", &NixWasmInstance::make_null);
    regFun(linker, "make_list", &NixWasmInstance::make_list);
    regFun(linker, "copy_list", &NixWasmInstance::copy_list);
    regFun(linker, "make_attrset", &NixWasmInstance::make_attrset);
    regFun(linker, "copy_attrset", &NixWasmInstance::copy_attrset);
    regFun(linker, "copy_attrname", &NixWasmInstance::copy_attrname);
    regFun(linker, "get_attrset", &NixWasmInstance::get_attrset);
    regFun(linker, "get_attr", &NixWasmInstance::get_attr);
    regFun(linker, "call_function", &NixWasmInstance::call_function);
    regFun(linker, "make_app", &NixWasmInstance::make_app);
    regFun(linker, "read_file", &NixWasmInstance::read_file);
    regFun(linker, "read_file_v2", &NixWasmInstance::read_file_v2);

    if (useWasi) {
        unwrap(linker.func_wrap(
            "env", "return_to_nix", [](Caller caller, ValueId resultId) -> wasmtime::Result<std::monostate, Trap> {
                auto instance = std::any_cast<NixWasmInstance *>(caller.context().get_data());
                instance->resultId = resultId;
                return Trap("return_to_nix");
            }));
    }
}

static NixWasmInstance instantiateWasm(EvalState & state, const SourcePath & wasmPath)
{
    return NixWasmInstance{state, state.getExtension(rWasmState).getInstancePre(wasmPath)};
}

/**
 * Callback for WASI stdout/stderr writes. It splits the output into lines and logs each line separately.
 */
struct WasiLogger
{
    NixWasmInstance & instance;

    std::string data;

    ~WasiLogger()
    {
        if (!data.empty())
            instance.doWarn(data);
    }

    void operator()(std::string_view s)
    {
        data.append(s);

        while (true) {
            auto pos = data.find('\n');
            if (pos == std::string_view::npos)
                break;
            instance.doWarn(data.substr(0, pos));
            data.erase(0, pos + 1);
        }
    }
};

/**
 * Gives the current fiber its own list of active Wasm calls. wasmtime
 * keeps that list in thread-local storage and requires calls to return
 * in LIFO order, but host functions may suspend the fiber (when they
 * have to wait for a value being evaluated by another fiber), after
 * which other fibers can start Wasm calls of their own on this thread.
 * So we take our list out of the thread-local storage while we're
 * suspended. This relies on fibers always being resumed on the same
 * thread.
 *
 * Unlike wasmtime's own async support, this doesn't save any per-store
 * state, so it also relies on each `builtins.wasm` call having its own
 * `wasmtime::Store` that no other fiber touches while this one is
 * suspended. (Don't cache or pool stores without revisiting this.)
 *
 * Note: if the fiber is suspended before this thread has ever entered
 * Wasm, `wasmtime_tls_swap_activations()` performs wasmtime's one-time
 * per-thread initialization (e.g. setting up the signal stack). That
 * happens while holding a waiter domain lock, but it's cheap and
 * doesn't wait for anything.
 */
struct WasmActivationsHook : FiberSuspendHook
{
    void * saved = nullptr;

    void suspend() override;
    void resume() override;
};

void WasmActivationsHook::suspend()
{
    saved = wasmtime_tls_swap_activations(nullptr);
}

void WasmActivationsHook::resume()
{
    [[maybe_unused]] auto prev = wasmtime_tls_swap_activations(saved);
    /* Any other fibers that ran on this thread in the meantime must
       have removed their Wasm calls as well. */
    assert(!prev);
    saved = nullptr;
}

static void prim_wasm(EvalState & state, CallSite callSite, Value * const * args, Value & v)
{
    state.forceAttrs(*args[0], noPos, "while evaluating the first argument to `builtins.wasm`");

    // Check for unknown attributes
    for (auto & attr : *args[0]->attrs()) {
        auto name = state.symbols[attr.name];
        if (name != "path" && name != "wat" && name != "function")
            throw Error("unknown attribute '%s' in first argument to `builtins.wasm`", name);
    }

    auto pathAttr = args[0]->attrs()->get(state.symbols.create("path"));
    auto watAttr = args[0]->attrs()->get(state.symbols.create("wat"));

    if (pathAttr && watAttr)
        throw Error("'path' and 'wat' are mutually exclusive in first argument to `builtins.wasm`");
    if (!pathAttr && !watAttr)
        throw Error("missing required 'path' or 'wat' attribute in first argument to `builtins.wasm`");

    // Second argument is the value to pass to the function
    auto argValue = args[1];

    /* The host functions called by the Wasm code below may suspend this
       fiber, so give it its own list of active Wasm calls. */
    WasmActivationsHook activationsHook;

    try {
        auto instance =
            pathAttr ? instantiateWasm(state, state.realisePath(noPos, *pathAttr->value))
                     : NixWasmInstance{
                           state,
                           make_ref<NixWasmInstancePre>(
                               state.getExtension(rWasmState).getEngine(),
                               state.forceStringNoCtx(*watAttr->value, noPos, "while evaluating the 'wat' attribute"))};

        // Extract 'function' attribute (optional for wasi, required for non-wasi)
        std::string functionName;
        auto functionAttr = args[0]->attrs()->get(state.symbols.create("function"));
        if (instance.pre->useWasi) {
            functionName = "_start";
            if (functionAttr)
                throw Error("'function' attribute is not allowed for WASI modules");
        } else {
            if (!functionAttr)
                throw Error(
                    "missing required 'function' attribute in first argument to `builtins.wasm` for non-WASI modules");
            functionName = std::string(
                state.forceStringNoCtx(*functionAttr->value, noPos, "while evaluating the 'function' attribute"));
        }

        debug("calling wasm module");

        auto argId = instance.addValue(argValue);

        if (instance.pre->useWasi) {
            WasiLogger logger{instance};

            auto loggerTrampoline = [](void * data, const unsigned char * buf, size_t len) -> ptrdiff_t {
                auto logger = static_cast<WasiLogger *>(data);
                (*logger)(std::string_view((const char *) buf, len));
                return len;
            };

            WasiConfig wasiConfig;
            wasi_config_set_stdout_custom(wasiConfig.capi(), loggerTrampoline, &logger, nullptr);
            wasi_config_set_stderr_custom(wasiConfig.capi(), loggerTrampoline, &logger, nullptr);
            wasiConfig.argv({"wasi", std::to_string(argId)});
            unwrap(instance.wasmStore.context().set_wasi(std::move(wasiConfig)));

            auto res = instance.getExport<Func>(functionName).call(instance.wasmCtx, {});
            if (!instance.resultId) {
                unwrap(std::move(res));
                throw Error(
                    "Wasm function '%s' from '%s' finished without returning a value",
                    functionName,
                    instance.pre->name);
            }

            auto & vRes = instance.getValue(instance.resultId);
            state.forceValue(vRes, noPos);
            v = vRes;
        } else {
            // FIXME: use the "start" function if present.
            instance.runFunction("nix_wasm_init_v1", {});

            auto res = instance.runFunction(functionName, {(int32_t) argId});
            if (res.size() != 1)
                throw Error(
                    "Wasm function '%s' from '%s' did not return exactly one value", functionName, instance.pre->name);
            if (res[0].kind() != ValKind::I32)
                throw Error(
                    "Wasm function '%s' from '%s' did not return an i32 value", functionName, instance.pre->name);
            auto & vRes = instance.getValue(res[0].i32());
            state.forceValue(vRes, noPos);
            v = vRes;
        }
    } catch (Error & e) {
        e.addTrace(state.positions[noPos], "while executing a Wasm module");
        throw;
    }
}

static RegisterPrimOp primop_wasm(
    {.name = "__wasm",
     .args = {"config", "arg"},
     .doc = R"(
      Call a Wasm function with the specified argument.

      The first argument must be an attribute set with the following attributes:
      - `path`: Path to the Wasm module (mutually exclusive with `wat`)
      - `wat`: WebAssembly Text format source as a string (mutually exclusive with `path`)
      - `function`: Function name to call (required for non-WASI modules, not allowed for WASI modules)

      Exactly one of `path` or `wat` must be specified.

      The second argument is the value to pass to the function.

      WASI mode is automatically enabled if the module imports from `wasi_snapshot_preview1`.

      Example (non-WASI):
      ```nix
      builtins.wasm {
        path = ./foo.wasm;
        function = "fib";
      } 33
      ```

      Example (reading from a WAT file):
      ```nix
      builtins.wasm {
        wat = builtins.readFile ./fib.wat;
        function = "fib";
      } 10
      ```

      Example (WASI):
      ```nix
      builtins.wasm {
        path = ./bar.wasm;
      } { x = 42; }
      ```
     )",
     .impl = prim_wasm,
     .experimentalFeature = Xp::WasmBuiltin});

} // namespace nix
