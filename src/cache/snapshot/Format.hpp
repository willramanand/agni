#pragma once

#include <cstddef>
#include <cstdint>

namespace Agni
{

inline constexpr char k_StdSnapshotMagic[8] = {'A', 'G', 'M', 'D', '0', '1', '\0', '\0'};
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
// unit 24: record copy-update base expression and span (FR-274)
// 25: Type::m_ShareQualified bit 15 for &(Interface + Share) (FR-28)
// 26: updated m_LoanDrop semantics for parametric ref structs and borrowing async ops (FR-769)
// 27: persist EffectiveSlot::m_Args for flattened generic parent interface slots (CR-160)
// 28: preserve Stmt::m_AsyncLet/m_ConsumeSelf (CR-213/CR-219) and stable decl identity on Snap*Ref (CR-212)
inline constexpr uint32_t k_StdSnapshotVersion = 28;
inline constexpr size_t k_StdSnapshotHeaderBytes = 48;             // 8 magic + 4 ver + 4 flags + 32 MAC
inline constexpr size_t k_StdSnapshotMaxBytes = size_t{64} << 20u; // 64 MiB
inline constexpr size_t k_StdSnapshotMaxUnits = 4096;
inline constexpr size_t k_StdSnapshotMaxExportRoutes = 16384;
inline constexpr size_t k_StdSnapshotMaxExportHops = 32;
inline constexpr size_t k_StdSnapshotMaxStrings = size_t{1} << 22u;
inline constexpr size_t k_StdSnapshotMaxDepth = 512;

inline constexpr char k_PkgSnapshotMagic[8] = {'A', 'G', 'P', 'K', '0', '1', '\0', '\0'};
// v10 binds checked package types to their standard library inputs, including
// source offsets that occur in generic type identities.
// v11 includes package-local re-export files bypassed by the loader.
// v12 records copy-update base expression and span (FR-274).
// v13 records Type::m_ShareQualified bit 15 for &(Interface + Share) (FR-28).
// v14 updates m_LoanDrop semantics for parametric ref structs and borrowing async ops (FR-769).
// v15 records bypassed re-export facade files belonging to upstream dependency packages.
// v16 persists EffectiveSlot::m_Args for flattened generic parent interface slots (CR-160).
// v17 preserves Stmt::m_AsyncLet/m_ConsumeSelf (CR-213/CR-219) and stable decl identity on Snap*Ref (CR-212).
inline constexpr uint32_t k_PkgSnapshotVersion = 17;
inline constexpr uint32_t k_PkgSnapshotFlagReplaceBitKnown = 1u << 0u;
inline constexpr uint32_t k_PkgSnapshotFlagHasReplaceBit = 1u << 1u;
inline constexpr uint32_t k_PkgSnapshotKnownFlagsMask =
    k_PkgSnapshotFlagReplaceBitKnown | k_PkgSnapshotFlagHasReplaceBit;
inline constexpr size_t k_PkgSnapshotMaxDeps = 4096;

} // namespace Agni
