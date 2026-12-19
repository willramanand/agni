#ifndef AGNI_SRC_MODEL_LINK_NAME_H_
#define AGNI_SRC_MODEL_LINK_NAME_H_

#include <string>
#include <string_view>
#include <vector>

#include "model/type.h"

namespace crux {

// R4d d3 slice 2 (D747): the link-name marker of a call `f(a)` on a Fn-bounded
// `f: F` in a generic body (args[0] = `&f` / `&mut f`); each instance rewrites
// it to a direct call.
inline constexpr std::string_view closure_bound_call = "crux_closure_bound$";
// R4d d3 slice 6 (D754): the link-name marker of a `&p` (p: `fn(A): R`) ->
// `&Fn(A): R` Cast; lowering names the real vtable + thunk after the pointer's
// IR signature.
inline constexpr std::string_view fn_pointer_vtable = "crux_vt$fnptr";
inline constexpr std::string_view static_fn_vtable = "crux_vt$staticfn";
inline constexpr std::string_view owned_fn_pointer_vtable =
    "crux_vt$owned_fnptr";
inline constexpr std::string_view ref_once_vtable = "crux_vt$refonce";
// D116: link name of a generic fn's instance = base + `$g` + 32 hex of
// BLAKE3(canonical args).
std::string instance_link_name(const std::string& base,
                               const std::vector<Type>& args);

}  // namespace crux

#endif  // AGNI_SRC_MODEL_LINK_NAME_H_
