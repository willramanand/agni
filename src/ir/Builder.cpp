#include "ir/Builder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir/Sink.hpp"
#include "model/Function.hpp"

namespace Agni::Lowering {
namespace {
bool integer(IrType type) { return type->kind == IrTypeNode::Int; }
bool floating(IrType type) {
  return type->kind == IrTypeNode::Float || type->kind == IrTypeNode::Double ||
         type->kind == IrTypeNode::Half || type->kind == IrTypeNode::BFloat;
}
// Half and BFloat share rank 0: no fpext / fptrunc between them (lowering goes
// through float).
unsigned float_rank(IrType type) {
  return type->kind == IrTypeNode::Double  ? 2
         : type->kind == IrTypeNode::Float ? 1
                                           : 0;
}
// H7.3: the lane of a `<N x T>` vector, else the type itself; lane-wise ops
// check the lane.
IrType lane_of(IrType type) {
  return type->kind == IrTypeNode::Vector ? type->element : type;
}
bool integer_lanes(IrType type) { return Lowering::integer(lane_of(type)); }
bool floating_lanes(IrType type) { return floating(lane_of(type)); }
// Same vector shape (lane count) on both sides of a lane-wise cast, or both
// scalars.
bool same_shape(IrType a, IrType b) {
  return (a->kind == IrTypeNode::Vector) == (b->kind == IrTypeNode::Vector) &&
         (a->kind != IrTypeNode::Vector || a->length == b->length);
}
}  // namespace

Addr Addr::assume(IrTypes& types, const Value& pointer, IrType pointee) {
  if (types.has_error()) {
    return {};
  }
  if (!pointer.type) {
    types.fail_null_type();
    return {};
  }
  if (pointer.type->kind != IrTypeNode::Ptr) {
    types.fail(
        "internal error: IR type mismatch: assume: expected ptr, got " +
        pointer.type.text());
    return {};
  }
  return {pointer.ref, pointee, pointer.ref};
}

std::string type_mismatch_message(const std::string& op,
                                  const std::string& expected,
                                  const std::string& got,
                                  const std::string& function) {
  return "internal error: IR type mismatch: " + op + ": expected " + expected +
         ", got " + got + " in @" + function;
}

void type_mismatch(const IrTypes& types, const std::string& op,
                   const std::string& expected, const std::string& got,
                   const std::string& function) {
  types.fail(type_mismatch_message(op, expected, got, function));
}

void FunctionBuilder::mismatch(const std::string& op, IrType expected,
                               IrType got) const {
  type_mismatch(types, op, expected ? expected.text() : "nothing",
                got ? got.text() : "nothing", name);
}
void FunctionBuilder::mismatch(const std::string& op,
                               const std::string& expected, IrType got) const {
  type_mismatch(types, op, expected, got ? got.text() : "nothing", name);
}
bool FunctionBuilder::expect(const char* op, IrType expected,
                             IrType got) const {
  if (has_error()) {
    return false;
  }
  if (!expected || !got) {
    types.fail_null_type();
    return false;
  }
  if (expected != got) {
    mismatch(op, expected, got);
    return false;
  }
  return true;
}

void FunctionBuilder::define(const std::string& linkage, const Callee& callee,
                             const std::vector<Parameter>& parameters,
                             const Attributes& attributes) {
  if (has_error()) {
    return;
  }
  if (parameters.size() != callee.params.size()) {
    type_mismatch(types, "define @" + callee.name,
                  std::to_string(callee.params.size()) + " parameters",
                  std::to_string(parameters.size()), callee.name);
    return;
  }
  const auto& registered = module.callee(callee.name);
  if (has_error()) {
    return;
  }
  if (!(registered == callee)) {
    type_mismatch(types, "define @" + callee.name, "its registered signature",
                  "a different one", callee.name);
    return;
  }
  parameter_types.clear();
  // Labels and counters number per function: a function's text never depends on
  // what the CGU lowered before it (fast-builds-p1c 12a).
  label_id = 0;
  counter_id = 0;
  for (size_t i = 0; i < parameters.size(); ++i) {
    parameter_types[parameters[i].name] = callee.params[i];
  }
  ++module.counted.functions;
  if (module.every_function.empty()) {
    sink.define(linkage, callee, parameters, attributes);
  } else {
    auto all = attributes;
    all.kinds.insert(all.kinds.end(), module.every_function.kinds.begin(),
                     module.every_function.kinds.end());
    // H7.4: a fn's own `target-features` (a superset of the module's) wins.
    for (const auto& entry : module.every_function.strings) {
      if (std::ranges::none_of(attributes.strings, [&](const auto& own) {
            return own.first == entry.first;
          })) {
        all.strings.push_back(entry);
      }
    }
    sink.define(linkage, callee, parameters, all);
  }
  open(callee.name, callee.result);
}
void FunctionBuilder::open(const std::string& function_name,
                           IrType result_type) {
  if (has_error()) {
    return;
  }
  name = function_name;
  result = result_type;
  sink.open(function_name, result_type);
  block = "entry";
  terminated = false;
}
void FunctionBuilder::close() {
  if (!has_error()) {
    sink.close();
  }
  slots.clear();
  parameter_types.clear();
  chain_successors.clear();
}
std::string FunctionBuilder::label() {
  return "b" + std::to_string(label_id++);
}
void FunctionBuilder::begin(const std::string& target) {
  if (has_error()) {
    return;
  }
  sink.begin(target);
  block = target;
  terminated = false;
}
void FunctionBuilder::jump(const std::string& target) {
  if (has_error()) {
    return;
  }
  if (!terminated) {
    emit().br(target);
    terminated = true;
  }
}

Addr FunctionBuilder::stack_slot(const std::string& slot, IrType type) {
  if (has_error()) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  auto found = slots.find(slot);
  if (found == slots.end()) {
    found = slots.emplace(slot, emit().frame_alloca(slot, type)).first;
  }
  return {found->second, type, found->second};
}
Addr FunctionBuilder::flag(const std::string& slot) {
  if (has_error()) {
    return {};
  }
  auto found = slots.find(slot);
  if (found == slots.end()) {
    const auto ref = emit().frame_alloca(slot, types.i1());
    emit().frame_store(sink.boolean(false), types.i1(), ref);
    found = slots.emplace(slot, ref).first;
  }
  return {found->second, types.i1(), found->second};
}
void FunctionBuilder::frame_store(const Value& value, const Addr& dest) {
  if (!expect("store", dest.pointee, value.type)) {
    return;
  }
  emit().frame_store(value.ref, value.type, dest.ptr);
}
Addr FunctionBuilder::parameter(const std::string& parameter_name,
                                IrType pointee) {
  if (has_error()) {
    return {};
  }
  const auto ref = sink.parameter(parameter_name);
  return {ref, pointee, ref};
}
Value FunctionBuilder::argument(const std::string& argument_name) {
  if (has_error()) {
    return {};
  }
  auto found = parameter_types.find(argument_name);
  if (found == parameter_types.end()) {
    type_mismatch(types, "argument", "a parameter of @" + name, argument_name,
                  name);
    return {};
  }
  return {found->second, sink.parameter(argument_name)};
}

namespace {
// H3.3a: the bytes covering a bitfield place, as one integer (`span` bits,
// align 1).
unsigned bit_span(const Addr& place) {
  return (place.bit_offset + place.bit_width + 7) / 8 * 8;
}
// `~(((1 << width) - 1) << offset)` in a `span`-bit integer, as signed decimal
// digits.
std::string keep_mask(unsigned span, unsigned offset, unsigned width) {
  using Bits = unsigned _BitInt(256);
  const Bits ones = ((Bits{1} << width) - 1) << offset;
  const Bits full = (Bits{1} << span) - 1;
  Bits keep = full & ~ones;
  const bool negative = ((keep >> (span - 1)) & 1) != 0;
  if (negative) {
    keep = (full - keep) + 1;  // two's complement magnitude
  }
  std::string digits;
  do {
    digits += static_cast<char>('0' + static_cast<int>(keep % 10));
    keep /= 10;
  } while (keep != 0);
  if (negative) {
    digits += '-';
  }
  return {digits.rbegin(), digits.rend()};
}
}  // namespace
Value FunctionBuilder::bit_load(const Addr& from) {
  if (has_error()) {
    return {};
  }
  if (!from.pointee) {
    types.fail_null_type();
    return {};
  }
  const unsigned span = bit_span(from);
  const auto unit = types.integer(span);
  Value word{unit, emit().load_access(unit, from.ptr, 1, false)};
  if (from.bit_offset != 0) {
    word = binary(BinOp::LShr, word,
                  integer(unit, std::to_string(from.bit_offset)));
  }
  const auto field = from.pointee;
  if (from.bit_width < field->bits) {
    if (span > from.bit_width) {
      word = cast(CastOp::Trunc, word, types.integer(from.bit_width));
    }
    return cast(from.bit_signed ? CastOp::Sext : CastOp::Zext, word, field);
  }
  return span > field->bits ? cast(CastOp::Trunc, word, field) : word;
}
void FunctionBuilder::bit_store(const Value& value, const Addr& dest) {
  if (has_error()) {
    return;
  }
  if (!value.type || !dest.pointee) {
    types.fail_null_type();
    return;
  }
  const unsigned span = bit_span(dest);
  const auto unit = types.integer(span);
  Value bits = value;
  if (value.type->bits > dest.bit_width) {
    bits = cast(CastOp::Trunc, bits, types.integer(dest.bit_width));
  }
  if (span > dest.bit_width) {
    bits = cast(CastOp::Zext, bits, unit);
    if (dest.bit_offset != 0) {
      bits = binary(BinOp::Shl, bits,
                    integer(unit, std::to_string(dest.bit_offset)));
    }
    // Read-modify-write: the neighbours' bits in the covering bytes stay.
    Value old{unit, emit().load_access(unit, dest.ptr, 1, false)};
    old =
        binary(BinOp::And, old,
               integer(unit, keep_mask(span, dest.bit_offset, dest.bit_width)));
    bits = binary(BinOp::Or, old, bits);
  }
  if (has_error()) {
    return;
  }
  emit().store_access(unit, bits.ref, dest.ptr, 1, false);
}

Value FunctionBuilder::integer(IrType type, const std::string& digits) {
  if (has_error()) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  if (!Lowering::integer(type)) {
    mismatch("integer constant", "an integer type", type);
    return {};
  }
  return {type, sink.integer(type, digits)};
}
Value FunctionBuilder::floating_constant(IrType type, const std::string& bits) {
  if (has_error()) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  if (!Lowering::floating(type)) {
    mismatch("floating constant", "float or double", type);
    return {};
  }
  return {type, sink.floating(type, bits)};
}
Value FunctionBuilder::boolean(bool value) {
  if (has_error()) {
    return {};
  }
  return {types.i1(), sink.boolean(value)};
}
Value FunctionBuilder::poison(IrType type) {
  if (has_error()) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  return {type, sink.poison(type)};
}
Value FunctionBuilder::null_pointer() {
  if (has_error()) {
    return {};
  }
  return {types.ptr(), sink.null_pointer()};
}
Value FunctionBuilder::size_of(IrType type) {
  if (has_error()) {
    return {};
  }
  const uint64_t bytes = types.alloc_size(type);
  if (has_error()) {
    return {};
  }
  return {types.i64(), sink.integer(types.i64(), std::to_string(bytes))};
}
std::optional<bool> FunctionBuilder::known_bool(const Value& value) const {
  if (has_error() || value.type != types.i1()) {
    return std::nullopt;
  }
  return sink.known_bool(value.ref);
}

IrType FunctionBuilder::truth_type(IrType type) {
  if (has_error()) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  return type->kind == IrTypeNode::Vector
             ? types.vector(type->length, types.i1())
             : types.i1();
}
Value FunctionBuilder::icmp(Pred pred, const Value& a, const Value& b) {
  if (has_error()) {
    return {};
  }
  if (!a.type) {
    types.fail_null_type();
    return {};
  }
  if (!integer_lanes(a.type) && a.type->kind != IrTypeNode::Ptr) {
    mismatch("icmp", "an integer or ptr", a.type);
    return {};
  }
  if (!expect("icmp", a.type, b.type)) {
    return {};
  }
  return {truth_type(a.type), emit().icmp(pred, a.type, a.ref, b.ref)};
}
Value FunctionBuilder::fcmp(FPred pred, const Value& a, const Value& b) {
  if (has_error()) {
    return {};
  }
  if (!a.type) {
    types.fail_null_type();
    return {};
  }
  if (!floating_lanes(a.type)) {
    mismatch("fcmp", "a floating type", a.type);
    return {};
  }
  if (!expect("fcmp", a.type, b.type)) {
    return {};
  }
  return {truth_type(a.type), emit().fcmp(pred, a.type, a.ref, b.ref)};
}
Value FunctionBuilder::select(const Value& condition, const Value& a,
                              const Value& b) {
  // A vector select takes one i1 per lane (sinks spell `<N x i1>` from the
  // value type).
  if (!expect("select", truth_type(a.type), condition.type) ||
      !expect("select", a.type, b.type)) {
    return {};
  }
  return {a.type, emit().select(a.type, condition.ref, a.ref, b.ref)};
}
Value FunctionBuilder::binary(BinOp op, const Value& a, const Value& b) {
  if (has_error()) {
    return {};
  }
  if (!a.type) {
    types.fail_null_type();
    return {};
  }
  bool fp = op == BinOp::FAdd || op == BinOp::FSub || op == BinOp::FMul ||
            op == BinOp::FDiv;
  if (fp ? !floating_lanes(a.type) : !integer_lanes(a.type)) {
    mismatch(text(op), fp ? "a floating type" : "an integer type", a.type);
    return {};
  }
  if (!expect(text(op), a.type, b.type)) {
    return {};
  }
  return {a.type, emit().binary(op, a.type, a.ref, b.ref)};
}
Value FunctionBuilder::fneg(const Value& a) {
  if (has_error()) {
    return {};
  }
  if (!a.type) {
    types.fail_null_type();
    return {};
  }
  if (!floating_lanes(a.type)) {
    mismatch("fneg", "a floating type", a.type);
    return {};
  }
  return {a.type, emit().fneg(a.type, a.ref)};
}
Value FunctionBuilder::cast(CastOp op, const Value& value, IrType to) {
  if (has_error()) {
    return {};
  }
  if (!value.type || !to) {
    types.fail_null_type();
    return {};
  }
  // H7.3: a lane-wise cast checks the lanes of two vectors of one length.
  const bool shaped = same_shape(value.type, to);
  auto from = lane_of(value.type);
  const auto whole = to;
  to = lane_of(to);
  bool ok = false;
  switch (op) {
    case CastOp::Sext:
    case CastOp::Zext:
      ok = Lowering::integer(from) && Lowering::integer(to) &&
           from->bits < to->bits;
      break;
    case CastOp::Trunc:
      ok = Lowering::integer(from) && Lowering::integer(to) &&
           from->bits > to->bits;
      break;
    case CastOp::SIToFP:
    case CastOp::UIToFP:
      ok = Lowering::integer(from) && floating(to);
      break;
    case CastOp::FPToSI:
    case CastOp::FPToUI:
      ok = floating(from) && Lowering::integer(to);
      break;
    case CastOp::FPTrunc:
      ok = floating(from) && floating(to) && float_rank(from) > float_rank(to);
      break;
    case CastOp::FPExt:
      ok = floating(from) && floating(to) && float_rank(from) < float_rank(to);
      break;
    case CastOp::PtrToInt:
      ok = from->kind == IrTypeNode::Ptr && Lowering::integer(to);
      break;
    case CastOp::PtrToAddr:
      // The address type of addrspace 0 is i64 (the only data layout Agni
      // targets).
      ok = from->kind == IrTypeNode::Ptr && to == types.i64();
      break;
    case CastOp::IntToPtr:
      ok = Lowering::integer(from) && to->kind == IrTypeNode::Ptr;
      break;
    case CastOp::Bitcast: {
      const auto bits = [](IrType t) -> uint64_t {
        const auto lane = lane_of(t);
        const uint64_t width = Lowering::integer(lane)            ? lane->bits
                               : lane->kind == IrTypeNode::Double ? 64
                               : lane->kind == IrTypeNode::Float  ? 32
                               : floating(lane)                   ? 16
                                                                  : 0;
        return width * (t->kind == IrTypeNode::Vector ? t->length : 1);
      };
      ok = bits(value.type) != 0 && bits(value.type) == bits(whole);
      if (!ok) {
        mismatch("bitcast to " + whole.text(), "an equal-sized type",
                 value.type);
        return {};
      }
      return {whole, emit().cast(op, value.type, value.ref, whole)};
    }
  }
  if (!ok || !shaped) {
    mismatch(std::string(text(op)) + " to " + whole.text(),
             "a convertible type", value.type);
    return {};
  }
  return {whole, emit().cast(op, value.type, value.ref, whole)};
}
Value FunctionBuilder::extract(const Value& aggregate, size_t index) {
  if (has_error()) {
    return {};
  }
  if (!aggregate.type) {
    types.fail_null_type();
    return {};
  }
  if (aggregate.type->kind == IrTypeNode::Array &&
      index < aggregate.type->length) {
    // R6a.6c: an AArch64 `[2 x i64]` C coercion.
    return {aggregate.type->element,
            emit().extract(aggregate.type, aggregate.ref, index)};
  }
  const auto* fields = types.fields(aggregate.type);
  if (!fields || index >= fields->size()) {
    mismatch("extractvalue " + std::to_string(index),
             "a struct with that field", aggregate.type);
    return {};
  }
  return {(*fields)[index],
          emit().extract(aggregate.type, aggregate.ref, index)};
}
Value FunctionBuilder::insert(const Value& aggregate, const Value& value,
                              size_t index) {
  if (has_error()) {
    return {};
  }
  if (!aggregate.type) {
    types.fail_null_type();
    return {};
  }
  if (aggregate.type->kind == IrTypeNode::Array &&
      index < aggregate.type->length) {
    if (!expect("insertvalue", aggregate.type->element, value.type)) {
      return {};
    }
    return {aggregate.type, emit().insert(aggregate.type, aggregate.ref,
                                          value.type, value.ref, index)};
  }
  const auto* fields = types.fields(aggregate.type);
  if (!fields || index >= fields->size()) {
    mismatch("insertvalue " + std::to_string(index), "a struct with that field",
             aggregate.type);
    return {};
  }
  if (!expect("insertvalue", (*fields)[index], value.type)) {
    return {};
  }
  return {aggregate.type, emit().insert(aggregate.type, aggregate.ref,
                                        value.type, value.ref, index)};
}
Value FunctionBuilder::overflow(Overflow op, const Value& a, const Value& b) {
  if (has_error()) {
    return {};
  }
  if (!a.type) {
    types.fail_null_type();
    return {};
  }
  if (!integer_lanes(a.type)) {
    mismatch("overflow", "an integer type", a.type);
    return {};
  }
  if (!expect("overflow", a.type, b.type)) {
    return {};
  }
  auto pair = types.literal({a.type, truth_type(a.type)}, true);
  const auto& callee =
      module.intrinsic({std::string("llvm.") + text(op) + ".with.overflow." +
                            intrinsic_suffix(a.type),
                        pair,
                        {a.type, a.type},
                        {{}, {}},
                        {}});
  const auto res = call(callee, {a, b});
  return res ? *res : Value{};
}
Value FunctionBuilder::extract_element(const Value& vector,
                                       const Value& index) {
  if (has_error()) {
    return {};
  }
  if (!vector.type) {
    types.fail_null_type();
    return {};
  }
  if (vector.type->kind != IrTypeNode::Vector) {
    mismatch("extractelement", "a vector", vector.type);
    return {};
  }
  if (!expect("extractelement index", types.i64(), index.type)) {
    return {};
  }
  return {vector.type->element,
          emit().extract_element(vector.type, vector.ref, index.ref)};
}
Value FunctionBuilder::insert_element(const Value& vector, const Value& value,
                                      const Value& index) {
  if (has_error()) {
    return {};
  }
  if (!vector.type) {
    types.fail_null_type();
    return {};
  }
  if (vector.type->kind != IrTypeNode::Vector) {
    mismatch("insertelement", "a vector", vector.type);
    return {};
  }
  if (!expect("insertelement", vector.type->element, value.type) ||
      !expect("insertelement index", types.i64(), index.type)) {
    return {};
  }
  return {vector.type,
          emit().insert_element(vector.type, vector.ref, value.ref, index.ref)};
}
Value FunctionBuilder::shuffle(const Value& a, const Value& b,
                               const std::vector<uint32_t>& mask) {
  if (has_error()) {
    return {};
  }
  if (!a.type) {
    types.fail_null_type();
    return {};
  }
  if (a.type->kind != IrTypeNode::Vector || mask.empty()) {
    mismatch("shufflevector", "a vector and a mask", a.type);
    return {};
  }
  if (!expect("shufflevector", a.type, b.type)) {
    return {};
  }
  for (const auto index : mask) {
    if (index >= 2 * a.type->length) {
      mismatch("shufflevector index " + std::to_string(index),
               "a lane of the inputs", a.type);
      return {};
    }
  }
  const auto shuffled = types.vector(mask.size(), a.type->element);
  return {shuffled, emit().shuffle(a.type, a.ref, b.ref, shuffled, mask)};
}
Value FunctionBuilder::splat(const Value& lane, uint64_t lanes) {
  if (has_error()) {
    return {};
  }
  if (!lane.type) {
    types.fail_null_type();
    return {};
  }
  const auto vector = types.vector(lanes, lane.type);
  const auto one =
      insert_element(poison(vector), lane, integer(types.i64(), "0"));
  return shuffle(one, poison(vector), std::vector<uint32_t>(lanes, 0));
}
Value FunctionBuilder::intrinsic_call(const std::string& intrinsic,
                                      IrType returns,
                                      const std::vector<Value>& arguments) {
  if (has_error()) {
    return {};
  }
  if (!returns) {
    types.fail_null_type();
    return {};
  }
  std::vector<IrType> parameters;
  std::vector<Arg> args;
  parameters.reserve(arguments.size());
  for (const auto& argument : arguments) {
    if (!argument.type) {
      types.fail_null_type();
      return {};
    }
    parameters.push_back(argument.type);
    args.emplace_back(argument);
  }
  const auto& callee = module.intrinsic({intrinsic,
                                         returns,
                                         parameters,
                                         std::vector<IrType>(arguments.size()),
                                         {}});
  const auto res = call(callee, args);
  return res ? *res : Value{};
}
Value FunctionBuilder::phi(
    IrType type, const std::vector<std::pair<Value, std::string>>& incoming) {
  if (has_error()) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  std::vector<std::pair<Ref, std::string>> edges;
  edges.reserve(incoming.size());
  for (const auto& [value, from] : incoming) {
    if (!expect("phi", type, value.type)) {
      return {};
    }
    const auto chained = chain_successors.find(from);
    if (chained != chain_successors.end() &&
        std::find(chained->second.begin(), chained->second.end(), block) ==
            chained->second.end()) {
      types.fail("internal error: IR type mismatch: phi in %" + block +
                 " names %" + from +
                 ", whose switch was lowered as a compare chain");
      return {};
    }
    edges.emplace_back(value.ref, from);
  }
  return {type, emit().phi(type, edges)};
}

void FunctionBuilder::br(const Value& condition, const std::string& yes,
                         const std::string& no) {
  if (!expect("br", types.i1(), condition.type)) {
    return;
  }
  emit().cond_br(condition.ref, yes, no);
  terminated = true;
}
void FunctionBuilder::br_weighted(const Value& condition,
                                  const std::string& yes, const std::string& no,
                                  uint32_t yes_weight, uint32_t no_weight) {
  if (!expect("br", types.i1(), condition.type)) {
    return;
  }
  emit().cond_br_weighted(condition.ref, yes, no, yes_weight, no_weight);
  terminated = true;
}
void FunctionBuilder::switch_(
    const Value& value, const std::string& otherwise,
    const std::vector<std::pair<Value, std::string>>& cases) {
  if (has_error()) {
    return;
  }
  if (!value.type) {
    types.fail_null_type();
    return;
  }
  if (!Lowering::integer(value.type)) {
    mismatch("switch", "an integer type", value.type);
    return;
  }
  // FastISel selects no `switch`: a few cases become an icmp + br chain, which
  // it does select (simplifycfg turns the chain back into a switch at O2). The
  // chain assumes no case target has a phi naming this block: only the first
  // case (and `otherwise` when there is one case) is still entered from it.
  // phi() enforces that.
  if (cases.size() <= switch_chain_limit) {
    if (!cases.empty()) {
      auto& successors = chain_successors[block];
      successors = {cases[0].second,
                    cases.size() == 1 ? otherwise : std::string()};
    }
    for (size_t i = 0; i < cases.size(); ++i) {
      if (!expect("switch case", value.type, cases[i].first.type)) {
        return;
      }
      const bool last = i + 1 == cases.size();
      auto next = last ? otherwise : label();
      const auto cond = icmp(Pred::Eq, value, cases[i].first);
      br(cond, cases[i].second, next);
      if (has_error()) {
        return;
      }
      if (!last) {
        begin(next);
      }
    }
    if (cases.empty()) {
      jump(otherwise);
    }
    return;
  }
  std::vector<std::pair<Ref, std::string>> targets;
  targets.reserve(cases.size());
  for (const auto& [match, target] : cases) {
    if (!expect("switch case", value.type, match.type)) {
      return;
    }
    targets.emplace_back(match.ref, target);
  }
  emit().switch_(value.type, value.ref, otherwise, targets);
  terminated = true;
}
void FunctionBuilder::ret() {
  if (!expect("ret", result, types.void_type())) {
    return;
  }
  emit().ret_void();
  terminated = true;
}
void FunctionBuilder::ret(const Value& value) {
  if (!expect("ret", result, value.type)) {
    return;
  }
  emit().ret(value.type, value.ref);
  terminated = true;
}
void FunctionBuilder::unreachable() {
  if (has_error()) {
    return;
  }
  emit().unreachable();
  terminated = true;
}
void FunctionBuilder::guard(const Value& failure, const Addr& message,
                            const Addr& source, size_t line_number,
                            size_t column) {
  if (has_error()) {
    return;
  }
  auto fail = label(), ok = label();
  br_weighted(failure, fail, ok, 1, 2000);
  if (has_error()) {
    return;
  }
  begin(fail);
  const auto& panic = module.callee("crux_panic");
  if (has_error()) {
    return;
  }
  call(panic, {Arg(message, types), Arg(source, types),
               integer(types.i32(), std::to_string(line_number)),
               integer(types.i32(), std::to_string(column))});
  unreachable();
  begin(ok);
}
void FunctionBuilder::counter_loop(
    const Value& count, const std::function<void(const Value&)>& loop_body) {
  if (!expect("counter_loop", types.i64(), count.type)) {
    return;
  }
  auto counter =
      stack_slot("%counter" + std::to_string(counter_id++), types.i64());
  store(integer(types.i64(), "0"), counter);
  auto head = label(), step = label(), end = label();
  jump(head);
  begin(head);
  auto index = load(counter);
  auto more = icmp(Pred::Ult, index, count);
  br(more, step, end);
  begin(step);
  loop_body(index);
  auto next = binary(BinOp::Add, index, integer(types.i64(), "1"));
  store(next, counter);
  jump(head);
  begin(end);
}

std::optional<Value> FunctionBuilder::call(const Callee& callee,
                                           const std::vector<Arg>& arguments,
                                           const Addr* sret) {
  return call_through(callee, nullptr, arguments, sret);
}
std::optional<Value> FunctionBuilder::call_indirect(
    const Callee& signature, const Value& target,
    const std::vector<Arg>& arguments, const Addr* sret) {
  if (has_error()) {
    return std::nullopt;
  }
  if (!target.type) {
    types.fail_null_type();
    return std::nullopt;
  }
  if (target.type != types.ptr()) {
    mismatch("call_indirect target", types.ptr(), target.type);
    return std::nullopt;
  }
  return call_through(signature, &target, arguments, sret);
}
std::optional<Value> FunctionBuilder::call_through(
    const Callee& callee, const Value* target,
    const std::vector<Arg>& arguments, const Addr* sret) {
  if (has_error()) {
    return std::nullopt;
  }
  if (arguments.size() != callee.params.size()) {
    type_mismatch(types, "call @" + callee.name,
                  std::to_string(callee.params.size()) + " arguments",
                  std::to_string(arguments.size()), name);
    return std::nullopt;
  }
  Ref sret_pointer;
  if (callee.sret) {
    if (!sret) {
      mismatch("call @" + callee.name + " sret", callee.sret, IrType());
      return std::nullopt;
    }
    if (callee.sret != sret->pointee) {
      mismatch("call @" + callee.name + " sret", callee.sret, sret->pointee);
      return std::nullopt;
    }
    sret_pointer = sret->ptr;
  } else if (sret) {
    mismatch("call @" + callee.name + " sret", IrType(), sret->pointee);
    return std::nullopt;
  }
  // The checks name the argument only when one fails: building that text per
  // argument was a measurable share of lowering.
  const auto argument_op = [&](size_t i) {
    return "call @" + callee.name + " argument " + std::to_string(i);
  };
  std::vector<Ref> operands;
  operands.reserve(arguments.size());
  for (size_t i = 0; i < arguments.size(); ++i) {
    const auto& arg = arguments[i];
    if (callee.params[i] != arg.value.type) {
      mismatch(argument_op(i), callee.params[i], arg.value.type);
      return std::nullopt;
    }
    if (i < callee.pointees.size() && callee.pointees[i] &&
        callee.pointees[i] != arg.pointee) {
      mismatch(argument_op(i), callee.pointees[i], arg.pointee);
      return std::nullopt;
    }
    operands.push_back(arg.value.ref);
  }
  const auto ref =
      target ? emit().call_indirect(callee, target->ref, operands, sret_pointer)
             : emit().call(callee, operands, sret_pointer);
  if (callee.result == types.void_type()) {
    return std::nullopt;
  }
  return Value{callee.result, ref};
}
}  // namespace Agni::Lowering
