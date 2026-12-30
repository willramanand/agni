#include "backend/llvm/LlvmApi.hpp"

#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>

#include "NativeTools.hpp"
#include "platform/ToolState.hpp"
#include "support/ToolName.hpp"

namespace Agni
{
namespace
{
template <class Function>
void Bind(Function& slot, void* address)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): dynamic loader returns void* for C function ptr
    slot = reinterpret_cast<Function>(address);
}
struct Loaded
{
    LlvmApi m_Api;
    std::string m_Error;
};
auto Configured() -> const Loaded&
{
    static const Loaded k_Loaded = []
    {
        Loaded result;
        result.m_Error = LoadLlvmApi(NativeTools::Library(false), result.m_Api);
        return result;
    }();
    return k_Loaded;
}
} // namespace

auto LoadLlvmApi(const std::filesystem::path& library, LlvmApi& api) -> std::string
{
    const std::string shown = library.string();
    std::string osError;
    // Only an absolute path: a bare name would go through the loader search
    // (POSIX LD_LIBRARY_PATH / RUNPATH, Windows the application directory), a
    // relative one through the working directory, which may be an untrusted
    // checkout.
    if (!library.empty() && !library.is_absolute())
    {
        return "cannot load LLVM library " + shown + ": the path is not absolute (set AGNI_LLVM_LIBRARY)";
    }
    ToolLibrary handle(library, ToolLibrary::DialogMode::Inherit, osError);
    if (!handle)
    {
        return "cannot load LLVM library " + shown + ": " +
               (library.empty() ? "no LLVM library was configured (AGNI_LLVM_LIBRARY)" : osError);
    }
    LlvmApi loaded;
    void* versionPtr = handle.Find("LLVMGetVersion");
    if (!versionPtr)
    {
        api = LlvmApi{};
        return "LLVM library " + shown + " lacks LLVMGetVersion";
    }
    Bind(loaded.m_LlvmGetVersion, versionPtr);
    unsigned major = 0;
    unsigned minor = 0;
    unsigned patch = 0;
    loaded.m_LlvmGetVersion(&major, &minor, &patch);
    if (std::string versionError = CheckLlvmVersion(major, minor, patch); !versionError.empty())
    {
        // Keep the LLVM library loaded so teardown cannot crash in its destructors/TLS (FR-115).
        handle.KeepLoaded();
        api = LlvmApi{};
        return versionError;
    }
#define AGNI_LLVM_FN(member, symbol)                                                                                   \
    if (!loaded.member)                                                                                                \
    {                                                                                                                  \
        if (void* symbolPtr = handle.Find(#symbol))                                                                    \
        {                                                                                                              \
            Bind(loaded.member, symbolPtr);                                                                            \
        }                                                                                                              \
        else                                                                                                           \
        {                                                                                                              \
            handle.KeepLoaded();                                                                                       \
            api = LlvmApi{};                                                                                           \
            return "LLVM library " + shown + " lacks " #symbol;                                                        \
        }                                                                                                              \
    }
#define AGNI_LLVM_INIT(member, symbol) AGNI_LLVM_FN(member, symbol)
#include "backend/llvm/llvm_api.inc"
    handle.KeepLoaded();
    api = loaded;
    return "";
}

auto CheckLlvmVersion(unsigned major, unsigned minor, unsigned patch) -> std::string
{
    if (major == 23)
    {
        return "";
    }
    return "LLVM library is " + std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch) +
           ", " + std::string(k_ToolName) + " needs 23.x";
}

auto TryGetLlvmApi() -> std::expected<const LlvmApi*, std::string>
{
    const Loaded& loaded = Configured();
    if (!loaded.m_Error.empty())
    {
        return std::unexpected(loaded.m_Error);
    }
    return &loaded.m_Api;
}

auto GetLlvmApi() -> const LlvmApi&
{
    const Loaded& loaded = Configured();
    if (!loaded.m_Error.empty())
    {
        std::fprintf(stderr, "error: %s\n", loaded.m_Error.c_str());
        std::abort();
    }
    return loaded.m_Api;
}

} // namespace Agni
