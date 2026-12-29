// `agni bind-c --overlay` (H9.3a,
// docs/manual/25-native-interop.md#binding-overlays, D-C74): a hand-written or
// generated (scripts/vk_overlay.py from vk.xml) TOML file of pointer contracts
// per function parameter, plus the COM binding config (H9.3b / H9.3c: Share /
// Transfer per interface with an SDK citation, `status` methods). Untrusted
// input: size, counts and strings are bounded, names must be ASCII C
// identifiers, unknown keys and contract kinds are refused.
#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace Agni::BindC
{
constexpr size_t k_OverlayMaxBytes = size_t{8} * 1024 * 1024;
constexpr size_t k_OverlayMaxEntries = size_t{1} << 18U;
constexpr size_t k_OverlayMaxString = 1024;

// One proved (or stated) contract. `kind`: "nonnull", "optional", "reads"
// (`_In_reads_(n)`, vk `len` on a const pointer), "writes" (`_Out_writes_(n)`),
// "cstring" (vk `null-terminated`), "com_outptr", "com_outptr_opt", "unknown".
// `len` = the sibling parameter, a member path `a->b` or a decimal constant
// (reads / writes only).
struct Contract
{
    std::string m_Kind;
    std::string m_Len;
    auto operator==(const Contract&) const -> bool = default;
};

struct ComInterfaceConfig
{
    std::string m_Share;    // SDK citation; empty = not Share
    std::string m_Transfer; // SDK citation; empty = not Transfer
};

// Moving std::map and std::set can allocate on MSVC, as in model/program.h.
// NOLINTNEXTLINE(bugprone-exception-escape): no sane alternative, the members
// are the layout
struct Overlay
{
    // function -> parameter -> contract.
    std::map<std::string, std::map<std::string, Contract>> m_Params;
    // function -> "nullable" / "nonnull" result.
    std::map<std::string, std::string> m_Results;
    std::map<std::string, ComInterfaceConfig> m_Interfaces;
    // "Interface.Method" whose positive HRESULT success codes are returned
    // (D-C72).
    std::set<std::string> m_Status;
    // "Interface.Method" whose wrapper stays `unsafe fn` although its arguments
    // are proved (D-C355: a contract beyond argument validity).
    std::set<std::string> m_UnsafeMethods;
    // "Interface.Method.param": a pointer proved one element although a
    // count-like integer parameter sits beside it (D-C359).
    std::set<std::string> m_SingleParams;
    // C type names (typedef or record tag) whose integer value is an address
    // (D-C360): never part of a proved COM wrapper parameter.
    std::set<std::string> m_AddressTypes;
    // "Interface.Method" or "Interface.*" -> the SDK citation that the callee
    // AddRefs every interface pointer it keeps (D-C363): only these wrappers may
    // borrow an interface argument in safe code (retention is not visible in a
    // header).
    std::map<std::string, std::string> m_Addref;
};

// Whether `kind` is a contract kind an overlay may state.
auto ContractKind(std::string_view kind) -> bool;
// nullopt with `error` naming the first problem (never echoes file bytes).
auto ReadOverlay(const std::filesystem::path& path, std::string& error) -> std::optional<Overlay>;
auto ParseOverlay(std::string_view text, std::string& error) -> std::optional<Overlay>;
} // namespace Agni::BindC
