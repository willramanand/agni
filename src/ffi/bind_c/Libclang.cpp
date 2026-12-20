#include "ffi/bind_c/Libclang.hpp"

#include <filesystem>
#include <string>

#include "native_tools.hpp"
#include "platform/Environment.hpp"
#include "platform/ToolState.hpp"

namespace Agni::BindC
{
namespace
{
template <class Function>
void Bind(Function& slot, void* address)
{
    slot = reinterpret_cast<Function>(address);
}
struct Loaded
{
    LibClang api;
    std::string error;
};
auto State() -> Loaded&
{
    static Loaded loaded;
    return loaded;
}
auto ConfiguredPath() -> std::filesystem::path
{
    return native_tools::library(true);
}
} // namespace

auto Libclang(std::string& error) -> const LibClang*
{
    static const bool k_Attempted = []
    {
        Loaded& s = State();
        const std::filesystem::path library = ConfiguredPath();
        if (library.empty())
        {
            if (const auto k_Chosen = TryEnvironmentValue("AGNI_LIBCLANG"); k_Chosen && *k_Chosen)
            {
                s.error = std::filesystem::path(**k_Chosen).is_absolute()
                              ? "cannot load libclang " + **k_Chosen + ": file not found"
                              : "AGNI_LIBCLANG must be an absolute path";
                return true;
            }
            s.error = "libclang is not configured (no libclang found at build time; set "
                      "AGNI_LIBCLANG to its absolute path)";
            return true;
        }
        std::string osError;
        ToolLibrary handle(library, ToolLibrary::DialogMode::Suppress, osError);
        if (!handle)
        {
            s.error = "cannot load libclang " + library.string() + ": " + osError;
            return true;
        }
        // NOLINTBEGIN(bugprone-macro-parentheses)
#define AGNI_CLANG_FN(result, member, symbol, params)                                                                  \
    if (void* sym = handle.Find(#symbol))                                                                              \
    {                                                                                                                  \
        Bind(loaded.member, sym);                                                                                      \
    }                                                                                                                  \
    else                                                                                                               \
    {                                                                                                                  \
        api = LibclangApi{};                                                                                           \
        return "libclang library " + shown + " lacks " #symbol;                                                        \
    }
#include "ffi/bind_c/libclang.inc"
#undef AGNI_CLANG_FN
        // NOLINTEND(bugprone-macro-parentheses)
        // libclang has always retained a successful OS load for process life.
        handle.KeepLoaded();
        return true;
    }();
    (void)k_Attempted;
    const Loaded& s = State();
    if (!s.error.empty())
    {
        error = s.error;
        return nullptr;
    }
    return &s.api;
}

auto LibclangPath() -> std::filesystem::path
{
    return ConfiguredPath();
}
} // namespace Agni::BindC
