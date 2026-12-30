#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni::Lowering
{

// The textual IR, byte for byte what lowering printed before the Sink existed.
// A Ref points at the operand's spelling (`%v3`, `@.msg0`, `42`); named
// operands and constants are interned, so one spelling is one Ref, and the
// strings live as long as the sink.
class TextSink final : public Sink
{
public:
    // `datalayout` and `triple` head the module finish() assembles (an empty
    // datalayout is left out).
    explicit TextSink(IrTypes& types, std::string datalayout = {}, std::string triple = {})
        : m_Types(types), m_Datalayout(std::move(datalayout)), m_Triple(std::move(triple)),
          m_Comdats(TripleHasComdats(this->m_Triple))
    {
    }
    // The module text: header, globals, the runtime's declarations, declarations,
    // code.
    [[nodiscard]]
    auto Finish() const -> std::string;
    // The module text so far, by section.
    [[nodiscard]]
    auto GlobalsText() const -> std::string
    {
        return m_Globals.str();
    }
    [[nodiscard]]
    auto DeclarationsText() const -> std::string
    {
        return m_TypeDefs.str() + m_Declarations.str();
    }
    [[nodiscard]]
    auto CodeText() const -> std::string
    {
        return m_Code.str();
    }
    // The function definitions so far, which are then dropped (unit tests).
    auto TakeCode() -> std::string;
    // Test helpers: the spelling of an operand, and the operand with a spelling.
    [[nodiscard]]
    auto Text(Ref ref) const -> std::string;
    auto Named(const std::string& operand) -> Ref;

    void NamedType(IrType namedStruct, IrType structBody) override;
    auto Global(const std::string& name, const std::string& linkage, IrType type, const Init& init) -> Ref override;
    auto ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Ref override;
    auto StaticStorage(const std::string& name, IrType type, const Init* init, bool writable, uint64_t align,
                       ThreadLocal tls) -> Ref override;
    void Declare(const Callee& callee) override;
    void DeclareExternal(const Callee& callee) override;
    void EntryPoint(const Callee& main, const Attributes& attributes, const StartupHooks& hooks) override;
    void FuzzEntryPoint(const Callee& target, const Attributes& attributes) override;
    void TestEntryPoint(const std::vector<Callee>& tests, const std::string& list,
                        const Attributes& attributes) override;
    void BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list,
                         const Attributes& attributes) override;
    void Define(const std::string& linkage, const Callee& callee, const std::vector<Parameter>& parameters,
                const Attributes& attributes) override;
    void Open(const std::string& name, IrType result) override;
    void Close() override;
    void begin(const std::string& label) override;
    auto ParamRef(const std::string& name) -> Ref override;
    auto FrameAlloca(const std::string& slot, IrType type) -> Ref override;
    void FrameStore(Ref value, IrType type, Ref dest) override;
    auto Integer(IrType type, const std::string& digits) -> Ref override;
    auto Floating(IrType type, const std::string& bits) -> Ref override;
    auto Poison(IrType type) -> Ref override;
    auto Boolean(bool value) -> Ref override;
    [[nodiscard]]
    auto KnownBool(Ref value) const -> std::optional<bool> override;
    auto Load(IrType type, Ref from) -> Ref override;
    void Store(IrType type, Ref value, Ref dest) override;
    auto LoadAccess(IrType type, Ref from, unsigned align, bool isVolatile) -> Ref override;
    auto NullPointer() -> Ref override;
    void StoreAccess(IrType type, Ref value, Ref dest, unsigned align, bool isVolatile) override;
    auto AtomicLoad(IrType type, Ref from, unsigned align, AtomicOrder order) -> Ref override;
    void AtomicStore(IrType type, Ref value, Ref dest, unsigned align, AtomicOrder order) override;
    auto AtomicRmw(enum AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align, AtomicOrder order)
        -> Ref override;
    auto Cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align, AtomicOrder success,
                 AtomicOrder failure, bool weak) -> Ref override;
    void Fence(AtomicOrder order, bool singleThread) override;
    void BlackBoxBarrier(Ref pointer) override;
    void SpinLoop() override;
    auto Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds)
        -> Ref override;
    [[nodiscard]]
    auto Folded(Ref value) const -> bool override;
    auto Icmp(Pred pred, IrType type, Ref a, Ref b) -> Ref override;
    auto Fcmp(FPred pred, IrType type, Ref a, Ref b) -> Ref override;
    auto Select(IrType type, Ref condition, Ref a, Ref b) -> Ref override;
    auto Binary(BinOp op, IrType type, Ref a, Ref b) -> Ref override;
    auto Fneg(IrType type, Ref a) -> Ref override;
    auto Cast(CastOp op, IrType from, Ref value, IrType to) -> Ref override;
    auto Extract(IrType aggregate, Ref value, size_t index) -> Ref override;
    auto Insert(IrType aggregate, Ref value, IrType elementType, Ref element, size_t index) -> Ref override;
    auto ExtractElement(IrType vector, Ref value, Ref index) -> Ref override;
    auto InsertElement(IrType vector, Ref value, Ref element, Ref index) -> Ref override;
    auto Shuffle(IrType vector, Ref a, Ref b, IrType result, const std::vector<uint32_t>& mask) -> Ref override;
    auto Phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) -> Ref override;
    auto Call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) -> Ref override;
    auto CallIndirect(const Callee& callee, Ref target, const std::vector<Ref>& arguments, Ref sret) -> Ref override;
    auto Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                const std::vector<uint64_t>& words) -> Ref override;
    auto FunctionAddress(const Callee& callee) -> Ref override;
    void Br(const std::string& target) override;
    void CondBr(Ref condition, const std::string& yes, const std::string& no) override;
    void CondBrWeighted(Ref condition, const std::string& yes, const std::string& no, uint32_t yesWeight,
                        uint32_t noWeight) override;
    void Switch(IrType type, Ref value, const std::string& otherwise,
                const std::vector<std::pair<Ref, std::string>>& cases) override;
    void Ret(IrType type, Ref value) override;
    void RetVoid() override;
    void Unreachable() override;

private:
    // The spelling a Ref points at; a default Ref is a lowering bug.
    [[nodiscard]]
    auto Spelling(Ref ref) const -> const std::string&;
    auto Make(std::string operand) -> Ref;
    // `  %vN = <instruction_text>`; the new temporary.
    auto Instruction(const std::string& instructionText) -> Ref;
    auto CallText(const Callee& callee, const std::string& target, const std::vector<Ref>& arguments, Ref sret) -> Ref;
    void Line(const std::string& instructionText);
    void FrameLine(const std::string& instructionText);
    IrTypes& m_Types;
    std::string m_Datalayout, m_Triple;
    // Mach-O has no COMDATs: a `linkonce_odr` definition there carries none.
    bool m_Comdats;
    bool m_DeclaredX86Pause = false;
    std::ostringstream m_TypeDefs, m_Globals, m_Declarations, m_Code, m_Frame, m_Body;
    // Every operand's spelling; a deque keeps the addresses Refs hold.
    std::deque<std::string> m_Strings;
    std::unordered_map<std::string, Ref> m_Interned;
    // Deduplicated `!{!"branch_weights", i32 tw, i32 fw}` metadata nodes, emitted
    // at finish().
    std::map<std::pair<uint32_t, uint32_t>, size_t> m_BranchWeightIds;
    std::vector<std::pair<uint32_t, uint32_t>> m_BranchWeights;
    // 64-bit: temporaries number per function, but a function may be any size.
    uint64_t m_Temporary = 0;
};

} // namespace Agni::Lowering
