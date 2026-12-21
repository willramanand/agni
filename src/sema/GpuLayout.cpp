#include "sema/GpuLayout.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "ir/DataLayout.hpp"
#include "ir/RecordLayout.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::Layout
{

namespace
{
// One field's GPU view under a rule: size, base alignment, array stride (0 =
// not an array).
struct GpuType
{
    std::uint64_t m_Size = 0, m_Align = 1, m_Stride = 0;
    bool m_Vector = false,
         m_Aggregate = false; // vecN; struct or array (padding rule)
    std::string m_What;       // "vec3 of f32", "f32[8]", "struct Light"
};

// The GPU scalar size of `t` (D-C60 mapping), 0 when `t` is no GPU scalar.
auto GpuScalar(const Type& t) -> std::uint64_t
{
    if (t.m_Form != Type::Form::Named)
    {
        return 0;
    }
    const auto& name = t.m_Name;
    if (name == "i32" || name == "u32" || name == "f32")
    {
        return 4;
    }
    if (name == "i64" || name == "u64" || name == "f64")
    {
        return 8;
    }
    // f16 / bf16 = float16_t / bfloat16_t (H7.3g, D-C62); bf16 under hlsl_cbuffer
    // waits for H3.4b (D902: HLSL has no bfloat16).
    if (name == "i16" || name == "u16" || name == "f16" || name == "bf16")
    {
        return 2; // needs 16-bit storage features; not checked (D-C60)
    }
    return 0;
}

// The lane type and count `@layout::vec` maps to a GPU vecN: a scalar
// `T[2..4]`, or (H7.9 slice 2, D-H7.12) a c struct of 2..4 fields of one GPU
// scalar (std `Vec3` = `vec3`); null otherwise.
auto VecLanes(const Program* program, const Type& t, std::uint64_t& lanes) -> const Type*
{
    if (t.m_Form == Type::Form::Array && t.m_Length >= 2 && t.m_Length <= 4 && GpuScalar(*t.m_Element))
    {
        lanes = t.m_Length;
        return t.m_Element.get();
    }
    if (t.m_Form != Type::Form::Named || !program || !program->m_Structures)
    {
        return nullptr;
    }
    const auto k_Found = program->m_Structures->find(t.m_Name.Str());
    if (k_Found == program->m_Structures->end())
    {
        return nullptr;
    }
    const auto& inner = *k_Found->second;
    const auto& fields = inner.m_Fields;
    if (!inner.m_CLayout || inner.m_CUnion || inner.m_Distinct || fields.size() < 2 || fields.size() > 4 ||
        !GpuScalar(fields.front().m_Type) || HasBitfields(inner))
    {
        return nullptr;
    }
    for (const auto& field : fields)
    {
        if (field.m_Type.m_Form != Type::Form::Named || field.m_Type.m_Name != fields.front().m_Type.m_Name)
        {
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
auto CpuPadding(const Program& program, const Field& field) -> bool
{
    if (!field.m_Name.starts_with('_'))
    {
        return false;
    }
    const Type* t = &field.m_Type;
    for (int guard = 0; guard < 256; ++guard)
    { // distinct chains are acyclic; cap anyway
        if (t->m_Form == Type::Form::Array && t->m_Element)
        {
            t = t->m_Element.get();
            continue;
        }
        if (t->m_Form == Type::Form::Named && program.m_Structures)
        {
            const auto k_Found = program.m_Structures->find(t->m_Name.Str());
            if (k_Found != program.m_Structures->end() && k_Found->second->m_Distinct &&
                k_Found->second->m_Fields.size() == 1)
            {
                t = &k_Found->second->m_Fields.front().m_Type;
                continue;
            }
        }
        break;
    }
    return t->m_Form == Type::Form::Named &&
           (t->m_Name == "u8" || t->m_Name == "u16" || t->m_Name == "u32" || t->m_Name == "u64");
}

auto HasDirective(const std::vector<BuiltinAnnotation>& annotations, std::string_view name) -> bool
{
    return std::any_of(annotations.begin(), annotations.end(),
                       [&](const auto& a)
                       {
                           return a.m_Space == "layout" && a.m_Name == name;
                       });
}

struct GpuChecker
{
    const Program& m_Program;
    Source& m_Source;
    std::string m_Rule; // "std140" | "std430" | "scalar"
    std::string m_RecordName;

    void Fail(const std::string& message, Span span) const
    {
        RecordThreadStop(m_Source, "E0841", "@layout::gpu(\"" + m_Rule + "\") " + m_RecordName + ": " + message, span);
    }

    // H7.3g (history.md#simd "GPU layout of `Simd`", D901): `Simd<T, 2>` /
    // `Simd<T, 4>` of a GPU scalar = vecN (CPU size / align == GPU); N = 3 (16 vs
    // 12 bytes), 1 or > 4 and lanes with no GPU scalar are E0841 with the fix.
    // (`@layout::vec` on a Simd field is E0802 before this check runs.)
    auto DescribeSimd(const Type& t, const Field& field) -> GpuType
    {
        const auto k_Lane = DisplayType(*t.m_Element);
        const auto k_N = t.m_Length;
        const auto k_At = "field '" + field.m_Name + "' is " + DisplayType(t);
        const auto k_S = GpuScalar(*t.m_Element);
        if (k_S == 0)
        {
            Fail(k_At + ": lane type " + k_Lane +
                     " has no GPU scalar; use i16 / u16 / i32 / u32 / f16 / bf16 / "
                     "f32 / i64 / "
                     "u64 / f64 lanes",
                 field.m_Span);
            return {};
        }
        if (k_N == 3)
        {
            Fail(k_At + ": " + std::to_string(SimdLayout(t).m_Size) + " bytes on the CPU, a GPU vec3 is " +
                     std::to_string(3 * k_S) + " (the next member packs at +" + std::to_string(3 * k_S) +
                     "); write `@layout::vec " + k_Lane + "[3]`",
                 field.m_Span);
            return {};
        }
        if (k_N != 2 && k_N != 4)
        {
            Fail(k_At + ": GPUs have vec2 / vec3 / vec4 only; use " +
                     (k_N == 1 ? k_Lane : k_Lane + "[" + std::to_string(k_N) + "]"),
                 field.m_Span);
            return {};
        }
        GpuType out;
        out.m_Vector = true;
        out.m_Size = k_N * k_S;
        out.m_Align = m_Rule == "scalar" ? k_S : k_N * k_S;
        out.m_What = "vec" + std::to_string(k_N) + " of " + k_Lane;
        return out;
    }

    auto Describe(const Type& t, bool vec, const Field& field) -> GpuType
    {
        if (vec)
        {
            std::uint64_t n = 0;
            const auto* lane = VecLanes(&m_Program, t, n);
            const auto k_S = lane ? GpuScalar(*lane) : 0;
            if (lane && ComputeStorageLayout(m_Program, t).m_Size != n * k_S)
            {
                Fail("field '" + field.m_Name + "' is " + DisplayType(t) + ": " +
                         std::to_string(ComputeStorageLayout(m_Program, t).m_Size) + " bytes on the CPU, a GPU vec" +
                         std::to_string(n) + " is " + std::to_string(n * k_S) + "; drop its padding / @layout::align",
                     field.m_Span);
                return {};
            }
            GpuType out;
            out.m_Vector = true;
            out.m_Size = n * k_S;
            out.m_Align = m_Rule == "scalar" ? k_S : (n == 3 ? 4 * k_S : n * k_S);
            out.m_What = "vec" + std::to_string(n) + " of " + (lane ? DisplayType(*lane) : "?");
            return out;
        }
        if (t.Simd())
        {
            return DescribeSimd(t, field);
        }
        if (const auto k_S = GpuScalar(t))
        {
            return {k_S, k_S, 0, false, false, DisplayType(t)};
        }
        if (t.m_Form == Type::Form::Named && t.m_Name == "bool")
        {
            Fail("field '" + field.m_Name + "' is bool: Agni bool is 1 byte, GLSL / HLSL bool is 4; use u32",
                 field.m_Span);
            return {};
        }
        if (t.m_Form == Type::Form::Array && t.m_Length != Type::k_Unsized)
        {
            const auto k_Element = Describe(*t.m_Element, false, field);
            if (HasThreadBail())
            {
                return {};
            }
            GpuType out;
            out.m_Aggregate = true;
            out.m_Align = m_Rule == "std140" ? AlignUp(k_Element.m_Align, 16) : k_Element.m_Align;
            out.m_Stride = AlignUp(k_Element.m_Size, out.m_Align);
            out.m_Size = out.m_Stride * t.m_Length;
            out.m_What = DisplayType(t);
            return out;
        }
        if (t.m_Form == Type::Form::Named && m_Program.m_Structures)
        {
            const auto k_Found = m_Program.m_Structures->find(t.m_Name.Str());
            if (k_Found != m_Program.m_Structures->end() && k_Found->second->m_CLayout && !k_Found->second->m_CUnion &&
                !k_Found->second->m_Distinct)
            {
                const auto& inner = *k_Found->second;
                // H7.9 slice 2 (D-H7.12): the std SIMD-padded linalg types are
                // CPU-only.
                const bool k_Mat = m_Program.IsLangItem(LangItem::Mat3, &inner);
                if (k_Mat || m_Program.IsLangItem(LangItem::Vec3A, &inner))
                {
                    Fail("field '" + field.m_Name + "' is " + DisplayType(t) + ": " +
                             (k_Mat ? "48 bytes (three 16-byte Vec3A columns), no GPU mat3 "
                                      "layout matches it; use Mat4, or three "
                                      "`@layout::vec Vec3` columns with padding"
                                    : "16 bytes (a SIMD f32x3 + pad), a GPU vec3 is 12; "
                                      "write "
                                      "`@layout::vec Vec3` (Vec3A.to_vec3()) or use Vec4"),
                         field.m_Span);
                    return {};
                }
                const auto [k_End, k_Align] = Walk(inner);
                if (HasThreadBail())
                {
                    return {};
                }
                GpuType out;
                out.m_Aggregate = true;
                out.m_Align = k_Align;
                if (m_Rule == "std140")
                {
                    out.m_Align = AlignUp(out.m_Align, 16);
                }
                out.m_Size = AlignUp(k_End, out.m_Align);
                out.m_What = "c struct " + inner.m_Name;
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
    auto Walk(const Structure& record) -> std::pair<std::uint64_t, std::uint64_t>
    {
        if (HasBitfields(record))
        {
            Fail("bitfields are not GPU-representable; use whole u32 fields", record.m_Span);
            return {};
        }
        std::uint64_t running = 0;
        std::uint64_t end = 0;
        std::uint64_t floor = 0;
        std::uint64_t align = 1;
        std::string floorAfter;
        std::string sizeMismatch;
        Span sizeSpan{};
        for (const auto& field : record.m_Fields)
        {
            const auto k_Cpu =
                FieldLayout(ComputeStorageLayout(m_Program, field.m_Type), record, field, *m_Program.m_Target);
            const auto k_Offset = AlignUp(running, k_Cpu.m_Align);
            running = k_Offset + k_Cpu.m_Size;
            end = std::max(end, running);
            if (CpuPadding(m_Program, field))
            {
                continue; // D815: `_pad: u32[3]` is CPU-only padding, no shader member
            }
            const auto k_Gpu = Describe(field.m_Type, HasDirective(field.m_Annotations, "vec"), field);
            if (HasThreadBail())
            {
                return {};
            }
            align = std::max(align, k_Gpu.m_Align);
            const auto k_At =
                "field '" + field.m_Name + "' (" + k_Gpu.m_What + ") at offset " + std::to_string(k_Offset);
            if (k_Offset < floor)
            {
                std::string message = k_At;
                message.append(" sits in the padding after '")
                    .append(floorAfter)
                    .append("': ")
                    .append(m_Rule)
                    .append(" places the next member at ")
                    .append(std::to_string(floor))
                    .append(" or later; insert padding before it");
                Fail(message, field.m_Span);
                return {};
            }
            if (k_Offset % k_Gpu.m_Align != 0)
            {
                Fail(k_At + ": " + m_Rule + " needs a multiple of " + std::to_string(k_Gpu.m_Align) +
                         "; insert padding before it or add @layout::align(" + std::to_string(k_Gpu.m_Align) + ")",
                     field.m_Span);
                return {};
            }
            if (k_Gpu.m_Vector && m_Rule != "scalar" &&
                (k_Gpu.m_Size <= 16 ? k_Offset % 16 + k_Gpu.m_Size > 16 : k_Offset % 16 != 0))
            {
                Fail(k_At + " straddles a 16-byte boundary, which " + m_Rule + " forbids", field.m_Span);
                return {};
            }
            if (k_Gpu.m_Stride != 0)
            {
                const auto k_CpuStride = ComputeStorageLayout(m_Program, *field.m_Type.m_Element).m_Size;
                if (k_CpuStride != k_Gpu.m_Stride)
                {
                    std::string fix =
                        "pad each element to " + std::to_string(k_Gpu.m_Stride) + " bytes (a c struct element)";
                    if (GpuScalar(*field.m_Type.m_Element) && field.m_Type.m_Length >= 2 && field.m_Type.m_Length <= 4)
                    {
                        std::string vector = "for a vector write `@layout::vec ";
                        vector.append(DisplayType(field.m_Type)).append("` (or Simd), else ");
                        fix = vector.append(fix);
                    }
                    if (m_Rule == "std140")
                    {
                        fix += " or use std430";
                    }
                    Fail("field '" + field.m_Name + "' (" + k_Gpu.m_What + ") has array stride " +
                             std::to_string(k_CpuStride) + " on the CPU, " + m_Rule + " needs " +
                             std::to_string(k_Gpu.m_Stride) + "; " + fix,
                         field.m_Span);
                    return {};
                }
            }
            if (sizeMismatch.empty() && k_Gpu.m_Aggregate && k_Gpu.m_Stride == 0 && k_Cpu.m_Size != k_Gpu.m_Size)
            {
                // A nested record: its CPU size must be the GPU size (spec check 2 +
                // struct size rounding), else the next member or the block end lands
                // elsewhere on the GPU. Reported after the loop so a later member's
                // padding / alignment finding (the sharper message) wins.
                sizeMismatch = k_At + ": the c struct is " + std::to_string(k_Cpu.m_Size) + " bytes on the CPU, " +
                               m_Rule + " makes it " + std::to_string(k_Gpu.m_Size) +
                               "; pad it (or drop its @layout::align) so both agree";
                sizeSpan = field.m_Span;
            }
            if (k_Gpu.m_Aggregate)
            {
                floor = AlignUp(k_Offset + k_Gpu.m_Size, k_Gpu.m_Align);
                floorAfter = field.m_Name;
            }
            else
            {
                floor = 0;
            }
        }
        if (!sizeMismatch.empty())
        {
            Fail(sizeMismatch, sizeSpan);
            return {};
        }
        return {end, align};
    }
};
} // namespace

void GpuCheck(const Program& program, Source& source, const Structure& record)
{
    const auto k_At = std::find_if(record.m_Annotations.begin(), record.m_Annotations.end(),
                                   [](const auto& a)
                                   {
                                       return a.m_Space == "layout" && a.m_Name == "gpu";
                                   });
    if (k_At == record.m_Annotations.end())
    {
        return;
    }
    const auto& text = k_At->m_Text;
    if (!text || *text == "hlsl_cbuffer")
    {
        return;
    }
    GpuChecker{program, source, *text, record.m_Name}.Walk(record);
}

void GpuFieldCheck(const Program& program, Source& source, const Structure& record, const Field& field)
{
    if (!HasDirective(record.m_Annotations, "gpu"))
    {
        return;
    }
    // L23c: `@layout::vec` needs a scalar `T[2..4]` (D-C60), or (H7.9 slice 2) a
    // c struct of 2..4 fields of one scalar (std `Vec3`).
    const auto& t = field.m_Type;
    const auto k_Vec = std::find_if(field.m_Annotations.begin(), field.m_Annotations.end(),
                                    [](const auto& a)
                                    {
                                        return a.m_Space == "layout" && a.m_Name == "vec";
                                    });
    std::uint64_t lanes = 0;
    if (k_Vec != field.m_Annotations.end() && !VecLanes(&program, t, lanes))
    {
        RecordThreadStop(source, "E0802",
                         "@layout::vec needs a scalar array T[2..4] or a c struct of 2..4 "
                         "fields of "
                         "one scalar (T = i16 u16 i32 u32 f16 bf16 f32 i64 u64 f64, std Vec3); "
                         "field '" +
                             field.m_Name + "' has type " + DisplayType(t),
                         k_Vec->m_Span);
        return;
    }
    // L25: before the c struct E0609, the GPU reason and fix.
    if (t.m_Form == Type::Form::Named && t.m_Name == "bool")
    {
        RecordThreadStop(source, "E0841",
                         "@layout::gpu record " + record.m_Name + ": field '" + field.m_Name +
                             "' is bool: Agni bool is 1 byte, GLSL / HLSL bool is 4; use u32",
                         field.m_Span);
        return;
    }
}

} // namespace Agni::Layout
