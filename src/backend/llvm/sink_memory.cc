#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <system_error>

#include "backend/llvm/llvm_sink.h"
#include "backend/llvm/sink_support.h"
#include "lowering/builder.hpp"

namespace crux {

using lowering::AtomicOrder;
using lowering::AtomicRmw;
using lowering::IrType;
using lowering::Ref;

Ref LlvmSink::integer(IrType ir, const std::string& digits) {
  std::optional<bool> literal;
  if (digits.size() == 1 && (digits[0] == '0' || digits[0] == '1')) {
    literal = (digits[0] == '1');
  }
  LLVMValueRef cv = nullptr;
  if (ir->bits <= 64 && !digits.empty()) {
    if (digits[0] == '-') {
      int64_t sval = 0;
      const auto [ptr, ec] =
          std::from_chars(digits.data(), digits.data() + digits.size(), sval);
      if (ec == std::errc{} && ptr == digits.data() + digits.size()) {
        cv = api_.LLVMConstInt(LlvmType(ir),
                               static_cast<unsigned long long>(sval), 1);
      }
    } else {
      uint64_t uval = 0;
      const auto [ptr, ec] =
          std::from_chars(digits.data(), digits.data() + digits.size(), uval);
      if (ec == std::errc{} && ptr == digits.data() + digits.size()) {
        cv = api_.LLVMConstInt(LlvmType(ir), uval, 0);
      }
    }
  }
  if (!cv) {
    cv = api_.LLVMConstIntOfString(LlvmType(ir), digits.c_str(), 10);
  }
  auto made = MakeRef(cv, literal);
  records_.back().integer = true;
  return made;
}
Ref LlvmSink::floating(IrType ir, const std::string& bits) {
  return MakeRef(FloatingValue(ir, bits));
}
Ref LlvmSink::poison(IrType ir) {
  return MakeRef(api_.LLVMGetPoison(LlvmType(ir)));
}
Ref LlvmSink::boolean(bool truth) {
  return MakeRef(api_.LLVMConstInt(api_.LLVMIntTypeInContext(context_, 1),
                                   truth ? 1 : 0, 0),
                 truth);
}
std::optional<bool> LlvmSink::known_bool(Ref operand) const {
  if (!operand) {
    llvm_internal::SinkError("use of a null IR value");
  }
  return static_cast<const Record*>(operand.p)->literal;
}

Ref LlvmSink::load(IrType ir, Ref from) {
  return MakeRef(api_.LLVMBuildLoad2(resources_.builder, LlvmType(ir),
                                     ValueOf(from), TemporaryName()));
}
void LlvmSink::store(IrType, Ref stored, Ref dest) {
  api_.LLVMBuildStore(resources_.builder, ValueOf(stored), ValueOf(dest));
}
Ref LlvmSink::null_pointer() {
  return MakeAddress(
      api_.LLVMConstNull(api_.LLVMPointerTypeInContext(context_, 0)));
}
Ref LlvmSink::load_access(IrType ir, Ref from, unsigned align,
                          bool is_volatile) {
  auto* built = api_.LLVMBuildLoad2(resources_.builder, LlvmType(ir),
                                    ValueOf(from), TemporaryName());
  if (align != 0) {
    api_.LLVMSetAlignment(built, align);
  }
  if (is_volatile) {
    api_.LLVMSetVolatile(built, 1);
  }
  return MakeRef(built);
}
void LlvmSink::store_access(IrType, Ref stored, Ref dest, unsigned align,
                            bool is_volatile) {
  auto* built =
      api_.LLVMBuildStore(resources_.builder, ValueOf(stored), ValueOf(dest));
  if (align != 0) {
    api_.LLVMSetAlignment(built, align);
  }
  if (is_volatile) {
    api_.LLVMSetVolatile(built, 1);
  }
}
// The builders without a name parameter: the next temporary's name, as the
// others take it.
void LlvmSink::NameInstruction(LLVMValueRef built) {
  const char* name = TemporaryName();
  if (*name != 0) {
    api_.LLVMSetValueName2(built, name, std::strlen(name));
  }
}
namespace {
LLVMAtomicOrdering LlvmOrder(AtomicOrder order) {
  switch (order) {
    case AtomicOrder::Monotonic:
      return LLVMAtomicOrderingMonotonic;
    case AtomicOrder::Acquire:
      return LLVMAtomicOrderingAcquire;
    case AtomicOrder::Release:
      return LLVMAtomicOrderingRelease;
    case AtomicOrder::AcqRel:
      return LLVMAtomicOrderingAcquireRelease;
    case AtomicOrder::SeqCst:
      break;
  }
  return LLVMAtomicOrderingSequentiallyConsistent;
}
LLVMAtomicRMWBinOp LlvmRmw(AtomicRmw op) {
  switch (op) {
    case AtomicRmw::Xchg:
      return LLVMAtomicRMWBinOpXchg;
    case AtomicRmw::Add:
      return LLVMAtomicRMWBinOpAdd;
    case AtomicRmw::Sub:
      return LLVMAtomicRMWBinOpSub;
    case AtomicRmw::And:
      return LLVMAtomicRMWBinOpAnd;
    case AtomicRmw::Nand:
      return LLVMAtomicRMWBinOpNand;
    case AtomicRmw::Or:
      return LLVMAtomicRMWBinOpOr;
    case AtomicRmw::Xor:
      return LLVMAtomicRMWBinOpXor;
    case AtomicRmw::Max:
      return LLVMAtomicRMWBinOpMax;
    case AtomicRmw::Min:
      return LLVMAtomicRMWBinOpMin;
    case AtomicRmw::UMax:
      return LLVMAtomicRMWBinOpUMax;
    case AtomicRmw::UMin:
      break;
  }
  return LLVMAtomicRMWBinOpUMin;
}
}  // namespace
Ref LlvmSink::atomic_load(IrType ir, Ref from, unsigned align,
                          AtomicOrder order) {
  auto* built = api_.LLVMBuildLoad2(resources_.builder, LlvmType(ir),
                                    ValueOf(from), TemporaryName());
  api_.LLVMSetAlignment(built, align);
  api_.LLVMSetOrdering(built, LlvmOrder(order));
  return MakeRef(built);
}
void LlvmSink::atomic_store(IrType, Ref stored, Ref dest, unsigned align,
                            AtomicOrder order) {
  auto* built =
      api_.LLVMBuildStore(resources_.builder, ValueOf(stored), ValueOf(dest));
  api_.LLVMSetAlignment(built, align);
  api_.LLVMSetOrdering(built, LlvmOrder(order));
}
Ref LlvmSink::atomic_rmw(AtomicRmw op, IrType, Ref dest, Ref operand,
                         unsigned align, AtomicOrder order) {
  auto* built =
      api_.LLVMBuildAtomicRMW(resources_.builder, LlvmRmw(op), ValueOf(dest),
                              ValueOf(operand), LlvmOrder(order), 0);
  api_.LLVMSetAlignment(built, align);
  NameInstruction(built);
  return MakeRef(built);
}
Ref LlvmSink::cmpxchg(IrType, Ref dest, Ref expected, Ref desired,
                      unsigned align, AtomicOrder success, AtomicOrder failure,
                      bool weak) {
  auto* built = api_.LLVMBuildAtomicCmpXchg(
      resources_.builder, ValueOf(dest), ValueOf(expected), ValueOf(desired),
      LlvmOrder(success), LlvmOrder(failure), 0);
  api_.LLVMSetAlignment(built, align);
  if (weak) {
    api_.LLVMSetWeak(built, 1);
  }
  NameInstruction(built);
  return MakeRef(built);
}
void LlvmSink::fence(AtomicOrder order, bool single_thread) {
  api_.LLVMBuildFence(resources_.builder, LlvmOrder(order),
                      single_thread ? 1 : 0, "");
}
void LlvmSink::black_box_barrier(Ref pointer) {
  auto* void_type = api_.LLVMVoidTypeInContext(context_);
  if (!pointer) {
    auto* fn_type = api_.LLVMFunctionType(void_type, nullptr, 0, 0);
    auto* asm_fn = api_.LLVMGetInlineAsm(fn_type, "", 0, "~{memory}", 9, 1, 0,
                                         LLVMInlineAsmDialectATT, 0);
    api_.LLVMBuildCall2(resources_.builder, fn_type, asm_fn, nullptr, 0, "");
    return;
  }
  auto* ptr_type = api_.LLVMPointerTypeInContext(context_, 0);
  auto* fn_type = api_.LLVMFunctionType(void_type, &ptr_type, 1, 0);
  auto* asm_fn = api_.LLVMGetInlineAsm(fn_type, "", 0, "r,~{memory}", 11, 1, 0,
                                       LLVMInlineAsmDialectATT, 0);
  auto* arg = ValueOf(pointer);
  api_.LLVMBuildCall2(resources_.builder, fn_type, asm_fn, &arg, 1, "");
}

}  // namespace crux
