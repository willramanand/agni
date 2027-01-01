#include "backend/llvm/LlvmApi.hpp"

#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>

#include "NativeTools.hpp"
#include "platform/Files.hpp"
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

struct ProcessBinding
{
    std::mutex m_Mutex;
    bool m_Bound = false;
    std::filesystem::path m_LoadedPath;
    std::optional<FileIdentity> m_LoadedIdentity;
    LlvmApi m_Api;
    std::string m_Error;
};

auto Binding() -> ProcessBinding&
{
    static ProcessBinding s_Binding;
    return s_Binding;
}

auto CanonicalizeLibrary(const std::filesystem::path& library, std::filesystem::path& outCanon,
                         std::optional<FileIdentity>& outId) -> std::string
{
    const std::string k_Shown = library.string();
    if (library.empty())
    {
        return "cannot load LLVM library " + k_Shown + ": no LLVM library was configured (AGNI_LLVM_LIBRARY)";
    }
    // Only an absolute path: a bare name would go through the loader search
    // (POSIX LD_LIBRARY_PATH / RUNPATH, Windows the application directory), a
    // relative one through the working directory, which may be an untrusted
    // checkout.
    if (!library.is_absolute())
    {
        return "cannot load LLVM library " + k_Shown + ": the path is not absolute (set AGNI_LLVM_LIBRARY)";
    }
    std::error_code ec;
    outCanon = std::filesystem::canonical(library, ec);
    if (ec || outCanon.empty())
    {
        return "cannot load LLVM library " + k_Shown + ": bad library identity (" +
               (ec ? ec.message() : std::string("unresolvable path")) + ")";
    }
    outId = GetFileIdentity(outCanon);
    if (!outId)
    {
        return "cannot load LLVM library " + outCanon.string() + ": bad library identity (cannot stat file)";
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
    if (std::string err = CanonicalizeLibrary(requestedPath, canonReq, reqId); !err.empty())
    {
        return err + " (process is bound to " + binding.m_LoadedPath.string() +
               "; process isolation / worker restart is required)";
    }
    const bool k_SamePath = (canonReq == binding.m_LoadedPath);
    const bool k_SameId = binding.m_LoadedIdentity && reqId && (*reqId == *binding.m_LoadedIdentity);
    if (k_SamePath && !k_SameId)
    {
        return "LLVM library identity changed at " + canonReq.string() +
               " (process isolation / worker restart is required)";
    }
    if (!k_SamePath && !k_SameId)
    {
        return "LLVM library mismatch: requested " + canonReq.string() + ", but this process is already bound to " +
               binding.m_LoadedPath.string() + " (process isolation / worker restart is required)";
    }
    return "";
}

auto LoadLlvmApiPinned(const std::filesystem::path& canonLibrary, LlvmApi& api, bool& outPinned) -> std::string
{
    outPinned = false;
    const std::string k_Shown = canonLibrary.string();
    std::string osError;
    ToolLibrary handle(canonLibrary, ToolLibrary::DialogMode::Inherit, osError);
    if (!handle)
    {
        return "cannot load LLVM library " + k_Shown + ": " + osError;
    }
    LlvmApi loaded;
    void* versionPtr = handle.Find("LLVMGetVersion");
    if (!versionPtr)
    {
        api = LlvmApi{};
        return "LLVM library " + k_Shown + " lacks LLVMGetVersion";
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
        outPinned = true;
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
            outPinned = true;                                                                                          \
            api = LlvmApi{};                                                                                           \
            return "LLVM library " + k_Shown + " lacks " #symbol;                                                      \
        }                                                                                                              \
    }
#define AGNI_LLVM_INIT(member, symbol) AGNI_LLVM_FN(member, symbol)
#include "backend/llvm/llvm_api.inc"
    handle.KeepLoaded();
    outPinned = true;
    api = loaded;
    return "";
}
} // namespace

auto LoadLlvmApi(const std::filesystem::path& library, LlvmApi& api) -> std::string
{
    std::filesystem::path canonLibrary;
    std::optional<FileIdentity> fileId;
    if (std::string err = CanonicalizeLibrary(library, canonLibrary, fileId); !err.empty())
    {
        api = LlvmApi{};
        return err;
    }
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    if (binding.m_Bound)
    {
        if (std::string mismatch = CheckCompatibleLocked(binding, canonLibrary); !mismatch.empty())
        {
            api = LlvmApi{};
            return mismatch;
        }
        if (!binding.m_Error.empty())
        {
            api = LlvmApi{};
            return binding.m_Error;
        }
        api = binding.m_Api;
        return "";
    }
    bool pinned = false;
    std::string err = LoadLlvmApiPinned(canonLibrary, api, pinned);
    if (pinned)
    {
        binding.m_Bound = true;
        binding.m_LoadedPath = canonLibrary;
        binding.m_LoadedIdentity = fileId;
        binding.m_Api = err.empty() ? api : LlvmApi{};
        binding.m_Error = err;
    }
    return err;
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

auto IsLlvmProcessBound() -> bool
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    return binding.m_Bound;
}

auto LoadedLlvmLibraryPath() -> std::filesystem::path
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    return binding.m_LoadedPath;
}

auto CheckLlvmBindingCompatible(const std::filesystem::path& requestedPath) -> std::string
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    return CheckCompatibleLocked(binding, requestedPath);
}

auto TryGetLlvmApiFor(const std::filesystem::path& resolvedPath) -> std::expected<const LlvmApi*, std::string>
{
    ProcessBinding& binding = Binding();
    const std::lock_guard<std::mutex> k_Lock(binding.m_Mutex);
    if (binding.m_Bound)
    {
        if (std::string mismatch = CheckCompatibleLocked(binding, resolvedPath); !mismatch.empty())
        {
            return std::unexpected(mismatch);
        }
        if (!binding.m_Error.empty())
        {
            return std::unexpected(binding.m_Error);
        }
        return &binding.m_Api;
    }
    std::filesystem::path canonLibrary;
    std::optional<FileIdentity> fileId;
    if (std::string err = CanonicalizeLibrary(resolvedPath, canonLibrary, fileId); !err.empty())
    {
        return std::unexpected(err);
    }
    LlvmApi loadedApi;
    bool pinned = false;
    std::string err = LoadLlvmApiPinned(canonLibrary, loadedApi, pinned);
    if (pinned)
    {
        binding.m_Bound = true;
        binding.m_LoadedPath = canonLibrary;
        binding.m_LoadedIdentity = fileId;
        binding.m_Api = err.empty() ? loadedApi : LlvmApi{};
        binding.m_Error = err;
    }
    if (!err.empty())
    {
        return std::unexpected(err);
    }
    return &binding.m_Api;
}

auto TryGetLlvmApi() -> std::expected<const LlvmApi*, std::string>
{
    return TryGetLlvmApiFor(NativeTools::Library(false));
}

auto GetLlvmApi() -> const LlvmApi&
{
    const auto k_Api = TryGetLlvmApi();
    if (!k_Api)
    {
        std::fprintf(stderr, "error: %s\n", k_Api.error().c_str());
        std::abort();
    }
    return **k_Api;
}

} // namespace Agni
