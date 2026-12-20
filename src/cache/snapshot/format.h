#ifndef AGNI_SRC_CACHE_SNAPSHOT_FORMAT_H_
#define AGNI_SRC_CACHE_SNAPSHOT_FORMAT_H_

#include <cstddef>
#include <cstdint>

namespace crux {

inline constexpr char std_snapshot_magic[8] = {'C', 'X', 'M',  'D',
                                               '0', '1', '\0', '\0'};
// 3: closure env struct refs; 4: async fn operation types + polls (G5.0)
// 5: scoped type parameters and parametric instance names (L3.4)
// 6: sealed enum annotations (LC2)
// 7: literal roles on resolved type traits (LC2)
// 8: sealed interface annotations (LC2)
// 9: inferred result-free requirements on generic function parameters
// 10: separate result-free requirements on associated types
// 11: shared-only borrow requirements on generic function parameters
// 12: inferred value requirements with their originating field locations
// 13: resolved conditional bounds and operands stored with each conformance
// 14: preserve checked whole-value moves through a generic Fn bound
// 15: TypeTraits marker/plain/zero_valid bits and per-declaration CapFormulas
// 16: Capability opt-out flags/spans and public Copy/Plain promise metadata
// 18: L5.2 bounded export index routes
// 22: retain method receiver autoref for two-phase borrowing in hydrated
// instances 23: charge result positions only to the snapshot that owns each
// unit
inline constexpr uint32_t std_snapshot_version = 23;
inline constexpr size_t std_snapshot_header_bytes =
    48;  // 8 magic + 4 ver + 4 flags + 32 MAC
inline constexpr size_t std_snapshot_max_bytes = size_t{64} << 20;  // 64 MiB
inline constexpr size_t std_snapshot_max_units = 4096;
inline constexpr size_t std_snapshot_max_export_routes = 16384;
inline constexpr size_t std_snapshot_max_export_hops = 32;
inline constexpr size_t std_snapshot_max_strings = size_t{1} << 22;
inline constexpr size_t std_snapshot_max_depth = 512;

inline constexpr char pkg_snapshot_magic[8] = {'C', 'X', 'P',  'K',
                                               '0', '1', '\0', '\0'};
// v10 binds checked package types to their standard library inputs, including
// source offsets that occur in generic type identities.
// v11 includes package-local re-export files bypassed by the loader.
inline constexpr uint32_t pkg_snapshot_version = 11;
inline constexpr size_t pkg_snapshot_max_deps = 4096;

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SNAPSHOT_FORMAT_H_
