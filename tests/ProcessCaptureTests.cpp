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
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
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
void Require(bool value, const std::string& message)
{
    if (!value)
    {
        throw std::runtime_error(message);
    }
}
#ifdef _WIN32
auto Affinity() -> DWORD_PTR
{
    DWORD_PTR mask = 0, system = 0;
    Require(GetProcessAffinityMask(GetCurrentProcess(), &mask, &system) && mask, "cannot read the process affinity");
    return mask;
}
#endif
auto Emit(size_t out, size_t err) -> int
{
    const std::string k_Chunk(4096, 'o'), k_ErrorChunk(4096, 'e');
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

auto main(int argc, char** argv) -> int
{
    try
    {
        if (argc == 4 && std::string(argv[1]) == "--emit")
        {
            return Emit(std::stoull(argv[2]), std::stoull(argv[3]));
        }
        if (argc == 4 && std::string(argv[1]) == "--emit-text")
        {
            // ARGV[2] as hex bytes, ARGV[3] times on stdout (keeps non-ASCII out of argv).
            std::string text;
            const std::string k_Hex = argv[2];
            for (size_t i = 0; i + 1 < k_Hex.size(); i += 2)
            {
                text += static_cast<char>(std::stoi(k_Hex.substr(i, 2), nullptr, 16));
            }
#ifdef _WIN32
            _setmode(_fileno(stdout), _O_BINARY);
#endif
            for (auto n = std::stoull(argv[3]); n > 0; --n)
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
            const int nice = getpriority(PRIO_PROCESS, 0);
            std::printf("%d", errno == 0 ? nice : -100);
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
                const auto k_Mask = std::stoull(k_Linked->m_Out);
                Require((k_Mask & k_Parent) == k_Mask &&
                            std::popcount(k_Mask) == std::min(k_Jobs, std::popcount(k_Parent)),
                        "linker must stay within both its job budget and inherited affinity");
                Require(Affinity() == k_Parent, "linker changed the parent affinity");
            }
            const auto k_Refused = Agni::TryCaptureLinker({k_Self + ".missing.exe"}, 1);
            Require(!k_Refused && k_Refused.error().find("cannot launch") != std::string::npos &&
                        Affinity() == k_Parent,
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
        const auto k_Chatty = k_Run(1 << 20, 1 << 20, 1000);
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
        auto utf8 = k_Text("c3a9", 1000, 101);
        Require(utf8.m_Truncated && utf8.m_Out.size() == 100 && static_cast<unsigned char>(utf8.m_Out[0]) == 0xC3,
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
                    try
                    {
                        const size_t k_OutN = 128 + i * 37;
                        const size_t k_ErrN = 64 + i * 29;
                        const auto k_Res = Agni::TryCaptureProcess(
                            {k_Self, "--emit", std::to_string(k_OutN), std::to_string(k_ErrN)}, 10000);
                        if (!k_Res)
                        {
                            errors[i] = k_Res.error();
                        }
                        else if (k_Res->m_ExitCode != 7 || k_Res->m_Out != std::string(k_OutN, 'o') ||
                                 k_Res->m_Err != std::string(k_ErrN, 'e'))
                        {
                            errors[i] = "concurrent capture mismatch";
                        }
                    }
                    catch (const std::exception& e)
                    {
                        errors[i] = e.what();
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
        const std::vector<std::pair<std::string, std::string>> k_ChildEnv{
            {"CRUX_CAP_Z", "z"},
            {"CRUX_CAP_A_B", "a_b"},
            {"CRUX_CAP_AA", "aa"},
            {"CRUX_CAP__UNDER", "under"},
        };
        const std::vector<std::string> k_UnsetEnv{"CRUX_CAP_Z"};
        const auto k_EnvRes =
            capture(std::vector<std::string>{k_Self, "--dump-env", "CRUX_CAP_A_B", "CRUX_CAP_AA", "CRUX_CAP__UNDER",
                                             "CRUX_CAP_Z"},
                    size_t{10000}, false, 0u, static_cast<const std::string*>(nullptr), &k_UnsetEnv, &k_ChildEnv);
        Require(k_EnvRes.m_ExitCode == 0, "dump-env child exited nonzero");
        std::string normalized = k_EnvRes.m_Out;
        normalized.erase(std::remove(normalized.begin(), normalized.end(), '\r'), normalized.end());
        Require(normalized == "CRUX_CAP_A_B=a_b\nCRUX_CAP_AA=aa\nCRUX_CAP__UNDER=under\n"
                              "CRUX_CAP_Z=z\n",
                "unexpected child environment output: " + normalized);
        const auto k_CapAb = Agni::TryEnvironmentValue("CRUX_CAP_A_B");
        const auto k_CapAa = Agni::TryEnvironmentValue("CRUX_CAP_AA");
        Require(k_CapAb && !k_CapAb->has_value() && k_CapAa && !k_CapAa->has_value(),
                "capture_process must not mutate parent environment");
#if defined(__linux__)
        // --priority=below-normal: from a pool worker lowered to nice 10 (tune_worker_thread), a
        // toolchain child inherits the lowered nice, while a `user_program` child (the user's
        // test / run / bench binary) keeps this process's own nice (run_at_process_priority).
        errno = 0;
        const int base_nice = getpriority(PRIO_PROCESS, 0);
        require(errno == 0, "getpriority failed");
        if (base_nice < 10)
        {
            Agni::SetProcessPriority(Agni::ProcessPriority::BelowNormal);
            std::string tool_nice, user_nice, failure;
            std::thread worker(
                [&]
                {
                    try
                    {
                        Agni::TuneWorkerThread();
                        const auto tool = Agni::TryCaptureProcess({self, "--print-nice"});
                        if (!tool)
                        {
                            failure = tool.error();
                            return;
                        }
                        tool_nice = tool->m_Out;
                        const auto user = Agni::TryCaptureProcess({self, "--print-nice"}, SIZE_MAX, false, 0, nullptr,
                                                                  nullptr, nullptr, nullptr, false, true);
                        if (!user)
                        {
                            failure = user.error();
                            return;
                        }
                        user_nice = user->m_Out;
                    }
                    catch (const std::exception& e)
                    {
                        failure = e.what();
                    }
                });
            worker.join();
            require(failure.empty(), failure);
            require(tool_nice == "10", "toolchain child from a lowered worker: nice " + tool_nice);
            require(user_nice == std::to_string(base_nice),
                    "user program from a lowered worker: nice " + user_nice + ", want " + std::to_string(base_nice));
        }
#endif
        std::puts("Process capture tests passed.");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "Process capture test failed: %s\n", error.what());
        return 1;
    }
}
