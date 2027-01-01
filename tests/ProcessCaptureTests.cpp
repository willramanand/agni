// capture_process limits: each stream keeps at most `limit` bytes and sets `truncated` only when
// a stream had more. The test re-runs itself as the chatty child (`--emit OUT ERR` writes OUT
// bytes to stdout and ERR bytes to stderr, then exits 7).
#include "platform/Environment.hpp"
#include "platform/ProcessTuning.hpp"
#include "platform/Subprocess.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace
{
[[noreturn]]
void Fail(const std::string& message)
{
    std::fprintf(stderr, "Process capture test failed: %s\n", message.c_str());
    std::fflush(stderr);
    std::_Exit(1);
}
void Require(bool value, const std::string& message)
{
    if (!value)
    {
        Fail(message);
    }
}
auto ParseSize(std::string_view text) -> std::optional<size_t>
{
    size_t value = 0;
    const auto* const k_Begin = text.data();
    const auto* const k_End = k_Begin + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Begin, k_End, value);
    if (k_Ec != std::errc{} || k_Ptr != k_End)
    {
        return std::nullopt;
    }
    return value;
}
auto ParseHexByte(std::string_view text) -> std::optional<unsigned>
{
    unsigned value = 0;
    const auto* const k_Begin = text.data();
    const auto* const k_End = k_Begin + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Begin, k_End, value, 16);
    if (k_Ec != std::errc{} || k_Ptr != k_End)
    {
        return std::nullopt;
    }
    return value;
}
auto ParseUint64(std::string_view text) -> std::optional<uint64_t>
{
    uint64_t value = 0;
    const auto* const k_Begin = text.data();
    const auto* const k_End = k_Begin + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Begin, k_End, value);
    if (k_Ec != std::errc{} || k_Ptr != k_End)
    {
        return std::nullopt;
    }
    return value;
}
#ifdef _WIN32
auto Affinity() -> DWORD_PTR
{
    DWORD_PTR mask = 0;
    DWORD_PTR system = 0;
    Require(GetProcessAffinityMask(GetCurrentProcess(), &mask, &system) && mask, "cannot read the process affinity");
    return mask;
}
#endif
auto Emit(size_t out, size_t err) -> int
{
    const std::string k_Chunk(4096, 'o');
    const std::string k_ErrorChunk(4096, 'e');
    for (size_t written = 0; written < out; written += k_Chunk.size())
    {
        std::fwrite(k_Chunk.data(), 1, std::min(k_Chunk.size(), out - written), stdout);
    }
    for (size_t written = 0; written < err; written += k_ErrorChunk.size())
    {
        std::fwrite(k_ErrorChunk.data(), 1, std::min(k_ErrorChunk.size(), err - written), stderr);
    }
    std::fflush(nullptr);
    return 7;
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    if (argc == 4 && std::string(argv[1]) == "--emit")
    {
        const auto k_Out = ParseSize(argv[2]);
        const auto k_Err = ParseSize(argv[3]);
        if (!k_Out.has_value() || !k_Err.has_value())
        {
            Fail("invalid --emit size");
        }
        return Emit(*k_Out, *k_Err);
    }
    if (argc == 4 && std::string(argv[1]) == "--emit-text")
    {
        // ARGV[2] as hex bytes, ARGV[3] times on stdout (keeps non-ASCII out of argv).
        std::string text;
        const std::string k_Hex = argv[2];
        for (size_t i = 0; i + 1 < k_Hex.size(); i += 2)
        {
            const auto k_Byte = ParseHexByte(std::string_view(k_Hex).substr(i, 2));
            if (!k_Byte.has_value())
            {
                Fail("invalid hex byte");
            }
            text += static_cast<char>(*k_Byte);
        }
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        const auto k_Times = ParseUint64(argv[3]);
        if (!k_Times.has_value())
        {
            Fail("invalid --emit-text repeat count");
        }
        for (uint64_t n = *k_Times; n > 0; --n)
        {
            std::fwrite(text.data(), 1, text.size(), stdout);
        }
        std::fflush(nullptr);
        return 0;
    }
    if (argc >= 3 && std::string(argv[1]) == "--dump-env")
    {
        for (int i = 2; i < argc; ++i)
        {
            const auto k_Val = Agni::TryEnvironmentValue(argv[i]);
            if (!k_Val)
            {
                std::fprintf(stderr, "EnvironmentValue failed: %s\n", k_Val.error().c_str());
                return 1;
            }
            std::printf("%s=%s\n", argv[i], *k_Val ? (*k_Val)->c_str() : "<unset>");
        }
        std::fflush(nullptr);
        return 0;
    }
#if defined(__linux__)
    if (argc == 2 && std::string(argv[1]) == "--print-nice")
    {
        errno = 0;
        const int k_Nice = getpriority(PRIO_PROCESS, 0);
        std::printf("%d", errno == 0 ? k_Nice : -100);
        std::fflush(nullptr);
        return 0;
    }
#endif
    const auto k_SelfPath = Agni::TryExecutablePath();
    Require(k_SelfPath.has_value(), k_SelfPath ? "" : k_SelfPath.error());
    const std::string k_Self = k_SelfPath->string();
#ifdef _WIN32
    if (argc == 2 && std::string(argv[1]) == "--print-affinity")
    {
        std::fputs(std::to_string(Affinity()).c_str(), stdout);
        std::fputs("linker stderr", stderr);
        return 7;
    }
    if (GetActiveProcessorGroupCount() == 1)
    {
        const auto k_Parent = Affinity();
        for (const auto k_Jobs : {1, 4, 128})
        {
            const auto k_Linked = Agni::TryCaptureLinker({k_Self, "--print-affinity"}, static_cast<size_t>(k_Jobs));
            Require(k_Linked.has_value(), k_Linked ? "" : k_Linked.error());
            Require(k_Linked->m_ExitCode == 7 && k_Linked->m_Err == "linker stderr",
                    "linker exit status and stderr must survive capture");
            const auto k_Mask = ParseUint64(k_Linked->m_Out);
            if (!k_Mask.has_value())
            {
                Fail("invalid affinity mask");
            }
            Require((*k_Mask & k_Parent) == *k_Mask &&
                        std::popcount(*k_Mask) == std::min(k_Jobs, std::popcount(k_Parent)),
                    "linker must stay within both its job budget and inherited affinity");
            Require(Affinity() == k_Parent, "linker changed the parent affinity");
        }
        const auto k_Refused = Agni::TryCaptureLinker({k_Self + ".missing.exe"}, 1);
        Require(!k_Refused && k_Refused.error().find("cannot launch") != std::string::npos && Affinity() == k_Parent,
                "failed linker launch affected the parent");
    }
#endif
    auto capture = [](const auto&... args)
    {
        auto result = Agni::TryCaptureProcess(args...);
        Require(result.has_value(), result ? "" : result.error());
        return std::move(*result);
    };
    const auto k_Run = [&](size_t out, size_t err, size_t limit)
    {
        return capture(std::vector<std::string>{k_Self, "--emit", std::to_string(out), std::to_string(err)}, limit);
    };
    // A chatty child (1 MiB on each stream) against a 1000-byte limit: both cut, flagged,
    // and the child still ran to completion (its exit status survives).
    const auto k_Chatty = k_Run(1U << 20U, 1U << 20U, 1000);
    Require(k_Chatty.m_ExitCode == 7, "child exit status is kept");
    Require(k_Chatty.m_Truncated, "output past the limit sets truncated");
    Require(k_Chatty.m_Out == std::string(1000, 'o') && k_Chatty.m_Err == std::string(1000, 'e'),
            "each stream keeps exactly the first `limit` bytes");
    // Exactly the limit is not truncation; one byte more on either stream is.
    const auto k_Exact = k_Run(1000, 1000, 1000);
    Require(!k_Exact.m_Truncated && k_Exact.m_Out.size() == 1000 && k_Exact.m_Err.size() == 1000,
            "output of exactly the limit is complete");
    Require(k_Run(1001, 0, 1000).m_Truncated, "one stdout byte past the limit is truncation");
    Require(k_Run(0, 1001, 1000).m_Truncated, "one stderr byte past the limit is truncation");
    // The default is unbounded.
    const auto k_Whole = capture(std::vector<std::string>{k_Self, "--emit", "300000", "5"});
    Require(!k_Whole.m_Truncated && k_Whole.m_Out.size() == 300000 && k_Whole.m_Err.size() == 5,
            "unlimited capture keeps everything");
    // Tail mode starts at a line / UTF-8 boundary, never mid-sequence (5f review nit).
    const auto k_Text = [&](const std::string& hex, size_t times, size_t limit)
    {
        return capture(std::vector<std::string>{k_Self, "--emit-text", hex, std::to_string(times)}, limit, true);
    };
    // "é" = C3 A9; a 101-byte tail of 2-byte sequences starts on a continuation byte.
    const auto k_Utf8 = k_Text("c3a9", 1000, 101);
    Require(k_Utf8.m_Truncated && k_Utf8.m_Out.size() == 100 && static_cast<unsigned char>(k_Utf8.m_Out[0]) == 0xC3,
            "tail without line breaks starts at a UTF-8 lead byte");
    // "line-1\n" x 1000 with a 20-byte tail: the partial first line is dropped.
    const auto k_Lines = k_Text("6c696e652d310a", 1000, 20);
    Require(k_Lines.m_Out == "line-1\nline-1\n", "tail starts at the next line");
    const auto k_WholeTail = k_Text("6c696e652d310a", 2, 20);
    Require(!k_WholeTail.m_Truncated && k_WholeTail.m_Out == "line-1\nline-1\n", "a tail that fits is kept whole");
    // Concurrent capture_process calls isolate each child's stdout and stderr cleanly.
    constexpr size_t k_WorkerCount = 8;
    std::array<std::string, k_WorkerCount> errors;
    std::vector<std::thread> workers;
    workers.reserve(k_WorkerCount);
    for (size_t i = 0; i < k_WorkerCount; ++i)
    {
        workers.emplace_back(
            [&, i]
            {
                const size_t k_OutN = 128 + i * 37;
                const size_t k_ErrN = 64 + i * 29;
                const auto k_Res =
                    Agni::TryCaptureProcess({k_Self, "--emit", std::to_string(k_OutN), std::to_string(k_ErrN)}, 10000);
                if (!k_Res)
                {
                    errors[i] = k_Res.error();
                }
                else if (k_Res->m_ExitCode != 7 || k_Res->m_Out != std::string(k_OutN, 'o') ||
                         k_Res->m_Err != std::string(k_ErrN, 'e'))
                {
                    errors[i] = "concurrent capture mismatch";
                }
            });
    }
    for (auto& w : workers)
    {
        w.join();
    }
    for (const auto& err : errors)
    {
        Require(err.empty(), err);
    }
    // Child-only environment block: underscore vs letter keys (Windows CompareStringOrdinal
    // uppercase ordinal sort) are all visible to the child without mutating the parent.
    struct EnvSnapshot
    {
        std::string m_Key;
        std::optional<std::string> m_Value;
    };
    struct ScopedEnvRestore
    {
        std::vector<EnvSnapshot> m_Saved;
        bool m_Active = true;
        ~ScopedEnvRestore()
        {
            Restore();
        }
        void Restore() noexcept
        {
            if (!m_Active)
            {
                return;
            }
            m_Active = false;
            for (const auto& entry : m_Saved)
            {
                if (entry.m_Value.has_value())
                {
                    if (auto var = Agni::ProcessVariable::TryCreate(entry.m_Key, *entry.m_Value))
                    {
                        (void)var->Apply();
                    }
                }
                else
                {
                    if (auto var = Agni::ProcessVariable::TryCreate(entry.m_Key))
                    {
                        (void)var->Apply();
                    }
                }
            }
        }
    };
    const auto k_SnapshotEnv = [](const std::vector<std::string>& keys) -> std::vector<EnvSnapshot>
    {
        std::vector<EnvSnapshot> snapshot;
        snapshot.reserve(keys.size());
        for (const auto& key : keys)
        {
            const auto k_Val = Agni::TryEnvironmentValue(key.c_str());
            Require(k_Val.has_value(), k_Val ? "" : k_Val.error());
            snapshot.push_back({key, *k_Val});
        }
        return snapshot;
    };
    const auto k_SetEnv = [](const std::string& key, const std::optional<std::string>& value)
    {
        const auto k_Var =
            value.has_value() ? Agni::ProcessVariable::TryCreate(key, *value) : Agni::ProcessVariable::TryCreate(key);
        Require(k_Var.has_value() && k_Var->Apply(), "failed to update parent env variable " + key);
    };
    const std::vector<std::string> k_EnvKeys{"CRUX_CAP_A_B", "CRUX_CAP_AA", "CRUX_CAP__UNDER", "CRUX_CAP_Z"};
    ScopedEnvRestore initialEnv{k_SnapshotEnv(k_EnvKeys)};
    const std::vector<std::pair<std::string, std::string>> k_ChildEnv{
        {"CRUX_CAP_Z", "z"},
        {"CRUX_CAP_A_B", "a_b"},
        {"CRUX_CAP_AA", "aa"},
        {"CRUX_CAP__UNDER", "under"},
    };
    const std::vector<std::string> k_UnsetEnv{"CRUX_CAP_Z"};
    const auto k_VerifyChildEnvIsolation = [&](const char* label)
    {
        const auto k_Before = k_SnapshotEnv(k_EnvKeys);
        const auto k_EnvRes =
            capture(std::vector<std::string>{k_Self, "--dump-env", "CRUX_CAP_A_B", "CRUX_CAP_AA", "CRUX_CAP__UNDER",
                                             "CRUX_CAP_Z"},
                    size_t{10000}, false, 0u, static_cast<const std::string*>(nullptr), &k_UnsetEnv, &k_ChildEnv);
        const auto k_After = k_SnapshotEnv(k_EnvKeys);
        std::string mismatch;
        if (k_EnvRes.m_ExitCode != 0)
        {
            mismatch = std::string(label) + ": dump-env child exited nonzero";
        }
        else
        {
            std::string normalized = k_EnvRes.m_Out;
            normalized.erase(std::remove(normalized.begin(), normalized.end(), '\r'), normalized.end());
            if (normalized != "CRUX_CAP_A_B=a_b\nCRUX_CAP_AA=aa\nCRUX_CAP__UNDER=under\n"
                              "CRUX_CAP_Z=z\n")
            {
                mismatch = std::string(label) + ": unexpected child environment output: " + normalized;
            }
        }
        for (size_t i = 0; mismatch.empty() && i < k_EnvKeys.size(); ++i)
        {
            if (k_After[i].m_Value != k_Before[i].m_Value)
            {
                mismatch = std::string(label) + ": capture_process mutated parent environment for " + k_EnvKeys[i];
            }
        }
        if (!mismatch.empty())
        {
            initialEnv.Restore();
            Fail(mismatch);
        }
    };
    // First verify against whatever inherited environment the parent started with.
    k_VerifyChildEnvIsolation("inherited");
    // Verify with all fixture variables explicitly absent.
    for (const auto& key : k_EnvKeys)
    {
        k_SetEnv(key, std::nullopt);
    }
    k_VerifyChildEnvIsolation("absent");
    // Verify with all fixture variables explicitly present in the parent.
    k_SetEnv("CRUX_CAP_A_B", std::string("parent_a_b"));
    k_SetEnv("CRUX_CAP_AA", std::string("parent_aa"));
    k_SetEnv("CRUX_CAP__UNDER", std::string("parent_under"));
    k_SetEnv("CRUX_CAP_Z", std::string("parent_z"));
    k_VerifyChildEnvIsolation("present");
    // Restore original inherited environment and verify it matches the initial snapshot.
    initialEnv.Restore();
    const auto k_Restored = k_SnapshotEnv(k_EnvKeys);
    for (size_t i = 0; i < k_EnvKeys.size(); ++i)
    {
        Require(k_Restored[i].m_Value == initialEnv.m_Saved[i].m_Value,
                "failed to restore initial parent environment for " + k_EnvKeys[i]);
    }
#if defined(__linux__)
    // --priority=below-normal: from a pool worker lowered to nice 10 (tune_worker_thread), a
    // toolchain child inherits the lowered nice, while a `user_program` child (the user's
    // test / run / bench binary) keeps this process's own nice (run_at_process_priority).
    errno = 0;
    const int k_BaseNice = getpriority(PRIO_PROCESS, 0);
    Require(errno == 0, "getpriority failed");
    if (k_BaseNice < 10)
    {
        Agni::SetProcessPriority(Agni::ProcessPriority::BelowNormal);
        std::string toolNice;
        std::string userNice;
        std::string failure;
        std::thread worker(
            [&]
            {
                Agni::TuneWorkerThread();
                const auto k_Tool = Agni::TryCaptureProcess({k_Self, "--print-nice"});
                if (!k_Tool)
                {
                    failure = k_Tool.error();
                    return;
                }
                toolNice = k_Tool->m_Out;
                const auto k_User = Agni::TryCaptureProcess({k_Self, "--print-nice"}, SIZE_MAX, false, 0, nullptr,
                                                            nullptr, nullptr, nullptr, false, true);
                if (!k_User)
                {
                    failure = k_User.error();
                    return;
                }
                userNice = k_User->m_Out;
            });
        worker.join();
        Require(failure.empty(), failure);
        Require(toolNice == "10", "toolchain child from a lowered worker: nice " + toolNice);
        Require(userNice == std::to_string(k_BaseNice),
                "user program from a lowered worker: nice " + userNice + ", want " + std::to_string(k_BaseNice));
    }
#endif
    std::puts("Process capture tests passed.");
    return 0;
}
