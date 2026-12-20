#include "ir/Builder.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering {
const char* text(Attribute attribute) {
  switch (attribute) {
    case Attribute::NoAlias:
      return "noalias";
    case Attribute::ReadOnly:
      return "readonly";
    case Attribute::CapturesNone:
      return "captures(none)";
    case Attribute::NonNull:
      return "nonnull";
    case Attribute::NoUndef:
      return "noundef";
    case Attribute::ZeroExt:
      return "zeroext";
    case Attribute::SignExt:
      return "signext";
    case Attribute::InlineHint:
      return "inlinehint";
    case Attribute::NoInline:
      return "noinline";
    case Attribute::AlwaysInline:
      return "alwaysinline";
    case Attribute::NoReturn:
      return "noreturn";
    case Attribute::Cold:
      return "cold";
    case Attribute::NoUnwind:
      return "nounwind";
    case Attribute::SanitizeAddress:
      return "sanitize_address";
    case Attribute::SanitizeThread:
      return "sanitize_thread";
    case Attribute::InReg:
      return "inreg";
  }
  return "";
}
std::string attributes_text(const Attributes& attributes) {
  std::string out;
  for (auto kind : attributes.kinds) {
    out.append(out.empty() ? "" : " ").append(text(kind));
  }
  for (const auto& [key, value] : attributes.strings) {
    out.append(out.empty() ? "\"" : " \"")
        .append(key)
        .append("\"=\"")
        .append(value)
        .append("\"");
  }
  if (attributes.byval) {
    out.append(out.empty() ? "" : " ")
        .append("byval(")
        .append(attributes.byval.text())
        .append(") align ")
        .append(std::to_string(attributes.byval_align));
  }
  if (attributes.stack_align != 0) {
    out.append(out.empty() ? "" : " ")
        .append("alignstack(")
        .append(std::to_string(attributes.stack_align))
        .append(")");
  }
  if (attributes.align != 0) {
    out.append(out.empty() ? "" : " ")
        .append("align ")
        .append(std::to_string(attributes.align));
  }
  if (attributes.dereferenceable != 0) {
    out.append(out.empty() ? "" : " ")
        .append("dereferenceable(")
        .append(std::to_string(attributes.dereferenceable))
        .append(")");
  }
  return out;
}
std::string join(const std::vector<IrType>& types) {
  std::string out;
  for (size_t i = 0; i < types.size(); ++i) {
    out += (i ? ", " : "") + types[i].text();
  }
  return out;
}
std::string intrinsic_suffix(IrType type) {
  switch (type->kind) {
    case IrTypeNode::Int:
      return "i" + std::to_string(type->bits);
    case IrTypeNode::Float:
      return "f32";
    case IrTypeNode::Double:
      return "f64";
    case IrTypeNode::Half:
      return "f16";
    case IrTypeNode::BFloat:
      return "bf16";
    case IrTypeNode::Vector:
      return "v" + std::to_string(type->length) +
             intrinsic_suffix(type->element);
    default:
      return type.text();
  }
}
const char* text(AtomicOrder order) {
  switch (order) {
    case AtomicOrder::Monotonic:
      return "monotonic";
    case AtomicOrder::Acquire:
      return "acquire";
    case AtomicOrder::Release:
      return "release";
    case AtomicOrder::AcqRel:
      return "acq_rel";
    case AtomicOrder::SeqCst:
      return "seq_cst";
  }
  return "?";
}
const char* text(AtomicRmw op) {
  switch (op) {
    case AtomicRmw::Xchg:
      return "xchg";
    case AtomicRmw::Add:
      return "add";
    case AtomicRmw::Sub:
      return "sub";
    case AtomicRmw::And:
      return "and";
    case AtomicRmw::Nand:
      return "nand";
    case AtomicRmw::Or:
      return "or";
    case AtomicRmw::Xor:
      return "xor";
    case AtomicRmw::Max:
      return "max";
    case AtomicRmw::Min:
      return "min";
    case AtomicRmw::UMax:
      return "umax";
    case AtomicRmw::UMin:
      return "umin";
  }
  return "?";
}
const char* text(Pred pred) {
  switch (pred) {
    case Pred::Eq:
      return "eq";
    case Pred::Ne:
      return "ne";
    case Pred::Slt:
      return "slt";
    case Pred::Sle:
      return "sle";
    case Pred::Sgt:
      return "sgt";
    case Pred::Sge:
      return "sge";
    case Pred::Ult:
      return "ult";
    case Pred::Ule:
      return "ule";
    case Pred::Ugt:
      return "ugt";
    case Pred::Uge:
      return "uge";
  }
  return "";
}
const char* text(FPred pred) {
  switch (pred) {
    case FPred::Oeq:
      return "oeq";
    case FPred::Une:
      return "une";
    case FPred::Olt:
      return "olt";
    case FPred::Ole:
      return "ole";
    case FPred::Ogt:
      return "ogt";
    case FPred::Oge:
      return "oge";
    case FPred::Uno:
      return "uno";
  }
  return "";
}
const char* text(BinOp op) {
  switch (op) {
    case BinOp::Add:
      return "add";
    case BinOp::Sub:
      return "sub";
    case BinOp::Mul:
      return "mul";
    case BinOp::SDiv:
      return "sdiv";
    case BinOp::UDiv:
      return "udiv";
    case BinOp::SRem:
      return "srem";
    case BinOp::URem:
      return "urem";
    case BinOp::Shl:
      return "shl";
    case BinOp::AShr:
      return "ashr";
    case BinOp::LShr:
      return "lshr";
    case BinOp::And:
      return "and";
    case BinOp::Or:
      return "or";
    case BinOp::Xor:
      return "xor";
    case BinOp::FAdd:
      return "fadd";
    case BinOp::FSub:
      return "fsub";
    case BinOp::FMul:
      return "fmul";
    case BinOp::FDiv:
      return "fdiv";
    case BinOp::ExactSDiv:
      return "sdiv exact";
  }
  return "";
}
const char* text(CastOp op) {
  switch (op) {
    case CastOp::Sext:
      return "sext";
    case CastOp::Zext:
      return "zext";
    case CastOp::Trunc:
      return "trunc";
    case CastOp::SIToFP:
      return "sitofp";
    case CastOp::UIToFP:
      return "uitofp";
    case CastOp::FPToSI:
      return "fptosi";
    case CastOp::FPToUI:
      return "fptoui";
    case CastOp::FPTrunc:
      return "fptrunc";
    case CastOp::FPExt:
      return "fpext";
    case CastOp::PtrToInt:
      return "ptrtoint";
    case CastOp::PtrToAddr:
      return "ptrtoaddr";
    case CastOp::IntToPtr:
      return "inttoptr";
    case CastOp::Bitcast:
      return "bitcast";
  }
  return "";
}
const char* text(Overflow op) {
  switch (op) {
    case Overflow::SAdd:
      return "sadd";
    case Overflow::UAdd:
      return "uadd";
    case Overflow::SSub:
      return "ssub";
    case Overflow::USub:
      return "usub";
    case Overflow::SMul:
      return "smul";
    case Overflow::UMul:
      return "umul";
  }
  return "";
}

const IrTypeNode* IrType::null_node() noexcept {
  static const IrTypeNode kNullNode{};
  return &kNullNode;
}
const std::string& IrType::text() const {
  return node ? node->spelling : null_node()->spelling;
}

IrTypes::IrTypes() {
  nodes.reserve(128);
  named_cache.reserve(64);
  void_ = intern({IrTypeNode::Void, 0, 0, {}, {}, false, false, "void"});
  i1_ = integer(1);
  i8_ = integer(8);
  i32_ = integer(32);
  i64_ = integer(64);
  ptr_ = intern({IrTypeNode::Ptr, 0, 0, {}, {}, false, false, "ptr"});
  float_ = intern({IrTypeNode::Float, 0, 0, {}, {}, false, false, "float"});
  double_ = intern({IrTypeNode::Double, 0, 0, {}, {}, false, false, "double"});
  half_ = intern({IrTypeNode::Half, 0, 0, {}, {}, false, false, "half"});
  bfloat_ = intern({IrTypeNode::BFloat, 0, 0, {}, {}, false, false, "bfloat"});
  slice_type_ = literal({ptr_, i64_}, true);
  fat_ptr_type_ = literal({ptr_, ptr_}, true);
  empty_struct_ = literal({}, false);
}
IrType IrTypes::intern(IrTypeNode node) {
  auto& slot = nodes[node.spelling];
  if (!slot) {
    slot = std::make_unique<IrTypeNode>(std::move(node));
  }
  return IrType(slot.get());
}
IrType IrTypes::integer(unsigned bits) {
  // Every scalar type query lands here: the common widths skip the spelling +
  // hash lookup.
  const bool cached = bits < small_integers.size();
  if (cached && small_integers[bits]) {
    return small_integers[bits];
  }
  auto spelling = "i" + std::to_string(bits);
  auto found = nodes.find(spelling);
  auto type = found != nodes.end() ? IrType(found->second.get())
                                   : intern({IrTypeNode::Int,
                                             bits,
                                             0,
                                             {},
                                             {},
                                             false,
                                             false,
                                             std::move(spelling)});
  if (cached) {
    small_integers[bits] = type;
  }
  return type;
}
namespace {
// H3.1b2: a field-alignment marker before the last member (a trailing one moves
// no field).
bool field_markers(const std::vector<IrType>& fields) {
  for (size_t i = 0; i + 1 < fields.size(); ++i) {
    if (IrTypes::is_align_marker(fields[i])) {
      return true;
    }
  }
  return false;
}
}  // namespace
IrType IrTypes::literal(const std::vector<IrType>& fields, bool spaced) {
  auto spelling = fields.empty() ? std::string("{}")
                  : spaced       ? "{ " + join(fields) + " }"
                                 : "{" + join(fields) + "}";
  auto found = nodes.find(spelling);
  if (found != nodes.end()) {
    return IrType(found->second.get());
  }
  return intern({IrTypeNode::Struct,
                 0,
                 0,
                 {},
                 fields,
                 false,
                 false,
                 std::move(spelling),
                 field_markers(fields)});
}
IrType IrTypes::array(uint64_t length, IrType element) {
  auto spelling = "[" + std::to_string(length) + " x " + element.text() + "]";
  auto found = nodes.find(spelling);
  if (found != nodes.end()) {
    return IrType(found->second.get());
  }
  return intern({IrTypeNode::Array,
                 0,
                 length,
                 element,
                 {},
                 false,
                 false,
                 std::move(spelling)});
}
IrType IrTypes::vector(uint64_t lanes, IrType element) {
  auto spelling = "<" + std::to_string(lanes) + " x " + element.text() + ">";
  auto found = nodes.find(spelling);
  return found != nodes.end() ? IrType(found->second.get())
                              : intern({IrTypeNode::Vector,
                                        0,
                                        lanes,
                                        element,
                                        {},
                                        false,
                                        false,
                                        std::move(spelling)});
}
IrType IrTypes::align_marker(uint64_t alignment) {
  // `<N x i8>` up to 2^31 lanes; 2^32 (the cap) takes i16 lanes, as a lane
  // count is 32-bit.
  const IrType lane = alignment > (uint64_t{1} << 31U) ? integer(16) : i8();
  const uint64_t lanes = alignment / alloc_size(lane);
  auto spelling = "<" + std::to_string(lanes) + " x " + lane.text() + ">";
  auto found = nodes.find(spelling);
  const IrType vector = found != nodes.end() ? IrType(found->second.get())
                                             : intern({IrTypeNode::Vector,
                                                       0,
                                                       lanes,
                                                       lane,
                                                       {},
                                                       false,
                                                       false,
                                                       std::move(spelling)});
  return array(0, vector);
}
std::string llvm_name(char sigil, const std::string& name) {
  const auto plain = [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '-' || c == '$' || c == '.' || c == '_';
  };
  if (!name.empty() && std::isdigit(static_cast<unsigned char>(name[0])) == 0 &&
      std::all_of(name.begin(), name.end(), [&](char c) {
        return plain(static_cast<unsigned char>(c));
      })) {
    return sigil + name;
  }
  static constexpr char digits[] = "0123456789ABCDEF";
  std::string out{sigil, '"'};
  for (const char c : name) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte >= 0x7F || c == '"' || c == '\\') {
      out += '\\';
      out += digits[byte >> 4];
      out += digits[byte & 15];
    } else {
      out += c;
    }
  }
  return out + '"';
}
IrType IrTypes::named(const std::string& name) {
  if (const auto cached = named_cache.find(name); cached != named_cache.end()) {
    return cached->second;
  }
  // A generic instance (`crux_user_Opt<i32>`) needs the quoted spelling in text
  // IR.
  auto spelling = llvm_name('%', name);
  auto found = nodes.find(spelling);
  if (found != nodes.end()) {
    const IrType existing(found->second.get());
    named_cache.emplace(name, existing);
    return existing;
  }
  const auto created = intern(
      {IrTypeNode::Struct, 0, 0, {}, {}, true, false, std::move(spelling)});
  named_cache.emplace(name, created);
  if (on_named && !has_error()) {
    on_named(created);
  }
  return created;
}
void IrTypes::set_body(IrType named_type, const std::vector<IrType>& fields) {
  if (!named_type) {
    fail_null_type();
    return;
  }
  const auto found = nodes.find(named_type.text());
  if (found == nodes.end()) {
    fail("internal error: IR type mismatch: body for unknown type " +
         named_type.text());
    return;
  }
  auto& node = *found->second;
  if (!node.named) {
    fail("internal error: IR type mismatch: body for literal type " +
         node.spelling);
    return;
  }
  if (node.has_body && node.fields != fields) {
    fail("internal error: IR type mismatch: second body for " + node.spelling);
    return;
  }
  node.fields = fields;
  node.has_body = true;
  node.field_markers = field_markers(fields);
  node.cached_size = std::numeric_limits<uint64_t>::max();
  node.cached_align = 0;
  node.leaves_cached = false;
  node.cached_leaves.clear();
  node.cached_flat = {};
}
void IrTypes::set_union(IrType named_type, std::vector<IrType> members) {
  if (!named_type) {
    fail_null_type();
    return;
  }
  const auto found = nodes.find(named_type.text());
  if (found == nodes.end()) {
    fail("internal error: IR type mismatch: union members for " +
         named_type.text());
    return;
  }
  auto& node = *found->second;
  if (!node.named || !node.has_body) {
    fail("internal error: IR type mismatch: union members for " +
         node.spelling);
    return;
  }
  node.union_members = std::move(members);
}
void IrTypes::set_packed(IrType named_type,
                         std::vector<IrTypeNode::PackedMember> members) {
  if (!named_type) {
    fail_null_type();
    return;
  }
  const auto found = nodes.find(named_type.text());
  if (found == nodes.end()) {
    fail("internal error: IR type mismatch: packed members for " +
         named_type.text());
    return;
  }
  auto& node = *found->second;
  if (!node.named || !node.has_body) {
    fail("internal error: IR type mismatch: packed members for " +
         node.spelling);
    return;
  }
  node.packed_members = std::move(members);
}
void IrTypes::set_bits(IrType named_type,
                       std::vector<IrTypeNode::BitMember> members) {
  if (!named_type) {
    fail_null_type();
    return;
  }
  const auto found = nodes.find(named_type.text());
  if (found == nodes.end()) {
    fail("internal error: IR type mismatch: bit members for " +
         named_type.text());
    return;
  }
  auto& node = *found->second;
  if (!node.named || !node.has_body) {
    fail("internal error: IR type mismatch: bit members for " + node.spelling);
    return;
  }
  node.bit_members = std::move(members);
}
const std::vector<IrType>* IrTypes::union_members(IrType type) {
  return type->union_members.empty() ? nullptr : &type->union_members;
}
const std::vector<IrType>* IrTypes::fields(IrType type) const {
  if (type->kind != IrTypeNode::Struct || (type->named && !type->has_body)) {
    return nullptr;
  }
  return &type->fields;
}
bool IrTypes::is_align_marker(IrType type) {
  return type->kind == IrTypeNode::Array && type->length == 0 &&
         type->element->kind == IrTypeNode::Vector;
}
size_t IrTypes::physical(IrType type, size_t logical) const {
  if (!type->field_markers) {
    return logical;
  }
  size_t seen = 0;
  for (size_t i = 0; i < type->fields.size(); ++i) {
    if (is_align_marker(type->fields[i])) {
      continue;
    }
    if (seen++ == logical) {
      return i;
    }
  }
  return type->fields.size();  // out of range: the caller reports the mismatch
}
uint64_t IrTypes::alignment(IrType type) const {
  if (!type) {
    fail_null_type();
    return 0;
  }
  if (type->cached_align != 0) {
    return type->cached_align;
  }
  uint64_t result = 0;
  switch (type->kind) {
    case IrTypeNode::Int:
      if (type->bits <= 8) {
        result = 1;
      } else if (type->bits == 16 || type->bits == 32 || type->bits == 64 ||
                 type->bits == 128) {
        result = type->bits / 8;
      }
      break;
    case IrTypeNode::Half:
    case IrTypeNode::BFloat:
      result = 2;
      break;
    case IrTypeNode::Float:
      result = 4;
      break;
    case IrTypeNode::Double:
    case IrTypeNode::Ptr:
      result = 8;
      break;
    case IrTypeNode::Array:
      result = alignment(type->element);
      if (has_error()) {
        return 0;
      }
      break;
    case IrTypeNode::Vector: {
      // H7.3 (D-H7.2, D903): `<3 x float>` = 16 / 16, as clang `vector_size`
      // and LLVM x86-64 / riscv64 datalayouts (aarch64 cap 16 waits for H7.0b).
      const uint64_t elem_size = alloc_size(type->element);
      if (has_error()) {
        return 0;
      }
      result = std::bit_ceil(type->length * elem_size);
      break;
    }
    case IrTypeNode::Struct: {
      const auto* body = fields(type);
      if (!body) {
        break;
      }
      uint64_t align = 1;
      for (auto field : *body) {
        const uint64_t field_align = alignment(field);
        if (has_error() || field_align == 0) {
          return 0;
        }
        align = std::max(align, field_align);
      }
      result = align;
      break;
    }
    case IrTypeNode::Void:
      break;
  }
  if (has_error()) {
    return 0;
  }
  if (result == 0) {
    fail("internal error: IR type mismatch: no layout for " + type.text());
    return 0;
  }
  type->cached_align = result;
  return result;
}
const std::vector<IrLeaf>& IrTypes::leaves(IrType type) const {
  static const std::vector<IrLeaf> kEmptyLeaves{};
  if (!type) {
    fail_null_type();
    return kEmptyLeaves;
  }
  if (type->leaves_cached) {
    return type->cached_leaves;
  }
  std::vector<IrLeaf> out;
  std::vector<size_t> path;
  const auto walk = [&](const auto& self, IrType node) -> bool {
    const auto* body = fields(node);
    if (!body) {
      fail("internal error: IR type mismatch: no leaves for " + node.text());
      return false;
    }
    for (size_t i = 0; i < body->size(); ++i) {
      auto field = (*body)[i];
      path.push_back(i);
      if (field->kind == IrTypeNode::Struct) {
        if (!self(self, field)) {
          return false;
        }
      } else if (field->kind == IrTypeNode::Array && field->length == 0) {
        // an H3.1b alignment marker: zero bytes, no leaf
      } else if (field->kind == IrTypeNode::Array ||
                 field->kind == IrTypeNode::Void) {
        fail("internal error: IR type mismatch: no leaves for " + field.text());
        return false;
      } else {
        out.push_back({field, path});
      }
      path.pop_back();
    }
    return true;
  };
  if (!walk(walk, type)) {
    return kEmptyLeaves;
  }
  type->cached_leaves = std::move(out);
  type->leaves_cached = true;
  return type->cached_leaves;
}
IrType IrTypes::flat(IrType type) {
  if (!type) {
    fail_null_type();
    return {};
  }
  if (type->cached_flat) {
    return type->cached_flat;
  }
  const auto& all = leaves(type);
  const auto* body = fields(type);
  if (has_error() || !body) {
    return {};
  }
  std::vector<IrType> scalars;
  scalars.reserve(all.size());
  bool nested = all.size() != body->size();
  for (const auto& leaf : all) {
    nested = nested || leaf.path.size() != 1;
    scalars.push_back(leaf.type);
  }
  const IrType result = nested ? literal(scalars, true) : type;
  type->cached_flat = result;
  return result;
}
uint64_t IrTypes::alloc_size(IrType type) const {
  if (!type) {
    fail_null_type();
    return 0;
  }
  if (type->cached_size != std::numeric_limits<uint64_t>::max()) {
    return type->cached_size;
  }
  const auto round_up = [](uint64_t size, uint64_t align) {
    return (size + align - 1) / align * align;
  };
  uint64_t result = 0;
  switch (type->kind) {
    case IrTypeNode::Array: {
      const uint64_t elem_size = alloc_size(type->element);
      if (has_error()) {
        return 0;
      }
      result = type->length * elem_size;
      break;
    }
    case IrTypeNode::Struct: {
      const auto* body = fields(type);
      if (!body) {
        fail("internal error: IR type mismatch: no layout for " + type.text());
        return 0;
      }
      uint64_t size = 0;
      for (auto field : *body) {
        const uint64_t field_align = alignment(field);
        if (has_error() || field_align == 0) {
          return 0;
        }
        const uint64_t field_size = alloc_size(field);
        if (has_error()) {
          return 0;
        }
        size = round_up(size, field_align) + field_size;
      }
      const uint64_t self_align = alignment(type);
      if (has_error() || self_align == 0) {
        return 0;
      }
      result = round_up(size, self_align);
      break;
    }
    default:
      result = alignment(type);
      if (has_error()) {
        return 0;
      }
      break;
  }
  type->cached_size = result;
  return result;
}
}  // namespace Agni::Lowering
