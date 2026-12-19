#include "sema/gpu_layout.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ir/data_layout.h"
#include "ir/record_layout.h"
#include "model/annotation.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/program.h"
#include "model/type.h"
#include "source/source_file.h"

namespace crux::layout {

namespace {
// One field's GPU view under a rule: size, base alignment, array stride (0 = not an array).
struct GpuType {
    std::uint64_t size = 0, align = 1, stride = 0;
    bool vector = false, aggregate = false; // vecN; struct or array (padding rule)
    std::string what;                       // "vec3 of f32", "f32[8]", "struct Light"
};

// The GPU scalar size of `t` (D-C60 mapping), 0 when `t` is no GPU scalar.
std::uint64_t gpu_scalar(const Type& t) {
    if (t.form != Type::Named) {
        return 0;
    }
    const auto& name = t.name;
    if (name == "i32" || name == "u32" || name == "f32") {
        return 4;
    }
    if (name == "i64" || name == "u64" || name == "f64") {
        return 8;
    }
    // f16 / bf16 = float16_t / bfloat16_t (H7.3g, D-C62); bf16 under hlsl_cbuffer waits for
    // H3.4b (D902: HLSL has no bfloat16).
    if (name == "i16" || name == "u16" || name == "f16" || name == "bf16") {
        return 2; // needs 16-bit storage features; not checked (D-C60)
    }
    return 0;
}

// The lane type and count `@layout::vec` maps to a GPU vecN: a scalar `T[2..4]`, or (H7.9
// slice 2, D-H7.12) a c struct of 2..4 fields of one GPU scalar (std `Vec3` = `vec3`); null
// otherwise.
const Type* vec_lanes(const Program* program, const Type& t, std::uint64_t& lanes) {
    if (t.form == Type::Array && t.length >= 2 && t.length <= 4 && gpu_scalar(*t.element)) {
        lanes = t.length;
        return t.element.get();
    }
    if (t.form != Type::Named || !program || !program->structures) {
        return nullptr;
    }
    const auto found = program->structures->find(t.name.str());
    if (found == program->structures->end()) {
        return nullptr;
    }
    const auto& inner = *found->second;
    const auto& fields = inner.fields;
    if (!inner.c_layout || inner.c_union || inner.distinct || fields.size() < 2 ||
        fields.size() > 4 || !gpu_scalar(fields.front().type) || has_bitfields(inner)) {
        return nullptr;
    }
    for (const auto& field : fields) {
        if (field.type.form != Type::Named || field.type.name != fields.front().type.name) {
            return nullptr;
        }
    }
    lanes = fields.size();
    return &fields.front().type;
}

// D815: a `_`-named field of unsigned integers (`_pad: u32[3]`, `_a: u32`) is CPU-only padding with
// no shader member. Any other `_`-named field (`_w: f32[4]`) is a real member and gets every check.
// Arrays unwrap at every level (`_pad: u32[3][2]`) and a `distinct` of an unsigned integer counts
// too (aliases are already resolved in field types).
bool cpu_padding(const Program& program, const Field& field) {
    if (!field.name.starts_with('_')) {
        return false;
    }
    const Type* t = &field.type;
    for (int guard = 0; guard < 256; ++guard) { // distinct chains are acyclic; cap anyway
        if (t->form == Type::Array && t->element) {
            t = t->element.get();
            continue;
        }
        if (t->form == Type::Named && program.structures) {
            const auto found = program.structures->find(t->name.str());
            if (found != program.structures->end() && found->second->distinct &&
                found->second->fields.size() == 1) {
                t = &found->second->fields.front().type;
                continue;
            }
        }
        break;
    }
    return t->form == Type::Named &&
           (t->name == "u8" || t->name == "u16" || t->name == "u32" || t->name == "u64");
}

bool has_directive(const std::vector<BuiltinAnnotation>& annotations, std::string_view name) {
    return std::any_of(annotations.begin(), annotations.end(),
                       [&](const auto& a) { return a.space == "layout" && a.name == name; });
}

struct GpuChecker {
    const Program& program;
    Source& source;
    std::string rule; // "std140" | "std430" | "scalar"
    std::string record_name;

    [[noreturn]] void fail(const std::string& message, Span span) const {
        source.fail("E0841", "@layout::gpu(\"" + rule + "\") " + record_name + ": " + message,
                    span);
    }

    // H7.3g (history.md#simd "GPU layout of `Simd`", D901): `Simd<T, 2>` / `Simd<T, 4>` of a GPU
    // scalar = vecN (CPU size / align == GPU); N = 3 (16 vs 12 bytes), 1 or > 4 and lanes with
    // no GPU scalar are E0841 with the fix.
    // (`@layout::vec` on a Simd field is E0802 before this check runs.)
    GpuType describe_simd(const Type& t, const Field& field) {
        const auto lane = display_type(*t.element);
        const auto n = t.length;
        const auto at = "field '" + field.name + "' is " + display_type(t);
        const auto s = gpu_scalar(*t.element);
        if (s == 0) {
            fail(at + ": lane type " + lane +
                     " has no GPU scalar; use i16 / u16 / i32 / u32 / f16 / bf16 / f32 / i64 / "
                     "u64 / f64 lanes",
                 field.span);
        }
        if (n == 3) {
            fail(at + ": " + std::to_string(simd_layout(t).size) +
                     " bytes on the CPU, a GPU vec3 is " + std::to_string(3 * s) +
                     " (the next member packs at +" + std::to_string(3 * s) +
                     "); write `@layout::vec " + lane + "[3]`",
                 field.span);
        }
        if (n != 2 && n != 4) {
            fail(at + ": GPUs have vec2 / vec3 / vec4 only; use " +
                     (n == 1 ? lane : lane + "[" + std::to_string(n) + "]"),
                 field.span);
        }
        GpuType out;
        out.vector = true;
        out.size = n * s;
        out.align = rule == "scalar" ? s : n * s;
        out.what = "vec" + std::to_string(n) + " of " + lane;
        return out;
    }

    GpuType describe(const Type& t, bool vec, const Field& field) {
        if (vec) {
            std::uint64_t n = 0;
            const auto* lane = vec_lanes(&program, t, n);
            const auto s = lane ? gpu_scalar(*lane) : 0;
            if (lane && storage_layout(program, t).size != n * s) {
                fail("field '" + field.name + "' is " + display_type(t) + ": " +
                         std::to_string(storage_layout(program, t).size) +
                         " bytes on the CPU, a GPU vec" + std::to_string(n) + " is " +
                         std::to_string(n * s) + "; drop its padding / @layout::align",
                     field.span);
            }
            GpuType out;
            out.vector = true;
            out.size = n * s;
            out.align = rule == "scalar" ? s : (n == 3 ? 4 * s : n * s);
            out.what = "vec" + std::to_string(n) + " of " + (lane ? display_type(*lane) : "?");
            return out;
        }
        if (t.simd()) {
            return describe_simd(t, field);
        }
        if (const auto s = gpu_scalar(t)) {
            return {s, s, 0, false, false, display_type(t)};
        }
        if (t.form == Type::Named && t.name == "bool") {
            fail("field '" + field.name +
                     "' is bool: Agni bool is 1 byte, GLSL / HLSL bool is 4; use u32",
                 field.span);
        }
        if (t.form == Type::Array && t.length != Type::unsized) {
            auto element = describe(*t.element, false, field);
            GpuType out;
            out.aggregate = true;
            out.align = rule == "std140" ? align_up(element.align, 16) : element.align;
            out.stride = align_up(element.size, out.align);
            out.size = out.stride * t.length;
            out.what = display_type(t);
            return out;
        }
        if (t.form == Type::Named && program.structures) {
            const auto found = program.structures->find(t.name.str());
            if (found != program.structures->end() && found->second->c_layout &&
                !found->second->c_union && !found->second->distinct) {
                const auto& inner = *found->second;
                // H7.9 slice 2 (D-H7.12): the std SIMD-padded linalg types are CPU-only.
                const bool mat = program.is_lang_item(LangItem::Mat3, &inner);
                if (mat || program.is_lang_item(LangItem::Vec3A, &inner)) {
                    fail("field '" + field.name + "' is " + display_type(t) + ": " +
                             (mat ? "48 bytes (three 16-byte Vec3A columns), no GPU mat3 "
                                    "layout matches it; use Mat4, or three "
                                    "`@layout::vec Vec3` columns with padding"
                                  : "16 bytes (a SIMD f32x3 + pad), a GPU vec3 is 12; write "
                                    "`@layout::vec Vec3` (Vec3A.to_vec3()) or use Vec4"),
                         field.span);
                }
                const auto [end, align] = walk(inner);
                GpuType out;
                out.aggregate = true;
                out.align = align;
                if (rule == "std140") {
                    out.align = align_up(out.align, 16);
                }
                out.size = align_up(end, out.align);
                out.what = "c struct " + inner.name;
                return out;
            }
        }
        fail("field '" + field.name + "' has type " + display_type(t) +
                 ", which is not GPU-representable (use i16 / u16 / i32 / u32 / f16 / bf16 / "
                 "f32 / i64 / u64 / f64, `Simd<T, 2 | 4>`, `@layout::vec T[2..4]`, fixed arrays "
                 "of those or a c struct)",
             field.span);
    }

    // Checks every field of `record` against the rule at its engine offset; returns the end
    // of the last field (CPU, the GPU extent before rounding) and the largest member base
    // alignment. A nested record is walked once per use.
    std::pair<std::uint64_t, std::uint64_t> walk(const Structure& record) {
        if (has_bitfields(record)) {
            fail("bitfields are not GPU-representable; use whole u32 fields", record.span);
        }
        std::uint64_t running = 0, end = 0, floor = 0, align = 1;
        std::string floor_after, size_mismatch;
        Span size_span{};
        for (const auto& field : record.fields) {
            const auto cpu =
                field_layout(storage_layout(program, field.type), record, field, *program.target);
            const auto offset = align_up(running, cpu.align);
            running = offset + cpu.size;
            end = std::max(end, running);
            if (cpu_padding(program, field)) {
                continue; // D815: `_pad: u32[3]` is CPU-only padding, no shader member
            }
            const auto gpu = describe(field.type, has_directive(field.annotations, "vec"), field);
            align = std::max(align, gpu.align);
            const auto at =
                "field '" + field.name + "' (" + gpu.what + ") at offset " + std::to_string(offset);
            if (offset < floor) {
                std::string message = at;
                message.append(" sits in the padding after '")
                    .append(floor_after)
                    .append("': ")
                    .append(rule)
                    .append(" places the next member at ")
                    .append(std::to_string(floor))
                    .append(" or later; insert padding before it");
                fail(message, field.span);
            }
            if (offset % gpu.align != 0) {
                fail(at + ": " + rule + " needs a multiple of " + std::to_string(gpu.align) +
                         "; insert padding before it or add @layout::align(" +
                         std::to_string(gpu.align) + ")",
                     field.span);
            }
            if (gpu.vector && rule != "scalar" &&
                (gpu.size <= 16 ? offset % 16 + gpu.size > 16 : offset % 16 != 0)) {
                fail(at + " straddles a 16-byte boundary, which " + rule + " forbids", field.span);
            }
            if (gpu.stride != 0) {
                const auto cpu_stride = storage_layout(program, *field.type.element).size;
                if (cpu_stride != gpu.stride) {
                    std::string fix = "pad each element to " + std::to_string(gpu.stride) +
                                      " bytes (a c struct element)";
                    if (gpu_scalar(*field.type.element) && field.type.length >= 2 &&
                        field.type.length <= 4) {
                        std::string vector = "for a vector write `@layout::vec ";
                        vector.append(display_type(field.type)).append("` (or Simd), else ");
                        fix = vector.append(fix);
                    }
                    if (rule == "std140") {
                        fix += " or use std430";
                    }
                    fail("field '" + field.name + "' (" + gpu.what + ") has array stride " +
                             std::to_string(cpu_stride) + " on the CPU, " + rule + " needs " +
                             std::to_string(gpu.stride) + "; " + fix,
                         field.span);
                }
            }
            if (size_mismatch.empty() && gpu.aggregate && gpu.stride == 0 && cpu.size != gpu.size) {
                // A nested record: its CPU size must be the GPU size (spec check 2 + struct size
                // rounding), else the next member or the block end lands elsewhere on the GPU.
                // Reported after the loop so a later member's padding / alignment finding (the
                // sharper message) wins.
                size_mismatch = at + ": the c struct is " + std::to_string(cpu.size) +
                                " bytes on the CPU, " + rule + " makes it " +
                                std::to_string(gpu.size) +
                                "; pad it (or drop its @layout::align) so both agree";
                size_span = field.span;
            }
            if (gpu.aggregate) {
                floor = align_up(offset + gpu.size, gpu.align);
                floor_after = field.name;
            } else {
                floor = 0;
            }
        }
        if (!size_mismatch.empty()) {
            fail(size_mismatch, size_span);
        }
        return {end, align};
    }
};
} // namespace

void gpu_check(const Program& program, Source& source, const Structure& record) {
    const auto at =
        std::find_if(record.annotations.begin(), record.annotations.end(),
                     [](const auto& a) { return a.space == "layout" && a.name == "gpu"; });
    if (at == record.annotations.end() || !at->text || *at->text == "hlsl_cbuffer") {
        return;
    }
    GpuChecker{program, source, *at->text, record.name}.walk(record);
}

void gpu_field_check(const Program& program, Source& source, const Structure& record,
                     const Field& field) {
    if (!has_directive(record.annotations, "gpu")) {
        return;
    }
    // L23c: `@layout::vec` needs a scalar `T[2..4]` (D-C60), or (H7.9 slice 2) a c struct of
    // 2..4 fields of one scalar (std `Vec3`).
    const auto& t = field.type;
    const auto vec =
        std::find_if(field.annotations.begin(), field.annotations.end(),
                     [](const auto& a) { return a.space == "layout" && a.name == "vec"; });
    std::uint64_t lanes = 0;
    if (vec != field.annotations.end() && !vec_lanes(&program, t, lanes)) {
        source.fail("E0802",
                    "@layout::vec needs a scalar array T[2..4] or a c struct of 2..4 fields of "
                    "one scalar (T = i16 u16 i32 u32 f16 bf16 f32 i64 u64 f64, std Vec3); "
                    "field '" +
                        field.name + "' has type " + display_type(t),
                    vec->span);
    }
    // L25: before the c struct E0609, the GPU reason and fix.
    if (t.form == Type::Named && t.name == "bool") {
        source.fail("E0841",
                    "@layout::gpu record " + record.name + ": field '" + field.name +
                        "' is bool: Agni bool is 1 byte, GLSL / HLSL bool is 4; use u32",
                    field.span);
    }
}

} // namespace crux::layout
