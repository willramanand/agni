#include "driver/RequestScope.hpp"

#include <exception>
#include <filesystem>
#include <ios>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

#include "platform/Environment.hpp"

namespace
{
namespace Fs = std::filesystem;
constexpr char k_Variable[] = "AGNI_TEST_REQUEST_SCOPE_1";
constexpr char k_Extra[] = "AGNI_TEST_REQUEST_SCOPE_2";

struct Interrupted
{
};

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

auto EnvValue(const char* name) -> std::optional<std::string>
{
    const auto k_Value = Agni::TryEnvironmentValue(name);
    Require(k_Value.has_value(), k_Value ? "" : k_Value.error().c_str());
    return *k_Value;
}

void CheckDisconnectedStreams(bool throwing)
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
    auto* restoredOutput = std::cout.rdbuf(output);
    auto* restoredErrors = std::cerr.rdbuf(errors);
    Require(!restoredOutput && !restoredErrors && reusable, "disconnected stream retained a request buffer");
}

void CheckRollback(const Fs::path& child)
{
    const auto k_Original = Fs::current_path();
    auto* output = std::cout.rdbuf();
    auto* errors = std::cerr.rdbuf();
    const auto k_Seed = Agni::ProcessVariable::TryCreate(k_Variable, "original");
    Require(k_Seed && k_Seed->Apply(), "seed");
    const auto k_Clear = Agni::ProcessVariable::TryCreate(k_Extra);
    Require(k_Clear && k_Clear->Apply(), "clear");
    const Agni::ForwardedEnvironment k_Baseline{{k_Variable, {k_Variable, "original"}}};
    bool reusable = true;
    for (int stage = 0; stage < 5; ++stage)
    {
        std::ostringstream out;
        std::ostringstream err;
        try
        {
            Agni::RequestScope scope(reusable);
            scope.Capture(out, err);
            if (stage == 0)
            {
                throw Interrupted{};
            }
            Require(!scope.EnterDirectory(child), "enter");
            if (stage == 1)
            {
                throw Interrupted{};
            }
            if (stage == 2)
            {
                Require(static_cast<bool>(scope.ApplyEnvironment(k_Baseline, {})), "apply empty");
                Require(!EnvValue(k_Variable), "unset");
                throw Interrupted{};
            }
            Require(static_cast<bool>(scope.ApplyEnvironment(
                        k_Baseline, {{k_Variable, {k_Variable, "new"}}, {k_Extra, {k_Extra, "temporary"}}})),
                    "apply updated");
            Require(EnvValue(k_Variable) == "new", "replace");
            Require(EnvValue(k_Extra) == "temporary", "add");
            if (stage == 3)
            {
                throw Interrupted{};
            }
            std::cout << "discard";
            std::cerr << "warning";
            std::cout.setstate(std::ios::failbit);
            std::cerr.setstate(std::ios::failbit);
            scope.DiscardOutput();
            std::cout << "next";
            std::cerr << "attempt";
        }
        catch (const Interrupted&)
        {
            Require(stage < 4, "unexpected interruption");
        }
        Require(reusable, "worker cannot be reused");
        Require(std::cout.rdbuf() == output && std::cerr.rdbuf() == errors, "stream buffers");
        Require(Fs::equivalent(k_Original, Fs::current_path()), "cwd");
        Require(EnvValue(k_Variable) == "original", "restore");
        Require(!EnvValue(k_Extra), "remove temporary value");
        if (stage == 4)
        {
            Require(out.str() == "next" && err.str() == "attempt", "retry");
        }
    }
    Agni::RequestScope invalid(reusable);
    Require(static_cast<bool>(invalid.EnterDirectory(child / "missing")), "missing cwd accepted");
    Require(Fs::equivalent(k_Original, Fs::current_path()), "failed cwd");
}
} // namespace

auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    try
    {
        const auto k_Child = Fs::absolute(argv[1]);
        Fs::create_directories(k_Child);
        CheckRollback(k_Child);
        CheckDisconnectedStreams(false);
        CheckDisconnectedStreams(true);
        Fs::remove(k_Child);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
