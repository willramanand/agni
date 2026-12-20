#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "platform/ProcessTuning.hpp"
#include "platform/Subprocess.hpp"
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>    // IWYU pragma: keep
#include <share.h> // IWYU pragma: keep
#include <sys/stat.h>

#include <bit>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef _WIN32
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- POSIX standard external environ.
extern char** environ;
#endif

namespace Agni
{
namespace
{
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
auto Temporary() -> std::expected<File, std::string>
{
#ifdef _WIN32
    FILE* rawFile = nullptr;
    if (::tmpfile_s(&rawFile) || !rawFile)
    {
        return std::unexpected("cannot create a temporary tool-output stream");
    }
    return File(rawFile, &std::fclose);
#else
    File file(std::tmpfile(), &std::fclose);
    if (!file)
    {
        return std::unexpected("cannot create a temporary tool-output stream");
    }
    const int k_Fd = fileno(file.get());
    if (k_Fd >= 0)
    {
        const int k_Flags = ::fcntl(k_Fd, F_GETFD);
        if (k_Flags >= 0)
        {
            const auto k_NextFlags = static_cast<unsigned>(k_Flags) | static_cast<unsigned>(FD_CLOEXEC);
            (void)::fcntl(k_Fd, F_SETFD, static_cast<int>(k_NextFlags));
        }
    }
    return file;
#endif
}
// Windows: a watched capture is a named delete-on-close file, so the watch can
// open its own descriptor (its own read position) on it; a tmpfile stream
// cannot be reopened. POSIX: the watch reads the tmpfile with pread, so any
// capture works.
// NOLINTNEXTLINE(misc-const-correctness) -- Out-parameter populated on Windows; unused on POSIX.
auto WatchedTemporary(std::wstring& path) -> std::expected<File, std::string>
{
#ifdef _WIN32
    for (int attempt = 0; attempt < 16; ++attempt)
    {
        std::array<wchar_t, L_tmpnam_s> name{};
        if (_wtmpnam_s(name.data(), name.size()))
        {
            break;
        }
        int fd = -1;
        if (_wsopen_s(&fd, name.data(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_TEMPORARY | _O_NOINHERIT,
                      _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0)
        {
            continue; // the name was taken meanwhile
        }
        FILE* file = _fdopen(fd, "w+b");
        if (!file)
        {
            _close(fd);
            break;
        }
        path = name.data();
        return File(file, &std::fclose);
    }
    return std::unexpected("cannot create a temporary tool-output stream");
#else
    (void)path;
    return Temporary();
#endif
}
auto Descriptor(FILE* file) -> int
{
#ifdef _WIN32
    return _fileno(file);
#else
    return fileno(file);
#endif
}
auto TimeoutText(unsigned timeoutMs) -> std::string
{
    return timeoutMs >= 1000 && timeoutMs % 1000 == 0 ? std::to_string(timeoutMs / 1000) + " s"
                                                      : std::to_string(timeoutMs) + " ms";
}
auto Contents(FILE* file, size_t limit, bool& truncated, bool tail) -> std::expected<std::string, std::string>
{
    bool skipped = false;
    if (tail)
    {
        // Start `limit` bytes before the end (the whole stream when it fits).
        if (std::fseek(file, 0, SEEK_END) != 0)
        {
            return std::unexpected("cannot seek captured tool output");
        }
        const long k_Size = std::ftell(file);
        if (k_Size < 0)
        {
            return std::unexpected("cannot size captured tool output");
        }
        const auto k_Length = static_cast<size_t>(k_Size);
        const size_t k_Skip = k_Length > limit ? k_Length - limit : 0;
        skipped = k_Skip > 0;
        truncated = truncated || skipped;
        // H1.6b: one byte before the cut too, so a cut exactly at a line start
        // keeps that line.
        if (std::fseek(file, static_cast<long>(skipped ? k_Skip - 1 : 0), SEEK_SET) != 0)
        {
            return std::unexpected("cannot seek captured tool output");
        }
    }
    else if (std::fseek(file, 0, SEEK_SET) != 0)
    {
        return std::unexpected("cannot seek captured tool output");
    }
    std::array<char, 4096> buffer{};
    std::string result;
    const size_t k_ReadLimit = skipped ? limit + 1 : limit;
    while (!std::feof(file) && !std::ferror(file))
    {
        const auto k_Count = std::fread(buffer.data(), 1, buffer.size(), file);
        const auto k_Available = k_ReadLimit - result.size();
        result.append(buffer.data(), std::min(k_Count, k_Available));
        if (k_Count > k_Available)
        {
            truncated = true;
            break;
        }
        if (k_Count == 0)
        {
            break;
        }
    }
    if (std::ferror(file))
    {
        return std::unexpected("cannot read captured tool output");
    }
    if (tail && skipped)
    {
        // The cut may land mid-line or mid UTF-8 sequence: start at the next line,
        // or, with no line break in the tail, at the next UTF-8 lead byte, so the
        // kept text stays valid. result[0] is the byte before the cut (not part of
        // the kept tail).
        const auto k_Line = result.find('\n');
        size_t start = k_Line == std::string::npos ? 1 : k_Line + 1;
        if (k_Line == std::string::npos)
        {
            while (start < result.size() &&
                   (static_cast<unsigned>(static_cast<unsigned char>(result[start])) & 0xC0U) == 0x80U)
            {
                ++start;
            }
        }
        result.erase(0, start);
    }
    return result;
}
// Reads what the child appends to a capture file while it runs, through its own
// file position (Windows: its own descriptor on the named file; POSIX: pread),
// so the child's shared write position never moves.
class CaptureReader
{
    int m_Fd = -1;
#ifdef _WIN32
    bool m_Owned = false;
#else
    off_t m_Offset = 0;
#endif

public:
    CaptureReader(int descriptor, const std::wstring& path)
    {
#ifdef _WIN32
        (void)descriptor;
        // _O_TEMPORARY = the delete share the writer's delete-on-close handle
        // requires.
        m_Owned =
            _wsopen_s(&m_Fd, path.c_str(), _O_RDONLY | _O_BINARY | _O_TEMPORARY | _O_NOINHERIT, _SH_DENYNO, 0) == 0;
        if (!m_Owned)
        {
            m_Fd = -1;
        }
#else
        (void)path;
        m_Fd = descriptor;
#endif
    }
    CaptureReader(const CaptureReader&) = delete;
    auto operator=(const CaptureReader&) -> CaptureReader& = delete;
    CaptureReader(CaptureReader&&) = delete;
    auto operator=(CaptureReader&&) -> CaptureReader& = delete;
    ~CaptureReader()
    {
#ifdef _WIN32
        if (m_Owned)
        {
            _close(m_Fd);
        }
#endif
    }
    // Everything appended since the last call, handed to `watch` in chunks.
    void Drain(const std::function<void(std::string_view)>& watch)
    {
        if (m_Fd < 0)
        {
            return;
        }
        std::array<char, 16384> buffer{};
        for (;;)
        {
#ifdef _WIN32
            const int k_Count = _read(m_Fd, buffer.data(), static_cast<unsigned>(buffer.size()));
#else
            const auto k_Count = ::pread(m_Fd, buffer.data(), buffer.size(), m_Offset);
#endif
            if (k_Count <= 0)
            {
                return;
            }
#ifndef _WIN32
            m_Offset += k_Count;
#endif
            watch(std::string_view(buffer.data(), static_cast<size_t>(k_Count)));
        }
    }
}; // The watch thread of one capture: drains the output file every 50 ms and
   // once more after
// the child exits (joined on every exit path, a launch failure included).
class CaptureWatch
{
    std::mutex m_Mutex;
    std::condition_variable m_Wake;
    bool m_Finished = false;
    std::thread m_Thread;

public:
    CaptureWatch(int descriptor, const std::wstring& path, const std::function<void(std::string_view)>& watch)
    {
        m_Thread = std::thread(
            [this, descriptor, &path, &watch]
            {
                CaptureReader reader(descriptor, path);
                std::unique_lock lock(m_Mutex);
                for (;;)
                {
                    const bool k_Last = m_Finished;
                    lock.unlock();
                    reader.Drain(watch);
                    lock.lock();
                    if (k_Last)
                    {
                        return;
                    }
                    m_Wake.wait_for(lock, std::chrono::milliseconds(50));
                }
            });
    }
    CaptureWatch(const CaptureWatch&) = delete;
    auto operator=(const CaptureWatch&) -> CaptureWatch& = delete;
    CaptureWatch(CaptureWatch&&) = delete;
    auto operator=(CaptureWatch&&) -> CaptureWatch& = delete;
    ~CaptureWatch()
    {
        {
            const std::lock_guard k_Lock(m_Mutex);
            m_Finished = true;
        }
        m_Wake.notify_all();
        m_Thread.join();
    }
};
#ifdef _WIN32
struct HandleGuard
{
    HANDLE m_Handle = nullptr;
    HandleGuard() = default;
    explicit HandleGuard(HANDLE value) : m_Handle(value)
    {
    }
    HandleGuard(const HandleGuard&) = delete;
    auto operator=(const HandleGuard&) -> HandleGuard& = delete;
    HandleGuard(HandleGuard&& other) noexcept : m_Handle(other.m_Handle)
    {
        other.m_Handle = nullptr;
    }
    auto operator=(HandleGuard&& other) noexcept -> HandleGuard&
    {
        if (this != &other)
        {
            if (m_Handle != nullptr && m_Handle != INVALID_HANDLE_VALUE)
            {
                CloseHandle(m_Handle);
            }
            m_Handle = other.m_Handle;
            other.m_Handle = nullptr;
        }
        return *this;
    }
    ~HandleGuard()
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
struct AttrListGuard
{
    LPPROC_THREAD_ATTRIBUTE_LIST m_List = nullptr;
    explicit AttrListGuard(LPPROC_THREAD_ATTRIBUTE_LIST value) : m_List(value)
    {
    }
    AttrListGuard(const AttrListGuard&) = delete;
    auto operator=(const AttrListGuard&) -> AttrListGuard& = delete;
    ~AttrListGuard()
    {
        if (m_List != nullptr)
        {
            DeleteProcThreadAttributeList(m_List);
        }
    }
};
auto Utf8ToWide(std::string_view text) -> std::expected<std::wstring, std::string>
{
    if (text.empty())
    {
        return std::wstring{};
    }
    const int k_Needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (k_Needed <= 0)
    {
        return std::unexpected("invalid UTF-8 tool argument");
    }
    std::wstring out(static_cast<size_t>(k_Needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), k_Needed);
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
auto InheritableFileHandle(FILE* file) -> std::expected<HandleGuard, std::string>
{
    const intptr_t k_Osf = _get_osfhandle(Descriptor(file));
    static_assert(sizeof(HANDLE) == sizeof(intptr_t));
    auto* const k_Source = std::bit_cast<HANDLE>(k_Osf);
    if (k_Osf == -1 || k_Source == INVALID_HANDLE_VALUE)
    {
        return std::unexpected("cannot obtain tool stream handle");
    }
    HANDLE dup = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), k_Source, GetCurrentProcess(), &dup, 0, TRUE, DUPLICATE_SAME_ACCESS))
    {
        return std::unexpected("cannot duplicate tool stream handle");
    }
    return HandleGuard(dup);
}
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
auto BuildWindowsEnvironment(const std::vector<std::string>* unsetEnvironment,
                             const std::vector<std::pair<std::string, std::string>>* setEnvironment)
    -> std::expected<std::wstring, std::string>
{
    std::vector<std::wstring> dropKeys{L"AGNI_REGISTRY_TOKEN", L"CRUX_REGISTRY_TOKEN"};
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
        if (!k_Value.empty())
        {
            std::wstring entry;
            entry.reserve(k_Name.size() + 1 + k_Value.size());
            entry = k_Name;
            entry.push_back(L'=');
            entry += k_Value;
            entries.push_back(std::move(entry));
        }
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
    std::vector<std::string> dropKeys{"AGNI_REGISTRY_TOKEN", "CRUX_REGISTRY_TOKEN"};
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
#endif
auto SpawnMutex() -> std::mutex&
{
    static std::mutex mu;
    return mu;
}
#ifdef _WIN32
auto RestrictLinkerCpus(HANDLE child, size_t budget) -> bool
{
    DWORD_PTR parentMask = 0;
    DWORD_PTR childMask = 0;
    DWORD_PTR systemMask = 0;
    if (GetActiveProcessorGroupCount() != 1 || !GetProcessAffinityMask(GetCurrentProcess(), &parentMask, &systemMask) ||
        !GetProcessAffinityMask(child, &childMask, &systemMask))
    {
        return false;
    }
    auto allowed = childMask & parentMask;
    while (static_cast<size_t>(std::popcount(allowed)) > budget)
    {
        allowed ^= std::bit_floor(allowed);
    }
    return allowed != 0 && (allowed == childMask || SetProcessAffinityMask(child, allowed));
}
#endif
auto CaptureImpl(const std::vector<std::string>& arguments, size_t limit, bool tail, unsigned timeoutMs,
                 const std::string* input, const std::vector<std::string>* unsetEnvironment,
                 const std::vector<std::pair<std::string, std::string>>* setEnvironment,
                 const std::function<void(std::string_view)>* watch, bool tunePriority, bool userProgram,
                 [[maybe_unused]] size_t cpuBudget) -> std::expected<ProcessOutput, std::string>
{
#if defined(_WIN32)
    (void)userProgram; // a child's priority class follows the process, not the
                       // thread
#endif
    if (arguments.empty())
    {
        return std::unexpected("cannot launch empty command");
    }
    std::wstring watchedPath; // Windows: the watched stdout capture's name
    auto output = watch ? WatchedTemporary(watchedPath) : Temporary();
    if (!output)
    {
        return std::unexpected(output.error());
    }
    auto error = Temporary();
    if (!error)
    {
        return std::unexpected(error.error());
    }
    File source(nullptr, &std::fclose);
    if (input)
    {
        auto tempSource = Temporary();
        if (!tempSource)
        {
            return std::unexpected(tempSource.error());
        }
        source = std::move(*tempSource);
        if (std::fwrite(input->data(), 1, input->size(), source.get()) != input->size() ||
            std::fflush(source.get()) != 0 || std::fseek(source.get(), 0, SEEK_SET) != 0)
        {
            return std::unexpected("cannot prepare tool input");
        }
    }
    const bool k_UseCustomEnv = true;
    (void)unsetEnvironment;
    (void)setEnvironment;
    int status = 0;
#ifdef _WIN32
    HandleGuard childProcess;
    {
        auto hOut = InheritableFileHandle(output->get());
        if (!hOut)
        {
            return std::unexpected(hOut.error());
        }
        auto hErr = InheritableFileHandle(error->get());
        if (!hErr)
        {
            return std::unexpected(hErr.error());
        }
        HandleGuard hIn;
        if (source)
        {
            auto dupIn = InheritableFileHandle(source.get());
            if (!dupIn)
            {
                return std::unexpected(dupIn.error());
            }
            hIn = std::move(*dupIn);
        }
        else
        {
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;
            HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
            if (nul == INVALID_HANDLE_VALUE)
            {
                return std::unexpected("cannot open NUL for child input");
            }
            hIn = HandleGuard(nul);
        }
        std::array<HANDLE, 3> handles{hIn.Get(), hOut->Get(), hErr->Get()};
        SIZE_T attrSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
        std::vector<std::uint8_t> attrBuffer(attrSize);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
        if (!InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize))
        {
            return std::unexpected("cannot initialize process attribute list");
        }
        const AttrListGuard k_AttrGuard(attrList);
        if (!UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       static_cast<void*>(handles.data()), handles.size() * sizeof(HANDLE), nullptr,
                                       nullptr))
        {
            return std::unexpected("cannot configure inherited handles");
        }
        auto wideCmd = Utf8ToWide(QuoteWindowsCommand(arguments));
        if (!wideCmd)
        {
            return std::unexpected(wideCmd.error());
        }
        std::wstring envBlock;
        if (k_UseCustomEnv)
        {
            auto builtEnv = BuildWindowsEnvironment(unsetEnvironment, setEnvironment);
            if (!builtEnv)
            {
                return std::unexpected(builtEnv.error());
            }
            envBlock = std::move(*builtEnv);
        }
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = hIn.Get();
        si.StartupInfo.hStdOutput = hOut->Get();
        si.StartupInfo.hStdError = hErr->Get();
        si.lpAttributeList = attrList;
        PROCESS_INFORMATION pi{};
        BOOL launched = FALSE;
        {
            const std::lock_guard<std::mutex> k_Lock(SpawnMutex());
            const DWORD k_Flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW |
                                  (k_UseCustomEnv ? CREATE_UNICODE_ENVIRONMENT : 0) |
                                  (tunePriority ? CREATE_SUSPENDED : 0);
            launched = CreateProcessW(nullptr, wideCmd->data(), nullptr, nullptr, TRUE, k_Flags,
                                      k_UseCustomEnv ? static_cast<void*>(envBlock.data()) : nullptr, nullptr,
                                      &si.StartupInfo, &pi);
        }
        if (!launched)
        {
            return std::unexpected("cannot launch " + arguments[0]);
        }
        const HandleGuard k_ChildThread(pi.hThread);
        childProcess = HandleGuard(pi.hProcess);
        if (tunePriority)
        {
            TuneChild(childProcess.Get());
            if (cpuBudget && !RestrictLinkerCpus(childProcess.Get(), cpuBudget))
            {
                TerminateProcess(childProcess.Get(), 1);
                WaitForSingleObject(childProcess.Get(), INFINITE);
                return ProcessOutput{1, {}, "cannot apply the Windows linker CPU budget\n"};
            }
            if (ResumeThread(k_ChildThread.Get()) == static_cast<DWORD>(-1))
            {
                TerminateProcess(childProcess.Get(), 1);
                WaitForSingleObject(childProcess.Get(), INFINITE);
                return std::unexpected("cannot resume " + arguments[0]);
            }
        }
    }
    {
        std::optional<CaptureWatch> watching;
        if (watch)
        {
            watching.emplace(Descriptor(output->get()), watchedPath, *watch);
        }
        const DWORD k_WaitLimit = timeoutMs == 0 ? INFINITE : static_cast<DWORD>(timeoutMs);
        const bool k_Late = WaitForSingleObject(childProcess.Get(), k_WaitLimit) != WAIT_OBJECT_0;
        DWORD code = 0;
        if (k_Late)
        {
            TerminateProcess(childProcess.Get(), 1);
            WaitForSingleObject(childProcess.Get(), INFINITE);
            return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
        }
        GetExitCodeProcess(childProcess.Get(), &code);
        status = static_cast<int>(code);
    }
#else
    std::vector<std::string> mutableArgs(arguments.begin(), arguments.end());
    std::vector<char*> argv;
    argv.reserve(mutableArgs.size() + 1);
    for (auto& arg : mutableArgs)
    {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    std::vector<std::string> envEntries;
    std::vector<char*> envp;
    if (k_UseCustomEnv)
    {
        envEntries = BuildPosixEnvironment(unsetEnvironment, setEnvironment);
        envp.reserve(envEntries.size() + 1);
        for (auto& entry : envEntries)
        {
            envp.push_back(entry.data());
        }
        envp.push_back(nullptr);
    }
    const int k_OutFd = Descriptor(output->get());
    const int k_ErrFd = Descriptor(error->get());
    const int k_InFd = source ? Descriptor(source.get()) : -1;
    std::fflush(output->get());
    std::fflush(error->get());
    if (source)
    {
        std::fflush(source.get());
    }
    pid_t pid = -1;
    const auto k_Spawn = [&]
    {
        const std::lock_guard<std::mutex> k_Lock(SpawnMutex());
        pid = fork();
        if (pid == 0)
        {
            if (k_InFd >= 0 && dup2(k_InFd, 0) < 0)
            {
                _exit(127);
            }
            if (dup2(k_OutFd, 1) < 0 || dup2(k_ErrFd, 2) < 0)
            {
                _exit(127);
            }
            if (tunePriority)
            {
                TuneChild(nullptr);
            }
            if (k_UseCustomEnv)
            {
                execve(argv[0], argv.data(), envp.data());
            }
            else
            {
                execv(argv[0], argv.data());
            }
            _exit(127);
        }
    };
    if (userProgram && !tunePriority)
    {
        RunAtProcessPriority(k_Spawn); // not the lowered nice of a pool worker thread
    }
    else
    {
        k_Spawn(); // toolchain child: inherits this thread's (possibly lowered) nice
    }
    if (pid < 0)
    {
        return std::unexpected("fork failed");
    }
    {
        std::optional<CaptureWatch> watching;
        if (watch)
        {
            watching.emplace(k_OutFd, watchedPath, *watch);
        }
        int waitStatus = 0;
        if (timeoutMs != 0)
        {
            const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            for (;;)
            {
                const auto k_Done = waitpid(pid, &waitStatus, WNOHANG);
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
                    waitpid(pid, &waitStatus, 0);
                    return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        else if (waitpid(pid, &waitStatus, 0) < 0)
        {
            return std::unexpected("waitpid failed");
        }
        status = WIFEXITED(waitStatus) ? WEXITSTATUS(waitStatus) : 128 + WTERMSIG(waitStatus);
    }
#endif
    ProcessOutput result{status, {}, {}};
    auto out = Contents(output->get(), limit, result.m_Truncated, tail);
    if (!out)
    {
        return std::unexpected(out.error());
    }
    auto err = Contents(error->get(), limit, result.m_Truncated, tail);
    if (!err)
    {
        return std::unexpected(err.error());
    }
    result.m_Out = std::move(*out);
    result.m_Err = std::move(*err);
    return result;
}
} // namespace

auto TryCaptureProcess(const std::vector<std::string>& arguments, size_t limit, bool tail, unsigned timeoutMs,
                       const std::string* input, const std::vector<std::string>* unsetEnvironment,
                       const std::vector<std::pair<std::string, std::string>>* setEnvironment,
                       const std::function<void(std::string_view)>* watch, bool tunePriority, bool userProgram)
    -> std::expected<ProcessOutput, std::string>
{
    return CaptureImpl(arguments, limit, tail, timeoutMs, input, unsetEnvironment, setEnvironment, watch, tunePriority,
                       userProgram, 0);
}

auto TryCaptureLinker(const std::vector<std::string>& arguments, size_t cpuBudget)
    -> std::expected<ProcessOutput, std::string>
{
    return CaptureImpl(arguments, SIZE_MAX, false, 0, nullptr, nullptr, nullptr, nullptr, true, false, cpuBudget);
}
} // namespace Agni
