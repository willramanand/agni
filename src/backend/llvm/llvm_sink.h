#ifndef AGNI_SRC_BACKEND_LLVM_LLVM_SINK_H_
#define AGNI_SRC_BACKEND_LLVM_LLVM_SINK_H_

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

#include "backend/llvm/llvm_api.h"
#include "backend/llvm/sink_resources.h"
#include "base/StringHash.hpp"
#include "ir/builder.h"
#include "ir/sink.h"
#include "lowering/api/options.h"
#include "target.hpp"

namespace Agni {

class LlvmSink final : public Lowering::Sink {
 public:
  // Builds module `name` in `context` (one context per built module: a named
  // struct in a shared context would be renamed `%T.0`, W5). The datalayout and
  // triple come from `target` and are set before the first instruction (W4).
  // `keep_names` names every value as TextSink spells it
  // (`%v3`, slots, labels; the sink_check mode, D22); otherwise the context
  // discards local names (LLVMContextSetDiscardValueNames).
  LlvmSink(const LlvmApi& api, LLVMContextRef context, const std::string& name,
           const TargetDescription& target, bool keep_names);
  ~LlvmSink() override;
  LlvmSink(const LlvmSink&) = delete;
  LlvmSink& operator=(const LlvmSink&) = delete;
  // The built module, now owned by the caller (the sink no longer disposes it).
  LLVMModuleRef TakeModule();
  [[nodiscard]] const std::string& Error() const noexcept { return error_; }

  void named_type(Lowering::IrType named_struct,
                  Lowering::IrType struct_body) override;
  Lowering::Ref global(const std::string& name, const std::string& linkage,
                       Lowering::IrType type,
                       const Lowering::Init& init) override;
  Lowering::Ref external_global(const std::string& name, Lowering::IrType type,
                                bool dllimport) override;
  Lowering::Ref static_storage(const std::string& name, Lowering::IrType type,
                               const Lowering::Init* init, bool writable,
                               uint64_t align,
                               Lowering::ThreadLocal tls) override;
  void declare(const Lowering::Callee& callee) override;
  void declare_external(const Lowering::Callee& callee) override;
  void entry_point(const Lowering::Callee& main,
                   const Lowering::Attributes& attributes,
                   const Lowering::StartupHooks& hooks) override;
  void test_entry_point(const std::vector<Lowering::Callee>& tests,
                        const std::string& list,
                        const Lowering::Attributes& attributes) override;
  void bench_entry_point(const std::vector<Lowering::Callee>& benches,
                         const std::string& list,
                         const Lowering::Attributes& attributes) override;
  void fuzz_entry_point(const Lowering::Callee& target,
                        const Lowering::Attributes& attributes) override;
  void define(const std::string& linkage, const Lowering::Callee& callee,
              const std::vector<Lowering::Parameter>& parameters,
              const Lowering::Attributes& attributes) override;
  void open(const std::string& name, Lowering::IrType result) override;
  void close() override;
  void begin(const std::string& label) override;
  Lowering::Ref parameter(const std::string& name) override;
  Lowering::Ref frame_alloca(const std::string& slot,
                             Lowering::IrType type) override;
  void frame_store(Lowering::Ref value, Lowering::IrType type,
                   Lowering::Ref dest) override;
  Lowering::Ref integer(Lowering::IrType type,
                        const std::string& digits) override;
  Lowering::Ref floating(Lowering::IrType type,
                         const std::string& bits) override;
  Lowering::Ref poison(Lowering::IrType type) override;
  Lowering::Ref boolean(bool value) override;
  std::optional<bool> known_bool(Lowering::Ref value) const override;
  Lowering::Ref load(Lowering::IrType type, Lowering::Ref from) override;
  void store(Lowering::IrType type, Lowering::Ref value,
             Lowering::Ref dest) override;
  Lowering::Ref load_access(Lowering::IrType type, Lowering::Ref from,
                            unsigned align, bool is_volatile) override;
  Lowering::Ref null_pointer() override;
  void store_access(Lowering::IrType type, Lowering::Ref value,
                    Lowering::Ref dest, unsigned align,
                    bool is_volatile) override;
  Lowering::Ref atomic_load(Lowering::IrType type, Lowering::Ref from,
                            unsigned align,
                            Lowering::AtomicOrder order) override;
  void atomic_store(Lowering::IrType type, Lowering::Ref value,
                    Lowering::Ref dest, unsigned align,
                    Lowering::AtomicOrder order) override;
  Lowering::Ref atomic_rmw(Lowering::AtomicRmw op, Lowering::IrType type,
                           Lowering::Ref dest, Lowering::Ref value,
                           unsigned align,
                           Lowering::AtomicOrder order) override;
  Lowering::Ref cmpxchg(Lowering::IrType type, Lowering::Ref dest,
                        Lowering::Ref expected, Lowering::Ref desired,
                        unsigned align, Lowering::AtomicOrder success,
                        Lowering::AtomicOrder failure, bool weak) override;
  void fence(Lowering::AtomicOrder order, bool single_thread) override;
  void black_box_barrier(Lowering::Ref pointer) override;
  Lowering::Ref gep(
      Lowering::IrType source, Lowering::Ref base,
      const std::vector<std::pair<Lowering::IrType, Lowering::Ref>>& indices,
      bool inbounds) override;
  bool folded(Lowering::Ref value) const override;
  Lowering::Ref icmp(Lowering::Pred pred, Lowering::IrType type,
                     Lowering::Ref a, Lowering::Ref b) override;
  Lowering::Ref fcmp(Lowering::FPred pred, Lowering::IrType type,
                     Lowering::Ref a, Lowering::Ref b) override;
  Lowering::Ref select(Lowering::IrType type, Lowering::Ref condition,
                       Lowering::Ref a, Lowering::Ref b) override;
  Lowering::Ref binary(Lowering::BinOp op, Lowering::IrType type,
                       Lowering::Ref a, Lowering::Ref b) override;
  Lowering::Ref fneg(Lowering::IrType type, Lowering::Ref a) override;
  Lowering::Ref cast(Lowering::CastOp op, Lowering::IrType from,
                     Lowering::Ref value, Lowering::IrType to) override;
  Lowering::Ref extract(Lowering::IrType aggregate, Lowering::Ref value,
                        size_t index) override;
  Lowering::Ref insert(Lowering::IrType aggregate, Lowering::Ref value,
                       Lowering::IrType element_type, Lowering::Ref element,
                       size_t index) override;
  Lowering::Ref extract_element(Lowering::IrType vector, Lowering::Ref value,
                                Lowering::Ref index) override;
  Lowering::Ref insert_element(Lowering::IrType vector, Lowering::Ref value,
                               Lowering::Ref element,
                               Lowering::Ref index) override;
  Lowering::Ref shuffle(Lowering::IrType vector, Lowering::Ref a,
                        Lowering::Ref b, Lowering::IrType result,
                        const std::vector<uint32_t>& mask) override;
  Lowering::Ref phi(Lowering::IrType type,
                    const std::vector<std::pair<Lowering::Ref, std::string>>&
                        incoming) override;
  Lowering::Ref call(const Lowering::Callee& callee,
                     const std::vector<Lowering::Ref>& arguments,
                     Lowering::Ref sret) override;
  Lowering::Ref call_indirect(const Lowering::Callee& callee,
                              Lowering::Ref target,
                              const std::vector<Lowering::Ref>& arguments,
                              Lowering::Ref sret) override;
  Lowering::Ref vtable(const std::string& name, bool comdat,
                       const std::vector<Lowering::Callee>& slots,
                       const std::vector<uint64_t>& words) override;
  Lowering::Ref function_address(const Lowering::Callee& callee) override;
  void br(const std::string& target) override;
  void cond_br(Lowering::Ref condition, const std::string& yes,
               const std::string& no) override;
  void cond_br_weighted(Lowering::Ref condition, const std::string& yes,
                        const std::string& no, uint32_t yes_weight,
                        uint32_t no_weight) override;
  void switch_(
      Lowering::IrType type, Lowering::Ref value, const std::string& otherwise,
      const std::vector<std::pair<Lowering::Ref, std::string>>& cases) override;
  void ret(Lowering::IrType type, Lowering::Ref value) override;
  void ret_void() override;
  void unreachable() override;

  // Debug info (H1.1, D75). EnableDebug() before lowering turns the hooks on:
  // one compile unit per module (CodeView or DWARF 5 per target, D287 module
  // flags), TakeModule() finalizes it.
  void EnableDebug(LoweringOptions::Debug level);
  void debug_file(const std::string& directory,
                  const std::string& file) override;
  void debug_function(const std::string& name, const std::string& link_name,
                      size_t line,
                      const Lowering::DebugSignature& signature) override;
  void debug_artificial(const std::string& link_name) override;
  void debug_variable(const std::string& name, size_t line, size_t column,
                      const Lowering::DebugType& type, Lowering::Ref storage,
                      unsigned argument) override;
  void location(size_t line, size_t column) override;
  void scope_open(size_t line, size_t column) override;
  void scope_close() override;

 private:
  // The current position in the innermost scope, on the instruction builder
  // (and the frame builder, whose slots take the function's declaration
  // position).
  void ApplyLocation();
  // An artificial subprogram for `function` (drop helper, `main` shim): line 0,
  // every instruction located there.
  void ArtificialSubprogram(LLVMValueRef function,
                            const std::string& link_name);
  // The DI node of `type`, cached per CU by its key (H1.2a).
  LLVMMetadataRef BuildDebugType(const Lowering::DebugType& type);
  std::map<std::string, LLVMMetadataRef> di_types_;
  // H1.2b recursive types: composites being built, and their forward
  // declarations (replaceable composites, replaced by the finished node).
  std::set<std::string> di_open_;
  std::map<std::string, LLVMMetadataRef> di_forwards_;
  LLVMMetadataRef di_unit_ = nullptr, di_file_ = nullptr,
                  di_subroutine_ = nullptr;
  LLVMDWARFEmissionKind di_kind_ = LLVMDWARFEmissionLineTablesOnly;
  std::map<std::pair<std::string, std::string>, LLVMMetadataRef> di_files_;
  // Subprogram, then the open lexical blocks; empty outside a function with
  // debug info.
  std::vector<LLVMMetadataRef> di_scopes_;
  LLVMMetadataRef frame_location_ = nullptr;
  unsigned di_line_ = 0, di_column_ = 0;
  bool codeview_ = false;
  // Mach-O has no COMDATs: `linkonce_odr` alone becomes a weak_def and ld64
  // keeps one copy.
  bool comdats_ = true;
  // What a Ref points at (D27): the LLVM value, and the constant spelling
  // TextSink's known_bool reads (`true` / `1` -> true, `false` / `0` -> false).
  // Recorded at creation, never read back from the value: the IRBuilder folds
  // constant operands, so a folded `icmp` is a ConstantInt that TextSink would
  // still print as `%vN` and known_bool must not answer for (W1a). Raw
  // LLVMValueRefs cannot be Refs either: constants are uniqued, so two Refs
  // would compare equal.
  struct Record {
    LLVMValueRef value;
    std::optional<bool> literal;
    // W1b, recorded at creation for the same reason: an integer() constant
    // (TextSink spells digits), a global / function / null (TextSink spells
    // `@..` / `null`), and a GEP TextSink spells as a constant expression
    // (folded()).
    bool integer = false;
    bool address = false;
    bool folded_gep = false;
  };
  Lowering::Ref MakeRef(LLVMValueRef value,
                        std::optional<bool> literal = std::nullopt);
  Lowering::Ref MakeAddress(LLVMValueRef value);
  // The LLVM value of an operand this sink made.
  LLVMValueRef ValueOf(Lowering::Ref ref) const;
  // Hands every label referenced but never begun to the current function, so
  // the module frees it (the ICE path: close() throwing, or the sink destroyed
  // mid-function).
  void AdoptUnbegun();
  LLVMTypeRef LlvmType(Lowering::IrType type);
  LLVMValueRef FunctionFor(const Lowering::Callee& callee);
  LLVMBasicBlockRef BlockFor(const std::string& label);
  LLVMValueRef InitValue(Lowering::IrType type, const Lowering::Init& init);
  LLVMValueRef FloatingValue(Lowering::IrType type, const std::string& bits);
  void RecordError(const std::string& message) {
    if (error_.empty()) {
      error_ = "internal error: LlvmSink: " + message;
    }
  }
  std::string error_;
  // The name of the next instruction result: `vN` as TextSink numbers it
  // (counted even when the IRBuilder folds the instruction away), or "" when
  // names are discarded.
  const char* TemporaryName();
  void NameInstruction(LLVMValueRef built);
  // `%x` / `@x` -> `x` when names are kept, else "".
  const char* LocalName(const std::string& spelled);
  unsigned AttributeKind(const char* name);
  LLVMAttributeRef EnumAttribute(Lowering::Attribute attribute);
  LLVMAttributeRef NamedAttribute(const char* name);
  // Adds `attributes` at `index` of a function (call == nullptr) or of a call
  // site.
  void AddAttributes(LLVMValueRef function, LLVMValueRef call, unsigned index,
                     const Lowering::Attributes& attributes);
  // The signature's own attributes: result, sret (`noalias sret(T)`),
  // per-parameter.
  void AddSignatureAttributes(LLVMValueRef function, LLVMValueRef call,
                              const Lowering::Callee& callee);
  // Places the frame builder after the last entry-block slot instruction.
  void PositionFrame();

  const LlvmApi& api_;
  LLVMContextRef context_;
  llvm_internal::SinkResources resources_;
  bool keep_names_;
  std::deque<Record> records_;
  std::unordered_map<const Lowering::IrTypeNode*, LLVMTypeRef> types_;
  std::unordered_map<std::string, unsigned, StringHash, std::equal_to<>>
      attribute_kinds_;
  std::array<LLVMAttributeRef, 16> enum_attr_cache_{};
  unsigned attr_byval_ = 0, attr_align_ = 0, attr_alignstack_ = 0,
           attr_deref_ = 0, attr_sret_ = 0;
  std::unordered_map<std::string, LLVMValueRef, StringHash, std::equal_to<>>
      functions_by_name_;
  unsigned prof_kind_ = 0;
  std::map<std::pair<uint32_t, uint32_t>, LLVMValueRef> branch_weights_;
  // The function being built: its parameters by spelled name, its labels (a
  // label is created detached on first reference and appended at begin), its
  // entry block and last slot instruction.
  LLVMValueRef current_ = nullptr;
  LLVMBasicBlockRef entry_ = nullptr;
  LLVMValueRef frame_end_ = nullptr;
  std::unordered_map<std::string, Lowering::Ref, StringHash, std::equal_to<>>
      parameters_;
  std::unordered_map<std::string, std::pair<LLVMBasicBlockRef, bool>,
                     StringHash, std::equal_to<>>
      labels_;
  uint64_t temporary_ = 0;
  std::string name_buffer_;
};

}  // namespace Agni

#endif  // AGNI_SRC_BACKEND_LLVM_LLVM_SINK_H_
