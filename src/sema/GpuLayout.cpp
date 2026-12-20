#include "sema/GpuLayout.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "ir/data_layout.h"
#include "ir/record_layout.h"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::layout {

namespace {
// One field's GPU view under a rule: size, base alignment, array stride (0 =
// not an array).
struct GpuType {
  std::uint64_t size = 0, align = 1, stride = 0;
  bool vector = false,
       aggregate = false;  // vecN; struct or array (padding rule)
  std::string what;        // "vec3 of f32", "f32[8]", "struct Light"
};

// The GPU scalar size of `t` (D-C60 mapping), 0 when `t` is no GPU scalar.
std::uint64_t GpuScalar(const Type& t) {
  if (t.m_Form != Type::Form::Named) {
    return 0;
  }
  const auto& name = t.m_Name;
  if (name == "i32" || name == "u32" || name == "f32") {
    return 4;
  }
  if (name == "i64" || name == "u64" || name == "f64") {
    return 8;
  }
  // f16 / bf16 = float16_t / bfloat16_t (H7.3g, D-C62); bf16 under hlsl_cbuffer
  // waits for H3.4b (D902: HLSL has no bfloat16).
  if (name == "i16" || name == "u16" || name == "f16" || name == "bf16") {
    return 2;  // needs 16-bit storage features; not checked (D-C60)
  }
  return 0;
}

// The lane type and count `@layout::vec` maps to a GPU vecN: a scalar
// `T[2..4]`, or (H7.9 slice 2, D-H7.12) a c struct of 2..4 fields of one GPU
// scalar (std `Vec3` = `vec3`); null otherwise.
const Type* VecLanes(const Program* program, const Type& t,
                     std::uint64_t& lanes) {
  if (t.m_Form == Type::Form::Array && t.m_Length >= 2 && t.m_Length <= 4 &&
      GpuScalar(*t.m_Element)) {
    lanes = t.m_Length;
    return t.m_Element.get();
  }
  if (t.m_Form != Type::Form::Named || !program || !program->m_Structures) {
    return nullptr;
  }
  const auto found = program->m_Structures->find(t.m_Name.Str());
  if (found == program->m_Structures->end()) {
    return nullptr;
  }
  const auto& inner = *found->second;
  const auto& fields = inner.m_Fields;
  if (!inner.m_CLayout || inner.m_CUnion || inner.m_Distinct || fields.size() < 2 ||
      fields.size() > 4 || !GpuScalar(fields.front().m_Type) ||
      HasBitfields(inner)) {
    return nullptr;
  }
  for (const auto& field : fields) {
    if (field.m_Type.m_Form != Type::Form::Named ||
        field.m_Type.m_Name != fields.front().m_Type.m_Name) {
      return nullptr;
    }
  }
  lanes = fields.size();
  return &fields.front().m_Type;
}

// D815: a `_`-named field of unsigned integers (`_pad: u32[3]`, `_a: u32`) is
// CPU-only padding with no shader member. Any other `_`-named field (`_w:
// f32[4]`) is a real member and gets every check. Arrays unwrap at every level
// (`_pad: u32[3][2]`) and a `distinct` of an unsigned integer counts too
// (aliases are already resolved in field types).
bool CpuPadding(const Program& program, const Field& field) {
  if (!field.m_Name.starts_with('_')) {
    return false;
  }
  const Type* t = &field.m_Type;
  for (int guard = 0; guard < 256;
       ++guard) {  // distinct chains are acyclic; cap anyway
    if (t->m_Form == Type::Form::Array && t->m_Element) {
      t = t->m_Element.get();
      continue;
    }
    if (t->m_Form == Type::Form::Named && program.m_Structures) {
      const auto found = program.m_Structures->find(t->m_Name.Str());
      if (found != program.m_Structures->end() && found->second->m_Distinct &&
          found->second->m_Fields.size() == 1) {
        t = &found->second->m_Fields.front().m_Type;
        continue;
      }
    }
    break;
  }
  return t->m_Form == Type::Form::Named && (t->m_Name == "u8" || t->m_Name == "u16" ||
                                    t->m_Name == "u32" || t->m_Name == "u64");
}

bool HasDirective(const std::vector<BuiltinAnnotation>& annotations,
                  std::string_view name) {
  return std::any_of(
      annotations.begin(), annotations.end(),
      [&](const auto& a) { return a.m_Space == "layout" && a.m_Name == name; });
}

struct GpuChecker {
  const Program& program;
  Source& source;
  std::string rule;  // "std140" | "std430" | "scalar"
  std::string record_name;

  void Fail(const std::string& message, Span span) const {
    RecordThreadStop(
        source, "E0841",
        "@layout::gpu(\"" + rule + "\") " + record_name + ": " + message, span);
  }

  // H7.3g (history.md#simd "GPU layout of `Simd`", D901): `Simd<T, 2>` /
  // `Simd<T, 4>` of a GPU scalar = vecN (CPU size / align == GPU); N = 3 (16 vs
  // 12 bytes), 1 or > 4 and lanes with no GPU scalar are E0841 with the fix.
  // (`@layout::vec` on a Simd field is E0802 before this check runs.)
  GpuType DescribeSimd(const Type& t, const Field& field) {
    const auto lane = DisplayType(*t.m_Element);
    const auto n = t.m_Length;
    const auto at = "field '" + field.m_Name + "' is " + DisplayType(t);
    const auto s = GpuScalar(*t.m_Element);
    if (s == 0) {
      Fail(at + ": lane type " + lane +
               " has no GPU scalar; use i16 / u16 / i32 / u32 / f16 / bf16 / "
               "f32 / i64 / "
               "u64 / f64 lanes",
           field.m_Span);
      return {};
    }
    if (n == 3) {
      Fail(at + ": " + std::to_string(SimdLayout(t).m_Size) +
               " bytes on the CPU, a GPU vec3 is " + std::to_string(3 * s) +
               " (the next member packs at +" + std::to_string(3 * s) +
               "); write `@layout::vec " + lane + "[3]`",
           field.m_Span);
      return {};
    }
    if (n != 2 && n != 4) {
      Fail(at + ": GPUs have vec2 / vec3 / vec4 only; use " +
               (n == 1 ? lane : lane + "[" + std::to_string(n) + "]"),
           field.m_Span);
      return {};
    }
    GpuType out;
    out.vector = true;
    out.size = n * s;
    out.align = rule == "scalar" ? s : n * s;
    out.what = "vec" + std::to_string(n) + " of " + lane;
    return out;
  }

  GpuType Describe(const Type& t, bool vec, const Field& field) {
    if (vec) {
      std::uint64_t n = 0;
      const auto* lane = VecLanes(&program, t, n);
      const auto s = lane ? GpuScalar(*lane) : 0;
      if (lane && storage_layout(program, t).m_Size != n * s) {
        Fail("field '" + field.m_Name + "' is " + DisplayType(t) + ": " +
                 std::to_string(storage_layout(program, t).m_Size) +
                 " bytes on the CPU, a GPU vec" + std::to_string(n) + " is " +
                 std::to_string(n * s) + "; drop its padding / @layout::align",
             field.m_Span);
        return {};
      }
      GpuType out;
      out.vector = true;
      out.size = n * s;
      out.align = rule == "scalar" ? s : (n == 3 ? 4 * s : n * s);
      out.what = "vec" + std::to_string(n) + " of " +
                 (lane ? DisplayType(*lane) : "?");
      return out;
    }
    if (t.Simd()) {
      return DescribeSimd(t, field);
    }
    if (const auto s = GpuScalar(t)) {
      return {s, s, 0, false, false, DisplayType(t)};
    }
    if (t.m_Form == Type::Form::Named && t.m_Name == "bool") {
      Fail("field '" + field.m_Name +
               "' is bool: Agni bool is 1 byte, GLSL / HLSL bool is 4; use u32",
           field.m_Span);
      return {};
    }
    if (t.m_Form == Type::Form::Array && t.m_Length != Type::k_Unsized) {
      auto element = Describe(*t.m_Element, false, field);
      if (HasThreadBail()) {
        return {};
      }
      GpuType out;
      out.aggregate = true;
      out.align = rule == "std140" ? AlignUp(element.align, 16) : element.align;
      out.stride = AlignUp(element.size, out.align);
      out.size = out.stride * t.m_Length;
      out.what = DisplayType(t);
      return out;
    }
    if (t.m_Form == Type::Form::Named && program.m_Structures) {
      const auto found = program.m_Structures->find(t.m_Name.Str());
      if (found != program.m_Structures->end() && found->second->m_CLayout &&
          !found->second->m_CUnion && !found->second->m_Distinct) {
        const auto& inner = *found->second;
        // H7.9 slice 2 (D-H7.12): the std SIMD-padded linalg types are
        // CPU-only.
        const bool mat = program.IsLangItem(LangItem::Mat3, &inner);
        if (mat || program.IsLangItem(LangItem::Vec3A, &inner)) {
          Fail("field '" + field.m_Name + "' is " + DisplayType(t) + ": " +
                   (mat ? "48 bytes (three 16-byte Vec3A columns), no GPU mat3 "
                          "layout matches it; use Mat4, or three "
                          "`@layout::vec Vec3` columns with padding"
                        : "16 bytes (a SIMD f32x3 + pad), a GPU vec3 is 12; "
                          "write "
                          "`@layout::vec Vec3` (Vec3A.to_vec3()) or use Vec4"),
               field.m_Span);
          return {};
        }
        const auto [end, align] = Walk(inner);
        if (HasThreadBail()) {
          return {};
        }
        GpuType out;
        out.aggregate = true;
        out.align = align;
        if (rule == "std140") {
          out.align = AlignUp(out.align, 16);
        }
        out.size = AlignUp(end, out.align);
        out.what = "c struct " + inner.m_Name;
        return out;
      }
    }
    Fail("field '" + field.m_Name + "' has type " + DisplayType(t) +
             ", which is not GPU-representable (use i16 / u16 / i32 / u32 / "
             "f16 / bf16 / "
             "f32 / i64 / u64 / f64, `Simd<T, 2 | 4>`, `@layout::vec T[2..4]`, "
             "fixed arrays "
             "of those or a c struct)",
         field.m_Span);
    return {};
  }

  // Checks every field of `record` against the rule at its engine offset;
  // returns the end of the last field (CPU, the GPU extent before rounding) and
  // the largest member base alignment. A nested record is walked once per use.
  std::pair<std::uint64_t, std::uint64_t> Walk(const Structure& record) {
    if (HasBitfields(record)) {
      Fail("bitfields are not GPU-representable; use whole u32 fields",
           record.m_Span);
      return {};
    }
    std::uint64_t running = 0, end = 0, floor = 0, align = 1;
    std::string floor_after, size_mismatch;
    Span size_span{};
    for (const auto& field : record.m_Fields) {
      const auto cpu = FieldLayout(storage_layout(program, field.m_Type), record,
                                   field, *program.m_Target);
      const auto offset = AlignUp(running, cpu.m_Align);
      running = offset + cpu.m_Size;
      end = std::max(end, running);
      if (CpuPadding(program, field)) {
        continue;  // D815: `_pad: u32[3]` is CPU-only padding, no shader member
      }
      const auto gpu =
          Describe(field.m_Type, HasDirective(field.m_Annotations, "vec"), field);
      if (HasThreadBail()) {
        return {};
      }
      align = std::max(align, gpu.align);
      const auto at = "field '" + field.m_Name + "' (" + gpu.what +
                      ") at offset " + std::to_string(offset);
      if (offset < floor) {
        std::string message = at;
        message.append(" sits in the padding after '")
            .append(floor_after)
            .append("': ")
            .append(rule)
            .append(" places the next member at ")
            .append(std::to_string(floor))
            .append(" or later; insert padding before it");
        Fail(message, field.m_Span);
        return {};
      }
      if (offset % gpu.align != 0) {
        Fail(at + ": " + rule + " needs a multiple of " +
                 std::to_string(gpu.align) +
                 "; insert padding before it or add @layout::align(" +
                 std::to_string(gpu.align) + ")",
             field.m_Span);
        return {};
      }
      if (gpu.vector && rule != "scalar" &&
          (gpu.size <= 16 ? offset % 16 + gpu.size > 16 : offset % 16 != 0)) {
        Fail(at + " straddles a 16-byte boundary, which " + rule + " forbids",
             field.m_Span);
        return {};
      }
      if (gpu.stride != 0) {
        const auto cpu_stride =
            storage_layout(program, *field.m_Type.m_Element).m_Size;
        if (cpu_stride != gpu.stride) {
          std::string fix = "pad each element to " +
                            std::to_string(gpu.stride) +
                            " bytes (a c struct element)";
          if (GpuScalar(*field.m_Type.m_Element) && field.m_Type.m_Length >= 2 &&
              field.m_Type.m_Length <= 4) {
            std::string vector = "for a vector write `@layout::vec ";
            vector.append(DisplayType(field.m_Type))
                .append("` (or Simd), else ");
            fix = vector.append(fix);
          }
          if (rule == "std140") {
            fix += " or use std430";
          }
          Fail("field '" + field.m_Name + "' (" + gpu.what +
                   ") has array stride " + std::to_string(cpu_stride) +
                   " on the CPU, " + rule + " needs " +
                   std::to_string(gpu.stride) + "; " + fix,
               field.m_Span);
          return {};
        }
      }
      if (size_mismatch.empty() && gpu.aggregate && gpu.stride == 0 &&
          cpu.m_Size != gpu.size) {
        // A nested record: its CPU size must be the GPU size (spec check 2 +
        // struct size rounding), else the next member or the block end lands
        // elsewhere on the GPU. Reported after the loop so a later member's
        // padding / alignment finding (the sharper message) wins.
        size_mismatch = at + ": the c struct is " + std::to_string(cpu.m_Size) +
                        " bytes on the CPU, " + rule + " makes it " +
                        std::to_string(gpu.size) +
                        "; pad it (or drop its @layout::align) so both agree";
        size_span = field.m_Span;
      }
      if (gpu.aggregate) {
        floor = AlignUp(offset + gpu.size, gpu.align);
        floor_after = field.m_Name;
      } else {
        floor = 0;
      }
    }
    if (!size_mismatch.empty()) {
      Fail(size_mismatch, size_span);
      return {};
    }
    return {end, align};
  }
};
}  // namespace

void GpuCheck(const Program& program, Source& source, const Structure& record) {
  const auto at = std::find_if(
      record.m_Annotations.begin(), record.m_Annotations.end(),
      [](const auto& a) { return a.m_Space == "layout" && a.m_Name == "gpu"; });
  if (at == record.m_Annotations.end() || !at->m_Text ||
      *at->m_Text == "hlsl_cbuffer") {
    return;
  }
  GpuChecker{program, source, *at->m_Text, record.m_Name}.Walk(record);
}

void GpuFieldCheck(const Program& program, Source& source,
                   const Structure& record, const Field& field) {
  if (!HasDirective(record.m_Annotations, "gpu")) {
    return;
  }
  // L23c: `@layout::vec` needs a scalar `T[2..4]` (D-C60), or (H7.9 slice 2) a
  // c struct of 2..4 fields of one scalar (std `Vec3`).
  const auto& t = field.m_Type;
  const auto vec = std::find_if(
      field.m_Annotations.begin(), field.m_Annotations.end(),
      [](const auto& a) { return a.m_Space == "layout" && a.m_Name == "vec"; });
  std::uint64_t lanes = 0;
  if (vec != field.m_Annotations.end() && !VecLanes(&program, t, lanes)) {
    RecordThreadStop(
        source, "E0802",
        "@layout::vec needs a scalar array T[2..4] or a c struct of 2..4 "
        "fields of "
        "one scalar (T = i16 u16 i32 u32 f16 bf16 f32 i64 u64 f64, std Vec3); "
        "field '" +
            field.m_Name + "' has type " + DisplayType(t),
        vec->m_Span);
    return;
  }
  // L25: before the c struct E0609, the GPU reason and fix.
  if (t.m_Form == Type::Form::Named && t.m_Name == "bool") {
    RecordThreadStop(
        source, "E0841",
        "@layout::gpu record " + record.m_Name + ": field '" + field.m_Name +
            "' is bool: Agni bool is 1 byte, GLSL / HLSL bool is 4; use u32",
        field.m_Span);
    return;
  }
}

}  // namespace Agni::layout
