#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "model/Type.hpp"

namespace Agni
{

// R4d d3 slice 2 (D747): the link-name marker of a call `f(a)` on a Fn-bounded
// `f: F` in a generic body (args[0] = `&f` / `&mut f`); each instance rewrites
// it to a direct call.
inline constexpr std::string_view k_ClosureBoundCall = "crux_closure_bound$";
// R4d d3 slice 6 (D754): the link-name marker of a `&p` (p: `fn(A): R`) ->
// `&Fn(A): R` Cast; lowering names the real vtable + thunk after the pointer's
// IR signature.
inline constexpr std::string_view k_FnPointerVtable = "agni_vt$fnptr";
inline constexpr std::string_view k_StaticFnVtable = "agni_vt$staticfn";
inline constexpr std::string_view k_OwnedFnPointerVtable = "agni_vt$owned_fnptr";
inline constexpr std::string_view k_RefOnceVtable = "agni_vt$refonce";
// D116: link name of a generic fn's instance = base + `$g` + 32 hex of
// BLAKE3(canonical args).
auto InstanceLinkName(const std::string& base, const std::vector<Type>& args) -> std::string;

} // namespace Agni
