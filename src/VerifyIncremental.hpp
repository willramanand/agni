#pragma once
// P2 b8 (history.md#fast-builds-p2 b8, history.md#toolchain "Incremental builds"): `agni build
// --verify-incremental ...` (or AGNI_VERIFY_INCREMENTAL=1 on a build) runs the build as asked
// (incremental: no-op, summaries, CGU reuse), then a clean shadow of it (`--no-incremental`, a
// fresh cache root and output in a temp directory), and compares the two builds' exit codes, CGU
// objects (in CGU order, by keyed digest) and executables (bytes; not for a Windows debug build,
// whose PDB records the output path, D-P2.57). A difference is a loud error naming the first
// differing CGU / module and a repro dump directory (inputs, both build records with keys, both
// objects) kept for the bug report; a match removes the temp directory.
//
// Each build reports what it linked through AGNI_INTERNAL_BUILD_RECORD=<file> (written by
// Agni's build path; a no-op hit records only its output).

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{
struct BuildRecord
{
    struct Cgu
    {
        size_t m_Index = 0;
        std::string m_Name;
        std::string m_Key;
        std::string m_Digest;
        bool m_Reused = false;
        std::filesystem::path m_Object;
    };
    std::filesystem::path m_Output;
    bool m_Noop = false;
    std::vector<Cgu> m_Cgus;
};

// Reversible escaping codec for tab-separated build record v2 fields. Escapes `\`, `\t`, `\n`,
// `\r`, `|`, and ASCII control bytes (`< 0x20` or `0x7F`); passes UTF-8 bytes verbatim.
auto EncodeBuildRecordField(std::string_view value) -> std::string;
auto DecodeBuildRecordField(std::string_view encoded) -> std::optional<std::string>;
auto ParseBuildRecord(std::string_view content) -> std::optional<BuildRecord>;

// Record lines (v2, tab-separated with escaped fields): "agni-build-record-2",
// "output\t<escaped abs path>", "noop\t0|1", then one
// "cgu\t<index>\t<name>\t<key>\t<digest>\t<reused 0|1>\t<object>" per CGU.
auto BuildRecordHeader(const std::filesystem::path& output, bool noop) -> std::string;
auto BuildRecordCgu(size_t index, const std::string& name, const std::string& key, const std::string& digest,
                    bool reused, const std::filesystem::path& object) -> std::string;
// The arguments after argv[0] without `--verify-incremental` when this invocation is a build to
// verify (the flag, or AGNI_VERIFY_INCREMENTAL set to anything but "" / "0"); nothing otherwise
// (the flag on another command is then refused by the compiler's own option parser).
auto VerifyIncrementalArguments(int argc, const char* const* argv) -> std::optional<std::vector<std::string>>;
// Runs both builds and compares them; returns the incremental build's exit code, or 1 on a
// difference.
auto VerifyIncremental(const std::vector<std::string>& arguments) -> int;
} // namespace Agni
