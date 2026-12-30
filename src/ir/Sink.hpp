#pragma once

// Where the typed builder's instructions go. FunctionBuilder / ModuleBuilder
// (ir/builder.h) check every operand and compute every type, label and
// composite operation; a Sink only records one already-checked instruction or
// declaration and returns the Ref of its result. TextSink prints the textual
// IR; a Sink that builds LLVM objects implements the same interface
// (fast-builds P1b step 10). Refs belong to the Sink that made them.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"

namespace Agni::Lowering
{
// H1.2a: an Agni type as debug info describes it, built by lowering
// (debug_types.cpp) so a sink needs no checker types. `key` is the type's
// identity (a sink caches its node by it).
struct DebugType
{
    enum class Kind
    {
        Signed,
        Unsigned,
        Boolean,
        Float,
        Character,
        Struct,
        Reference,
        Typedef,
        Enumeration, // C-like enum, or the tag of an enum / optional / result
                     // (H1.2b)
        Pointer,     // `own T`
        // A use of a struct / enum still being described (recursion through `own T`
        // / `&T`): same key as `definition`, which a sink describes in full or
        // forward-declares.
        Forward,
        Array, // H1.2c: `T[N]`, `count` elements of `target`
        // Not described (an unsized `T[]` referent): name + size only.
        Opaque
    } m_Kind = Kind::Opaque;
    std::string m_Key, m_Name;
    uint64_t m_SizeBits = 0;
    uint32_t m_AlignBits = 0;
    struct Member
    {
        std::string m_Name;
        uint64_t m_OffsetBits = 0;
        std::shared_ptr<const DebugType> m_Type;
        // H3.3a: a bitfield's width (0 = whole member) and the bit offset of its
        // storage unit (the aligned unit of the declared type holding it, as clang
        // emits).
        uint64_t m_BitSize = 0, m_StorageOffsetBits = 0;
    };
    std::vector<Member> m_Members;             // Struct
    std::shared_ptr<const DebugType> m_Target; // Reference, Typedef, Pointer, Array
    uint64_t m_Count = 0;                      // Array
    bool m_MutableReference = false;
    bool m_EnumSigned = false;
    std::vector<std::pair<std::string, int64_t>> m_Enumerators; // Enumeration
    const DebugType* m_Definition = nullptr;                    // Forward: owned by the lowering's type cache
};
using DebugSignature = std::vector<std::shared_ptr<const DebugType>>;
class Sink
{
public:
    virtual ~Sink() = default;

    // Module.
    // `%name = type <body>`: registers the body of a named struct (the builder
    // checked it).
    virtual void NamedType(IrType named, IrType body) = 0;
    // A global of `type` with `init` (the builder checked the pair); the address
    // of the global.
    virtual auto Global(const std::string& name, const std::string& linkage, IrType type, const Init& init) -> Ref = 0;
    // R6a.7 slice 4: a global the module reads / writes but C code defines (no
    // initializer); `dllimport` = Windows DLL data, addressed through
    // `__imp_name`.
    virtual auto ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Ref = 0;
    // H4.3: a `static` item, hidden and aligned to `align`: defined with `*init`
    // (`constant` unless `writable`), or with a null `init` declared for another
    // CGU's definition.
    virtual auto StaticStorage(const std::string& name, IrType type, const Init* init, bool writable, uint64_t align,
                               ThreadLocal tls) -> Ref = 0;
    // An external function the module calls but does not define: an LLVM
    // intrinsic, declared on first use. The module's own functions and the
    // runtime's are not declared here.
    virtual void Declare(const Callee& callee) = 0;
    // A function another CGU defines (fast-builds-p1c D34): `declare hidden` with
    // the full signature (sret and parameter attributes), so a call to it binds
    // within the executable.
    virtual void DeclareExternal(const Callee& callee) = 0;
    // `define i32 @main() <attributes>` calling the checked `main`; with `hooks`
    // it takes (argc, argv) and calls the runtime hooks first.
    virtual void EntryPoint(const Callee& main, const Attributes& attributes, const StartupHooks& hooks) = 0;
    // H1.5 slice 5d (D83): `define i32 @LLVMFuzzerTestOneInput(ptr, i64)` passing
    // the bytes to `target` (a `(ptr, i64) -> void` Slice<u8> view) and returning
    // 0; `attributes` as for entry_point.
    virtual void FuzzEntryPoint(const Callee& target, const Attributes& attributes) = 0;
    // L3 (D639): `define i32 @main(i32, ptr)` passing argc / argv, the test
    // count, a private
    // `[N x ptr]` table of the `tests` (each `() -> void`) and the NUL-terminated
    // `list` (one line per test) to the runtime's `agni_test_main`, returning its
    // status.
    virtual void TestEntryPoint(const std::vector<Callee>& tests, const std::string& list,
                                const Attributes& attributes) = 0;
    // VG (G1b): `define i32 @main(i32, ptr)` passing argc / argv, the bench
    // count, a private
    // `[N x ptr]` table of the `benches` (each `(ptr) -> void`) and
    // NUL-terminated `list`.
    virtual void BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list,
                                 const Attributes& attributes) = 0;

    // Function. `define` writes the header of a registered signature; `open`
    // starts the body; `close` ends it. Entry-block slots come before the body,
    // in creation order. `linkage` is `internal`, `private`, `hidden` (external,
    // hidden visibility) or `linkonce_odr hidden` (also placed in a comdat `any`
    // of its own name, D34).
    virtual void Define(const std::string& linkage, const Callee& callee, const std::vector<Parameter>& parameters,
                        const Attributes& attributes) = 0;
    virtual void Open(const std::string& name, IrType result) = 0;
    virtual void Close() = 0;
    // NOLINTNEXTLINE(readability-identifier-naming) -- virtual interface overridden in src/backend/
    virtual void begin(const std::string& label) = 0;
    // The incoming value of the parameter `define` named (`%ret` for the sret
    // one).
    virtual auto ParamRef(const std::string& name) -> Ref = 0;
    virtual auto FrameAlloca(const std::string& slot, IrType type) -> Ref = 0;
    // A store placed with the entry-block slots.
    virtual void FrameStore(Ref value, IrType type, Ref dest) = 0;

    // Constants.
    virtual auto Integer(IrType type, const std::string& digits) -> Ref = 0;
    // A float or double constant spelled as its bits (`0x...`).
    virtual auto Floating(IrType type, const std::string& bits) -> Ref = 0;
    virtual auto Poison(IrType type) -> Ref = 0;
    virtual auto Boolean(bool value) -> Ref = 0;
    // The value of an `i1` constant, or nothing for any other operand.
    [[nodiscard]]
    virtual auto KnownBool(Ref value) const -> std::optional<bool> = 0;

    // Operations: the types are the operands' (checked by the builder).
    virtual auto Load(IrType type, Ref from) -> Ref = 0;
    virtual void Store(IrType type, Ref value, Ref dest) = 0;
    // H2.2b raw access: an explicit `align` (0 = natural) and the volatile flag.
    virtual auto LoadAccess(IrType type, Ref from, unsigned align, bool isVolatile) -> Ref = 0;
    // `ptr null` (H2.2a `memory::without_provenance`: a GEP from null, no
    // inttoptr).
    virtual auto NullPointer() -> Ref = 0;
    virtual void StoreAccess(IrType type, Ref value, Ref dest, unsigned align, bool isVolatile) = 0;
    // H4.2 atomics (the builder checked the operand types; `align` is always
    // explicit).
    virtual auto AtomicLoad(IrType type, Ref from, unsigned align, AtomicOrder order) -> Ref = 0;
    virtual void AtomicStore(IrType type, Ref value, Ref dest, unsigned align, AtomicOrder order) = 0;
    virtual auto AtomicRmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align, AtomicOrder order)
        -> Ref = 0;
    virtual auto Cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align, AtomicOrder success,
                         AtomicOrder failure, bool weak) -> Ref = 0;
    virtual void Fence(AtomicOrder order, bool singleThread) = 0;
    // Compiler optimization barrier (`std::hint::black_box`): opaque
    // side-effecting asm call.
    virtual void BlackBoxBarrier(Ref pointer) = 0;
    // CPU spin-wait loop hint (`std::hint::spin_loop`).
    virtual void SpinLoop() = 0;
    // One `getelementptr` of `source` from `base` by the typed indices.
    virtual auto Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds)
        -> Ref = 0;
    // True when the operation that made `value` folded to a constant (no
    // instruction line): a GEP with constant indices on a global, on null or on
    // such a fold (W1b, the IRBuilder's DataLayout-free fold; the builder counts
    // only real instructions).
    [[nodiscard]]
    virtual auto Folded(Ref value) const -> bool = 0;
    virtual auto Icmp(Pred pred, IrType type, Ref a, Ref b) -> Ref = 0;
    virtual auto Fcmp(FPred pred, IrType type, Ref a, Ref b) -> Ref = 0;
    // `select i1 condition, T a, T b` (R6a.7 slice 2: the C null niche of `T*?`).
    virtual auto Select(IrType type, Ref condition, Ref a, Ref b) -> Ref = 0;
    virtual auto Binary(BinOp op, IrType type, Ref a, Ref b) -> Ref = 0;
    virtual auto Fneg(IrType type, Ref a) -> Ref = 0;
    virtual auto Cast(CastOp op, IrType from, Ref value, IrType to) -> Ref = 0;
    // One index deep: D26 made every aggregate access a single field.
    virtual auto Extract(IrType aggregate, Ref value, size_t index) -> Ref = 0;
    virtual auto Insert(IrType aggregate, Ref value, IrType elementType, Ref element, size_t index) -> Ref = 0;
    // H7.3 vectors: `extractelement` / `insertelement` with an i64 index,
    // `shufflevector` with a constant i32 mask (result = `<mask.size() x lane>`).
    virtual auto ExtractElement(IrType vector, Ref value, Ref index) -> Ref = 0;
    virtual auto InsertElement(IrType vector, Ref value, Ref element, Ref index) -> Ref = 0;
    virtual auto Shuffle(IrType vector, Ref a, Ref b, IrType result, const std::vector<uint32_t>& mask) -> Ref = 0;
    virtual auto Phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) -> Ref = 0;
    // The result of the call, or no Ref for a void one; `sret` is the sret
    // pointer when the signature has one.
    virtual auto Call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) -> Ref = 0;
    // R4d d1: a call through the function pointer `target` with `signature` (its
    // name unused).
    virtual auto CallIndirect(const Callee& signature, Ref target, const std::vector<Ref>& arguments, Ref sret)
        -> Ref = 0;
    // R4d d1: the vtable global `name = <linkage> constant [N x ptr] [ptr @slot,
    // ..]` (`ptr null` for a slot with an empty name); `comdat` = `linkonce_odr
    // hidden` in a comdat of its own name (one copy per program), else
    // `internal`. Its address. d1b (D828): `words` follow the slots as `ptr
    // inttoptr (i64 w to ptr)` (size, align).
    virtual auto Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                        const std::vector<uint64_t>& words) -> Ref = 0;
    // R4d d2: `ptr @name`, the address of a function (a `fn(..)` pointer value).
    virtual auto FunctionAddress(const Callee& callee) -> Ref = 0;

    // Terminators.
    virtual void Br(const std::string& target) = 0;
    virtual void CondBr(Ref condition, const std::string& yes, const std::string& no) = 0;
    virtual void CondBrWeighted(Ref condition, const std::string& yes, const std::string& no, uint32_t yesWeight,
                                uint32_t noWeight) = 0;
    virtual void Switch(IrType type, Ref value, const std::string& otherwise,
                        const std::vector<std::pair<Ref, std::string>>& cases) = 0;
    virtual void Ret(IrType type, Ref value) = 0;
    virtual void RetVoid() = 0;
    virtual void Unreachable() = 0;

    // Debug info (H1.1, D75): called only when LoweringOptions::debug != None, so
    // a debug-off build makes no call; the default ignores them (TextSink prints
    // no metadata). The unit the functions that follow belong to: `directory` +
    // `file` after remapping.
    virtual void DebugFile(const std::string& /*directory*/, const std::string& /*file*/)
    {
    }
    // The function define() just started is `name` (`link_name` in the object)
    // declared at `line` (its subprogram). `signature` (H1.2c, debug = full only;
    // else empty) = the return type (null for `void`) then each parameter's type.
    virtual void DebugFunction(const std::string& /*name*/, const std::string& /*link_name*/, size_t /*line*/,
                               const DebugSignature& /*signature*/)
    {
    }
    // The function define() just started is compiler-made (a drop helper): an
    // artificial subprogram at line 0, so calls inlined from it keep a location
    // (H1.2a).
    virtual void DebugArtificial(const std::string& /*link_name*/)
    {
    }
    // H1.2a: a parameter (`argument` 1-based) or local (`argument` 0) named
    // `name` of `type`, declared at line / column in the innermost scope, living
    // at `storage` (a frame slot or an indirect parameter's pointer) for its
    // whole scope. Called only at debug = full, at the point the variable comes
    // into scope, with the instruction position in an open block.
    virtual void DebugVariable(const std::string& /*name*/, size_t /*line*/, size_t /*column*/,
                               const DebugType& /*type*/, Ref /*storage*/, unsigned /*argument*/,
                               std::optional<uint64_t> /*derefOffset*/ = std::nullopt)
    {
    }
    // The source position the instructions that follow come from (1-based line
    // and column).
    virtual void Location(size_t /*line*/, size_t /*column*/)
    {
    }
    // A lexical block (a `{ ... }` body) opens at line / column, or the innermost
    // one closes.
    virtual void ScopeOpen(size_t /*line*/, size_t /*column*/)
    {
    }
    virtual void ScopeClose()
    {
    }
};

} // namespace Agni::Lowering
