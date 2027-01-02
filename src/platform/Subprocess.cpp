#include "platform/Subprocess.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "platform/ProcessTuning.hpp"

#ifdef _WIN32
#include <cwchar>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- POSIX standard external environ.
extern char** environ;
#endif

namespace Agni
{

namespace
{
// The timeout warning: whole seconds as "N s", anything else in milliseconds
// (500 ms is not "0 s", 1500 ms is not "1 s").
auto TimeoutText(unsigned timeoutMs) -> std::string
{
    return timeoutMs >= 1000 && timeoutMs % 1000 == 0 ? std::to_string(timeoutMs / 1000) + " s"
                                                      : std::to_string(timeoutMs) + " ms";
}
#ifdef _WIN32
struct ProcessHandleGuard
{
    HANDLE m_Handle = nullptr;
    ProcessHandleGuard() = default;
    explicit ProcessHandleGuard(HANDLE value) : m_Handle(value)
    {
    }
    ProcessHandleGuard(const ProcessHandleGuard&) = delete;
    auto operator=(const ProcessHandleGuard&) -> ProcessHandleGuard& = delete;
    ProcessHandleGuard(ProcessHandleGuard&&) = delete;
    auto operator=(ProcessHandleGuard&&) -> ProcessHandleGuard& = delete;
    ~ProcessHandleGuard()
    {
        if (m_Handle != nullptr && m_Handle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(m_Handle);
        }
    }
    [[nodiscard]]
    auto Get() const -> HANDLE
    {
        return m_Handle;
    }
};
auto WideEnvKey(const std::wstring& entry) -> std::wstring
{
    if (entry.empty())
    {
        return {};
    }
    const size_t k_Eq = entry.find(L'=', entry[0] == L'=' ? 1U : 0U);
    return k_Eq == std::wstring::npos ? entry : entry.substr(0, k_Eq);
}
auto WideIeq(const std::wstring& a, const std::wstring& b) -> bool
{
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
           CSTR_EQUAL;
}
#endif
} // namespace

namespace Detail
{
auto SpawnMutex() -> std::mutex&
{
    static std::mutex mu;
    return mu;
}
#ifdef _WIN32
auto Utf8ToWide(std::string_view text) -> std::expected<std::wstring, std::string>
{
    if (text.empty())
    {
        return std::wstring{};
    }
    const int k_Needed =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (k_Needed <= 0)
    {
        return std::unexpected("invalid UTF-8 tool argument");
    }
    std::wstring out(static_cast<size_t>(k_Needed), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), out.data(),
                        k_Needed);
    return out;
}
auto QuoteWindowsCommand(const std::vector<std::string>& arguments) -> std::string
{
    std::string command;
    for (size_t i = 0; i < arguments.size(); ++i)
    {
        if (i > 0)
        {
            command += ' ';
        }
        command += '"';
        size_t slashes = 0;
        for (const char k_C : arguments[i])
        {
            if (k_C == '\\')
            {
                ++slashes;
                continue;
            }
            command.append(slashes * (k_C == '"' ? 2U : 1U), '\\');
            slashes = 0;
            if (k_C == '"')
            {
                command += '\\';
            }
            command += k_C;
        }
        command.append(slashes * 2U, '\\');
        command += '"';
    }
    return command;
}
auto BuildWindowsEnvironment(const std::vector<std::string>* unsetEnvironment,
                             const std::vector<std::pair<std::string, std::string>>* setEnvironment)
    -> std::expected<std::wstring, std::string>
{
    std::vector<std::wstring> dropKeys{L"AGNI_REGISTRY_TOKEN"};
    if (unsetEnvironment)
    {
        for (const auto& name : *unsetEnvironment)
        {
            auto wide = Utf8ToWide(name);
            if (!wide)
            {
                return std::unexpected(wide.error());
            }
            dropKeys.push_back(std::move(*wide));
        }
    }
    std::vector<std::pair<std::wstring, std::wstring>> updates;
    if (setEnvironment)
    {
        for (const auto& [k_Name, k_Value] : *setEnvironment)
        {
            auto wname = Utf8ToWide(k_Name);
            if (!wname)
            {
                return std::unexpected(wname.error());
            }
            auto wvalue = Utf8ToWide(k_Value);
            if (!wvalue)
            {
                return std::unexpected(wvalue.error());
            }
            dropKeys.push_back(*wname);
            const auto k_It = std::find_if(updates.begin(), updates.end(),
                                           [&](const auto& existing)
                                           {
                                               return WideIeq(existing.first, *wname);
                                           });
            if (k_It != updates.end())
            {
                k_It->second = std::move(*wvalue);
            }
            else
            {
                updates.emplace_back(std::move(*wname), std::move(*wvalue));
            }
        }
    }
    struct EnvStringsGuard
    {
        LPWCH m_Ptr = nullptr;
        ~EnvStringsGuard()
        {
            if (m_Ptr)
            {
                FreeEnvironmentStringsW(m_Ptr);
            }
        }
    };
    const EnvStringsGuard k_Raw{GetEnvironmentStringsW()};
    if (!k_Raw.m_Ptr)
    {
        return std::unexpected("cannot read process environment");
    }
    std::vector<std::wstring> entries;
    for (const wchar_t* cursor = k_Raw.m_Ptr; *cursor != L'\0';)
    {
        const size_t k_Len = std::wcslen(cursor);
        std::wstring entry(cursor, k_Len);
        cursor += k_Len + 1;
        const auto k_Key = WideEnvKey(entry);
        const bool k_Dropped = std::any_of(dropKeys.begin(), dropKeys.end(),
                                           [&](const std::wstring& k)
                                           {
                                               return WideIeq(k_Key, k);
                                           });
        if (!k_Dropped)
        {
            entries.push_back(std::move(entry));
        }
    }
    for (const auto& [k_Name, k_Value] : updates)
    {
        std::wstring entry;
        entry.reserve(k_Name.size() + 1 + k_Value.size());
        entry = k_Name;
        entry.push_back(L'=');
        entry += k_Value;
        entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end(),
              [](const std::wstring& a, const std::wstring& b)
              {
                  const auto k_Ka = WideEnvKey(a);
                  const auto k_Kb = WideEnvKey(b);
                  return CompareStringOrdinal(k_Ka.data(), static_cast<int>(k_Ka.size()), k_Kb.data(),
                                              static_cast<int>(k_Kb.size()), TRUE) == CSTR_LESS_THAN;
              });
    std::wstring block;
    for (const auto& entry : entries)
    {
        block.append(entry);
        block.push_back(L'\0');
    }
    if (block.empty())
    {
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}
#else
auto BuildPosixEnvironment(const std::vector<std::string>* unsetEnvironment,
                           const std::vector<std::pair<std::string, std::string>>* setEnvironment)
    -> std::vector<std::string>
{
    std::vector<std::string> dropKeys{"AGNI_REGISTRY_TOKEN"};
    if (unsetEnvironment)
    {
        dropKeys.insert(dropKeys.end(), unsetEnvironment->begin(), unsetEnvironment->end());
    }
    std::vector<std::pair<std::string, std::string>> updates;
    if (setEnvironment)
    {
        for (const auto& [k_Name, k_Value] : *setEnvironment)
        {
            dropKeys.push_back(k_Name);
            bool replaced = false;
            for (auto& existing : updates)
            {
                if (existing.first == k_Name)
                {
                    existing.second = k_Value;
                    replaced = true;
                    break;
                }
            }
            if (!replaced)
            {
                updates.emplace_back(k_Name, k_Value);
            }
        }
    }
    std::vector<std::string> entries;
    for (const char* const* cursor = environ; cursor && *cursor; ++cursor)
    {
        const std::string_view k_Entry(*cursor);
        const auto k_Eq = k_Entry.find('=');
        const std::string_view k_Key = k_Eq == std::string_view::npos ? k_Entry : k_Entry.substr(0, k_Eq);
        const bool k_Dropped = std::any_of(dropKeys.begin(), dropKeys.end(),
                                           [&](const std::string& k)
                                           {
                                               return k == k_Key;
                                           });
        if (!k_Dropped)
        {
            entries.emplace_back(k_Entry);
        }
    }
    for (const auto& [k_Name, k_Value] : updates)
    {
        std::string entry;
        entry.reserve(k_Name.size() + 1 + k_Value.size());
        entry.append(k_Name);
        entry.push_back('=');
        entry.append(k_Value);
        entries.push_back(std::move(entry));
    }
    return entries;
}
auto ResolvePosixExecutable(std::string_view command, const std::vector<std::string>& envEntries) -> std::string
{
    if (command.empty() || command.find('/') != std::string_view::npos)
    {
        return std::string(command);
    }
    std::string_view pathValue;
    bool hasPath = false;
    for (const auto& entry : envEntries)
    {
        if (entry.starts_with("PATH="))
        {
            pathValue = std::string_view(entry).substr(5);
            hasPath = true;
            break;
        }
    }
    if (!hasPath || pathValue.empty())
    {
        return std::string(command);
    }
    size_t start = 0;
    for (;;)
    {
        const size_t k_Colon = pathValue.find(':', start);
        const std::string_view k_Dir =
            k_Colon == std::string_view::npos ? pathValue.substr(start) : pathValue.substr(start, k_Colon - start);
        std::string candidate = k_Dir.empty() ? std::string(".") : std::string(k_Dir);
        if (candidate.back() != '/')
        {
            candidate.push_back('/');
        }
        candidate.append(command);
        struct stat st{};
        if (::access(candidate.c_str(), X_OK) == 0 && ::stat(candidate.c_str(), &st) == 0 && !S_ISDIR(st.st_mode))
        {
            return candidate;
        }
        if (k_Colon == std::string_view::npos)
        {
            break;
        }
        start = k_Colon + 1;
    }
    return std::string(command);
}
#endif
} // namespace Detail

auto TryRunProcess(const std::vector<std::string>& arguments, unsigned timeoutMs, bool tool,
                   const std::vector<std::string>* unsetEnvironment) -> std::expected<int, std::string>
{
    if (arguments.empty())
    {
        return std::unexpected("cannot launch empty command");
    }
    // Direct argv invocation: source paths are never interpreted by a shell.
#ifdef _WIN32
    auto wideCmd = Detail::Utf8ToWide(Detail::QuoteWindowsCommand(arguments));
    if (!wideCmd)
    {
        return std::unexpected(wideCmd.error());
    }
    auto envBlock = Detail::BuildWindowsEnvironment(unsetEnvironment, nullptr);
    if (!envBlock)
    {
        return std::unexpected(envBlock.error());
    }
    std::wstring wideApp;
    const wchar_t* appNamePtr = nullptr;
    if (arguments[0].find('\\') != std::string::npos || arguments[0].find('/') != std::string::npos ||
        arguments[0].find(':') != std::string::npos)
    {
        auto maybeApp = Detail::Utf8ToWide(arguments[0]);
        if (!maybeApp)
        {
            return std::unexpected(maybeApp.error());
        }
        const DWORD k_Attrs = GetFileAttributesW(maybeApp->c_str());
        if (k_Attrs != INVALID_FILE_ATTRIBUTES && (k_Attrs & FILE_ATTRIBUTE_DIRECTORY) == 0U)
        {
            wideApp = std::move(*maybeApp);
            appNamePtr = wideApp.c_str();
        }
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    BOOL launched = FALSE;
    DWORD launchErr = 0;
    {
        const std::lock_guard<std::mutex> k_Lock(Detail::SpawnMutex());
        const DWORD k_Flags = CREATE_UNICODE_ENVIRONMENT | (tool ? CREATE_SUSPENDED : 0);
        launched = CreateProcessW(appNamePtr, wideCmd->data(), nullptr, nullptr, TRUE, k_Flags,
                                  static_cast<void*>(envBlock->data()), nullptr, &si, &pi);
        if (!launched)
        {
            launchErr = GetLastError();
        }
    }
    if (!launched)
    {
        return std::unexpected("cannot launch " + arguments[0] + " (win32 error " + std::to_string(launchErr) + ")");
    }
    const ProcessHandleGuard k_ChildThread(pi.hThread);
    const ProcessHandleGuard k_Child(pi.hProcess);
    if (tool)
    {
        // P2 a6: Windows infers EcoQoS per process; a child of a high-QoS build is
        // not exempt.
        TuneChild(k_Child.Get());
        if (ResumeThread(k_ChildThread.Get()) == static_cast<DWORD>(-1))
        {
            TerminateProcess(k_Child.Get(), 1);
            WaitForSingleObject(k_Child.Get(), INFINITE);
            return std::unexpected("cannot resume " + arguments[0]);
        }
    }
    // H1.6b (D524): bounded wait; a child past the deadline is terminated.
    const bool k_Late = WaitForSingleObject(k_Child.Get(), timeoutMs == 0 ? INFINITE : timeoutMs) != WAIT_OBJECT_0;
    DWORD code = 0;
    if (k_Late)
    {
        TerminateProcess(k_Child.Get(), 1);
        WaitForSingleObject(k_Child.Get(), INFINITE);
        return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
    }
    if (!GetExitCodeProcess(k_Child.Get(), &code))
    {
        return std::unexpected("cannot inspect exit status of " + arguments[0]);
    }
    return static_cast<int>(code);
#else
    std::vector<std::string> mutableArgs(arguments.begin(), arguments.end());
    std::vector<char*> posixArgv;
    posixArgv.reserve(mutableArgs.size() + 1);
    for (auto& arg : mutableArgs)
    {
        posixArgv.push_back(arg.data());
    }
    posixArgv.push_back(nullptr);
    std::vector<std::string> envEntries = Detail::BuildPosixEnvironment(unsetEnvironment, nullptr);
    std::vector<char*> envp;
    envp.reserve(envEntries.size() + 1);
    for (auto& entry : envEntries)
    {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);
    const std::string k_Executable = Detail::ResolvePosixExecutable(arguments[0], envEntries);
    pid_t pid = -1;
    {
        const std::lock_guard<std::mutex> k_Lock(Detail::SpawnMutex());
        pid = fork();
        if (pid == 0)
        {
            if (tool)
            {
                TuneChild(nullptr);
            }
            execve(k_Executable.c_str(), posixArgv.data(), envp.data());
            _exit(127);
        }
    }
    if (pid < 0)
    {
        return std::unexpected("fork failed");
    }
    int status = 0;
    if (timeoutMs != 0)
    {
        // H1.6b (D524): poll until the deadline, then SIGKILL + reap.
        const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;)
        {
            const auto k_Done = waitpid(pid, &status, WNOHANG);
            if (k_Done < 0)
            {
                return std::unexpected("waitpid failed");
            }
            if (k_Done == pid)
            {
                break;
            }
            if (std::chrono::steady_clock::now() >= k_Deadline)
            {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    if (waitpid(pid, &status, 0) < 0)
    {
        return std::unexpected("waitpid failed");
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

} // namespace Agni
