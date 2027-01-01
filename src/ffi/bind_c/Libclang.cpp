#include "ffi/bind_c/Libclang.hpp"

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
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

struct ProcessBinding
{
    std::mutex m_Mutex;
    bool m_Bound = false;
    std::filesystem::path m_LoadedPath;
    std::optional<FileIdentity> m_LoadedIdentity;
    LibClang m_Api;
    std::string m_Error;
};

auto Binding() -> ProcessBinding&
{
    static ProcessBinding binding;
    return binding;
}

auto ConfiguredPath() -> std::filesystem::path
{
    return NativeTools::Library(true);
}

auto CanonicalizeLibclang(const std::filesystem::path& library, std::filesystem::path& outCanon,
                          std::optional<FileIdentity>& outId) -> std::string
{
    if (library.empty())
    {
        return "libclang is not configured (no libclang found at build time; set "
               "AGNI_LIBCLANG to its absolute path)";
    }
    if (!library.is_absolute())
    {
        return "AGNI_LIBCLANG must be an absolute path";
    }
    std::error_code ec;
    outCanon = std::filesystem::canonical(library, ec);
    if (ec || outCanon.empty())
    {
        return "cannot load libclang " + library.string() + ": bad library identity (" +
               (ec ? ec.message() : std::string("unresolvable path")) + ")";
    }
    outId = GetFileIdentity(outCanon);
    if (!outId)
    {
        return "cannot load libclang " + outCanon.string() + ": bad library identity (cannot stat file)";
    }
    return "";
}

auto CheckCompatibleLocked(const ProcessBinding& binding, const std::filesystem::path& requestedPath) -> std::string
{
    if (!binding.m_Bound)
    {
        return "";
    }
    std::filesystem::path canonReq;
    std::optional<FileIdentity> reqId;
    if (const std::string k_Err = CanonicalizeLibclang(requestedPath, canonReq, reqId); !k_Err.empty())
    {
        return k_Err + " (process is bound to " + binding.m_LoadedPath.string() +
               "; process isolation / worker restart is required)";
    }
    const bool k_SamePath = (canonReq == binding.m_LoadedPath);
    const bool k_SameId = binding.m_LoadedIdentity && reqId && (*reqId == *binding.m_LoadedIdentity);
    if (k_SamePath && !k_SameId)
    {
        return "libclang identity changed at " + canonReq.string() +
               " (process isolation / worker restart is required)";
    }
    if (!k_SamePath && !k_SameId)
    {
        return "libclang mismatch: requested " + canonReq.string() + ", but this process is already bound to " +
               binding.m_LoadedPath.string() + " (process isolation / worker restart is required)";
    }
    return "";
}

auto LoadLibclangPinned(const std::filesystem::path& canonLibrary, LibClang& api, bool& outPinned) -> std::string
{
    outPinned = false;
    std::string osError;
    ToolLibrary handle(canonLibrary, ToolLibrary::DialogMode::Suppress, osError);
    if (!handle)
    {
        return "cannot load libclang " + canonLibrary.string() + ": " + osError;
    }
    LibClang loaded;
    // X-macro arguments are member and C symbol names, not parenthesizable expressions.
    // NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_CLANG_FN(result, member, symbol, params)                                                                  \
    if (void* sym = handle.Find(#symbol))                                                                              \
    {                                                                                                                  \
        Bind(loaded.member, sym);                                                                                      \
    }                                                                                                                  \
    else                                                                                                               \
    {                                                                                                                  \
        api = LibClang{};                                                                                              \
        return "libclang " + canonLibrary.string() + " lacks " #symbol;                                                \
    }
#include "ffi/bind_c/libclang.inc"
#undef AGNI_CLANG_FN
    // libclang has always retained a successful OS load for process life.
    handle.KeepLoaded();
    outPinned = true;
    api = loaded;
    return "";
}
} // namespace

auto LibclangFor(const std::filesystem::path& library, std::string& error) -> const LibClang*
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    if (binding.m_Bound)
    {
        if (std::string mismatch = CheckCompatibleLocked(binding, library); !mismatch.empty())
        {
            error = std::move(mismatch);
            return nullptr;
        }
        if (!binding.m_Error.empty())
        {
            error = binding.m_Error;
            return nullptr;
        }
        return &binding.m_Api;
    }
    std::filesystem::path canonLibrary;
    std::optional<FileIdentity> fileId;
    if (std::string err = CanonicalizeLibclang(library, canonLibrary, fileId); !err.empty())
    {
        error = std::move(err);
        return nullptr;
    }
    LibClang loaded;
    bool pinned = false;
    std::string err = LoadLibclangPinned(canonLibrary, loaded, pinned);
    if (pinned)
    {
        binding.m_Bound = true;
        binding.m_LoadedPath = std::move(canonLibrary);
        binding.m_LoadedIdentity = fileId;
        binding.m_Api = err.empty() ? loaded : LibClang{};
        binding.m_Error = err;
    }
    if (!err.empty())
    {
        error = std::move(err);
        return nullptr;
    }
    return &binding.m_Api;
}

auto Libclang(std::string& error) -> const LibClang*
{
    const std::filesystem::path k_Library = ConfiguredPath();
    if (k_Library.empty())
    {
        if (const auto k_Chosen = TryEnvironmentValue("AGNI_LIBCLANG"); k_Chosen && *k_Chosen)
        {
            error = std::filesystem::path(**k_Chosen).is_absolute()
                        ? "cannot load libclang " + **k_Chosen + ": file not found"
                        : "AGNI_LIBCLANG must be an absolute path";
            return nullptr;
        }
    }
    return LibclangFor(k_Library, error);
}

auto IsLibclangProcessBound() -> bool
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    return binding.m_Bound;
}

auto LoadedLibclangPath() -> std::filesystem::path
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    return binding.m_LoadedPath;
}

auto CheckLibclangBindingCompatible(const std::filesystem::path& requestedPath) -> std::string
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    return CheckCompatibleLocked(binding, requestedPath);
}

auto LibclangPath() -> std::filesystem::path
{
    return ConfiguredPath();
}
} // namespace Agni::BindC
