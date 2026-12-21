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

namespace {
namespace fs = std::filesystem;
constexpr char kVariable[] = "AGNI_TEST_REQUEST_SCOPE_1";
constexpr char kExtra[] = "AGNI_TEST_REQUEST_SCOPE_2";

struct Interrupted {};

void Require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::optional<std::string> EnvValue(const char* name) {
  const auto value = Agni::TryEnvironmentValue(name);
  Require(value.has_value(), value ? "" : value.error().c_str());
  return *value;
}

void CheckDisconnectedStreams(bool throwing) {
  bool reusable = true;
  std::ostringstream out;
  std::ostringstream err;
  auto* output = std::cout.rdbuf(nullptr);
  auto* errors = std::cerr.rdbuf(nullptr);
  const auto mask = std::cout.exceptions();
  {
    Agni::RequestScope scope(reusable);
    scope.Capture(out, err);
    if (throwing) {
      std::cout.exceptions(std::ios::badbit);
    }
  }
  std::cout.exceptions(mask);
  auto* restored_output = std::cout.rdbuf(output);
  auto* restored_errors = std::cerr.rdbuf(errors);
  Require(!restored_output && !restored_errors && reusable,
          "disconnected stream retained a request buffer");
}

void CheckRollback(const fs::path& child) {
  const auto original = fs::current_path();
  auto* output = std::cout.rdbuf();
  auto* errors = std::cerr.rdbuf();
  const auto seed = Agni::ProcessVariable::TryCreate(kVariable, "original");
  Require(seed && seed->Apply(), "seed");
  const auto clear = Agni::ProcessVariable::TryCreate(kExtra);
  Require(clear && clear->Apply(), "clear");
  const Agni::ForwardedEnvironment baseline{
      {kVariable, {kVariable, "original"}}};
  bool reusable = true;
  for (int stage = 0; stage < 5; ++stage) {
    std::ostringstream out;
    std::ostringstream err;
    try {
      Agni::RequestScope scope(reusable);
      scope.Capture(out, err);
      if (stage == 0) {
        throw Interrupted{};
      }
      Require(!scope.EnterDirectory(child), "enter");
      if (stage == 1) {
        throw Interrupted{};
      }
      if (stage == 2) {
        Require(static_cast<bool>(scope.ApplyEnvironment(baseline, {})),
                "apply empty");
        Require(!EnvValue(kVariable), "unset");
        throw Interrupted{};
      }
      Require(static_cast<bool>(scope.ApplyEnvironment(
                  baseline, {{kVariable, {kVariable, "new"}},
                             {kExtra, {kExtra, "temporary"}}})),
              "apply updated");
      Require(EnvValue(kVariable) == "new", "replace");
      Require(EnvValue(kExtra) == "temporary", "add");
      if (stage == 3) {
        throw Interrupted{};
      }
      std::cout << "discard";
      std::cerr << "warning";
      std::cout.setstate(std::ios::failbit);
      std::cerr.setstate(std::ios::failbit);
      scope.DiscardOutput();
      std::cout << "next";
      std::cerr << "attempt";
    } catch (const Interrupted&) {
      Require(stage < 4, "unexpected interruption");
    }
    Require(reusable, "worker cannot be reused");
    Require(std::cout.rdbuf() == output && std::cerr.rdbuf() == errors,
            "stream buffers");
    Require(fs::equivalent(original, fs::current_path()), "cwd");
    Require(EnvValue(kVariable) == "original", "restore");
    Require(!EnvValue(kExtra), "remove temporary value");
    if (stage == 4) {
      Require(out.str() == "next" && err.str() == "attempt", "retry");
    }
  }
  Agni::RequestScope invalid(reusable);
  Require(static_cast<bool>(invalid.EnterDirectory(child / "missing")),
          "missing cwd accepted");
  Require(fs::equivalent(original, fs::current_path()), "failed cwd");
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    const auto child = fs::absolute(argv[1]);
    fs::create_directories(child);
    CheckRollback(child);
    CheckDisconnectedStreams(false);
    CheckDisconnectedStreams(true);
    fs::remove(child);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
