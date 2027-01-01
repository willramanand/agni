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

auto CheckInvalidEnvironment() -> bool
{
    const auto k_Seed = Agni::ProcessVariable::TryCreate(k_Variable, "original");
    if (!Require(k_Seed && k_Seed->Apply(), "seed invalid test"))
    {
        return false;
    }
    const auto k_Clear = Agni::ProcessVariable::TryCreate(k_Extra);
    if (!Require(k_Clear && k_Clear->Apply(), "clear invalid test"))
    {
        return false;
    }
    const Agni::ForwardedEnvironment k_Baseline{{k_Variable, {k_Variable, "original"}}};
    const std::string k_NulKey = std::string("AGNI_TEST_NUL") + '\0' + "KEY";
    const std::string k_NulVal = std::string("abc") + '\0' + "def";
    const Agni::ForwardedEnvironment k_InvalidCases[] = {
        {{k_Variable, {k_Variable, "mutated"}}, {"BAD=KEY", {"BAD=KEY", "value"}}},
        {{k_Variable, {k_Variable, "mutated"}}, {"", {"", "value"}}},
        {{k_Variable, {k_Variable, "mutated"}}, {k_NulKey, {k_NulKey, "value"}}},
        {{k_Variable, {k_Variable, "mutated"}}, {k_Extra, {k_Extra, k_NulVal}}},
    };
    bool reusable = true;
    for (const auto& bad : k_InvalidCases)
    {
        {
            Agni::RequestScope scope(reusable);
            if (!Require(!scope.ApplyEnvironment(k_Baseline, bad), "invalid env accepted"))
            {
                return false;
            }
        }
        bool ok = true;
        if (!Require(reusable, "invalid env poisoned worker") ||
            !Require(EnvValue(k_Variable, ok) == "original" && ok, "invalid env mutated baseline") ||
            !Require(!EnvValue(k_Extra, ok) && ok, "invalid env leaked extra"))
        {
            return false;
        }
    }
    // Subsequent valid job still observes baseline and restores cleanly.
    {
        Agni::RequestScope scope(reusable);
        bool ok = true;
        if (!Require(static_cast<bool>(scope.ApplyEnvironment(k_Baseline, {{k_Extra, {k_Extra, "next"}}})),
                     "valid env after invalid rejected") ||
            !Require(!EnvValue(k_Variable, ok) && ok, "valid env clear") ||
            !Require(EnvValue(k_Extra, ok) == "next" && ok, "valid env set"))
        {
            return false;
        }
    }
    bool ok = true;
    return Require(reusable, "worker poisoned after valid env") &&
           Require(EnvValue(k_Variable, ok) == "original" && ok, "baseline restored after valid env") &&
           Require(!EnvValue(k_Extra, ok) && ok, "extra cleared after valid env");
}

auto CheckEmptyEnvironment() -> bool
{
    bool ok = true;
    const auto k_UnsetVar = Agni::ProcessVariable::TryCreate(k_Variable);
    const auto k_UnsetExtra = Agni::ProcessVariable::TryCreate(k_Extra);
    if (!Require(k_UnsetVar && k_UnsetVar->Apply(), "unset var") ||
        !Require(k_UnsetExtra && k_UnsetExtra->Apply(), "unset extra") ||
        !Require(!EnvValue(k_Variable, ok) && ok, "missing must read as nullopt"))
    {
        return false;
    }
    const auto k_SeedEmpty = Agni::ProcessVariable::TryCreate(k_Variable, "");
    if (!Require(k_SeedEmpty && k_SeedEmpty->Apply(), "seed empty"))
    {
        return false;
    }
    const auto k_ReadEmpty = EnvValue(k_Variable, ok);
    if (!Require(ok && k_ReadEmpty.has_value() && k_ReadEmpty->empty(), "empty value must be distinct from unset"))
    {
        return false;
    }
    const Agni::ForwardedEnvironment k_EmptyBaseline{{k_Variable, {k_Variable, ""}}};
    bool reusable = true;
    {
        Agni::RequestScope scope(reusable);
        if (!Require(static_cast<bool>(scope.ApplyEnvironment(k_EmptyBaseline, {})), "clear empty baseline") ||
            !Require(!EnvValue(k_Variable, ok) && ok, "empty baseline cleared to unset"))
        {
            return false;
        }
    }
    const auto k_RestoredEmpty = EnvValue(k_Variable, ok);
    if (!Require(reusable && ok && k_RestoredEmpty.has_value() && k_RestoredEmpty->empty(),
                 "empty baseline restored as empty"))
    {
        return false;
    }
    {
        Agni::RequestScope scope(reusable);
        if (!Require(static_cast<bool>(scope.ApplyEnvironment(
                         k_EmptyBaseline, {{k_Variable, {k_Variable, "nonempty"}}, {k_Extra, {k_Extra, ""}}})),
                     "replace empty with nonempty and add empty extra") ||
            !Require(EnvValue(k_Variable, ok) == "nonempty" && ok, "empty replaced with nonempty"))
        {
            return false;
        }
        const auto k_ExtraEmpty = EnvValue(k_Extra, ok);
        if (!Require(ok && k_ExtraEmpty.has_value() && k_ExtraEmpty->empty(), "added empty extra preserved"))
        {
            return false;
        }
    }
    const auto k_RestoredAgain = EnvValue(k_Variable, ok);
    if (!Require(reusable && ok && k_RestoredAgain.has_value() && k_RestoredAgain->empty(),
                 "empty baseline restored after nonempty") ||
        !Require(!EnvValue(k_Extra, ok) && ok, "empty extra removed on unwind"))
    {
        return false;
    }
    const Agni::ForwardedEnvironment k_NonemptyBaseline{{k_Variable, {k_Variable, "original"}}};
    const auto k_SeedOrig = Agni::ProcessVariable::TryCreate(k_Variable, "original");
    if (!Require(k_SeedOrig && k_SeedOrig->Apply(), "seed nonempty"))
    {
        return false;
    }
    {
        Agni::RequestScope scope(reusable);
        if (!Require(static_cast<bool>(scope.ApplyEnvironment(k_NonemptyBaseline, {{k_Variable, {k_Variable, ""}}})),
                     "override nonempty with empty"))
        {
            return false;
        }
        const auto k_Overridden = EnvValue(k_Variable, ok);
        if (!Require(ok && k_Overridden.has_value() && k_Overridden->empty(), "nonempty overridden with empty"))
        {
            return false;
        }
    }
    return Require(reusable, "worker poisoned after empty env") &&
           Require(EnvValue(k_Variable, ok) == "original" && ok, "nonempty restored after empty");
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
    if (!Require(!ec, "create_directories") || !CheckRollback(k_Child) || !CheckInvalidEnvironment() ||
        !CheckEmptyEnvironment() || !CheckDisconnectedStreams(false) || !CheckDisconnectedStreams(true))
    {
        return 1;
    }
    Fs::remove(k_Child, ec);
    return Require(!ec, "remove") ? 0 : 1;
}
