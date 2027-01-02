#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Object.hpp"
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"

namespace Agni::X64
{

// One sink records a single lowering session. It owns the function records
// and sections. The caller retains the IR types until serialization ends.

using Lowering::AtomicOrder;
using Lowering::AtomicRmw;
using Lowering::Attributes;
using Lowering::BinOp;
using Lowering::Callee;
using Lowering::CastOp;
using Lowering::FPred;
using Lowering::Init;
using Lowering::IrType;
using Lowering::IrTypes;
using Lowering::Parameter;
using Lowering::Pred;
using Lowering::Ref;
using Lowering::Sink;
using Lowering::StartupHooks;
using Lowering::ThreadLocal;

class FastX64Sink final : public Sink
{
public:
    FastX64Sink(IrTypes& irTypes, bool isWindows, bool debugLines = false, bool isWindowsGnu = false);

    // Debug Info Hooks (--debug=lines)

    void DebugFile(const std::string& directory, const std::string& file) override;
    void DebugFunction(const std::string& name, const std::string& /*link_name*/, size_t line,
                       const Lowering::DebugSignature& /*signature*/) override;
    void DebugArtificial(const std::string& linkName) override;
    void Location(size_t line, size_t column) override;

    // Module-level Sink methods

    void NamedType(IrType, IrType) override;
    auto Global(const std::string& name, const std::string& linkageStr, IrType type, const Init& init) -> Ref override;
    auto ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Ref override;
    auto StaticStorage(const std::string& name, IrType type, const Init* init, bool writable, uint64_t align,
                       ThreadLocal tls) -> Ref override;
    void Declare(const Callee&) override
    {
    }
    void DeclareExternal(const Callee&) override
    {
    }

    void EntryPoint(const Callee& mainCallee, const Attributes&, const StartupHooks& hooks) override;
    void FuzzEntryPoint(const Callee&, const Attributes&) override;
    void TestEntryPoint(const std::vector<Callee>& tests, const std::string& list,
                        const Attributes& attributes) override;
    void BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list,
                         const Attributes& attributes) override;

    // Function-level Sink methods

    void Define(const std::string& linkageStr, const Callee& callee, const std::vector<Parameter>& parameterList,
                const Attributes&) override;
    void Open(const std::string&, IrType) override;
    void Close() override;
    void begin(const std::string& label) override;
    auto ParamRef(const std::string& name) -> Ref override;
    auto FrameAlloca(const std::string&, IrType type) -> Ref override;
    void FrameStore(Ref value, IrType type, Ref dest) override;
    auto Integer(IrType type, const std::string& digits) -> Ref override;
    auto Floating(IrType type, const std::string& bits) -> Ref override;
    auto Poison(IrType type) -> Ref override;
    auto Boolean(bool value) -> Ref override;
    [[nodiscard]]
    auto KnownBool(Ref value) const -> std::optional<bool> override;
    auto Load(IrType type, Ref from) -> Ref override;
    void Store(IrType type, Ref value, Ref dest) override;
    auto NullPointer() -> Ref override;
    auto LoadAccess(IrType type, Ref from, unsigned, bool) -> Ref override;
    void StoreAccess(IrType type, Ref value, Ref dest, unsigned, bool) override;
    auto CheckAtomicScalar(IrType type) -> bool;
    auto AtomicLoad(IrType type, Ref from, unsigned /*align*/, AtomicOrder order) -> Ref override;
    void AtomicStore(IrType type, Ref value, Ref dest, unsigned /*align*/, AtomicOrder order) override;
    auto AtomicRmw(enum AtomicRmw op, IrType type, Ref dest, Ref value, unsigned /*align*/, AtomicOrder /*order*/)
        -> Ref override;
    auto Cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned /*align*/, AtomicOrder /*success*/,
                 AtomicOrder /*failure*/, bool /*weak*/) -> Ref override;
    void Fence(AtomicOrder order, bool singleThread) override;
    void BlackBoxBarrier(Ref) override;
    void SpinLoop() override;
    auto Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool) -> Ref override;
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
    auto ExtractElement(IrType, Ref, Ref) -> Ref override;
    auto InsertElement(IrType, Ref, Ref, Ref) -> Ref override;
    auto Shuffle(IrType, Ref, Ref, IrType, const std::vector<uint32_t>&) -> Ref override;
    auto Phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) -> Ref override;
    auto Call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) -> Ref override;
    auto CallIndirect(const Callee& signature, Ref target, const std::vector<Ref>& arguments, Ref sret) -> Ref override;
    auto Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                const std::vector<uint64_t>& words) -> Ref override;
    auto FunctionAddress(const Callee& callee) -> Ref override;
    void Br(const std::string& target) override;
    void CondBr(Ref condition, const std::string& yes, const std::string& no) override;
    void CondBrWeighted(Ref condition, const std::string& yes, const std::string& no, uint32_t, uint32_t) override;
    void Switch(IrType type, Ref value, const std::string& otherwise,
                const std::vector<std::pair<Ref, std::string>>& cases) override;
    void Ret(IrType type, Ref value) override;
    void RetVoid() override;
    void Unreachable() override;

    // Final Codegen + Object Emission

    auto EmitObjectBytes() -> std::string;
    [[nodiscard]]
    auto HasError() const noexcept -> bool
    {
        return !m_UnsupportedReason.empty();
    }
    [[nodiscard]]
    auto UnsupportedReason() const noexcept -> const std::string&
    {
        return m_UnsupportedReason;
    }

private:
    friend struct PhiTestPeer;
    struct DbgFile
    {
        std::string m_Dir;
        std::string m_File;
    };
    struct DbgFuncRecord
    {
        std::string m_LinkName;
        std::string m_DbgName;
        ObjLinkage m_Linkage = ObjLinkage::Local;
        uint32_t m_TextSec = 0;
        uint32_t m_CodeSize = 0;
        uint32_t m_FileIdx = 0;
        bool m_IsComdat = false;
        bool m_IsArtificial = false;
        std::vector<DbgLineEntry> m_Lines;
    };
    IrTypes& m_Types;
    bool m_IsWindows = false;
    bool m_IsWindowsGnu = false;
    bool m_DebugLines = false;
    ObjBuilder m_Obj;
    std::optional<uint32_t> m_TextSec;
    std::optional<uint32_t> m_RdataSec;
    std::optional<uint32_t> m_RdataRelSec;
    std::optional<uint32_t> m_DataSec;
    std::optional<uint32_t> m_BssSec;
    std::optional<uint32_t> m_XdataSec;
    std::optional<uint32_t> m_PdataSec;
    std::unordered_set<std::string> m_DsoLocalSyms;
    std::vector<DbgFile> m_DbgFiles;
    std::unordered_map<std::string, uint32_t> m_DbgFileMap;
    bool m_HasDbgFile = false;
    uint32_t m_CurDbgFileIdx = 0;
    uint32_t m_CurDbgLine = 0;
    uint32_t m_CurDbgCol = 0;
    std::vector<DbgFuncRecord> m_DbgFuncs;
    std::vector<ModVal> m_ModVals;
    std::unordered_map<std::string, Ref> m_ModSymRefs;
    Ref m_NullPtrRef{};
    std::vector<FastFunc> m_Funcs;
    FastFunc m_Cur;
    uint32_t m_CurBlock = 0;
    auto InternModSym(const std::string& sym) -> Ref;
    auto AddFnVal(ValKind kind, IrType type) -> uint32_t;
    auto GetOrCreateBlock(const std::string& label) -> uint32_t;
    void PushInst(FastInst inst);
    auto EnsureTextSection() -> uint32_t;
    auto EnsureRdataSection(uint32_t align) -> uint32_t;
    auto EnsureRdataRelSection(uint32_t align) -> uint32_t;
    auto EnsureDataSection(uint32_t align) -> uint32_t;
    auto EnsureBssSection(uint32_t align) -> uint32_t;
    void EnsureWin64UnwindInfo();
    void AddWin64Pdata(const std::string& fnSym, uint32_t fnSize, uint32_t comdatTextSec, bool isComdat);
    auto AlignSectionData(uint32_t sec, uint32_t align) -> uint32_t;
    void SerializeInit(IrType ir, const Init& init, std::vector<uint8_t>& out, std::vector<ObjReloc>& rels,
                       size_t baseOff);
    void AddDataGlobal(const std::string& sym, IrType type, const Init* init, bool writable, uint32_t align,
                       ObjLinkage link, bool isComdat);
    void EmitRunnerEntryPoint(const char* runnerName, const char* tableName, const char* listName,
                              const std::vector<Callee>& entries, const std::string& list, const Attributes&);
    void CheckSupportedIntrinsic(std::string_view sym, const Callee& callee);

    // Native line tables for Windows CodeView and Linux DWARF v4.

    [[nodiscard]]
    auto DbgFileFullPath(const DbgFile& f) const -> std::string;
    void EmitCodeviewDebug();
    void EmitDwarfDebug();

    // Per-function x86_64 machine-code generator
    void EmitFunction(FastFunc& fn);
    void FailUnsupported(std::string msg)
    {
        if (m_UnsupportedReason.empty())
        {
            m_UnsupportedReason = std::move(msg);
        }
    }
    std::string m_UnsupportedReason;
};

} // namespace Agni::X64
