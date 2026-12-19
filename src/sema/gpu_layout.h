#ifndef AGNI_SRC_SEMA_GPU_LAYOUT_H_
#define AGNI_SRC_SEMA_GPU_LAYOUT_H_

namespace crux {
struct Program;
struct Structure;
struct Field;
struct Source;
}  // namespace crux

namespace crux::layout {

// H3.4a (history.md#layout-control "GPU check", rule 6, D-C60):
// `@layout::gpu("std140" | "std430" | "scalar")` on `record` only checks, never
// re-lays out: every field's engine (CPU) offset / array stride must be valid
// for the rule (Vulkan "Offset and Stride Assignment": base alignment, std140
// 16-rounded arrays / structs, vec3 = 4s aligned, no vector straddle, no member
// inside the padding after a struct / array). `@layout::vec` on `T[2..4]` maps
// a field to vecN (else E0802). The first mismatch -> E0841 naming the field,
// the CPU value, the rule's and a fix. No directive, or `hlsl_cbuffer` (H3.4b,
// refused by the parser) -> no-op. Needs every nominal layout of `program`
// measured.
void gpu_check(const Program& program, Source& source, const Structure& record);
// H3.4a: per field of a `@layout::gpu` record, before the c struct field checks
// (E0609):
// `@layout::vec` on anything but a scalar `T[2..4]` or a c struct of 2..4
// fields of one scalar (std `Vec3`, H7.9 slice 2) -> E0802 (L23c), `bool` ->
// E0841 (L25).
void gpu_field_check(const Program& program, Source& source,
                     const Structure& record, const Field& field);

}  // namespace crux::layout

#endif  // AGNI_SRC_SEMA_GPU_LAYOUT_H_
