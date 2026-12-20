#ifndef AGNI_SRC_IR_TEXT_SINK_H_
#define AGNI_SRC_IR_TEXT_SINK_H_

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

#include "lowering/builder.hpp"
#include "lowering/sink.hpp"
#include "target/object_format.h"

namespace crux::lowering {

// The textual IR, byte for byte what lowering printed before the Sink existed.
// A Ref points at the operand's spelling (`%v3`, `@.msg0`, `42`); named
// operands and constants are interned, so one spelling is one Ref, and the
// strings live as long as the sink.
class TextSink final : public Sink {
 public:
  // `datalayout` and `triple` head the module finish() assembles (an empty
  // datalayout is left out).
  explicit TextSink(IrTypes& types, std::string datalayout = {},
                    std::string triple = {})
      : types(types),
        datalayout(std::move(datalayout)),
        triple(std::move(triple)),
        comdats(TripleHasComdats(this->triple)) {}
  // The module text: header, globals, the runtime's declarations, declarations,
  // code.
  std::string finish() const;
  // The module text so far, by section.
  std::string globals_text() const { return globals.str(); }
  std::string declarations_text() const {
    return type_defs.str() + declarations.str();
  }
  std::string code_text() const { return code.str(); }
  // The function definitions so far, which are then dropped (unit tests).
  std::string take_code();
  // Test helpers: the spelling of an operand, and the operand with a spelling.
  std::string text(Ref ref) const;
  Ref named(const std::string& operand);

  void named_type(IrType named_struct, IrType struct_body) override;
  Ref global(const std::string& name, const std::string& linkage, IrType type,
             const Init& init) override;
  Ref external_global(const std::string& name, IrType type,
                      bool dllimport) override;
  Ref static_storage(const std::string& name, IrType type, const Init* init,
                     bool writable, uint64_t align, ThreadLocal tls) override;
  void declare(const Callee& callee) override;
  void declare_external(const Callee& callee) override;
  void entry_point(const Callee& main, const Attributes& attributes,
                   const StartupHooks& hooks) override;
  void fuzz_entry_point(const Callee& target,
                        const Attributes& attributes) override;
  void test_entry_point(const std::vector<Callee>& tests,
                        const std::string& list,
                        const Attributes& attributes) override;
  void bench_entry_point(const std::vector<Callee>& benches,
                         const std::string& list,
                         const Attributes& attributes) override;
  void define(const std::string& linkage, const Callee& callee,
              const std::vector<Parameter>& parameters,
              const Attributes& attributes) override;
  void open(const std::string& name, IrType result) override;
  void close() override;
  void begin(const std::string& label) override;
  Ref parameter(const std::string& name) override;
  Ref frame_alloca(const std::string& slot, IrType type) override;
  void frame_store(Ref value, IrType type, Ref dest) override;
  Ref integer(IrType type, const std::string& digits) override;
  Ref floating(IrType type, const std::string& bits) override;
  Ref poison(IrType type) override;
  Ref boolean(bool value) override;
  std::optional<bool> known_bool(Ref value) const override;
  Ref load(IrType type, Ref from) override;
  void store(IrType type, Ref value, Ref dest) override;
  Ref load_access(IrType type, Ref from, unsigned align,
                  bool is_volatile) override;
  Ref null_pointer() override;
  void store_access(IrType type, Ref value, Ref dest, unsigned align,
                    bool is_volatile) override;
  Ref atomic_load(IrType type, Ref from, unsigned align,
                  AtomicOrder order) override;
  void atomic_store(IrType type, Ref value, Ref dest, unsigned align,
                    AtomicOrder order) override;
  Ref atomic_rmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align,
                 AtomicOrder order) override;
  Ref cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align,
              AtomicOrder success, AtomicOrder failure, bool weak) override;
  void fence(AtomicOrder order, bool single_thread) override;
  void black_box_barrier(Ref pointer) override;
  Ref gep(IrType source, Ref base,
          const std::vector<std::pair<IrType, Ref>>& indices,
          bool inbounds) override;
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
  Ref extract_element(IrType vector, Ref value, Ref index) override;
  Ref insert_element(IrType vector, Ref value, Ref element, Ref index) override;
  Ref shuffle(IrType vector, Ref a, Ref b, IrType result,
              const std::vector<uint32_t>& mask) override;
  Ref phi(IrType type,
          const std::vector<std::pair<Ref, std::string>>& incoming) override;
  Ref call(const Callee& callee, const std::vector<Ref>& arguments,
           Ref sret) override;
  Ref call_indirect(const Callee& signature, Ref target,
                    const std::vector<Ref>& arguments, Ref sret) override;
  Ref vtable(const std::string& name, bool comdat,
             const std::vector<Callee>& slots,
             const std::vector<uint64_t>& words) override;
  Ref function_address(const Callee& callee) override;
  void br(const std::string& target) override;
  void cond_br(Ref condition, const std::string& yes,
               const std::string& no) override;
  void cond_br_weighted(Ref condition, const std::string& yes,
                        const std::string& no, uint32_t yes_weight,
                        uint32_t no_weight) override;
  void switch_(IrType type, Ref value, const std::string& otherwise,
               const std::vector<std::pair<Ref, std::string>>& cases) override;
  void ret(IrType type, Ref value) override;
  void ret_void() override;
  void unreachable() override;

 private:
  // The spelling a Ref points at; a default Ref is a lowering bug.
  const std::string& spelling(Ref ref) const;
  Ref make(std::string operand);
  // `  %vN = <instruction_text>`; the new temporary.
  Ref instruction(const std::string& instruction_text);
  Ref call_text(const Callee& callee, const std::string& target,
                const std::vector<Ref>& arguments, Ref sret);
  void line(const std::string& instruction_text);
  void frame_line(const std::string& instruction_text);
  IrTypes& types;
  std::string datalayout, triple;
  // Mach-O has no COMDATs: a `linkonce_odr` definition there carries none.
  bool comdats;
  std::ostringstream type_defs, globals, declarations, code, frame, body;
  // Every operand's spelling; a deque keeps the addresses Refs hold.
  std::deque<std::string> strings;
  std::unordered_map<std::string, Ref> interned;
  // Deduplicated `!{!"branch_weights", i32 tw, i32 fw}` metadata nodes, emitted
  // at finish().
  std::map<std::pair<uint32_t, uint32_t>, size_t> branch_weight_ids;
  std::vector<std::pair<uint32_t, uint32_t>> branch_weights;
  // 64-bit: temporaries number per function, but a function may be any size.
  uint64_t temporary = 0;
};

}  // namespace crux::lowering

#endif  // AGNI_SRC_IR_TEXT_SINK_H_
