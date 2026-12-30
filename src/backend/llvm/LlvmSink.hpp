#pragma once

#include <llvm-c/DebugInfo.h>
#include <llvm-c/Types.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/SinkResources.hpp"
#include "base/StringHash.hpp"
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "lowering/api/Options.hpp"
#include "Target.hpp"

namespace Agni
{

class LlvmSink final : public Lowering::Sink
{
public:
    // Builds module `name` in `context` (one context per built module: a named
    // struct in a shared context would be renamed `%T.0`, W5). The datalayout and
    // triple come from `target` and are set before the first instruction (W4).
    // `keep_names` names every value as TextSink spells it
    // (`%v3`, slots, labels; the sink_check mode, D22); otherwise the context
    // discards local names (LLVMContextSetDiscardValueNames).
    LlvmSink(const LlvmApi& llvm, LLVMContextRef llvmContext, const std::string& name, const TargetDescription& target,
             bool keepValueNames);
    ~LlvmSink() override;
    LlvmSink(const LlvmSink&) = delete;
    auto operator=(const LlvmSink&) -> LlvmSink& = delete;
    // The built module, now owned by the caller (the sink no longer disposes it).
    auto TakeModule() -> LLVMModuleRef;
    [[nodiscard]]
    auto Error() const noexcept -> const std::string&
    {
        return m_Error;
    }

    void NamedType(Lowering::IrType namedStruct, Lowering::IrType structBody) override;
    auto Global(const std::string& name, const std::string& linkage, Lowering::IrType ir, const Lowering::Init& init)
        -> Lowering::Ref override;
    auto ExternalGlobal(const std::string& name, Lowering::IrType ir, bool dllimport) -> Lowering::Ref override;
    auto StaticStorage(const std::string& name, Lowering::IrType ir, const Lowering::Init* init, bool writable,
                       uint64_t align, Lowering::ThreadLocal tls) -> Lowering::Ref override;
    void Declare(const Lowering::Callee& callee) override;
    void DeclareExternal(const Lowering::Callee& callee) override;
    void EntryPoint(const Lowering::Callee& main, const Lowering::Attributes& attributes,
                    const Lowering::StartupHooks& hooks) override;
    void TestEntryPoint(const std::vector<Lowering::Callee>& tests, const std::string& list,
                        const Lowering::Attributes& attributes) override;
    void BenchEntryPoint(const std::vector<Lowering::Callee>& benches, const std::string& list,
                         const Lowering::Attributes& attributes) override;
    void FuzzEntryPoint(const Lowering::Callee& target, const Lowering::Attributes& attributes) override;
    void Define(const std::string& linkage, const Lowering::Callee& callee,
                const std::vector<Lowering::Parameter>& parameterList, const Lowering::Attributes& attributes) override;
    void Open(const std::string& name, Lowering::IrType result) override;
    void Close() override;
    void begin(const std::string& label) override;
    auto ParamRef(const std::string& name) -> Lowering::Ref override;
    auto FrameAlloca(const std::string& slot, Lowering::IrType ir) -> Lowering::Ref override;
    void FrameStore(Lowering::Ref stored, Lowering::IrType type, Lowering::Ref dest) override;
    auto Integer(Lowering::IrType ir, const std::string& digits) -> Lowering::Ref override;
    auto Floating(Lowering::IrType ir, const std::string& bits) -> Lowering::Ref override;
    auto Poison(Lowering::IrType ir) -> Lowering::Ref override;
    auto Boolean(bool truth) -> Lowering::Ref override;
    [[nodiscard]]
    auto KnownBool(Lowering::Ref operand) const -> std::optional<bool> override;
    auto Load(Lowering::IrType ir, Lowering::Ref from) -> Lowering::Ref override;
    void Store(Lowering::IrType type, Lowering::Ref stored, Lowering::Ref dest) override;
    auto LoadAccess(Lowering::IrType ir, Lowering::Ref from, unsigned align, bool isVolatile) -> Lowering::Ref override;
    auto NullPointer() -> Lowering::Ref override;
    void StoreAccess(Lowering::IrType type, Lowering::Ref stored, Lowering::Ref dest, unsigned align,
                     bool isVolatile) override;
    auto AtomicLoad(Lowering::IrType ir, Lowering::Ref from, unsigned align, Lowering::AtomicOrder order)
        -> Lowering::Ref override;
    void AtomicStore(Lowering::IrType type, Lowering::Ref stored, Lowering::Ref dest, unsigned align,
                     Lowering::AtomicOrder order) override;
    auto AtomicRmw(Lowering::AtomicRmw op, Lowering::IrType type, Lowering::Ref dest, Lowering::Ref operand,
                   unsigned align, Lowering::AtomicOrder order) -> Lowering::Ref override;
    auto Cmpxchg(Lowering::IrType type, Lowering::Ref dest, Lowering::Ref expected, Lowering::Ref desired,
                 unsigned align, Lowering::AtomicOrder success, Lowering::AtomicOrder failure, bool weak)
        -> Lowering::Ref override;
    void Fence(Lowering::AtomicOrder order, bool singleThread) override;
    void BlackBoxBarrier(Lowering::Ref pointer) override;
    void SpinLoop() override;
    auto Gep(Lowering::IrType source, Lowering::Ref base,
             const std::vector<std::pair<Lowering::IrType, Lowering::Ref>>& indices, bool inbounds)
        -> Lowering::Ref override;
    [[nodiscard]]
    auto Folded(Lowering::Ref foldedValue) const -> bool override;
    auto Icmp(Lowering::Pred pred, Lowering::IrType type, Lowering::Ref a, Lowering::Ref b) -> Lowering::Ref override;
    auto Fcmp(Lowering::FPred pred, Lowering::IrType type, Lowering::Ref a, Lowering::Ref b) -> Lowering::Ref override;
    auto Select(Lowering::IrType type, Lowering::Ref condition, Lowering::Ref a, Lowering::Ref b)
        -> Lowering::Ref override;
    auto Binary(Lowering::BinOp op, Lowering::IrType type, Lowering::Ref a, Lowering::Ref b) -> Lowering::Ref override;
    auto Fneg(Lowering::IrType type, Lowering::Ref a) -> Lowering::Ref override;
    auto Cast(Lowering::CastOp op, Lowering::IrType from, Lowering::Ref operand, Lowering::IrType to)
        -> Lowering::Ref override;
    auto Extract(Lowering::IrType, Lowering::Ref aggregate, size_t index) -> Lowering::Ref override;
    auto Insert(Lowering::IrType, Lowering::Ref aggregate, Lowering::IrType elementType, Lowering::Ref element,
                size_t index) -> Lowering::Ref override;
    auto ExtractElement(Lowering::IrType, Lowering::Ref vector, Lowering::Ref index) -> Lowering::Ref override;
    auto InsertElement(Lowering::IrType, Lowering::Ref vector, Lowering::Ref element, Lowering::Ref index)
        -> Lowering::Ref override;
    auto Shuffle(Lowering::IrType vector, Lowering::Ref a, Lowering::Ref b, Lowering::IrType result,
                 const std::vector<uint32_t>& mask) -> Lowering::Ref override;
    auto Phi(Lowering::IrType ir, const std::vector<std::pair<Lowering::Ref, std::string>>& incoming)
        -> Lowering::Ref override;
    auto Call(const Lowering::Callee& callee, const std::vector<Lowering::Ref>& arguments, Lowering::Ref sret)
        -> Lowering::Ref override;
    auto CallIndirect(const Lowering::Callee& callee, Lowering::Ref target, const std::vector<Lowering::Ref>& arguments,
                      Lowering::Ref sret) -> Lowering::Ref override;
    auto Vtable(const std::string& name, bool comdat, const std::vector<Lowering::Callee>& slots,
                const std::vector<uint64_t>& words) -> Lowering::Ref override;
    auto FunctionAddress(const Lowering::Callee& callee) -> Lowering::Ref override;
    void Br(const std::string& target) override;
    void CondBr(Lowering::Ref condition, const std::string& yes, const std::string& no) override;
    void CondBrWeighted(Lowering::Ref condition, const std::string& yes, const std::string& no, uint32_t yesWeight,
                        uint32_t noWeight) override;
    void Switch(Lowering::IrType type, Lowering::Ref operand, const std::string& otherwise,
                const std::vector<std::pair<Lowering::Ref, std::string>>& cases) override;
    void Ret(Lowering::IrType type, Lowering::Ref returned) override;
    void RetVoid() override;
    void Unreachable() override;

    // Debug info (H1.1, D75). EnableDebug() before lowering turns the hooks on:
    // one compile unit per module (CodeView or DWARF 5 per target, D287 module
    // flags), TakeModule() finalizes it.
    void EnableDebug(LoweringOptions::Debug level);
    void DebugFile(const std::string& directory, const std::string& file) override;
    void DebugFunction(const std::string& name, const std::string& linkName, size_t line,
                       const Lowering::DebugSignature& signature) override;
    void DebugArtificial(const std::string& linkName) override;
    void DebugVariable(const std::string& name, size_t line, size_t column, const Lowering::DebugType& type,
                       Lowering::Ref storage, unsigned argument,
                       std::optional<uint64_t> derefOffset = std::nullopt) override;
    void Location(size_t line, size_t column) override;
    void ScopeOpen(size_t line, size_t column) override;
    void ScopeClose() override;

private:
    // The current position in the innermost scope, on the instruction builder
    // (and the frame builder, whose slots take the function's declaration
    // position).
    void ApplyLocation();
    // An artificial subprogram for `function` (drop helper, `main` shim): line 0,
    // every instruction located there.
    void ArtificialSubprogram(LLVMValueRef function, const std::string& linkName);
    // The DI node of `type`, cached per CU by its key (H1.2a).
    auto BuildDebugType(const Lowering::DebugType& type) -> LLVMMetadataRef;
    std::map<std::string, LLVMMetadataRef> m_DiTypes;
    // H1.2b recursive types: composites being built, and their forward
    // declarations (replaceable composites, replaced by the finished node).
    std::set<std::string> m_DiOpen;
    std::map<std::string, LLVMMetadataRef> m_DiForwards;
    LLVMMetadataRef m_DiUnit = nullptr, m_DiFile = nullptr, m_DiSubroutine = nullptr;
    LLVMDWARFEmissionKind m_DiKind = LLVMDWARFEmissionLineTablesOnly;
    std::map<std::pair<std::string, std::string>, LLVMMetadataRef> m_DiFiles;
    // Subprogram, then the open lexical blocks; empty outside a function with
    // debug info.
    std::vector<LLVMMetadataRef> m_DiScopes;
    LLVMMetadataRef m_FrameLocation = nullptr;
    unsigned m_DiLine = 0, m_DiColumn = 0;
    bool m_Codeview = false;
    // Mach-O has no COMDATs: `linkonce_odr` alone becomes a weak_def and ld64
    // keeps one copy.
    bool m_Comdats = true;
    bool m_IsX86 = false;
    bool m_IsArm64 = false;
    // What a Ref points at (D27): the LLVM value, and the constant spelling
    // TextSink's known_bool reads (`true` / `1` -> true, `false` / `0` -> false).
    // Recorded at creation, never read back from the value: the IRBuilder folds
    // constant operands, so a folded `icmp` is a ConstantInt that TextSink would
    // still print as `%vN` and known_bool must not answer for (W1a). Raw
    // LLVMValueRefs cannot be Refs either: constants are uniqued, so two Refs
    // would compare equal.
    struct Record
    {
        LLVMValueRef m_Value = nullptr;
        std::optional<bool> m_Literal;
        // W1b, recorded at creation for the same reason: an integer() constant
        // (TextSink spells digits), a global / function / null (TextSink spells
        // `@..` / `null`), and a GEP TextSink spells as a constant expression
        // (folded()).
        bool m_Integer = false;
        bool m_Address = false;
        bool m_FoldedGep = false;
    };
    auto MakeRef(LLVMValueRef llvmValue, std::optional<bool> literal = std::nullopt) -> Lowering::Ref;
    auto MakeAddress(LLVMValueRef llvmValue) -> Lowering::Ref;
    // The LLVM value of an operand this sink made.
    [[nodiscard]]
    auto ValueOf(Lowering::Ref ref) const -> LLVMValueRef;
    // Hands every label referenced but never begun to the current function, so
    // the module frees it (the ICE path: close() throwing, or the sink destroyed
    // mid-function).
    void AdoptUnbegun();
    auto LlvmType(Lowering::IrType ir) -> LLVMTypeRef;
    auto FunctionFor(const Lowering::Callee& callee) -> LLVMValueRef;
    auto BlockFor(const std::string& label) -> LLVMBasicBlockRef;
    auto InitValue(Lowering::IrType ir, const Lowering::Init& init) -> LLVMValueRef;
    auto FloatingValue(Lowering::IrType ir, const std::string& bits) -> LLVMValueRef;
    void RecordError(const std::string& message)
    {
        if (m_Error.empty())
        {
            m_Error = "internal error: LlvmSink: " + message;
        }
    }
    std::string m_Error;
    // The name of the next instruction result: `vN` as TextSink numbers it
    // (counted even when the IRBuilder folds the instruction away), or "" when
    // names are discarded.
    auto TemporaryName() -> const char*;
    void NameInstruction(LLVMValueRef built);
    // `%x` / `@x` -> `x` when names are kept, else "".
    auto LocalName(const std::string& spelled) -> const char*;
    auto AttributeKind(const char* name) -> unsigned;
    auto EnumAttribute(Lowering::Attribute attribute) -> LLVMAttributeRef;
    auto NamedAttribute(const char* name) -> LLVMAttributeRef;
    // Adds `attributes` at `index` of a function (call == nullptr) or of a call
    // site.
    void AddAttributes(LLVMValueRef functionValue, LLVMValueRef callValue, unsigned index,
                       const Lowering::Attributes& attributes);
    // The signature's own attributes: result, sret (`noalias sret(T)`),
    // per-parameter.
    void AddSignatureAttributes(LLVMValueRef functionValue, LLVMValueRef callValue, const Lowering::Callee& callee);
    // Places the frame builder after the last entry-block slot instruction.
    void PositionFrame();

    const LlvmApi& m_Api;
    LLVMContextRef m_Context;
    LlvmInternal::SinkResources m_Resources;
    bool m_KeepNames;
    std::deque<Record> m_Records;
    std::unordered_map<const Lowering::IrTypeNode*, LLVMTypeRef> m_Types;
    std::unordered_map<std::string, unsigned, StringHash, std::equal_to<>> m_AttributeKinds;
    std::array<LLVMAttributeRef, 16> m_EnumAttrCache{};
    unsigned m_AttrByval = 0, m_AttrAlign = 0, m_AttrAlignstack = 0, m_AttrDeref = 0, m_AttrSret = 0;
    std::unordered_map<std::string, LLVMValueRef, StringHash, std::equal_to<>> m_FunctionsByName;
    unsigned m_ProfKind = 0;
    std::map<std::pair<uint32_t, uint32_t>, LLVMValueRef> m_BranchWeights;
    // The function being built: its parameters by spelled name, its labels (a
    // label is created detached on first reference and appended at begin), its
    // entry block and last slot instruction.
    LLVMValueRef m_Current = nullptr;
    LLVMBasicBlockRef m_Entry = nullptr;
    LLVMValueRef m_FrameEnd = nullptr;
    std::unordered_map<std::string, Lowering::Ref, StringHash, std::equal_to<>> m_Parameters;
    std::unordered_map<std::string, std::pair<LLVMBasicBlockRef, bool>, StringHash, std::equal_to<>> m_Labels;
    uint64_t m_Temporary = 0;
    std::string m_NameBuffer;
};

} // namespace Agni
