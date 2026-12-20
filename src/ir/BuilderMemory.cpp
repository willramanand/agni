#include "ir/Builder.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir/Sink.hpp"

namespace Agni::Lowering {
namespace {
bool integer(IrType type) { return type->kind == IrTypeNode::Int; }
}  // namespace
Value FunctionBuilder::load(const Addr& from) {
  if (has_error()) {
    return {};
  }
  if (!from.pointee) {
    types.fail_null_type();
    return {};
  }
  if (from.pointee->kind == IrTypeNode::Void) {
    mismatch("load", "a sized type", from.pointee);
    return {};
  }
  if (from.bit_width != 0) {
    return bit_load(from);
  }
  if (from.align != 0) {
    // H3.2a: an under-aligned packed place.
    return {from.pointee,
            emit().load_access(from.pointee, from.ptr,
                               static_cast<unsigned>(from.align), false)};
  }
  return {from.pointee, emit().load(from.pointee, from.ptr)};
}
void FunctionBuilder::store(const Value& value, const Addr& dest) {
  if (!expect("store", dest.pointee, value.type)) {
    return;
  }
  if (dest.bit_width != 0) {
    bit_store(value, dest);
    return;
  }
  if (dest.align != 0) {
    emit().store_access(value.type, value.ref, dest.ptr,
                        static_cast<unsigned>(dest.align), false);
    return;
  }
  emit().store(value.type, value.ref, dest.ptr);
}
namespace {
// H3.2a: a place inside an under-aligned one (`base_align` != 0) keeps at most
// that alignment.
uint64_t inner_align(const IrTypes& types, uint64_t base_align, uint64_t own,
                     IrType target) {
  const uint64_t natural = types.alignment(target);
  uint64_t align = own != 0 ? own : natural;
  if (base_align != 0) {
    align = std::min(align, base_align);
  }
  return align < natural ? align : 0;
}
}  // namespace
namespace {
const std::string& small_index_str(size_t index, std::string& fallback) {
  static const std::array<std::string, 32> kDigits = {
      "0",  "1",  "2",  "3",  "4",  "5",  "6",  "7",  "8",  "9",  "10",
      "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21",
      "22", "23", "24", "25", "26", "27", "28", "29", "30", "31",
  };
  if (index < kDigits.size()) {
    return kDigits[index];
  }
  fallback = std::to_string(index);
  return fallback;
}
}  // namespace

void FunctionBuilder::memcpy(const Addr& dest, const Addr& from) {
  if (!expect("memcpy", dest.pointee, from.pointee)) {
    return;
  }
  if (!module.memcpy_callee) {
    auto ptr = types.ptr();
    module.memcpy_callee =
        &module.intrinsic({"llvm.memcpy.p0.p0.i64",
                           types.void_type(),
                           {ptr, ptr, types.i64(), types.i1()},
                           {{}, {}, {}, {}},
                           {}});
  }
  call(*module.memcpy_callee, {dest.value(types), from.value(types),
                               size_of(dest.pointee), boolean(false)});
}
void FunctionBuilder::memset0(const Addr& dest) {
  if (has_error()) {
    return;
  }
  if (!module.memset_callee) {
    module.memset_callee =
        &module.intrinsic({"llvm.memset.p0.i64",
                           types.void_type(),
                           {types.ptr(), types.i8(), types.i64(), types.i1()},
                           {{}, {}, {}, {}},
                           {}});
  }
  static const std::string kZero = "0";
  call(*module.memset_callee, {dest.value(types), integer(types.i8(), kZero),
                               size_of(dest.pointee), boolean(false)});
}
namespace {
// What a field index out of range expected: "a struct with at least N fields".
std::string field_count(size_t index) {
  return "a struct with at least " + std::to_string(index + 1) + " fields";
}
}  // namespace
Addr FunctionBuilder::field(const Addr& base, size_t logical,
                            std::optional<size_t> inner) {
  if (has_error()) {
    return {};
  }
  if (!base.pointee) {
    types.fail_null_type();
    return {};
  }
  if (const auto* members = IrTypes::union_members(base.pointee)) {
    // H3.1b3: a `c union` member starts at the union's address (no GEP).
    if (logical >= members->size() || inner) {
      mismatch("union member " + std::to_string(logical), "a c union member",
               base.pointee);
      return {};
    }
    return {base.ptr, (*members)[logical], base.root,
            inner_align(types, base.align, 0, (*members)[logical])};
  }
  if (!base.pointee->bit_members.empty()) {
    // H3.3a: a bitfield record's field sits at its engine byte (`gep i8`).
    if (logical >= base.pointee->bit_members.size() || inner) {
      mismatch("bitfield record field " + std::to_string(logical),
               "a field of the record", base.pointee);
      return {};
    }
    const auto& member = base.pointee->bit_members[logical];
    Addr place{
        gep(types.i8(), base.ptr,
            {{types.i64(),
              sink.integer(types.i64(), std::to_string(member.byte_offset))}},
            true),
        member.shape, base.root,
        member.width != 0 ? 0
                          : inner_align(types, base.align, 0, member.shape)};
    place.bit_offset = member.bit_offset;
    place.bit_width = member.width;
    place.bit_signed = member.is_signed;
    return place;
  }
  const auto* outer = types.fields(base.pointee);
  if (!outer) {
    mismatch("field", "a struct with a body", base.pointee);
    return {};
  }
  const size_t index = types.physical(base.pointee, logical);
  if (index >= outer->size()) {
    mismatch("field " + std::to_string(index), field_count(index),
             base.pointee);
    return {};
  }
  auto target = (*outer)[index];
  uint64_t own = 0;
  if (!base.pointee->packed_members.empty()) {
    // H3.2a: the body member may be a byte stand-in; the place has the field's
    // own shape.
    if (logical >= base.pointee->packed_members.size()) {
      mismatch("field " + std::to_string(logical), field_count(logical),
               base.pointee);
      return {};
    }
    const auto& member = base.pointee->packed_members[logical];
    target = member.shape;
    own = member.align;
  }
  static const std::string kZero = "0";
  std::string fallback1, fallback2;
  gep_indices_buf.clear();
  gep_indices_buf.emplace_back(types.i32(), sink.integer(types.i32(), kZero));
  gep_indices_buf.emplace_back(
      types.i32(),
      sink.integer(types.i32(), small_index_str(index, fallback1)));
  if (inner) {
    const auto* fields = types.fields(target);
    if (!fields) {
      mismatch("field", "a struct with a body", target);
      return {};
    }
    if (*inner >= fields->size()) {
      mismatch("field " + std::to_string(*inner), field_count(*inner), target);
      return {};
    }
    if (!target->packed_members.empty() ||
        !base.pointee->packed_members.empty()) {
      mismatch("field", "a two-level field path outside packed records",
               target);
      return {};
    }
    target = (*fields)[*inner];
    gep_indices_buf.emplace_back(
        types.i32(),
        sink.integer(types.i32(), small_index_str(*inner, fallback2)));
  }
  return {gep(base.pointee, base.ptr, gep_indices_buf, true), target, base.root,
          inner_align(types, base.align, own, target)};
}
Addr FunctionBuilder::at(const Addr& base, const std::vector<size_t>& path) {
  if (has_error()) {
    return {};
  }
  if (!base.pointee) {
    types.fail_null_type();
    return {};
  }
  auto target = base.pointee;
  static const std::string kZero = "0";
  std::string fallback;
  gep_indices_buf.clear();
  gep_indices_buf.emplace_back(types.i32(), sink.integer(types.i32(), kZero));
  for (auto index : path) {
    const auto* fields = types.fields(target);
    if (!fields || index >= fields->size()) {
      mismatch("field " + std::to_string(index), field_count(index), target);
      return {};
    }
    if (!target->packed_members.empty()) {
      mismatch("field path", "no packed record on a physical path", target);
      return {};
    }
    target = (*fields)[index];
    gep_indices_buf.emplace_back(
        types.i32(),
        sink.integer(types.i32(), small_index_str(index, fallback)));
  }
  return {gep(base.pointee, base.ptr, gep_indices_buf, true), target, base.root,
          inner_align(types, base.align, 0, target)};
}
void FunctionBuilder::store_leaves(const Value& flat, const Addr& dest) {
  if (has_error()) {
    return;
  }
  if (!dest.pointee) {
    types.fail_null_type();
    return;
  }
  if (!expect("store_leaves", types.flat(dest.pointee), flat.type)) {
    return;
  }
  const auto& leaves = types.leaves(dest.pointee);
  if (has_error()) {
    return;
  }
  for (size_t i = 0; i < leaves.size(); ++i) {
    auto value = extract(flat, i);
    store(value, at(dest, leaves[i].path));
    if (has_error()) {
      return;
    }
  }
}
std::vector<Value> FunctionBuilder::load_leaves(const Addr& from) {
  if (has_error()) {
    return {};
  }
  if (!from.pointee) {
    types.fail_null_type();
    return {};
  }
  const auto& all = types.leaves(from.pointee);
  if (has_error()) {
    return {};
  }
  std::vector<Value> out;
  out.reserve(all.size());
  for (const auto& leaf : all) {
    out.push_back(load(at(from, leaf.path)));
    if (has_error()) {
      return {};
    }
  }
  return out;
}
Ref FunctionBuilder::gep(IrType source, Ref base,
                         const std::vector<std::pair<IrType, Ref>>& indices,
                         bool inbounds) {
  auto built = sink.gep(source, base, indices, inbounds);
  if (!sink.folded(built)) {
    ++module.counted.instructions;
  }
  return built;
}
Addr FunctionBuilder::element(const Addr& array, const Value& index,
                              bool inbounds) {
  if (has_error()) {
    return {};
  }
  if (!array.pointee) {
    types.fail_null_type();
    return {};
  }
  if (array.pointee->kind == IrTypeNode::Vector) {
    // H7.3: lane i of an in-memory `<N x T>` sits at byte i * size(T)
    // (history.md#simd Lane semantics), so a lane place is a `T` offset from
    // the vector's start.
    if (!expect("lane index", types.i64(), index.type)) {
      return {};
    }
    const std::vector<std::pair<IrType, Ref>> indices{{types.i64(), index.ref}};
    const auto lane = array.pointee->element;
    return {gep(lane, array.ptr, indices, inbounds), lane, array.root,
            inner_align(types, array.align, 0, lane)};
  }
  if (array.pointee->kind != IrTypeNode::Array) {
    mismatch("element", "an array", array.pointee);
    return {};
  }
  if (!expect("element index", types.i64(), index.type)) {
    return {};
  }
  const std::vector<std::pair<IrType, Ref>> indices{
      {types.i64(), sink.integer(types.i64(), "0")}, {types.i64(), index.ref}};
  return {gep(array.pointee, array.ptr, indices, inbounds),
          array.pointee->element, array.root,
          inner_align(types, array.align, 0, array.pointee->element)};
}
Addr FunctionBuilder::offset(const Addr& base, const Value& index) {
  if (!expect("offset index", types.i64(), index.type)) {
    return {};
  }
  if (!base.pointee) {
    types.fail_null_type();
    return {};
  }
  const std::vector<std::pair<IrType, Ref>> indices{{types.i64(), index.ref}};
  return {gep(base.pointee, base.ptr, indices, true), base.pointee, base.root};
}

Value FunctionBuilder::pointer_offset(const Value& base, IrType element,
                                      const Value& index, bool inbounds) {
  if (!expect("pointer offset base", types.ptr(), base.type) ||
      !expect("pointer offset index", types.i64(), index.type)) {
    return {};
  }
  if (!element) {
    types.fail_null_type();
    return {};
  }
  const std::vector<std::pair<IrType, Ref>> indices{{types.i64(), index.ref}};
  return {types.ptr(), gep(element, base.ref, indices, inbounds)};
}
Value FunctionBuilder::raw_load(IrType type, const Value& pointer,
                                unsigned align, bool is_volatile) {
  if (!expect("raw load pointer", types.ptr(), pointer.type)) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  if (type->kind == IrTypeNode::Void) {
    mismatch("raw load", "a sized type", type);
    return {};
  }
  return {type, emit().load_access(type, pointer.ref, align, is_volatile)};
}
void FunctionBuilder::raw_store(const Value& value, const Value& pointer,
                                unsigned align, bool is_volatile) {
  if (!expect("raw store pointer", types.ptr(), pointer.type)) {
    return;
  }
  if (!value.type) {
    types.fail_null_type();
    return;
  }
  emit().store_access(value.type, value.ref, pointer.ref, align, is_volatile);
}
namespace {
bool atomic_operand(IrType type) {
  return Lowering::integer(type) || type->kind == IrTypeNode::Ptr;
}
}  // namespace
Value FunctionBuilder::atomic_load(IrType type, const Value& pointer,
                                   unsigned align, AtomicOrder order) {
  if (!expect("atomic load pointer", types.ptr(), pointer.type)) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  if (!atomic_operand(type)) {
    mismatch("atomic load", "an integer or ptr", type);
    return {};
  }
  return {type, emit().atomic_load(type, pointer.ref, align, order)};
}
void FunctionBuilder::atomic_store(const Value& value, const Value& pointer,
                                   unsigned align, AtomicOrder order) {
  if (!expect("atomic store pointer", types.ptr(), pointer.type)) {
    return;
  }
  if (!value.type) {
    types.fail_null_type();
    return;
  }
  if (!atomic_operand(value.type)) {
    mismatch("atomic store", "an integer or ptr", value.type);
    return;
  }
  emit().atomic_store(value.type, value.ref, pointer.ref, align, order);
}
Value FunctionBuilder::atomic_rmw(AtomicRmw op, const Value& pointer,
                                  const Value& value, unsigned align,
                                  AtomicOrder order) {
  if (!expect("atomicrmw pointer", types.ptr(), pointer.type)) {
    return {};
  }
  if (!value.type) {
    types.fail_null_type();
    return {};
  }
  if (!Lowering::integer(value.type) &&
      !(op == AtomicRmw::Xchg && value.type->kind == IrTypeNode::Ptr)) {
    mismatch("atomicrmw", "an integer (or ptr for xchg)", value.type);
    return {};
  }
  return {value.type, emit().atomic_rmw(op, value.type, pointer.ref, value.ref,
                                        align, order)};
}
Value FunctionBuilder::cmpxchg(const Value& pointer, const Value& expected,
                               const Value& desired, unsigned align,
                               AtomicOrder success, AtomicOrder failure,
                               bool weak) {
  if (!expect("cmpxchg pointer", types.ptr(), pointer.type)) {
    return {};
  }
  if (!expected.type) {
    types.fail_null_type();
    return {};
  }
  if (!atomic_operand(expected.type)) {
    mismatch("cmpxchg", "an integer or ptr", expected.type);
    return {};
  }
  if (!expect("cmpxchg desired", expected.type, desired.type)) {
    return {};
  }
  const auto pair = types.literal({expected.type, types.i1()}, true);
  return {pair, emit().cmpxchg(expected.type, pointer.ref, expected.ref,
                               desired.ref, align, success, failure, weak)};
}
void FunctionBuilder::fence(AtomicOrder order, bool single_thread) {
  if (has_error()) {
    return;
  }
  emit().fence(order, single_thread);
}
void FunctionBuilder::black_box_barrier(const Value& pointer) {
  if (has_error()) {
    return;
  }
  emit().black_box_barrier(pointer.ref);
}
void FunctionBuilder::raw_memory(const char* intrinsic, const Value& dest,
                                 const Value& source, const Value& bytes) {
  if (!expect("raw memory dest", types.ptr(), dest.type) ||
      !expect("raw memory size", types.i64(), bytes.type)) {
    return;
  }
  if (!source.type) {
    types.fail_null_type();
    return;
  }
  const auto& callee =
      module.intrinsic({intrinsic,
                        types.void_type(),
                        {types.ptr(), source.type, types.i64(), types.i1()},
                        {{}, {}, {}, {}},
                        {}});
  call(callee, {dest, source, bytes, boolean(false)});
}
}  // namespace Agni::Lowering
