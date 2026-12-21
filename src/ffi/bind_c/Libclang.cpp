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
    // OS dynamic loader returns untyped symbol address (GetProcAddress / dlsym).
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    slot = reinterpret_cast<Function>(address);
}
struct Loaded
{
    LibClang m_Api;
    std::string m_Error;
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
        const std::filesystem::path k_Library = ConfiguredPath();
        if (k_Library.empty())
        {
            if (const auto k_Chosen = TryEnvironmentValue("AGNI_LIBCLANG"); k_Chosen && *k_Chosen)
            {
                s.m_Error = std::filesystem::path(**k_Chosen).is_absolute()
                                ? "cannot load libclang " + **k_Chosen + ": file not found"
                                : "AGNI_LIBCLANG must be an absolute path";
                return true;
            }
            s.m_Error = "libclang is not configured (no libclang found at build time; set "
                        "AGNI_LIBCLANG to its absolute path)";
            return true;
        }
        std::string osError;
        ToolLibrary handle(k_Library, ToolLibrary::DialogMode::Suppress, osError);
        if (!handle)
        {
            s.m_Error = "cannot load libclang " + k_Library.string() + ": " + osError;
            return true;
        }
        // X-macro arguments are member and C symbol names, not parenthesizable expressions.
        // NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_CLANG_FN(result, member, symbol, params)                                                                  \
    if (void* sym = handle.Find(#symbol))                                                                              \
    {                                                                                                                  \
        Bind(s.m_Api.member, sym);                                                                                     \
    }                                                                                                                  \
    else                                                                                                               \
    {                                                                                                                  \
        s.m_Api = LibClang{};                                                                                          \
        s.m_Error = "libclang " + k_Library.string() + " lacks " #symbol;                                              \
        return true;                                                                                                   \
    }
#include "ffi/bind_c/libclang.inc"
#undef AGNI_CLANG_FN
        // libclang has always retained a successful OS load for process life.
        handle.KeepLoaded();
        return true;
    }();
    (void)k_Attempted;
    const Loaded& s = State();
    if (!s.m_Error.empty())
    {
        error = s.m_Error;
        return nullptr;
    }
    return &s.m_Api;
}

auto LibclangPath() -> std::filesystem::path
{
    return ConfiguredPath();
}
} // namespace Agni::BindC
