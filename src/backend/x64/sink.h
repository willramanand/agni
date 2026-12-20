#ifndef AGNI_SRC_BACKEND_X64_SINK_H_
#define AGNI_SRC_BACKEND_X64_SINK_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "backend/x64/function_ir.h"
#include "backend/x64/object.h"
#include "lowering/builder.hpp"
#include "lowering/sink.hpp"

namespace crux::x64 {

// One sink records a single lowering session. It owns the function records
// and sections. The caller retains the IR types until serialization ends.

using lowering::AtomicOrder;
using lowering::AtomicRmw;
using lowering::Attributes;
using lowering::BinOp;
using lowering::Callee;
using lowering::CastOp;
using lowering::FPred;
using lowering::Init;
using lowering::IrType;
using lowering::IrTypes;
using lowering::Parameter;
using lowering::Pred;
using lowering::Ref;
using lowering::Sink;
using lowering::StartupHooks;
using lowering::ThreadLocal;

class FastX64Sink final : public Sink {
  public:
    FastX64Sink(IrTypes& ir_types, bool is_windows, bool debug_lines = false);

    // --- Debug Info Hooks (--debug=lines) ---

    void debug_file(const std::string& directory, const std::string& file) override;

    void debug_function(const std::string& name, const std::string& /*link_name*/, size_t line,
                        const lowering::DebugSignature& /*signature*/) override;

    void debug_artificial(const std::string& link_name) override;

    void location(size_t line, size_t column) override;

    // --- Module-level Sink methods ---

    void named_type(IrType, IrType) override;

    Ref global(const std::string& name, const std::string& linkage_str, IrType type,
               const Init& init) override;

    Ref external_global(const std::string& name, IrType type, bool dllimport) override;

    Ref static_storage(const std::string& name, IrType type, const Init* init, bool writable,
                       uint64_t align, ThreadLocal tls) override;

    void declare(const Callee&) override {}
    void declare_external(const Callee&) override {}

    void entry_point(const Callee& main_callee, const Attributes&,
                     const StartupHooks& hooks) override;

    void fuzz_entry_point(const Callee&, const Attributes&) override;

    void test_entry_point(const std::vector<Callee>& tests, const std::string& list,
                          const Attributes& attributes) override;

    void bench_entry_point(const std::vector<Callee>& benches, const std::string& list,
                           const Attributes& attributes) override;

    // --- Function-level Sink methods ---

    void define(const std::string& linkage_str, const Callee& callee,
                const std::vector<Parameter>& parameter_list, const Attributes&) override;

    void open(const std::string&, IrType) override;

    void close() override;

    void begin(const std::string& label) override;

    Ref parameter(const std::string& name) override;

    Ref frame_alloca(const std::string&, IrType type) override;

    void frame_store(Ref value, IrType type, Ref dest) override;

    Ref integer(IrType type, const std::string& digits) override;

    Ref floating(IrType type, const std::string& bits) override;

    Ref poison(IrType type) override;

    Ref boolean(bool value) override;

    std::optional<bool> known_bool(Ref value) const override;

    Ref load(IrType type, Ref from) override;
    void store(IrType type, Ref value, Ref dest) override;
    Ref null_pointer() override;

    Ref load_access(IrType type, Ref from, unsigned, bool) override;

    void store_access(IrType type, Ref value, Ref dest, unsigned, bool) override;

    static void CheckAtomicScalar(IrType type);

    Ref atomic_load(IrType type, Ref from, unsigned /*align*/, AtomicOrder order) override;
    void atomic_store(IrType type, Ref value, Ref dest, unsigned /*align*/,
                      AtomicOrder order) override;
    Ref atomic_rmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned /*align*/,
                   AtomicOrder /*order*/) override;
    Ref cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned /*align*/,
                AtomicOrder /*success*/, AtomicOrder /*failure*/, bool /*weak*/) override;
    void fence(AtomicOrder order, bool single_thread) override;
    void black_box_barrier(Ref) override;

    Ref gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
            bool) override;

    bool folded(Ref value) const override;

    Ref icmp(Pred pred, IrType type, Ref a, Ref b) override;

    Ref fcmp(FPred pred, IrType type, Ref a, Ref b) override;

    Ref select(IrType type, Ref condition, Ref a, Ref b) override;

    Ref binary(BinOp op, IrType type, Ref a, Ref b) override;

    Ref fneg(IrType type, Ref a) override;

    Ref cast(CastOp op, IrType from, Ref value, IrType to) override;

    Ref extract(IrType aggregate, Ref value, size_t index) override;

    Ref insert(IrType aggregate, Ref value, IrType element_type, Ref element,
               size_t index) override;

    Ref extract_element(IrType, Ref, Ref) override;
    Ref insert_element(IrType, Ref, Ref, Ref) override;
    Ref shuffle(IrType, Ref, Ref, IrType, const std::vector<uint32_t>&) override;

    Ref phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) override;

    Ref call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) override;

    Ref call_indirect(const Callee& signature, Ref target, const std::vector<Ref>& arguments,
                      Ref sret) override;

    Ref vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
               const std::vector<uint64_t>& words) override;

    Ref function_address(const Callee& callee) override;

    void br(const std::string& target) override;

    void cond_br(Ref condition, const std::string& yes, const std::string& no) override;

    void cond_br_weighted(Ref condition, const std::string& yes, const std::string& no, uint32_t,
                          uint32_t) override;

    void switch_(IrType type, Ref value, const std::string& otherwise,
                 const std::vector<std::pair<Ref, std::string>>& cases) override;

    void ret(IrType type, Ref value) override;

    void ret_void() override;

    void unreachable() override;

    // --- Final Codegen + Object Emission ---

    std::string EmitObjectBytes();

  private:
    friend struct PhiTestPeer;

    struct DbgFile {
        std::string dir;
        std::string file;
    };
    struct DbgLineEntry {
        uint32_t offset = 0;
        uint32_t line = 0;
        uint32_t col = 0;
    };
    struct DbgFuncRecord {
        std::string link_name;
        std::string dbg_name;
        ObjLinkage linkage = ObjLinkage::kLocal;
        uint32_t text_sec = 0;
        uint32_t code_size = 0;
        uint32_t file_idx = 0;
        bool is_comdat = false;
        bool is_artificial = false;
        std::vector<DbgLineEntry> lines;
    };

    IrTypes& types_;
    bool is_windows_ = false;
    bool debug_lines_ = false;
    ObjBuilder obj_;
    std::optional<uint32_t> text_sec_;
    std::optional<uint32_t> rdata_sec_;
    std::optional<uint32_t> rdata_rel_sec_;
    std::optional<uint32_t> data_sec_;
    std::optional<uint32_t> bss_sec_;
    std::optional<uint32_t> xdata_sec_;
    std::optional<uint32_t> pdata_sec_;
    std::unordered_set<std::string> dso_local_syms_;

    std::vector<DbgFile> dbg_files_;
    std::unordered_map<std::string, uint32_t> dbg_file_map_;
    bool has_dbg_file_ = false;
    uint32_t cur_dbg_file_idx_ = 0;
    uint32_t cur_dbg_line_ = 0;
    uint32_t cur_dbg_col_ = 0;
    std::vector<DbgFuncRecord> dbg_funcs_;

    std::vector<ModVal> mod_vals_;
    std::unordered_map<std::string, Ref> mod_sym_refs_;
    Ref null_ptr_ref_{};

    std::vector<FastFunc> funcs_;
    FastFunc cur_;
    uint32_t cur_block_ = 0;

    Ref InternModSym(const std::string& sym);

    uint32_t AddFnVal(ValKind kind, IrType type);

    uint32_t GetOrCreateBlock(const std::string& label);

    void PushInst(FastInst inst);

    uint32_t EnsureTextSection();
    uint32_t EnsureRdataSection(uint32_t align);
    uint32_t EnsureRdataRelSection(uint32_t align);
    uint32_t EnsureDataSection(uint32_t align);
    uint32_t EnsureBssSection(uint32_t align);
    void EnsureWin64UnwindInfo();
    void AddWin64Pdata(const std::string& fn_sym, uint32_t fn_size, uint32_t comdat_text_sec,
                         bool is_comdat);

    uint32_t AlignSectionData(uint32_t sec, uint32_t align);

    void SerializeInit(IrType ir, const Init& init, std::vector<uint8_t>& out,
                        std::vector<ObjReloc>& rels, size_t base_off);

    void AddDataGlobal(const std::string& sym, IrType type, const Init* init, bool writable,
                         uint32_t align, ObjLinkage link, bool is_comdat);

    void EmitRunnerEntryPoint(const char* runner_name, const char* table_name,
                                 const char* list_name, const std::vector<Callee>& entries,
                                 const std::string& list, const Attributes&);

    static bool IsSupportedOverflowIntrinsic(std::string_view sym);

    void CheckSupportedIntrinsic(std::string_view sym, const Callee& callee);

    // Native line tables for Windows CodeView and Linux DWARF v4.

    std::string DbgFileFullPath(const DbgFile& f) const;

    void EmitCodeviewDebug();

    void EmitDwarfDebug();

    // Per-function x86_64 machine-code generator
    void EmitFunction(FastFunc& fn);
};

}  // namespace crux::x64

#endif  // AGNI_SRC_BACKEND_X64_SINK_H_
