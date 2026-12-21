#include "driver/RequestScope.hpp"

#include <exception>
#include <filesystem>
#include <ios>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>

#include "platform/Environment.hpp"

namespace
{
namespace Fs = std::filesystem;
constexpr char k_Variable[] = "AGNI_TEST_REQUEST_SCOPE_1";
constexpr char k_Extra[] = "AGNI_TEST_REQUEST_SCOPE_2";

#if defined(__cpp_exceptions)
struct Interrupted final : std::exception
{
};
#endif

auto Require(bool condition, const char* message) -> bool
{
    if (!condition)
    {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

auto EnvValue(const char* name, bool& ok) -> std::optional<std::string>
{
    const auto k_Value = Agni::TryEnvironmentValue(name);
    if (!Require(k_Value.has_value(), k_Value ? "" : k_Value.error().c_str()))
    {
        ok = false;
        return std::nullopt;
    }
    return *k_Value;
}

auto CheckDisconnectedStreams(bool throwing) -> bool
{
    bool reusable = true;
    std::ostringstream out;
    std::ostringstream err;
    auto* output = std::cout.rdbuf(nullptr);
    auto* errors = std::cerr.rdbuf(nullptr);
    const auto k_Mask = std::cout.exceptions();
    {
        Agni::RequestScope scope(reusable);
        scope.Capture(out, err);
        if (throwing)
        {
            std::cout.exceptions(std::ios::badbit);
        }
    }
    std::cout.exceptions(k_Mask);
    const auto* restoredOutput = std::cout.rdbuf(output);
    const auto* restoredErrors = std::cerr.rdbuf(errors);
    return Require(!restoredOutput && !restoredErrors && reusable, "disconnected stream retained a request buffer");
}

auto CheckRollback(const Fs::path& child) -> bool
{
    std::error_code ec;
    const auto k_Original = Fs::current_path(ec);
    if (!Require(!ec, "current_path"))
    {
        return false;
    }
    const auto* output = std::cout.rdbuf();
    const auto* errors = std::cerr.rdbuf();
    const auto k_Seed = Agni::ProcessVariable::TryCreate(k_Variable, "original");
    if (!Require(k_Seed && k_Seed->Apply(), "seed"))
    {
        return false;
    }
    const auto k_Clear = Agni::ProcessVariable::TryCreate(k_Extra);
    if (!Require(k_Clear && k_Clear->Apply(), "clear"))
    {
        return false;
    }
    const Agni::ForwardedEnvironment k_Baseline{{k_Variable, {k_Variable, "original"}}};
    bool reusable = true;
    for (int stage = 0; stage < 5; ++stage)
    {
        std::ostringstream out;
        std::ostringstream err;
        bool ok = true;
        std::string failure;
        const auto k_Record = [&](bool condition, std::string message) -> bool
        {
            if (!condition)
            {
                if (failure.empty())
                {
                    failure = std::move(message);
                }
                return false;
            }
            return true;
        };
        const auto k_ReadEnv = [&](const char* name) -> std::optional<std::string>
        {
            const auto k_Value = Agni::TryEnvironmentValue(name);
            if (!k_Record(k_Value.has_value(), k_Value ? "" : k_Value.error()))
            {
                return std::nullopt;
            }
            return *k_Value;
        };
        const auto k_RunStage = [&]() -> bool
        {
            Agni::RequestScope scope(reusable);
            scope.Capture(out, err);
            if (stage == 0)
            {
#if defined(__cpp_exceptions)
                throw Interrupted{};
#else
                return true;
#endif
            }
            if (!k_Record(!scope.EnterDirectory(child), "enter"))
            {
                return false;
            }
            if (stage == 1)
            {
#if defined(__cpp_exceptions)
                throw Interrupted{};
#else
                return true;
#endif
            }
            if (stage == 2)
            {
                if (!k_Record(static_cast<bool>(scope.ApplyEnvironment(k_Baseline, {})), "apply empty") ||
                    !k_Record(!k_ReadEnv(k_Variable) && failure.empty(), "unset"))
                {
                    return false;
                }
#if defined(__cpp_exceptions)
                throw Interrupted{};
#else
                return true;
#endif
            }
            if (!k_Record(static_cast<bool>(scope.ApplyEnvironment(
                              k_Baseline, {{k_Variable, {k_Variable, "new"}}, {k_Extra, {k_Extra, "temporary"}}})),
                          "apply updated") ||
                !k_Record(k_ReadEnv(k_Variable) == "new" && failure.empty(), "replace") ||
                !k_Record(k_ReadEnv(k_Extra) == "temporary" && failure.empty(), "add"))
            {
                return false;
            }
            if (stage == 3)
            {
#if defined(__cpp_exceptions)
                throw Interrupted{};
#else
                return true;
#endif
            }
            std::cout << "discard";
            std::cerr << "warning";
            std::cout.setstate(std::ios::failbit);
            std::cerr.setstate(std::ios::failbit);
            scope.DiscardOutput();
            std::cout << "next";
            std::cerr << "attempt";
            return true;
        };
        bool stageOk = true;
#if defined(__cpp_exceptions)
        try
        {
            stageOk = k_RunStage();
        }
        catch (const Interrupted&)
        {
            if (!Require(stage < 4, "unexpected interruption"))
            {
                return false;
            }
        }
#else
        stageOk = k_RunStage();
#endif
        if (!Require(stageOk, failure.empty() ? "stage failed" : failure.c_str()))
        {
            return false;
        }
        if (!Require(reusable, "worker cannot be reused") ||
            !Require(std::cout.rdbuf() == output && std::cerr.rdbuf() == errors, "stream buffers") ||
            !Require(Fs::equivalent(k_Original, Fs::current_path(ec), ec) && !ec, "cwd") ||
            !Require(EnvValue(k_Variable, ok) == "original" && ok, "restore") ||
            !Require(!EnvValue(k_Extra, ok) && ok, "remove temporary value"))
        {
            return false;
        }
        if (stage == 4 && !Require(out.str() == "next" && err.str() == "attempt", "retry"))
        {
            return false;
        }
    }
    Agni::RequestScope invalid(reusable);
    return Require(static_cast<bool>(invalid.EnterDirectory(child / "missing")), "missing cwd accepted") &&
           Require(Fs::equivalent(k_Original, Fs::current_path(ec), ec) && !ec, "failed cwd");
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- standard main signature requires char**
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    std::error_code ec;
    const auto k_Child = Fs::absolute(argv[1], ec);
    if (!Require(!ec, "absolute"))
    {
        return 1;
    }
    Fs::create_directories(k_Child, ec);
    if (!Require(!ec, "create_directories") || !CheckRollback(k_Child) || !CheckDisconnectedStreams(false) ||
        !CheckDisconnectedStreams(true))
    {
        return 1;
    }
    Fs::remove(k_Child, ec);
    return Require(!ec, "remove") ? 0 : 1;
}
