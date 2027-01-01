#pragma once

// Typed LLVM IR builder (docs/history.md#typed-ir-builder). Every value carries
// its IR type and every address the type of what it points to; each instruction
// helper checks its operands, then hands the instruction to a Sink (ir/sink.h),
// which prints it (TextSink) or builds it. A mismatch is a compiler bug: it
// records "internal error: IR type mismatch: ..." on the module's IrTypes
// (first error wins) and suppresses further emission, so a mistyped module
// never reaches clang. Checks stay on in every build type: types are interned,
// so a check is a pointer comparison.
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"

namespace Agni::Lowering
{
// What lowering emitted, counted by the IR builder as it hands instructions to
// the sink: the `define`s (helpers and the entry point included) and the
// instruction lines inside them, as the perf gate's functions_lowered /
// ir_instructions counters (equal to counting TextSink lines).
struct IrCounts
{
    uint64_t m_Functions = 0;
    uint64_t m_Instructions = 0;
    // P2 a4 (lower() only): the sorted link names of the other units' functions
    // the CGU referenced (Backend::cross_unit_callees); empty without
    // Partition::cross_unit_inline.
    std::vector<std::string> m_CrossUnitCallees;
};
// R6a.3 (D982 / D844): runtime/args.c hooks the entry shim calls before `main`.
// Set only for POSIX programs importing std::env (args) / std::io (sigpipe);
// with neither the shim stays `main()` (pay for what you use: hello world
// unchanged). R8.1 slice 4 (D-R8.10): programs importing std::thread record the
// main thread's id first (any OS; no argc / argv). R8.5: the TLS model of a
// `thread_local static` (none = an ordinary static). Programs with an entry
// point use local-exec (the cheapest; the object ends up in the executable);
// others (a library linked into foreign code) keep LLVM's general-dynamic
// default.
enum class ThreadLocal : uint8_t
{
    None,
    LocalExec,
    GeneralDynamic
};
struct StartupHooks
{
    bool m_Args = false;
    bool m_IgnoreSigpipe = false;
    bool m_MainThread = false;
    bool m_Executable = false;
    bool m_PanicHookExternal = false;
    std::string m_PanicHook{};
    // SO.2 (D-B4): `main` returns a signed integer; a status narrower than i32
    // sign-extends (zero-extends when unsigned), a wider one truncates.
    bool m_SignedStatus = true;
    // Whether the shim takes `(argc, argv)`.
    [[nodiscard]]
    auto TakesArguments() const -> bool
    {
        return m_Args || m_IgnoreSigpipe;
    }
};
struct IrTypeNode;

// An interned IR type. Two types are equal when their spellings are: `{T}` and
// `{ T }` differ, as two emission sites that spell one Agni type differently
// are a lowering bug.
class IrType
{
public:
    IrType() = default;
    explicit IrType(const IrTypeNode* node) : m_Node(node)
    {
    }
    // A default (null) type is a lowering bug: checked IR APIs record the
    // type-mismatch internal error on IrTypes; direct access falls back to a
    // harmless Void sentinel node instead of dereferencing null.
    auto operator->() const -> const IrTypeNode*
    {
        return m_Node ? m_Node : NullNode();
    }
    auto operator==(IrType other) const -> bool
    {
        return m_Node == other.m_Node;
    }
    auto operator!=(IrType other) const -> bool
    {
        return m_Node != other.m_Node;
    }
    // An arbitrary but stable order, so types key a std::map (scratch pools).
    auto operator<(IrType other) const -> bool
    {
        return std::less<const IrTypeNode*>{}(m_Node, other.m_Node);
    }
    [[nodiscard]]
    auto Raw() const noexcept -> const IrTypeNode*
    {
        return m_Node;
    }
    explicit operator bool() const
    {
        return m_Node != nullptr;
    }
    [[nodiscard]]
    auto Text() const -> const std::string&;

private:
    static auto NullNode() noexcept -> const IrTypeNode*;
    const IrTypeNode* m_Node = nullptr;
};

struct IrTypeHash
{
    auto operator()(IrType t) const noexcept -> size_t
    {
        return std::hash<const IrTypeNode*>{}(t.Raw());
    }
};

// A scalar inside a struct and the field indices that reach it.
struct IrLeaf
{
    IrType m_Type;
    std::vector<size_t> m_Path;
};

struct IrTypeNode
{
    // Vector: only `<N x i8>` as the element of an H3.1b alignment marker `[0 x
    // <N x i8>]`. Half / BFloat: H7.2 `f16` / `bf16` (LLVM half / bfloat).
    enum class Kind
    {
        Void,
        Int,
        Float,
        Double,
        Ptr,
        Struct,
        Array,
        Vector,
        Half,
        BFloat
    } m_Kind = Kind::Void;
    unsigned m_Bits = 0;   // Int
    uint64_t m_Length = 0; // Array, Vector
    IrType m_Element;      // Array, Vector
    // Struct: a literal's fields, or a named struct's body once registered.
    std::vector<IrType> m_Fields;
    bool m_Named = false, m_HasBody = false;
    std::string m_Spelling;
    // Struct: some member before the last is an alignment marker
    // (IrTypes::physical remaps).
    bool m_FieldMarkers = false;
    // Named struct of a `c union` (H3.1b3): source member i has shape
    // union_members[i] at offset 0 (FunctionBuilder::field, FieldOffset); empty
    // otherwise.
    std::vector<IrType> m_UnionMembers = {};
    // Tagged union (`Result<T, E>` or native payload `enum`): physical body is
    // `{ i32 }` (all empty payloads) or `{ i32, payloadUnion }`; logical field
    // `v + 1` projects to field 1 reinterpreted as `m_VariantPayloads[v]`.
    std::vector<IrType> m_VariantPayloads = {};
    bool m_HasTaggedChild = false;
    // Explicit marker bit for private alignment padding `[0 x <N x i8>]`
    // created by IrTypes::AlignMarker (never set on user zero-length SIMD fields).
    bool m_IsAlignMarker = false;
    // Named struct of a `@layout::packed[(N)]` record (H3.2a): source field i has
    // shape packed_members[i].shape (its body member may be a `[S x i8]`
    // stand-in) and the place alignment packed_members[i].align (< its natural
    // alignment, 0 = natural).
    struct PackedMember
    {
        IrType m_Shape;
        uint64_t m_Align = 0;
    };
    std::vector<PackedMember> m_PackedMembers = {};
    // Named struct of a bitfield `c struct` (H3.3a; body = engine bytes): source
    // field i has shape bit_members[i].shape at byte byte_offset; a bitfield
    // (width != 0) holds bits [bit_offset, bit_offset + width) from that byte
    // (FunctionBuilder::load / store).
    struct BitMember
    {
        IrType m_Shape;
        uint64_t m_ByteOffset = 0;
        unsigned m_BitOffset = 0, m_Width = 0;
        bool m_IsSigned = false;
    };
    std::vector<BitMember> m_BitMembers = {};
    // Phase 7B: per-CGU memoized layout, leaves, and flat type (cleared in
    // IrTypes::set_body).
    mutable uint64_t m_CachedSize = std::numeric_limits<uint64_t>::max();
    mutable uint64_t m_CachedAlign = 0;
    mutable bool m_LeavesCached = false;
    mutable std::vector<IrLeaf> m_CachedLeaves = {};
    mutable IrType m_CachedFlat = {};
};

// Owns every type of one module.
class IrTypes
{
public:
    IrTypes();
    IrTypes(const IrTypes&) = delete;
    auto operator=(const IrTypes&) -> IrTypes& = delete;
    auto VoidType() const -> IrType
    {
        return m_Void;
    }
    auto I1() const -> IrType
    {
        return m_I1;
    }
    auto I8() const -> IrType
    {
        return m_I8;
    }
    auto I32() const -> IrType
    {
        return m_I32;
    }
    auto I64() const -> IrType
    {
        return m_I64;
    }
    auto Ptr() const -> IrType
    {
        return m_Ptr;
    }
    auto F32() const -> IrType
    {
        return m_Float;
    }
    auto F64() const -> IrType
    {
        return m_Double;
    }
    auto F16() const -> IrType
    {
        return m_Half;
    }
    auto Bf16() const -> IrType
    {
        return m_Bfloat;
    }
    auto SliceType() const -> IrType
    {
        return m_SliceType;
    }
    auto FatPtrType() const -> IrType
    {
        return m_FatPtrType;
    }
    auto EmptyStruct() const -> IrType
    {
        return m_EmptyStruct;
    }
    auto Integer(unsigned bits) -> IrType;
    // `{ a, b }` when spaced, else `{a, b}` (`{}` when empty).
    auto Literal(const std::vector<IrType>& fields, bool spaced) -> IrType;
    // Literal struct body carrying per-member semantic shapes for packed
    // structs whose physical members include `[S x i8]` stand-ins.
    auto PackedLiteral(const std::vector<IrType>& fields, std::vector<IrTypeNode::PackedMember> packedMembers)
        -> IrType;
    auto Array(uint64_t length, IrType element) -> IrType;
    // H3.1b (history.md#layout-control "One layout engine"): `[0 x <N x i8>]`,
    // zero bytes, alignment N (a power of two <= 2^32) under every datalayout of
    // target.cpp (no vector entries there, so LLVM aligns a vector naturally =
    // its size). A record ends with one to raise its alignment.
    auto AlignMarker(uint64_t alignment) -> IrType;
    // R6a.6: `<N x T>` (C ABI coercions: SysV `<2 x float>`, Win64 128-bit result
    // `<2 x i64>`).
    auto Vector(uint64_t lanes, IrType element) -> IrType;
    // `%name`; field access needs set_body first. The first call for a name runs
    // `on_named`.
    auto Named(const std::string& name) -> IrType;
    // Set by lowering, which defines each named struct on first use
    // (fast-builds-p1c 12a: a CGU declares only the types it touches). Runs after
    // the node exists, so it may call named() again, for the same name (returns
    // the node) or for the types of its fields.
    std::function<void(IrType)> m_OnNamed;
    // Sticky internal error state (first error wins).
    auto HasError() const noexcept -> bool
    {
        return !m_InternalError.empty();
    }
    auto Error() const noexcept -> std::string_view
    {
        return m_InternalError;
    }
    void Fail(const std::string& message) const
    {
        if (m_InternalError.empty())
        {
            m_InternalError = message;
        }
    }
    void FailNullType() const
    {
        Fail("internal error: IR type mismatch: use of a null IR type");
    }
    // Registers the fields of a named struct; registering a different body again
    // records an internal error.
    void SetBody(IrType namedType, const std::vector<IrType>& fields);
    // The fields of a literal struct or of a named struct with a body; nullptr
    // otherwise.
    auto Fields(IrType type) const -> const std::vector<IrType>*;
    // H3.1b2 (D698): the member index of source field `logical` of struct `type`,
    // past the zero-byte field-alignment markers NamedBody puts before
    // over-aligned fields (identity when there are none). Leaf paths (leaves())
    // are already member indices.
    auto Physical(IrType type, size_t logical) const -> size_t;
    // H3.1b3: registers the member shapes of named `c union` struct `named`
    // (after set_body).
    void SetUnion(IrType namedType, std::vector<IrType> members);
    void SetVariantPayloads(IrType namedType, std::vector<IrType> payloads);
    auto TaggedResult(IrType okPayload, IrType errPayload, IrType payloadUnion) -> IrType;
    auto TaggedEnum(IrType payloadUnion, std::vector<IrType> variantPayloads) -> IrType;
    void SetPacked(IrType namedType, std::vector<IrTypeNode::PackedMember> members);
    void SetBits(IrType namedType, std::vector<IrTypeNode::BitMember> members);
    // CheckedIrShape memoization keyed by target context + declaration + name.
    auto FindCheckedShape(const std::string& key) const -> std::optional<IrType>;
    void CacheCheckedShape(const std::string& key, IrType shape);
    // The member shapes of a `c union` named struct; nullptr for every other
    // type.
    static auto UnionMembers(IrType type) -> const std::vector<IrType>*;
    static auto IsAlignMarker(IrType type) -> bool;
    // LLVM's alloc size and ABI alignment of `type` in bytes under every
    // datalayout of target.cpp (all share it: ptr / i64 / double 8, i128 16,
    // natural C struct layout).
    auto AllocSize(IrType type) const -> uint64_t;
    auto Alignment(IrType type) const -> uint64_t;
    // The scalar leaves of a struct in field order (empty structs add none);
    // arrays record an internal error and return an empty vector.
    auto Leaves(IrType type) const -> const std::vector<IrLeaf>&;
    // The IR result type of a Direct value of `type`: `type` itself when its
    // fields are all scalars, else the literal struct of its leaves, so every
    // leaf is one index deep at the call boundary (fast-builds-p1b-plan D26).
    auto Flat(IrType type) -> IrType;

private:
    auto Intern(IrTypeNode node) -> IrType;
    std::unordered_map<std::string, std::unique_ptr<IrTypeNode>, StringHash, std::equal_to<>> m_Nodes;
    std::unordered_map<std::string, IrType, StringHash, std::equal_to<>> m_NamedCache;
    std::unordered_map<std::string, IrType, StringHash, std::equal_to<>> m_CheckedShapeCache;
    std::map<std::pair<IrType, IrType>, IrType> m_ResultCache;
    std::vector<std::unique_ptr<IrTypeNode>> m_ResultNodes;
    IrType m_Void, m_I1, m_I8, m_I32, m_I64, m_Ptr, m_Float, m_Double, m_Half, m_Bfloat;
    IrType m_SliceType, m_FatPtrType, m_EmptyStruct;
    // integer(bits) for bits <= 128, filled on first use.
    std::array<IrType, 129> m_SmallIntegers{};
    mutable std::string m_InternalError;
};

// An operand a Sink produced: an SSA value, a constant, a parameter, an alloca
// or a global. Opaque here: only the Sink that made it knows what it points at
// (ir/sink.h). Two Refs are equal when they name the same operand; a default
// Ref names none.
struct Ref
{
    const void* m_P = nullptr;
    explicit operator bool() const
    {
        return m_P != nullptr;
    }
    auto operator==(const Ref&) const -> bool = default;
};

// An SSA value or a constant operand.
struct Value
{
    IrType m_Type;
    Ref m_Ref;
    // A default Value is no value (void); every value an instruction produced has
    // a type.
    explicit operator bool() const
    {
        return static_cast<bool>(m_Type);
    }
};

// A pointer with the type of what it points to, and the alloca, parameter or
// global it derives from (addressing keeps it), so slot reuse can see pointers
// derived from a slot.
struct Addr
{
    Ref m_Ptr;
    IrType m_Pointee;
    Ref m_Root;
    // H3.2a: the place's guaranteed alignment when below the pointee's natural
    // one (a field of a packed record, or inside one); loads / stores then carry
    // `align N`. 0 = natural.
    uint64_t m_Align = 0;
    // H3.3a: a bitfield place: `bit_width` bits from bit `bit_offset` of the byte
    // at `ptr` (0 = a whole place). load / store read / read-modify-write the
    // covering bytes and zero- / sign-extend (`bit_signed`) or truncate to the
    // field.
    unsigned m_BitOffset = 0, m_BitWidth = 0;
    bool m_BitSigned = false;
    // Escape hatch (counted by scripts/check_lowering_escapes.py): a pointer
    // whose pointee the IR erases by design, such as slice data, allocation
    // results and references. Its root is itself.
    static auto Assume(IrTypes& types, const Value& pointer, IrType pointee) -> Addr;
    [[nodiscard]]
    auto Value(const IrTypes& types) const -> Value
    {
        return {types.Ptr(), m_Ptr};
    }
    // False for a default Addr (no place).
    explicit operator bool() const
    {
        return static_cast<bool>(m_Ptr);
    }
};

// A call argument: a value, or a pointer to a caller copy (Indirect passing).
struct Arg
{
    // NOLINTNEXTLINE(google-explicit-constructor) -- implicit Value->Arg conversion for Call({v, ...})
    Arg(Value value) : m_Value(value)
    {
    }
    Arg(const Addr& address, const IrTypes& types)
        : m_Value(address.Value(types)), m_Pointee(address.m_Pointee), m_Slot(address.m_Ptr)
    {
    }
    Value m_Value;
    IrType m_Pointee;
    // The caller copy an Indirect argument points to (no Ref for a value).
    Ref m_Slot;
};

// An enum attribute lowering puts on a parameter, a result or a function
// (fast-builds-p1b D28): structured, so a sink that builds LLVM objects never
// parses attribute text. text() is the TextSink spelling.
enum class Attribute
{
    NoAlias,
    ReadOnly,
    CapturesNone,
    NonNull,
    NoUndef,
    ZeroExt,
    SignExt,
    InlineHint,
    NoInline,
    AlwaysInline, // H7.5: vendor intrinsic thunks (clang's always_inline)
    NoReturn,
    Cold,
    NoUnwind,
    SanitizeAddress,
    SanitizeThread,
    InReg // H6.1b: a vectorcall HFA / HVA parameter in XMM registers
};
auto Text(Attribute attribute) -> const char*;

// The attributes of one parameter, result or function: enum attributes in
// order, then string key / value pairs (`"probe-stack"="inline-asm"`). An sret
// parameter's `sret(T)` type attribute is Callee::sret. R6a.6b: `byval` (with
// `byval_align`) = a SysV `byval(T) align N` pointer.
struct Attributes
{
    std::vector<Attribute> m_Kinds = {};
    std::vector<std::pair<std::string, std::string>> m_Strings = {};
    IrType m_Byval = {};
    uint64_t m_ByvalAlign = 0;
    uint64_t m_StackAlign = 0; // R6a.6c: `alignstack(N)` (an AAPCS64 HFA / HVA parameter)
    uint64_t m_Align = 0;
    uint64_t m_Dereferenceable = 0;
    [[nodiscard]]
    auto Empty() const -> bool
    {
        return m_Kinds.empty() && m_Strings.empty() && !m_Byval && m_StackAlign == 0 && m_Align == 0 &&
               m_Dereferenceable == 0;
    }
    auto operator==(const Attributes& other) const -> bool = default;
};
// `noalias readonly captures(none)`, `inlinehint "probe-stack"="inline-asm"`:
// each attribute spelled and joined by spaces, enum attributes first ("" when
// empty).
auto AttributesText(const Attributes& attributes) -> std::string;

// R6a.6: how one C-convention parameter or result crosses (lowering/c_abi.cpp).
// Scalar = the value itself (R6a.1); Coerce = the aggregate's bytes loaded as
// `coerce` (Win64 1 / 2 / 4 / 8-byte records -> iN; `align` = the record's
// alignment for that load / store); Indirect = a pointer to a caller copy
// (parameter) or a leading sret pointer (result). R6a.6b SysV x64: Coerce may
// have a second eightbyte `coerce_hi` (bytes 8..), passed as a second IR
// parameter and returned as the literal `{ coerce, coerce_hi }`; an Indirect
// parameter with `byval` is the psABI MEMORY copy on the stack (`byval(T) align
// max(align, 8)`).
struct CPass
{
    enum class Kind : uint8_t
    {
        Scalar,
        Coerce,
        Indirect
    } m_Kind = Kind::Scalar;
    IrType m_Coerce = {};
    uint64_t m_Align = 0;
    IrType m_CoerceHi = {};
    bool m_Byval = false;
    // R6a.7 slice 2: a `T*?` / `(extern C fn ..)?` (IR `{i1, ptr}`) crossing as
    // one C pointer, None = null (Coerce with `coerce` = ptr; the helpers convert
    // both ways).
    bool m_Nullable = false;
    // R6a.6c AArch64: `bytes` = the record's size when the Coerce type is wider
    // (`i64` for 1-7 bytes, `[2 x i64]` for 9-15): loads read only the record's
    // bytes and zero-extend, stores truncate. `stack_align` = the AAPCS64 HFA /
    // HVA `alignstack(8 | 16)` (not Apple / Windows).
    uint64_t m_Bytes = 0;
    uint64_t m_StackAlign = 0;
    // H6.1b vectorcall: an HFA / HVA parameter that got free XMM registers
    // (`inreg`, the literal `{ base.. }` as Coerce).
    bool m_Inreg = false;
    auto operator==(const CPass& other) const -> bool = default;
};

// A function signature, shared by its definition and every call to it.
struct Callee
{
    std::string m_Name;
    IrType m_Result;
    std::vector<IrType> m_Params;
    // Per parameter: the pointee of a pointer to a caller copy, or null.
    std::vector<IrType> m_Pointees;
    // The pointee of a leading `ptr noalias sret(T)` argument, or null.
    IrType m_Sret;
    // Per parameter: attributes printed after its type in the definition and at
    // every call
    // (`zeroext` on a widened bool), or empty. The result's attribute likewise.
    std::vector<Attributes> m_ParamAttributes = {};
    Attributes m_ResultAttributes = {};
    // Extra attributes on the leading `sret` parameter (e.g. nonnull noundef
    // align N dereferenceable(S)).
    Attributes m_SretAttributes = {};
    // R6a.1: an `extern C fn`, defined outside Agni (maybe in a shared library):
    // its declaration keeps default visibility, never the hidden cross-CGU form.
    bool m_Foreign = false;
    // R6a.6: set for an `extern C` / `export C` fn: one entry per source
    // parameter, and the result's (Indirect = sret). Native callees leave
    // c_params empty.
    bool m_CAbi = false;
    std::vector<CPass> m_CParams = {};
    CPass m_CResult = {};
    // H6.1: the LLVM calling convention id (abi_call_conv), 0 = the target's C
    // default.
    unsigned m_CallConv = 0;
    // H9.1a: a C variadic (`i32 (ptr, ...)`): the declaration's type has the
    // first `fixed` params; a call's copy (Backend::c_callee) appends one param
    // per extra argument.
    bool m_Variadic = false;
    size_t m_Fixed = 0;
    // H6.1b: the emitted symbol when it differs from `name` (the registry key): a
    // vectorcall fn spells clang's `\01name@@N` (N = source parameter bytes, each
    // rounded up to 8), since LLVM would count IR parameters (a by-reference
    // record = 8). Read through symbol_of.
    std::string m_Symbol = {};
    auto operator==(const Callee& other) const -> bool = default;
};

// A global's initializer, one of the five forms lowering emits. Integer and
// Floating hold the constant's spelling (decimal digits, hex float bits), Bytes
// the raw bytes of a string (the builder escapes them and appends the NUL),
// Array its elements of type `element`.
struct Init
{
    enum class Kind
    {
        Integer,
        Floating,
        Zero,
        Bytes,
        Array,
        Address,
        Struct
    } m_Kind = Kind::Zero;
    std::string m_Text;
    IrType m_Element;
    std::vector<Init> m_Elements;
    static auto Integer(const std::string& digits) -> Init
    {
        return {Kind::Integer, digits, {}, {}};
    }
    static auto Floating(const std::string& bits) -> Init
    {
        return {Kind::Floating, bits, {}, {}};
    }
    static auto Zero() -> Init
    {
        return {};
    }
    static auto Bytes(const std::string& raw) -> Init
    {
        return {Kind::Bytes, raw, {}, {}};
    }
    static auto Array(IrType element, std::vector<Init> elements) -> Init
    {
        return {Kind::Array, {}, element, std::move(elements)};
    }
    static auto Address(const std::string& globalName) -> Init
    {
        return {Kind::Address, globalName, {}, {}};
    }
    static auto Record(IrType structType, std::vector<Init> fields) -> Init
    {
        return {Kind::Struct, {}, structType, std::move(fields)};
    }
};

// Records the type-mismatch internal error on `types` and returns false unless
// `init` is a valid initializer of a global of `type`: Integer needs an integer
// type, Floating float or double, Zero any sized type, and a Bytes or Array its
// length and element type.
auto CheckInit(const IrTypes& types, IrType type, const Init& init) -> bool;

// The initializer's spelling as a value of `type`: `5`, `0x3FF0000000000000`,
// `zeroinitializer`, `c"a\00"`, `[i32 1, i32 2]`. Checks it first (check_init).
auto InitText(const IrTypes& types, IrType type, const Init& init) -> std::string;
// The same spelling without the check, for an initializer check_init already
// accepted; returns nullopt on an unknown initializer kind.
auto InitSpelling(const Init& init) -> std::optional<std::string>;

// `<sigil>name`, or `<sigil>"name"` when the name holds a character an unquoted
// LLVM identifier cannot (a drop helper or a generic instance names its type:
// `agni_drop$Owner<main.Node>`,
// `%"agni_user_Holder<Pair<u8, i32>>"`); `"`, `\` and control bytes are escaped
// as `\XX`, as LLVM prints them. Both sinks share it: the text sink prints it,
// the API sink strips it (unsigiled).
auto LlvmName(char sigil, const std::string& name) -> std::string;

// The types of a signature as `a, b` (an intrinsic's declaration, a struct
// body).
auto Join(const std::vector<IrType>& types) -> std::string;
// H7.3: an LLVM intrinsic overload suffix (`i32`, `f16`, `v4f32`).
auto IntrinsicSuffix(IrType type) -> std::string;

// The symbol a sink emits for `callee` (Callee::symbol, else its name).
inline auto SymbolOf(const Callee& callee) -> const std::string&
{
    return callee.m_Symbol.empty() ? callee.m_Name : callee.m_Symbol;
}
// Formats the type-mismatch internal error message.
auto TypeMismatchMessage(const std::string& op, const std::string& expected, const std::string& got,
                         const std::string& function) -> std::string;
// Records the type-mismatch internal error on `types`.
void TypeMismatch(const IrTypes& types, const std::string& op, const std::string& expected, const std::string& got,
                  const std::string& function);

class Sink;

// The module level of the typed builder: it checks what it is given, keeps the
// signatures, and hands each declaration to the Sink that prints (or builds)
// it.
class ModuleBuilder
{
public:
    ModuleBuilder(IrTypes& types, Sink& sink) : m_Types(types), m_Sink(sink)
    {
    }
    IrTypes& m_Types;
    [[nodiscard]]
    auto HasError() const noexcept -> bool
    {
        return m_Types.HasError();
    }
    [[nodiscard]]
    auto Error() const noexcept -> std::string_view
    {
        return m_Types.Error();
    }
    void Fail(const std::string& message) const
    {
        m_Types.Fail(message);
    }
    // `define i32 @main()` calling `main`, which takes nothing and returns void
    // or i32 (a void main exits with status 0).
    void EntryPoint(const Callee& main, const StartupHooks& hooks = {});
    // H1.5 slice 5d (D83): `LLVMFuzzerTestOneInput` calling `target`, which takes
    // one Slice<u8> view (ptr, i64) and returns void.
    void FuzzEntryPoint(const Callee& target);
    // L3 (D639): the test runner's `main` over `tests` (each takes nothing,
    // returns void).
    void TestEntryPoint(const std::vector<Callee>& tests, const std::string& list);
    // VG (G1b): the benchmark runner's `main` over `benches` (each takes ptr,
    // returns void).
    void BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list);
    // Appends `name = <linkage> T init` to the globals; the address of the new
    // global.
    auto Global(const std::string& name, const std::string& linkage, IrType type, const Init& init) -> Addr;
    // R6a.7 slice 4: `name = external [dllimport] global T`, defined by C code.
    auto ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Addr;
    // H4.3: a static's `[size x i8]` storage (Sink::static_storage), addressed as
    // `value`.
    auto StaticStorage(const std::string& name, IrType value, uint64_t size, const std::string* image, bool define,
                       bool writable, uint64_t align, ThreadLocal tls) -> Addr;
    // R4d d1: the constant `[N x ptr]` vtable `name` over `slots` (an empty name
    // = a null slot): linkonce_odr hidden in its own comdat when `comdat`, else
    // internal. Its address. d1b (D828): `words` (size, align) follow the slots
    // as inttoptr constants.
    auto Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                const std::vector<uint64_t>& words) -> Addr;
    // R4d d2: the address of `callee` as a `ptr` value (a `fn(..)` pointer).
    auto FunctionAddress(const Callee& callee) -> Value;
    // Registers `body` (a literal struct) as the body of `named` and declares
    // `%name = type <body>`.
    void DefineType(IrType named, IrType body);
    // Records a signature; registering a different one under the same name
    // records an internal error. Prints nothing: a function is declared by its
    // definition, and the runtime's by the sink's own preamble.
    void Declare(const Callee& callee);
    // The registered signature of `name`. On a miss, `resolve` (when set) may
    // supply the signature of a function another CGU defines: it is registered
    // and declared to the sink as an external function (Sink::declare_external).
    // Otherwise a miss records an internal error and returns a dummy Callee.
    auto LookupCallee(const std::string& name) -> const struct Callee&;
    // Registers `callee` (a function another CGU defines) and declares it to the
    // sink as an external function, once; registering a different one under the
    // same name records an internal error.
    auto External(const struct Callee& callee) -> const struct Callee&;
    std::function<std::optional<Callee>(const std::string&)> m_Resolve;
    // Function attributes every definition of this module carries, entry points
    // included, after its own (H1.5 D81 `sanitize_address`): one path for both
    // sinks (h2-6d D689).
    Attributes m_EveryFunction;
    // Records an LLVM intrinsic and declares it to the sink on first use.
    auto Intrinsic(const struct Callee& callee) -> const struct Callee&;
    // What this module emitted so far (the perf gate counters,
    // Lowering::IrCounts): FunctionBuilder counts each definition and each
    // instruction it hands the sink.
    [[nodiscard]]
    auto Counts() const -> const IrCounts&
    {
        return m_Counted;
    }

private:
    friend class FunctionBuilder;
    IrCounts m_Counted;
    Sink& m_Sink;
    std::unordered_map<std::string, Callee, StringHash, std::equal_to<>> m_Callees;
    struct Callee m_InvalidCallee{};
    const struct Callee* m_MemcpyCallee = nullptr;
    const struct Callee* m_MemsetCallee = nullptr;
};

// One parameter of a definition: its attributes (between type and name, may be
// empty) and its
// `%name`. The type comes from the signature.
struct Parameter
{
    Attributes m_Attributes;
    std::string m_Name;
};

enum class Pred
{
    Eq,
    Ne,
    Slt,
    Sle,
    Sgt,
    Sge,
    Ult,
    Ule,
    Ugt,
    Uge
};
enum class FPred
{
    Oeq,
    Une,
    Olt,
    Ole,
    Ogt,
    Oge,
    Uno
};
enum class BinOp
{
    Add,
    Sub,
    Mul,
    SDiv,
    UDiv,
    SRem,
    URem,
    Shl,
    AShr,
    LShr,
    And,
    Or,
    Xor,
    FAdd,
    FSub,
    FMul,
    FDiv,
    // `sdiv exact`: the remainder is known to be zero (pointer diff,
    // history.md#raw-memory).
    ExactSDiv
};
// PtrToAddr drops provenance without exposing it; PtrToInt exposes it; IntToPtr
// picks up an exposed provenance (history.md#raw-memory Provenance lowering,
// D580).
enum class CastOp
{
    Sext,
    Zext,
    Trunc,
    SIToFP,
    UIToFP,
    FPToSI,
    FPToUI,
    FPTrunc,
    FPExt,
    PtrToInt,
    PtrToAddr,
    IntToPtr,
    // H7.5: same total bits, no lane-wise shape rule (vendor intrinsic bodies, <4
    // x i1> -> i4).
    Bitcast
};
enum class Overflow
{
    SAdd,
    UAdd,
    SSub,
    USub,
    SMul,
    UMul
};
// H4.2 (history.md#memory-model B): the C11 orderings as LLVM spells them
// (relaxed = monotonic) and the `atomicrmw` operations Atomic<T> lowers to.
enum class AtomicOrder
{
    Monotonic,
    Acquire,
    Release,
    AcqRel,
    SeqCst
};
enum class AtomicRmw
{
    Xchg,
    Add,
    Sub,
    And,
    Nand,
    Or,
    Xor,
    Max,
    Min,
    UMax,
    UMin
};

// The spelling of each operator in the textual IR (mismatch messages,
// TextSink).
auto Text(AtomicOrder order) -> const char*;
auto Text(AtomicRmw op) -> const char*;
auto Text(Pred pred) -> const char*;
auto Text(FPred pred) -> const char*;
auto Text(BinOp op) -> const char*;
auto Text(CastOp op) -> const char*;
auto Text(Overflow op) -> const char*;

// The function being emitted. One builder serves every function of a module in
// turn: labels are numbered across the module. It keeps every check, type
// computation and label, and composes the compound operations (guard, loops,
// leaf moves, intrinsic calls); each instruction itself is the Sink's.
class FunctionBuilder
{
public:
    FunctionBuilder(IrTypes& types, ModuleBuilder& module) : m_Types(types), m_Module(module), m_Sink(module.m_Sink)
    {
    }
    [[nodiscard]]
    auto HasError() const noexcept -> bool
    {
        return m_Types.HasError();
    }
    [[nodiscard]]
    auto Error() const noexcept -> std::string_view
    {
        return m_Types.Error();
    }
    void Fail(const std::string& message) const
    {
        m_Types.Fail(message);
    }

    // Writes `define <linkage> R @name(<params>) <attributes> {` for the
    // registered signature `callee` (R is its result; an sret signature gets `ptr
    // noalias sret(T) %ret` first), then open()s its body. `parameters` names
    // each signature parameter in order.
    void Define(const std::string& linkage, const Callee& callee, const std::vector<Parameter>& parameters,
                const Attributes& attributes);
    // Starts the body (`entry:`) of `name`, whose header define() already wrote
    // (unit tests open a bare body); `result` is what `ret` must return. close()
    // writes the entry-block slots, the body and `}`.
    void Open(const std::string& functionName, IrType resultType);
    void Close();
    [[nodiscard]]
    auto Function() const -> const std::string&
    {
        return m_Name;
    }

    auto Label() -> std::string;
    // NOLINTNEXTLINE(readability-identifier-naming) -- public API used by tests/backend and tests/llvm_sink
    void begin(const std::string& target);
    // `br label %target`, unless the block already ended.
    void Jump(const std::string& target);
    [[nodiscard]]
    auto Current() const -> const std::string&
    {
        return m_Block;
    }
    [[nodiscard]]
    auto Ended() const -> bool
    {
        return m_Terminated;
    }
    void SetEnded(bool value)
    {
        m_Terminated = value;
    }

    // Entry-block slots: one alloca per name, placed before the body when the
    // function closes.
    auto StackSlot(const std::string& slot, IrType type) -> Addr;
    // An i1 drop flag that starts false.
    auto Flag(const std::string& slot) -> Addr;
    // A store placed with the entry-block slots (parameter spills, live flags).
    void FrameStore(const Value& value, const Addr& dest);
    // A pointer parameter the signature types (an Indirect parameter or `%ret`).
    auto ParamAddr(const std::string& parameterName, IrType pointee) -> Addr;
    // The incoming value of a parameter define() named, typed by the signature (a
    // bool is `i8`).
    auto Argument(const std::string& argumentName) -> Value;

    // Memory.
    auto Load(const Addr& from) -> Value;
    void Store(const Value& value, const Addr& dest);
    // H3.3a: load / store of a bitfield place (Addr::bit_width != 0).
    auto BitLoad(const Addr& from) -> Value;
    void BitStore(const Value& value, const Addr& dest);
    void Memcpy(const Addr& dest, const Addr& from);
    void Memset0(const Addr& dest);
    // `getelementptr inbounds T, ptr base, i32 0, i32 index[, i32 inner]`.
    auto Field(const Addr& base, size_t logical, std::optional<size_t> inner = std::nullopt) -> Addr;
    // `getelementptr inbounds T, ptr base, i32 0, i32 path...`.
    auto At(const Addr& base, const std::vector<size_t>& path) -> Addr;
    // A struct value moved leaf by leaf (IrTypes::leaves), never as one
    // first-class aggregate load or store: FastISel selects neither and hands the
    // whole block to SelectionDAG. `flat` has type IrTypes::flat(dest.pointee):
    // leaf i is its field i.
    void StoreLeaves(const Value& flat, const Addr& dest);
    auto LoadLeaves(const Addr& from) -> std::vector<Value>;
    // `getelementptr [inbounds] [N x T], ptr base, i64 0, i64 index`, to an
    // element of T.
    auto Element(const Addr& array, const Value& index, bool inbounds) -> Addr;
    // `getelementptr inbounds T, ptr base, i64 index`: `index` elements of T past
    // `base`.
    auto Offset(const Addr& base, const Value& index) -> Addr;
    // `getelementptr [inbounds] T, ptr base, i64 index` on a raw pointer value
    // (H2.2a pointer arithmetic): `inbounds` only for add / sub / offset, plain
    // for the wrapping forms.
    auto PointerOffset(const Value& base, IrType element, const Value& index, bool inbounds) -> Value;
    // H2.2b `p.read*()` / `p.write*(v)` through a raw pointer value: `align` 0 =
    // natural.
    auto RawLoad(IrType type, const Value& pointer, unsigned align, bool isVolatile) -> Value;
    void RawStore(const Value& value, const Value& pointer, unsigned align, bool isVolatile);
    // H4.2 Atomic<T>: one atomic instruction on an integer / ptr at `pointer`,
    // `align` = the size (C `_Atomic T`). cmpxchg yields `{ T, i1 }` (old value,
    // success).
    auto AtomicLoad(IrType type, const Value& pointer, unsigned align, AtomicOrder order) -> Value;
    void AtomicStore(const Value& value, const Value& pointer, unsigned align, AtomicOrder order);
    auto AtomicRmw(AtomicRmw op, const Value& pointer, const Value& value, unsigned align, AtomicOrder order) -> Value;
    auto Cmpxchg(const Value& pointer, const Value& expected, const Value& desired, unsigned align, AtomicOrder success,
                 AtomicOrder failure, bool weak) -> Value;
    // `fence [syncscope("singlethread")] order` (compiler_fence = single thread).
    void Fence(AtomicOrder order, bool singleThread);
    // Compiler optimization barrier (`std::hint::black_box`).
    void BlackBoxBarrier(const Value& pointer);
    // CPU spin-wait loop hint (`std::hint::spin_loop`).
    void SpinLoop();
    // `llvm.memmove` / `llvm.memcpy` (`source` a ptr) or `llvm.memset` (`source`
    // an i8) over `bytes` (i64) bytes at raw `dest`.
    void RawMemory(const char* intrinsic, const Value& dest, const Value& source, const Value& bytes);

    // Constants.
    // Not const: the sink interns (or builds) the constant.
    auto Integer(IrType type, const std::string& digits) -> Value;
    // A float or double constant spelled as its bits (`0x...`).
    auto FloatingConstant(IrType type, const std::string& bits) -> Value;
    auto Boolean(bool value) -> Value;
    auto Poison(IrType type) -> Value;
    auto NullPointer() -> Value;
    // The alloc size of `type` as an i64 literal (IrTypes::alloc_size).
    auto SizeOf(IrType type) -> Value;
    // `i1` constant of a value: true / false when `value` is a constant `i1`
    // (`true` / `false` / `1` / `0`), else nothing.
    [[nodiscard]]
    auto KnownBool(const Value& value) const -> std::optional<bool>;

    // Scalar operations.
    auto Icmp(Pred pred, const Value& a, const Value& b) -> Value;
    auto Fcmp(FPred pred, const Value& a, const Value& b) -> Value;
    auto Select(const Value& condition, const Value& a, const Value& b) -> Value;
    auto Binary(BinOp op, const Value& a, const Value& b) -> Value;
    auto Fneg(const Value& a) -> Value;
    auto Cast(CastOp op, const Value& value, IrType to) -> Value;
    auto Extract(const Value& aggregate, size_t index) -> Value;
    auto Insert(const Value& aggregate, const Value& value, size_t index) -> Value;
    // `call { T, i1 } @llvm.<op>.with.overflow.<T>(T a, T b)` (`<N x i1>` for a
    // vector T).
    auto Overflow(Overflow op, const Value& a, const Value& b) -> Value;
    // H7.3 vector operations. `i1`, or `<N x i1>` for a `<N x T>` operand.
    auto TruthType(IrType type) -> IrType;
    auto ExtractElement(const Value& vector, const Value& index) -> Value;
    auto InsertElement(const Value& vector, const Value& value, const Value& index) -> Value;
    // `shufflevector a, b, <mask>`: each mask entry < 2N picks a lane of `a` then
    // `b`.
    auto Shuffle(const Value& a, const Value& b, const std::vector<uint32_t>& mask) -> Value;
    // `<lanes x T>` with every lane `lane`.
    auto Splat(const Value& lane, uint64_t lanes) -> Value;
    // `call returns @<intrinsic>(arguments..)` of an LLVM intrinsic (overloads
    // named by the caller, see intrinsic_suffix).
    auto IntrinsicCall(const std::string& intrinsic, IrType returns, const std::vector<Value>& arguments) -> Value;
    auto Phi(IrType type, const std::vector<std::pair<Value, std::string>>& incoming) -> Value;

    // Control flow. Terminators end the block.
    void Br(const Value& condition, const std::string& yes, const std::string& no);
    void BrWeighted(const Value& condition, const std::string& yes, const std::string& no, uint32_t yesWeight,
                    uint32_t noWeight);
    // Up to `switch_chain_limit` cases lower as an `icmp eq` + `br` chain, more
    // as a `switch`. FastISel selects no `switch` (its block goes to
    // SelectionDAG); a chain stays on FastISel (fast-builds step 6: lowering_mix
    // ISel 118 -> 63 ms). 4 is chosen, not tuned: a longer chain is a linear scan
    // at O0, so larger matches keep the `switch`. A chain reaches case 2.. from
    // new blocks, not the switch block: a target that needs a phi naming its
    // predecessor must not be a chained case (phi() checks this).
    static constexpr size_t k_SwitchChainLimit = 4;
    void Switch(const Value& value, const std::string& otherwise,
                const std::vector<std::pair<Value, std::string>>& cases);
    void Ret();
    void Ret(const Value& value);
    void Unreachable();
    // Branches on `failure` to a block that calls agni_panic(message, source,
    // line, column).
    void Guard(const Value& failure, const Addr& message, const Addr& source, size_t lineNumber, size_t column);
    // for (i = 0; i < count; ++i) body(i), with an i64 counter in an entry-block
    // slot.
    void CounterLoop(const Value& count, const std::function<void(const Value&)>& loopBody);

    // Checks arity, every argument and the sret pointee against the signature.
    // Returns the result, or nothing for a void or sret call.
    auto Call(const Callee& callee, const std::vector<Arg>& arguments, const Addr* sret = nullptr)
        -> std::optional<Value>;
    // R4d d1: the same call through the function pointer `target` (a vtable
    // slot); `signature` names no function, only the parameter and result types
    // and attributes.
    auto CallIndirect(const Callee& signature, const Value& target, const std::vector<Arg>& arguments,
                      const Addr* sret = nullptr) -> std::optional<Value>;

private:
    auto CallThrough(const Callee& callee, const Value* target, const std::vector<Arg>& arguments, const Addr* sret)
        -> std::optional<Value>;
    void Mismatch(const std::string& op, IrType expected, IrType got) const;
    void Mismatch(const std::string& op, const std::string& expected, IrType got) const;
    // The sink, for one instruction line (counted, ModuleBuilder::counts).
    auto Emit() -> Sink&
    {
        ++m_Module.m_Counted.m_Instructions;
        return m_Sink;
    }
    // A GEP, counted only when the sink did not fold it to a constant (W1b).
    auto Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds) -> Ref;
    // `op` is a literal, so a passing check builds no text.
    auto Expect(const char* op, IrType expected, IrType got) const -> bool;
    IrTypes& m_Types;
    ModuleBuilder& m_Module;
    Sink& m_Sink;
    std::string m_Name, m_Block;
    IrType m_Result;
    // The parameters define() named -> their signature types (argument()).
    std::unordered_map<std::string, IrType, StringHash, std::equal_to<>> m_ParameterTypes;
    // Per function (reset by define()); 64-bit: a function may be any size, so a
    // 32-bit counter would be a program-size cap (and signed overflow undefined).
    uint64_t m_LabelId = 0, m_CounterId = 0;
    bool m_Terminated = false;
    // The entry-block slots of this function by name: one alloca per name, one
    // Ref per slot.
    std::unordered_map<std::string, Ref, StringHash, std::equal_to<>> m_Slots;
    // Blocks that ended in a compare chain (switch_) -> the successors they
    // really branch to. phi() checks an incoming edge from such a block against
    // it.
    std::unordered_map<std::string, std::vector<std::string>, StringHash, std::equal_to<>> m_ChainSuccessors;
    // Reusable scratch buffer for GEP index vectors (avoids heap churn in
    // field()/at()/element()).
    std::vector<std::pair<IrType, Ref>> m_GepIndicesBuf;
};
} // namespace Agni::Lowering
