#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "abi/CallingConvention.hpp"

namespace Agni
{
struct TargetDescription
{
    const char* m_Name = nullptr;
    const char* m_Os = nullptr;
    const char* m_Arch = nullptr;
    const char* m_Abi = nullptr;
    const char* m_Environment = nullptr;
    const char* m_LlvmTriple = nullptr;
    unsigned m_PointerBits = 0;
    // clang's `target datalayout` for the triple; lowering sizes follow it.
    const char* m_LlvmDatalayout = "";
    [[nodiscard]]
    auto Family(std::string_view familyName) const -> bool;
};
auto TargetDescriptions() -> std::span<const TargetDescription>;
auto FindTarget(std::string_view name) -> const TargetDescription*;
auto HostTarget() noexcept -> const TargetDescription&;
[[nodiscard]]
auto ResolveDefaultTarget(std::string_view bundledDefault) noexcept -> const TargetDescription&;
enum class LinkSupport : uint8_t
{
    HostNative,
    ExternalSdk,
    Unavailable
};
enum class ExecutionSupport : uint8_t
{
    Direct,
    Emulator,
    Unavailable
};
enum class LinkFlavor : uint8_t
{
    None,
    ElfGnu,
    CoffMsvc,
    CoffGnu,
    MachO
};
[[nodiscard]]
auto TargetLinkFlavor(const TargetDescription& target) noexcept -> LinkFlavor;
[[nodiscard]]
auto IsHostTarget(const TargetDescription& target) noexcept -> bool;
[[nodiscard]]
auto IsHostTarget(const TargetDescription& target, const TargetDescription& host) noexcept -> bool;
[[nodiscard]]
auto CanRunOnHost(const TargetDescription& target) noexcept -> bool;
[[nodiscard]]
auto CanRunOnHost(const TargetDescription& target, const TargetDescription& host) noexcept -> bool;
[[nodiscard]]
auto AllowsHostCpu(const TargetDescription& target) noexcept -> bool;
[[nodiscard]]
auto AllowsHostCpu(const TargetDescription& target, const TargetDescription& host) noexcept -> bool;
[[nodiscard]]
auto CanEmitObject(const TargetDescription& target) noexcept -> bool;
[[nodiscard]]
auto ResolveLinkSupport(const TargetDescription& target, bool hasVerifiedSdk = false) noexcept -> LinkSupport;
[[nodiscard]]
auto ResolveLinkSupport(const TargetDescription& target, const TargetDescription& host,
                        bool hasVerifiedSdk = false) noexcept -> LinkSupport;
[[nodiscard]]
auto ResolveExecution(const TargetDescription& target, bool hasExplicitRunner = false) noexcept -> ExecutionSupport;
[[nodiscard]]
auto ResolveExecution(const TargetDescription& target, const TargetDescription& host,
                      bool hasExplicitRunner = false) noexcept -> ExecutionSupport;
auto NativeTargetAvailable(const TargetDescription& target) -> bool;
auto TargetDescriptionJson(const TargetDescription& target) -> std::string;
auto TargetPredicateValue(std::string_view predicate, std::string_view value) -> bool;
// H5.1 (spec 16 "Build conditions"): whether `name` is a leaf predicate (`os` .. `pointer_width`,
// `build::profile`, `build::feature`, `build::test`).
auto ConditionPredicate(std::string_view name) -> bool;
// H5.3b: a profile or package feature name: `[a-z0-9_-]`, 1..64 bytes (D-H5.5).
inline constexpr size_t k_MaxBuildName = 64;
auto ValidBuildName(std::string_view name) -> bool;
// H5.1 / H5.3b: what conditions evaluate against: the target, the active profile chain (own name
// first, then what it inherits: `bench`, `release`) and the enabled package features. A set
// `declared_features` makes `@build::feature` of any other name E0804; unset (a single file
// without `--feature`) checks only the name's spelling.
struct BuildConfig
{
    const TargetDescription* m_Target = nullptr;
    std::vector<std::string> m_Profiles = {"dev"};
    std::vector<std::string> m_Features = {};
    std::vector<std::string> m_DeclaredFeatures = {};
    // H5.2: the target CPU (empty = the architecture's default) and the `+name` / `-name`
    // feature changes on top of it, in order. Both empty = the default configuration (keys
    // and IR unchanged).
    std::string m_Cpu = {};
    std::vector<std::string> m_TargetFeatureChanges = {};
    // R10: when `cpu == "native"`, Agni resolves host CPU/features via LLVM after the no-op check
    // so IR lowering and `@target::feature` see the host capabilities while `target_config_key`
    // keeps `cpu:native` for LLVM-free parity with the `agni` driver.
    std::string m_ResolvedCpu = {};
    std::string m_ResolvedFeatures = {};
    bool m_FeaturesDeclared = false;
    bool m_TestBuild = false;
    // H5.3a slice 2 (plan v2): per package id its enabled + declared feature sets, sorted by id;
    // empty = one set for every module (`features` / `declared_features`, single-file Agni).
    // A sorted vector, not a map: MSVC's debug map allocates in its default constructor.
    struct PackageFeatures
    {
        std::string m_Id;
        std::vector<std::string> m_Features, m_Declared;
    };
    std::vector<PackageFeatures> m_Packages = {};
    // The configuration a module of package `id` selects with: this one, with `features` /
    // `declared_features` from `packages` when that is set (a package it lacks: none, all
    // checked). Without `packages` that is `*this` (no copy); else the copy lands in `storage`.
    auto ForPackage(std::string_view id, std::optional<BuildConfig>& storage) const -> const BuildConfig&;
    [[nodiscard]]
    auto Profile(std::string_view name) const -> bool;
    [[nodiscard]]
    auto Feature(std::string_view name) const -> bool;
    // `@target::feature(name)`: membership in the static set the CPU and changes enable.
    [[nodiscard]]
    auto TargetFeature(std::string_view name) const -> bool;
};
// H5.2 (D-H5.4): own CPU / feature table (LLVM-C has no CPU -> feature query). x86_64 levels
// `x86-64` .. `x86-64-v4` (psABI), aarch64 `generic` / `apple-m1`; implications close over
// (`avx2` => `avx` => `sse4.2` ..), a `-name` change also drops what implies `name`.
auto DefaultTargetCpu(const TargetDescription& target) -> const char*;
// A `feature(..)` value / change name: `[a-z0-9._-]`, 1..64 bytes (D-C308: names no table
// knows evaluate false, as D-H5.2 future values do).
auto ValidTargetFeatureName(std::string_view name) -> bool;
// Bound of a `--target-feature` / manifest `features` change list.
inline constexpr size_t k_MaxTargetFeatureChanges = 256;
// Why `cpu` (empty = default) + `changes` (`+name` / `-name`) do not fit `target`, or empty.
auto TargetConfigError(const TargetDescription& target, std::string_view cpu, const std::vector<std::string>& changes)
    -> std::string;
// The sorted static feature set of `target` with `cpu` (empty = default) and `changes`.
auto StaticTargetFeatures(const TargetDescription& target, std::string_view cpu,
                          const std::vector<std::string>& changes) -> std::vector<std::string>;
// H7.4 (spec 15 SIMD rule 7, D-H7.8): whether `name` is a feature of `target`'s table.
auto KnownTargetFeature(const TargetDescription& target, std::string_view name) -> bool;
// H7.4: `names` with everything they imply (`avx2` -> `avx`, `sse4.2`, ..), unsorted.
auto TargetFeatureClosure(const TargetDescription& target, const std::vector<std::string>& names)
    -> std::vector<std::string>;
// H7.4 (spec 15 SIMD rule 8): the bit of `name` in the run-time detected feature word
// (runtime/cpu.c `agni_cpu_features`, same order), or -1 when `target` does not detect it.
// Bit 63 marks the word as filled.
auto RuntimeFeatureBit(const TargetDescription& target, std::string_view name) -> int;
// The LLVM `target-features` string (`+a,+b,-c`) of a non-default configuration; empty for
// the default one (no per-function attributes, machine features "").
auto LlvmTargetFeatures(const BuildConfig& build) -> std::string;
// H7.4: a `@codegen::target_feature` fn's `target-features` string: the configuration's
// (llvm_target_features) plus `+name` per added feature.
auto LlvmFunctionFeatures(const BuildConfig& build, const std::vector<std::string>& added) -> std::string;
// The CPU LLVM targets: `build.cpu` or the architecture's default.
auto LlvmTargetCpu(const BuildConfig& build) -> std::string;
// Bounds of a feature list (Agni `--feature`, manifest `[features]`; D-H5.5).
inline constexpr size_t k_MaxBuildFeatures = 1024;
// Agni's configuration: `profile` empty = `release` / `dev` by `release`; a custom profile
// inherits that one (D-C302). `features` are enabled (single-file, D-H5.12); a non-empty
// `declared` (plus `features`) is the whole declared set, checked by E0804 (D-C303).
// H5.2: `cpu` / `target_feature_changes` are checked by the caller (target_config_error); a CPU
// equal to the default with no changes normalizes to the default configuration.
auto MakeBuildConfig(const TargetDescription& target, const std::string& profile, bool release,
                     std::vector<std::string> features, std::vector<std::string> declared, bool checkDeclared = false,
                     std::string cpu = {}, std::vector<std::string> targetFeatureChanges = {}) -> BuildConfig;
// H5.2: the cache-key part of the CPU / target features: empty for the default (keys
// unchanged), else `build=cpu:c;target-features:+a,-b` (every CGU, slot and no-op record).
auto TargetConfigKey(const struct BuildConfig& build) -> std::string;
// H5.3a slice 2: the no-op key part of the standalone profile and feature flags: empty for
// the optimization level's default, else `profile:a>b;features:x,y[;declared:..]`. Not in CGU
// keys: those hash each unit's condition_inputs instead (a toggle rebuilds only what it gates).
auto BuildConditionsKey(const struct BuildConfig& build) -> std::string;
// R6a.1 (spec 14): the fixed-width Agni type a target C scalar (`c_int`, `c_long`, ..) has on
// `target` (LLP64 / LP64, plain-char sign), or null when `name` is no C scalar. `c_bool` -> bool.
auto CScalarType(const TargetDescription& target, std::string_view name) -> const char*;
// R6a.1: callers sign / zero extend 8- and 16-bit C integer arguments and results (x86_64 SysV and
// Apple arm64 only; not Win64, AAPCS64 or Windows ARM64).
auto CExtendsSmallIntegers(const TargetDescription& target) -> bool;
// R6a.1: `_Bool` arguments and results are `zeroext` (every x86_64 target, Apple arm64).
auto CBoolZeroext(const TargetDescription& target) -> bool;
// R6a.6: the rule a target's C convention passes records (`c struct` / `c union`) and 128-bit
// integers by: Win64 (x86_64 Windows), SysV (x86_64 others, R6a.6b), Aapcs64 (every aarch64
// target, R6a.6c: AAPCS64 with the Apple / Windows ARM64 spellings), or none implemented yet
// (by-value records refused E0609, never miscompiled).
enum class CAggregateRule
{
    Win64,
    SysV,
    Aapcs64,
    Unsupported
};
auto ResolveCAggregateRule(const TargetDescription& target) -> CAggregateRule;
// Why `abi` has no meaning on `target` (E0608 text), or null when it does.
auto AbiUnsupported(const TargetDescription& target, Agni::Abi abi) -> const char*;
// The record rule, small-integer extension and `_Bool` extension of `abi` on `target` (the
// target's own C rule for Agni::Abi::C).
auto ResolveCAggregateRule(const TargetDescription& target, Agni::Abi abi) -> CAggregateRule;
auto CExtendsSmallIntegers(const TargetDescription& target, Agni::Abi abi) -> bool;
// The LLVM calling convention id of `abi` on `target`: 0 (the C default) when it is the
// target's C convention (D-H6.1: no attribute then, as clang), else x86_64_sysvcc 78 / win64cc
// 79 / x86_vectorcallcc 80.
auto AbiCallConv(const TargetDescription& target, Agni::Abi abi) -> unsigned;
// R6a.8 (D988): a system library named by `agni.toml [target.<alias>] libraries` or Agni
// `--link-lib=`: `[A-Za-z0-9_.+-]+`, at most `max_link_library_name` bytes, no leading `-` or
// `.` (never a linker flag, a path or `..`). The list holds at most `max_link_libraries`.
inline constexpr size_t k_MaxLinkLibraryName = 128, k_MaxLinkLibraries = 256;
// VG G3a / CI.2: Agni `--link-archive=PATH` entries ([c-source] archives + project libraries).
inline constexpr size_t k_MaxLinkArchives = 64;
auto ValidLinkLibrary(std::string_view name) -> bool;
// The linker argument for library `name` on `target`: `name.lib` (CoffMsvc) or `-lname` (CoffGnu/ElfGnu/MachO).
auto LinkLibraryArgument(const TargetDescription& target, std::string_view name) -> std::string;
// The build-cache / no-op key part for a library list: empty for none (keys unchanged), else
// `libs=a,b`.
auto LinkLibrariesKey(const std::vector<std::string>& names) -> std::string;
} // namespace Agni
