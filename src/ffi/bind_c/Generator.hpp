#ifndef AGNI_SRC_FFI_BIND_C_GENERATOR_HPP_
#define AGNI_SRC_FFI_BIND_C_GENERATOR_HPP_

#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ffi/bind_c/Options.hpp"
#include "ffi/bind_c/Libclang.hpp"
#include "ffi/bind_c/Manifest.hpp"
#include "ffi/bind_c/Overlay.hpp"
#include "target.hpp"

namespace Agni::BindC
{

auto Text(const LibClang& clang, CXString value) -> std::string;
auto FloatLiteral(double value) -> std::string;
auto EvaluatedLiteral(const LibClang& clang, CXEvalResult result) -> std::string;

// One generator run over a parsed translation unit.
class Generator
{
public:
    Generator(const LibClang& clang, const TargetDescription& target, std::vector<fs::path> bound,
              const Overlay* overlay, bool com, std::map<std::string, std::vector<std::string>> implement = {},
              std::string stripPrefix = {}, std::string dylibTable = {});

    // H9.3a (D-C74): a SAL annotation and the overlay disagree (E0803).
    [[nodiscard]]
    auto Conflicts() const -> const std::vector<std::string>&
    {
        return m_Conflicts;
    }

    // H9.3b: one bound file's raw text, before collect() (COM mode only).
    void ScanMidlText(std::string_view text);

    void Collect(CXTranslationUnit unit);

    // An overlay entry that names nothing bound is a typo or a stale name: its
    // contract / grant would otherwise vanish silently, so each is reported (the
    // parameter level is checked in function()).
    void OverlayUnused();

    // Object-like macros with a body, in bound files, in definition order
    // (R6a.9b).
    [[nodiscard]]
    auto Macros() const -> const std::vector<std::string>&
    {
        return m_Macros;
    }

    // A macro clang evaluated to an integer or floating constant of C type
    // `type`.
    void Constant(const std::string& name, CXType type, const std::string& literal, std::string_view kind = "macro");

    auto TryStringMacro(const std::string& name) -> bool;

    void MacroSkipped(const std::string& name);

    auto Render(const std::string& module, const std::string& headerName) -> std::string;

    [[nodiscard]]
    auto Collisions() const -> const std::vector<std::string>&
    {
        return m_Collisions;
    }

    [[nodiscard]]
    auto Error() const -> const std::string&
    {
        return m_Error;
    }

    [[nodiscard]]
    auto Skips() const -> const std::vector<ManifestSkip>&
    {
        return m_Skips;
    }

    [[nodiscard]]
    auto ManifestItems() const -> std::vector<std::string>;

private:
    static auto AsciiCIdentifierPath(std::string_view name) -> bool;

    struct Location
    {
        std::string m_File;
        unsigned m_Offset = 0;
        auto operator<(const Location& other) const -> bool
        {
            return m_File != other.m_File ? m_File < other.m_File : m_Offset < other.m_Offset;
        }
    };

    // H9.3a: one SAL annotation use and its macro arguments.
    struct SalSite
    {
        std::string m_Name;
        std::vector<std::string> m_Args;
    };

    // H9.3b: one COM vtable slot (a function-pointer field of `XVtbl`).
    struct ComSlot
    {
        std::string m_Name;
        CXType m_Function;
        std::vector<std::string> m_Params; // C parameter names (empty = unnamed)
        // SAL: the slot's file, the offset its name starts at, and each parameter's
        // (previous end, own end] offset window (sal_ sites are read after the
        // visit).
        std::string m_File;
        unsigned m_Begin = 0;
        std::vector<std::pair<unsigned, unsigned>> m_Windows;
        // H9.3d: the slot's Agni parameter types (`this` first) + its result type
        // last.
        std::vector<std::string> m_Types;
    };

    [[nodiscard]]
    auto CursorLocation(CXCursor cursor) const -> Location;

    [[nodiscard]]
    auto InBoundFile(CXCursor cursor) const -> bool;

    [[nodiscard]]
    auto Spelling(CXCursor cursor) const -> std::string;

    void Skip(std::string_view kind, const std::string& name, std::string_view reason);

    // R6a.9c manifest: the bound file `cursor` comes from, relative to its
    // include root.
    [[nodiscard]]
    auto Origin(CXCursor cursor) const -> std::string;

    // Strips the sugar a raw `kind` test must not see: an attributed type (`T*
    // _Nonnull`, kept by CXTranslationUnit_IncludeAttributedTypes so nullability
    // survives) and elaboration.
    [[nodiscard]]
    auto Unwrap(CXType type) const -> CXType;

    // Declared nullability of a C pointer type (`_Nonnull` / `_Nullable`), empty
    // for a non-pointer. Plain C pointers are "unspecified".
    [[nodiscard]]
    auto Nullability(CXType type) const -> std::string;

    // `{ name = "n", nullability = "x" }` (nullability only for pointers).
    [[nodiscard]]
    auto Part(const std::string& name, CXType type, const std::optional<Contract>& contract = std::nullopt) const
        -> std::string;

    // One `[[item]]` table per emitted item, in output order.
    void Note(std::string_view kind, const std::string& agniName, const std::string& cName, const std::string& from,
              const std::string& extra = "");

    // D985: one Agni namespace for every emitted item; a second C entity mapping
    // to a taken name (C tag vs ordinary name, keyword escape `type` vs `type_`)
    // is E0611. CI.3 (D-CI3-1): one `--dylib-table` field, the bound function's
    // type as an extern fn pointer; `@link::name` keeps the C symbol when the
    // Agni name differs. Bounded: a symbol over dylib_table_max_symbol bytes
    // stays out (noted), past dylib_table_max_fields fails.
    void TableField(const std::string& agniName, const std::string& symbol, const char* abi, const std::string& types,
                    const std::string& result);

    auto Claim(const std::string& agniName, std::string_view kind, const std::string& cName) -> bool;

    void TopLevel(CXCursor cursor);

    // Pass 1: object-like macros (evaluated later through clang) and the
    // expansion sites of VK_DEFINE_NON_DISPATCHABLE_HANDLE (their typedefs bind
    // as `distinct`).
    void Preprocessor(CXCursor cursor);

    // H9.3a SAL table (docs/manual/25-native-interop.md#binding-overlays):
    // annotation -> contract kind;
    // `_Ret_maybenull_` is the one result annotation. Others are not read (never
    // guessed).
    static auto SalKind(std::string_view name) -> const char*;

    // H9.3e (D-C357): the MIDL spellings of the unsized SAL annotations
    // (rpcsal.h; wincodec.h, objidlbase.h slots use them) -> the SAL name they
    // mean. Read only to prove a COM wrapper parameter (slot_sal), plus the
    // `deref_inout` marker (never a proof); sized forms
    // (`__RPC__in_ecount_full(n)`) are not listed, so such a parameter stays raw.
    static auto RpcSal(std::string_view name) -> const char*;

    // A sized buffer annotation the contract table does not read
    // (`_Inout_updates_(n)`,
    // `_Outptr_result_buffer_(n)`, `_Out_writes_opt_(n)`, ..): it only tells a
    // slot's pointer parameter is an array, never a single `Com<Y>` out slot
    // (slot_sized), so it carries no contract. H9.3e (D-C358): also the MIDL
    // sized forms (`__RPC__in_ecount_full(n)`,
    // `__RPC__out_bcount_part(n, m)`, `[size_is]` / `[length_is]` slots) and the
    // SAL 1 ones
    // (`__in_ecount(n)`, `_Out_cap_(n)`), so no COM wrapper proves a sized
    // parameter.
    static auto SalSizedName(std::string_view name) -> bool;

    // H9.3e (D-C358): an explicit single-element out-slot annotation on a
    // trailing `Y**` / `void**` / `BSTR*` (exact names; sized forms are
    // sal_sized_name). Without one the trailing result forms (`Com<Y>`, `Com<U>`,
    // `Bstr`) keep the wrapper `unsafe`.
    static auto SingleOutName(std::string_view name) -> bool;

    // The top-level comma-separated arguments of a function-like macro use, each
    // as its tokens' spellings joined without spaces (`_In_reads_(a->n)` ->
    // {"a->n"}); at most `most` (one more collected so a caller sees "too many").
    [[nodiscard]]
    auto MacroArgs(CXCursor cursor, size_t most = 8) const -> std::vector<std::string>;

    // File offset of a source location (0 when it has no file).
    [[nodiscard]]
    auto OffsetOf(CXSourceLocation where) const -> unsigned;

    // A SAL length argument: a sibling parameter, a member path `p->n` from one,
    // or a decimal constant; anything else is not resolved (N27: contract
    // `unknown`, never guessed).
    static auto SalLength(const std::string& arg, const std::set<std::string>& params) -> bool;

    // The source contract of one SAL site; `unknown` (with `why`) for an
    // unresolved length.
    auto SalContract(const SalSite& site, const std::set<std::string>& params, std::string& why) const -> Contract;

    // Merges a source (SAL) and an overlay contract: equal or one-sided -> that
    // one; an `unknown` side yields to the other; otherwise E0803 (source vs
    // binding configuration).
    auto MergeContract(const std::string& where, const std::optional<Contract>& source,
                       const std::optional<Contract>& stated) -> std::optional<Contract>;

    // Where a declaration was expanded from (a macro use site, else its own
    // location).
    [[nodiscard]]
    auto Expansion(CXCursor cursor) const -> Location;

    static auto WellKnown(const std::string& name) -> const char*;

    static auto Scalar(int kind) -> const char*;

    // The Agni `TxN` alias of a C vector type, or nullopt: lanes an integer or
    // float, the whole 64, 128, 256 or 512 bits, and C size = alignment = lanes x
    // lane size (Agni Simd layout).
    auto VectorAlias(CXType type) -> std::optional<std::string>;

    // Value = function signature, Field = struct field (pointers nullable in
    // both: C stores NULL there, and `T*?` is one null-niche word, H4.2c D889),
    // Alias = typedef target (bare: nullability is added where the alias is
    // used), Pointee = behind a pointer (an incomplete struct binds as `c opaque`
    // only here).
    enum class Use
    {
        Value,
        Field,
        Alias,
        Pointee
    };

    // A parameter: as a value, except that an array parameter is a pointer to its
    // element (C11 6.7.6.3p7; Vulkan `const float blendConstants[4]`), nullable
    // like any pointer.
    auto MapParam(CXType type, std::string& reason) -> std::optional<std::string>;

    // Agni spelling of `type`, or nullopt with `reason` set. A pointer in a
    // function signature is nullable (`T*?`, D-C251): C may pass or return NULL
    // and an Agni `T*` is never null. COM HRESULT has a fixed ABI. A Windows
    // header can spell it as long, but c_long changes width when the generated
    // module is checked on LP64.
    [[nodiscard]]
    auto FixedHresult(const std::string& name, CXType type) const -> bool;

    auto MapType(CXType type, Use use, std::string& reason) -> std::optional<std::string>;

    // A null cursor (no definition: incomplete type).
    // CXCursor_FirstInvalid..LastInvalid.
    static auto Invalid(CXCursor cursor) -> bool;

    // H6.1: the Agni ABI name of a function type's convention (`C`, `win64`,
    // `sysv64`, `vectorcall`), or null when Agni has none. The target's own
    // convention, and x64
    // `__stdcall` / `__fastcall` (which x86-64 compilers treat as C), are `C`;
    // `ms_abi` off Windows is `win64`, `sysv_abi` on Windows `sysv64`. Asks the
    // canonical type: unwrap() takes an attributed type's *modified* type, which
    // is the function before `__attribute__((ms_abi))` applied, so its convention
    // is the default.
    [[nodiscard]]
    auto CConvention(CXType function) const -> const char*;

    // `extern C fn(A, B): R` for a C function type (R6a.7); parts map like a
    // signature, so pointers inside are nullable (R6a.7 slice 2). `parts`
    // (H9.3d): each parameter's Agni type in order (`this`, then a member-form
    // result pointer) and, last, the result type (empty = none), for thunk
    // definitions.
    auto FnPointer(CXType function, std::string& reason, std::vector<std::string>* parts = nullptr)
        -> std::optional<std::string>;

    // `pub c enum E: T { a = 1, .. }` (R6a.7 slice 3): T = the enum's integer
    // type on this target, values exact.
    void EnumDecl(CXCursor cursor, const std::string& sourceName);

    // An anonymous enum's constants as `pub const NAME: T = v;` (C uses them as
    // plain ints).
    void EnumConstants(CXCursor cursor);

    using Members = std::pair<std::string, std::vector<std::pair<std::string, std::string>>>;

    auto EnumMembers(CXCursor cursor, std::string& reason) -> std::optional<Members>;

    [[nodiscard]]
    auto ClangType(CXType type) const -> std::string;

    void BindFunction(CXCursor cursor, const std::string& name);

    // `c struct` / `c union` for a record definition; `agni_name` is its Agni
    // name (the typedef name for an anonymous `typedef struct { .. } T;`). A
    // bit-field binds as `@layout::bits(N)` (H3 storage layout = the C layout,
    // D-C253). RF1.e: the first named field of a record, looking through leading
    // anonymous members; it sits at the record's offset 0, so the enclosing
    // record's offset of it is the member's.
    auto FirstLeafField(CXCursor recordCursor) -> std::string;

    void Record(CXCursor cursor, const std::string& cName, const std::string& sourceName);

    void TypedefDecl(CXCursor cursor, const std::string& name);

    // H9.3b: `DEFINE_GUID(IID_X, l, w1, w2, b1, .., b8)` in a bound header: X's
    // IID. Header text is untrusted: exactly 12 arguments, each part an integer
    // literal within its C type, the name an `IID_` identifier; two different
    // values for one name drop the IID (no guessing).
    void DefineGuid(const std::vector<std::string>& args);

    void RecordGuid(const std::string& name, const std::array<unsigned long long, 11>& parts);

    // H9.3b: MIDL headers (wincodec.h, objidlbase.h) carry most IIDs only as
    // `MIDL_INTERFACE("8-4-4-4-12") X` in their C++ section, which a C parse
    // never expands; the bound file's raw text is scanned for that exact shape.
    // Untrusted text: the uuid is exactly 36 characters of hex digits and dashes
    // at fixed positions, the name an ASCII identifier of at most 256 bytes;
    // anything else is ignored. Same conflict rule as DEFINE_GUID.
    void ScanMidl(std::string_view text);

    static auto ParseUuid(std::string_view uuid, std::array<unsigned long long, 11>& parts) -> bool;

    static auto Hex(unsigned long long value) -> std::string;

    // H9.3b: after the visit (slots and interfaces are both known): per interface
    // its IID, the overlay's Share / Transfer grants, and one wrapper method per
    // non-IUnknown slot.
    void ComFinish();

    // A public C record or enum need not promise Copy. Both wrappers and server
    // thunks forward these by-value arguments exactly once.
    auto MoveComValue(CXType arg) -> bool;

    // H9.3d (D-C73, D-C398): Agni-implemented `iface` objects. `ifaceImpl` = one
    // method per slot after IUnknown's with the slot's raw C parameters (callers
    // are foreign code), one generic `extern C` thunk per slot over
    // `com::Object<ifaceVtbl, T>`, and `iface.implement(value)` building the
    // vtable. QueryInterface answers IUnknown, `iface` and each base the caller
    // listed (`--com-implement X:Base`, D-C399; libclang gives C vtables no base
    // list, and a same-shape unrelated interface must not answer S_OK). A listed
    // base needs an IID and slots of its own whose slot list (names + types after
    // `this`) starts `iface`'s (never an IUnknown-only marker such as
    // IAgileObject: that is a promise), since the object hands out one pointer
    // for all of them.
    auto ComServer(const std::string& iface, const std::vector<std::string>& bases, const std::vector<ComSlot>& slots,
                   std::set<std::string>& methods, std::string& reason) -> std::optional<std::string>;

    // `X**` (pointer to pointer to a bound COM interface with an IID): that
    // interface's name. `X* const*` is an input array (ID3D12Device.Evict), never
    // an out-parameter.
    auto ComOutInterface(CXType type) -> std::string;

    // Whether parameter `index` of a slot carries the SAL annotation `name`
    // (`_In_`, `_Inout_`..), spelled as SAL or as its MIDL `__RPC__` form.
    auto SlotSal(const ComSlot& slot, int index, std::string_view name) -> bool;

    // Whether parameter `index` of a slot carries a sized SAL annotation
    // (`_Out_writes_(n)`,
    // `_In_reads_(n)`, `_Inout_updates_(n)`, `_Outptr_result_buffer_(n)`, ..): an
    // array, never the single out slot a `Com<Y>` wrapper passes.
    auto SlotSized(const ComSlot& slot, int index) -> bool;

    // Whether parameter `index` of a slot carries an explicit single-element
    // out-slot annotation (single_out_name: `_COM_Outptr_`, `_Out_`,
    // `__RPC__deref_out_opt`, ..) and no sized one (D-C358).
    auto SlotSingleOut(const ComSlot& slot, int index) -> bool;

    // H9.3e (D-C359): an integer parameter whose name says it counts something
    // (`NumViews`, `cCount`, `nItems`, `cbSize`, `Count`, `BufferSize`,
    // `Length`): SAL / MIDL may annotate the pointer beside it as one element
    // although the callee reads or writes that many.
    static auto CountName(std::string_view name) -> bool;

    // H9.3e (D-C362): an interface parameter whose name says it is a COM
    // aggregation's controlling unknown (`pUnkOuter`, `punkOuter`, `pCtrlUnk`,
    // `pUnkControlling`, `controllingUnknown`, `OuterObject`). The inner object
    // keeps that pointer WITHOUT AddRef (COM aggregation rules), so a borrow
    // would let safe code drop the outer while the inner still delegates AddRef /
    // QueryInterface to it. Matched loosely: a false hit only costs an `unsafe
    // fn`.
    static auto AggregationOuterName(std::string_view name) -> bool;

    auto IntegerType(CXType type) -> bool;

    // H9.3e (D-C360): an integer that holds a CPU / GPU address (d3d12.h
    // `D3D12_CPU_DESCRIPTOR_HANDLE { SIZE_T ptr; }`,
    // `D3D12_GPU_VIRTUAL_ADDRESS`): any typedef or record name on the sugar chain
    // containing `HANDLE` / `ADDRESS` (any case) or listed under overlay
    // `[[address]]`, or a record whose sole field is a pointer-sized integer
    // named `ptr` / `address` / `addr`. Passing one lets the callee write
    // anywhere.
    auto AddressLike(CXType type) -> bool;

    auto GuidPointer(CXType type) -> bool;

    auto VoidOut(CXType type) -> bool;

    // The SDK `BSTR` typedef (`OLECHAR*`, wtypes.h), by name.
    auto BstrType(CXType type) -> bool;

    // `BSTR*` (non-const BSTR): a callee-allocated out-parameter the caller
    // frees.
    auto BstrOut(CXType type) -> bool;

    // H9.3e (D-C354): a pointer-free value type (scalars, enums, structs / arrays
    // of them; never a union or anything holding a raw / fn pointer): passing it,
    // or a reference to it, needs no caller contract.
    auto PointerFree(CXType type, int depth = 0) -> bool;

    // `[[status]]` (D-C72): `iface.method` returns its success code. D-C386
    // (F-032): an entry on a base interface also covers every derived one, i.e. a
    // bound interface whose vtable starts with the base's whole slot list
    // (`IDXGISwapChain.Present` -> `IDXGISwapChain3.Present`).
    auto StatusMethod(const std::string& iface, const std::string& method) -> bool;

    // The bound COM interface a record type is, else empty.
    auto ComInterfaceName(CXType type) -> std::string;

    // One wrapper parameter: its Agni type (empty = not bindable, `reason` set)
    // and how it is passed (`#` = the parameter name). An empty `pass` is a raw C
    // parameter passed as is, which keeps the wrapper `unsafe`; a non-empty one
    // is proved (H9.3e, D-C354).
    struct ComParam
    {
        std::string m_Type;
        std::string m_Pass;
        // A borrowed interface (`&X` / `(&X)?`): proved only under an [[addref]]
        // entry (D-C363).
        bool m_Borrow = false;
    };

    // H9.3e (D-C363): whether the overlay vouches that `iface.method` AddRefs
    // every interface argument it keeps (`[[addref]]` per method or `iface.*`). A
    // callee may retain a borrowed interface pointer WITHOUT AddRef (d3d12.h
    // command lists: debug layer msg 921), and no header shows it, so an
    // unvouched interface borrow keeps the wrapper `unsafe fn`.
    auto AddrefVouched(const std::string& iface, const std::string& method) -> bool;

    // `counted`: the method has a count-like integer parameter (count_name,
    // D-C359), so a pointer is proved only when overlay `[[single]]` names it
    // (`single`).
    auto MapComParam(const ComSlot& slot, int index, CXType arg, std::string& reason, bool counted, bool single)
        -> ComParam;

    // One wrapper `pub fn X.Method(self: &X, ..): R` over a vtable slot (D-C71,
    // D-C72). H9.3e (D-C352..D-C357): `self` is a sealed struct only a live COM
    // object yields, so the wrapper is safe iff every parameter is proved
    // (com_param: values, references SAL / MIDL annotate, Bstr, Com results; an
    // interface borrow only under `[[addref]]`, D-C363) and the overlay has no
    // `[[unsafe]]` entry; else `pub unsafe fn`:
    // - HRESULT + trailing `REFIID, void**` -> `<U: com::Interface>` returning
    // `com::Com<U>`;
    // - HRESULT + trailing `Y**` (Y a COM interface) -> `com::Com<Y>`;
    // - HRESULT + overlay `status` -> the success code as `com::HResult`;
    // - HRESULT + trailing `BSTR*` (not SAL `_Inout_`) -> the callee-allocated
    // `bstr::Bstr`,
    //   caller-owned (H9.3);
    // - other HRESULT -> `fails com::HResult` without a value;
    // - a `BSTR` parameter -> `&bstr::Bstr` (caller-owned borrow, passed with
    // `as_raw()`);
    // - an aggregate result (member form, or the SDK's explicit `R* (X*, R*
    // RetVal)`) -> `R`;
    // - anything else -> the slot's own result.
    auto ComWrapper(const std::string& iface, const ComSlot& slot, std::string& reason) -> std::optional<std::string>;

    const LibClang& m_Clang;
    bool m_Windows;
    bool m_Long64;                                     // C `long` is 64 bits (LP64: every non-Windows 64-bit target)
    std::map<std::string, std::string> m_TypedefTexts; // Agni typedef name -> its mapped type
    std::map<std::string, std::string> m_TypedefCanonical; // -> its canonical C type spelling
    CXTranslationUnit m_Unit = nullptr;
    std::vector<fs::path> m_Bound;
    std::vector<std::string> m_Items;
    std::vector<std::string> m_Constants;
    std::vector<std::string> m_Macros;
    std::set<std::string> m_SeenMacros;
    std::set<Location> m_HandleSites;
    std::map<Location, std::string> m_Enums;
    std::vector<std::pair<Location, CXCursor>> m_AnonymousEnums;
    std::map<std::string, std::string> m_Opaques; // C tag -> Agni opaque name
    std::set<std::string> m_OpaqueNames;          // Agni names that are opaque (pointer-only)
    std::set<std::string> m_Distincts;            // Agni handle names bound as `distinct`
    std::vector<std::string> m_Skipped;
    std::vector<ManifestSkip> m_Skips;
    std::vector<std::string> m_Manifest; // `[[item]]` tables
    struct ConstantNote
    {
        std::string m_AgniName;
        std::string m_CName;
        std::string m_Type;
    };
    std::vector<ConstantNote> m_ConstantNotes; // after the items, like the `.agni`
    std::vector<std::string> m_Collisions;
    std::map<std::string, std::string> m_Names;
    std::map<std::string, std::string> m_EnumConstantValues; // bound anonymous-enum constants
    std::map<Location, std::string> m_Records;
    std::map<Location, std::string> m_Typedefs;
    std::set<std::string> m_SeenFunctions;
    // H9.3a: SAL expansions per bound file, by offset; contracts from the
    // overlay.
    std::map<std::string, std::map<unsigned, SalSite>> m_Sal;
    // Offsets of the sized-buffer annotations sal_kind does not read
    // (sal_sized_name).
    std::map<std::string, std::set<unsigned>> m_SalSized;
    // H9.3e: MIDL `__RPC__in` .. expansions (--com) by offset -> the SAL name
    // (rpc_sal).
    std::map<std::string, std::map<unsigned, std::string>> m_RpcSal;
    // H9.3e (D-C358): offsets of single-element out-slot annotations
    // (single_out_name, --com).
    std::map<std::string, std::set<unsigned>> m_OutSlot;
    // H9.3e (D-C360): overlay `[[address]]` names a type walk reached (the rest
    // are reported).
    std::set<std::string> m_AddressSeen;
    // H9.3e (D-C363): overlay `[[addref]]` keys a borrowed interface argument
    // asked for.
    std::set<std::string> m_AddrefUsed;
    std::map<std::string, unsigned> m_SalFloor; // per file: end of the last function bound
    const Overlay* m_Overlay = nullptr;
    std::vector<std::string> m_Conflicts;
    // H9.3b (D-C71): `--com` mode. Interface `X { lpVtbl: XVtbl* }` + `XVtbl`
    // slots -> a non-null vtable with `this: X*`, member-form aggregate returns,
    // `X impl com::Interface` with the DEFINE_GUID IID, typed wrapper methods on
    // `X`.
    bool m_Com = false;
    // H9.3d --com-implement: interface -> the bases QueryInterface also answers
    // (D-C399)
    std::map<std::string, std::vector<std::string>> m_ComImplement;
    std::string m_StripPrefix;
    // CI.3 (D-CI3-1): `--dylib-table` name (empty = off) and its fields in
    // declaration order.
    std::string m_DylibTable;
    std::vector<std::string> m_TableFields;
    bool m_ComMemory = false; // a wrapper uses memory::Uninit (member-form return)
    bool m_ComGuid = false;   // the output names com::Guid (needs `import
                              // std::os::windows::com`)
    bool m_ComBstr = false;   // a wrapper uses bstr::Bstr (needs `import
                              // std::os::windows::bstr`)
    bool m_ComSlot = false;   // mapping a COM slot / wrapper: unbound record pointee -> void
    bool m_UsesCstr = false;  // `#define` C string literals need `import std::ffi::CStr`
    std::map<std::string, std::string> m_StringMacroValues;
    std::string m_ComThis;                                  // while mapping a vtable: its interface's Agni name
    std::map<std::string, std::vector<ComSlot>> m_ComVtbls; // vtable Agni name -> slots
    std::set<std::string> m_ComPartial;                     // vtables with an untyped (unbound) slot
    std::vector<std::string> m_ComInterfaces;               // in binding order
    std::set<std::string> m_ComWithIid;                     // interfaces given `impl Interface`
    std::map<std::string, std::array<unsigned long long, 11>> m_Guids; // interface -> IID parts
    std::set<std::string> m_BadGuids;                                  // conflicting definitions
    std::string m_Error;
};

void EvaluateMacros(const LibClang& clang, CXIndex index, const fs::path& header,
                    const std::vector<std::string>& arguments, Generator& generator, bool stringMacros);

} // namespace Agni::BindC

#endif // AGNI_SRC_FFI_BIND_C_GENERATOR_HPP_
