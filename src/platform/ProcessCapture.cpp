#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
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
#include <io.h> // IWYU pragma: keep

#include <bit>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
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

// Active bounded capture sink: retains at most `limit` bytes (or `limit + 1`
// in tail mode to preserve exact line-boundary and UTF-8 cut semantics) while
// allowing reader threads to drain pipes continuously with zero temp files.
class BoundedSink
{
    size_t m_Limit;
    bool m_Tail;
    bool m_Truncated = false;
    bool m_Overflowed = false;
    size_t m_Total = 0;
    size_t m_WritePos = 0;
    std::string m_Buffer;
    std::string m_Error;

    void GrowToFit(size_t targetSize, size_t maxCap)
    {
        if (targetSize <= m_Buffer.capacity())
        {
            return;
        }
        const size_t k_Doubled =
            m_Buffer.capacity() > maxCap / 2U ? maxCap : std::max<size_t>(m_Buffer.capacity() * 2U, 4096U);
        m_Buffer.reserve(std::min(maxCap, std::max(targetSize, k_Doubled)));
    }

public:
    BoundedSink(size_t limit, bool tail) : m_Limit(limit), m_Tail(tail)
    {
    }
    void Append(std::string_view chunk)
    {
        if (chunk.empty())
        {
            return;
        }
        if (m_Limit == SIZE_MAX)
        {
            m_Buffer.append(chunk);
            return;
        }
        if (m_Limit == 0)
        {
            m_Truncated = true;
            return;
        }
        if (!m_Tail)
        {
            const size_t k_Available = m_Limit - m_Buffer.size();
            if (chunk.size() > k_Available)
            {
                m_Truncated = true;
                GrowToFit(m_Limit, m_Limit);
                m_Buffer.append(chunk.substr(0, k_Available));
            }
            else
            {
                GrowToFit(m_Buffer.size() + chunk.size(), m_Limit);
                m_Buffer.append(chunk);
            }
            return;
        }
        // Tail mode: keep the last `m_Limit + 1` bytes so a cut exactly at a
        // line start still sees the preceding byte.
        const size_t k_Cap = m_Limit + 1;
        m_Total = chunk.size() > SIZE_MAX - m_Total ? SIZE_MAX : m_Total + chunk.size();
        if (m_Total > m_Limit)
        {
            m_Truncated = true;
        }
        if (chunk.size() >= k_Cap)
        {
            const size_t k_Start = chunk.size() - k_Cap;
            GrowToFit(k_Cap, k_Cap);
            m_Buffer.assign(chunk.substr(k_Start, k_Cap));
            m_WritePos = 0;
            m_Overflowed = m_Total > k_Cap;
            return;
        }
        if (!m_Overflowed && chunk.size() <= k_Cap - m_Buffer.size())
        {
            GrowToFit(m_Buffer.size() + chunk.size(), k_Cap);
            m_Buffer.append(chunk);
            if (m_Buffer.size() == k_Cap)
            {
                m_WritePos = 0;
            }
            return;
        }
        if (m_Buffer.size() < k_Cap)
        {
            const size_t k_Fill = k_Cap - m_Buffer.size();
            GrowToFit(k_Cap, k_Cap);
            m_Buffer.append(chunk.substr(0, k_Fill));
            chunk.remove_prefix(k_Fill);
            m_WritePos = 0;
        }
        m_Overflowed = true;
        const size_t k_First = std::min(chunk.size(), k_Cap - m_WritePos);
        m_Buffer.replace(m_WritePos, k_First, chunk.substr(0, k_First));
        m_WritePos = (m_WritePos + k_First) % k_Cap;
        if (k_First < chunk.size())
        {
            const size_t k_Rest = chunk.size() - k_First;
            m_Buffer.replace(0, k_Rest, chunk.substr(k_First, k_Rest));
            m_WritePos = k_Rest;
        }
    }
    void RecordError(std::string message)
    {
        if (m_Error.empty())
        {
            m_Error = std::move(message);
        }
    }
    [[nodiscard]]
    auto Error() const -> const std::string&
    {
        return m_Error;
    }
    [[nodiscard]]
    auto Truncated() const -> bool
    {
        return m_Truncated;
    }
    auto Finish() -> std::string
    {
        if (!m_Tail || m_Limit == SIZE_MAX || m_Limit == 0 || m_Total <= m_Limit)
        {
            return std::move(m_Buffer);
        }
        const size_t k_Cap = m_Limit + 1;
        std::string result;
        if (m_Buffer.size() == k_Cap && m_WritePos != 0)
        {
            result.reserve(k_Cap);
            result.append(m_Buffer.data() + m_WritePos, k_Cap - m_WritePos);
            result.append(m_Buffer.data(), m_WritePos);
        }
        else
        {
            result = std::move(m_Buffer);
        }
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
        return result;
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
auto OpenNulInput() -> std::expected<HandleGuard, std::string>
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
    return HandleGuard(nul);
}
auto CreateCapturePipe() -> std::expected<std::pair<HandleGuard, HandleGuard>, std::string>
{
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readRaw = nullptr;
    HANDLE writeRaw = nullptr;
    if (!CreatePipe(&readRaw, &writeRaw, &sa, 0))
    {
        return std::unexpected("cannot create tool output pipe");
    }
    HandleGuard readEnd(readRaw);
    HandleGuard writeEnd(writeRaw);
    if (!SetHandleInformation(readEnd.Get(), HANDLE_FLAG_INHERIT, 0))
    {
        return std::unexpected("cannot configure tool output pipe");
    }
    return std::pair<HandleGuard, HandleGuard>{std::move(readEnd), std::move(writeEnd)};
}
void DrainWindowsPipe(HANDLE handle, BoundedSink& sink, const std::function<void(std::string_view)>* watch,
                      const std::atomic<bool>& stop, std::atomic<int>& activeReaders)
{
    struct ActiveGuard
    {
        std::atomic<int>& m_Count;
        ~ActiveGuard()
        {
            m_Count.fetch_sub(1, std::memory_order_release);
        }
    };
    const ActiveGuard k_Guard{activeReaders};
    std::array<char, 16384> buffer{};
    while (!stop.load(std::memory_order_acquire))
    {
        DWORD bytesRead = 0;
        const BOOL k_Ok = ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr);
        if (!k_Ok)
        {
            const DWORD k_Err = GetLastError();
            if (k_Err == ERROR_BROKEN_PIPE || k_Err == ERROR_HANDLE_EOF)
            {
                return;
            }
            if (k_Err == ERROR_OPERATION_ABORTED && stop.load(std::memory_order_acquire))
            {
                return;
            }
            sink.RecordError("cannot read captured tool output");
            return;
        }
        if (bytesRead == 0)
        {
            return;
        }
        const std::string_view k_Chunk(buffer.data(), static_cast<size_t>(bytesRead));
        sink.Append(k_Chunk);
        if (watch)
        {
            (*watch)(k_Chunk);
        }
    }
}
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
#else
struct FdGuard
{
    int m_Fd = -1;
    FdGuard() = default;
    explicit FdGuard(int value) : m_Fd(value)
    {
    }
    FdGuard(const FdGuard&) = delete;
    auto operator=(const FdGuard&) -> FdGuard& = delete;
    FdGuard(FdGuard&& other) noexcept : m_Fd(other.m_Fd)
    {
        other.m_Fd = -1;
    }
    auto operator=(FdGuard&& other) noexcept -> FdGuard&
    {
        if (this != &other)
        {
            if (m_Fd >= 0)
            {
                ::close(m_Fd);
            }
            m_Fd = other.m_Fd;
            other.m_Fd = -1;
        }
        return *this;
    }
    ~FdGuard()
    {
        if (m_Fd >= 0)
        {
            ::close(m_Fd);
        }
    }
    [[nodiscard]]
    auto Get() const -> int
    {
        return m_Fd;
    }
    void Reset()
    {
        if (m_Fd >= 0)
        {
            ::close(m_Fd);
            m_Fd = -1;
        }
    }
};
auto SetFdFlag(int fd, int getCmd, int setCmd, unsigned flag) -> bool
{
    const int k_Flags = ::fcntl(fd, getCmd);
    return k_Flags >= 0 && ::fcntl(fd, setCmd, static_cast<int>(static_cast<unsigned>(k_Flags) | flag)) == 0;
}
auto CreateCapturePipe() -> std::expected<std::pair<FdGuard, FdGuard>, std::string>
{
    std::array<int, 2> raw{-1, -1};
#if defined(__linux__) && defined(O_CLOEXEC) && defined(_GNU_SOURCE)
    if (::pipe2(raw.data(), O_CLOEXEC) != 0)
    {
        return std::unexpected("cannot create tool output pipe");
    }
    FdGuard readEnd(raw[0]);
    FdGuard writeEnd(raw[1]);
#else
    FdGuard readEnd;
    FdGuard writeEnd;
    {
        const std::lock_guard<std::mutex> k_Lock(Detail::SpawnMutex());
        if (::pipe(raw.data()) != 0)
        {
            return std::unexpected("cannot create tool output pipe");
        }
        readEnd = FdGuard(raw[0]);
        writeEnd = FdGuard(raw[1]);
        if (!SetFdFlag(readEnd.Get(), F_GETFD, F_SETFD, static_cast<unsigned>(FD_CLOEXEC)) ||
            !SetFdFlag(writeEnd.Get(), F_GETFD, F_SETFD, static_cast<unsigned>(FD_CLOEXEC)))
        {
            return std::unexpected("cannot configure tool output pipe");
        }
    }
#endif
    if (!SetFdFlag(readEnd.Get(), F_GETFL, F_SETFL, static_cast<unsigned>(O_NONBLOCK)))
    {
        return std::unexpected("cannot configure tool output pipe");
    }
    return std::pair<FdGuard, FdGuard>{std::move(readEnd), std::move(writeEnd)};
}
void DrainPosixPipe(int fd, BoundedSink& sink, const std::function<void(std::string_view)>* watch,
                    const std::atomic<bool>& stop)
{
    std::array<char, 16384> buffer{};
    while (!stop.load(std::memory_order_acquire))
    {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int k_Polled = ::poll(&pfd, 1, 50);
        if (k_Polled < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            sink.RecordError("cannot read captured tool output");
            return;
        }
        if (k_Polled == 0)
        {
            continue;
        }
        const auto k_Events = static_cast<unsigned>(pfd.revents);
        if ((k_Events &
             (static_cast<unsigned>(POLLIN) | static_cast<unsigned>(POLLHUP) | static_cast<unsigned>(POLLERR))) == 0U)
        {
            continue;
        }
        while (!stop.load(std::memory_order_acquire))
        {
            const auto k_Count = ::read(fd, buffer.data(), buffer.size());
            if (k_Count < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    break;
                }
                sink.RecordError("cannot read captured tool output");
                return;
            }
            if (k_Count == 0)
            {
                return;
            }
            const std::string_view k_Chunk(buffer.data(), static_cast<size_t>(k_Count));
            sink.Append(k_Chunk);
            if (watch)
            {
                (*watch)(k_Chunk);
            }
        }
    }
}
#endif
auto CaptureImpl(const std::vector<std::string>& arguments, size_t limit, bool tail, unsigned timeoutMs,
                 const std::string* input, const std::vector<std::string>* unsetEnvironment,
                 const std::vector<std::pair<std::string, std::string>>* setEnvironment,
                 const std::function<void(std::string_view)>* watch, bool tunePriority, bool userProgram,
                 [[maybe_unused]] bool inheritStdin, [[maybe_unused]] size_t cpuBudget)
    -> std::expected<ProcessOutput, std::string>
{
#if defined(_WIN32)
    (void)userProgram; // a child's priority class follows the process, not the thread
#endif
    if (arguments.empty())
    {
        return std::unexpected("cannot launch empty command");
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
    BoundedSink outSink(limit, tail);
    BoundedSink errSink(limit, tail);
    int status = 0;
#ifdef _WIN32
    auto outPipe = CreateCapturePipe();
    if (!outPipe)
    {
        return std::unexpected(outPipe.error());
    }
    auto errPipe = CreateCapturePipe();
    if (!errPipe)
    {
        return std::unexpected(errPipe.error());
    }
    const HandleGuard k_OutRead = std::move(outPipe->first);
    const HandleGuard k_ErrRead = std::move(errPipe->first);
    HandleGuard childProcess;
    {
        const HandleGuard k_OutWrite = std::move(outPipe->second);
        const HandleGuard k_ErrWrite = std::move(errPipe->second);
        HandleGuard hIn;
        bool consoleStdin = false;
        if (source)
        {
            auto dupIn = InheritableFileHandle(source.get());
            if (!dupIn)
            {
                return std::unexpected(dupIn.error());
            }
            hIn = std::move(*dupIn);
        }
        else if (inheritStdin)
        {
            HANDLE rawIn = GetStdHandle(STD_INPUT_HANDLE);
            if (rawIn != nullptr && rawIn != INVALID_HANDLE_VALUE && GetFileType(rawIn) != FILE_TYPE_UNKNOWN)
            {
                DWORD mode = 0;
                consoleStdin = GetFileType(rawIn) == FILE_TYPE_CHAR && GetConsoleMode(rawIn, &mode) != 0;
                HANDLE dup = nullptr;
                if (!DuplicateHandle(GetCurrentProcess(), rawIn, GetCurrentProcess(), &dup, 0, TRUE,
                                     DUPLICATE_SAME_ACCESS))
                {
                    return std::unexpected("cannot duplicate inherited standard input handle");
                }
                hIn = HandleGuard(dup);
            }
            else
            {
                auto nul = OpenNulInput();
                if (!nul)
                {
                    return std::unexpected(nul.error());
                }
                hIn = std::move(*nul);
            }
        }
        else
        {
            auto nul = OpenNulInput();
            if (!nul)
            {
                return std::unexpected(nul.error());
            }
            hIn = std::move(*nul);
        }
        std::array<HANDLE, 3> handles{hIn.Get(), k_OutWrite.Get(), k_ErrWrite.Get()};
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
        auto wideCmd = Detail::Utf8ToWide(Detail::QuoteWindowsCommand(arguments));
        if (!wideCmd)
        {
            return std::unexpected(wideCmd.error());
        }
        auto builtEnv = Detail::BuildWindowsEnvironment(unsetEnvironment, setEnvironment);
        if (!builtEnv)
        {
            return std::unexpected(builtEnv.error());
        }
        std::wstring envBlock = std::move(*builtEnv);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = hIn.Get();
        si.StartupInfo.hStdOutput = k_OutWrite.Get();
        si.StartupInfo.hStdError = k_ErrWrite.Get();
        si.lpAttributeList = attrList;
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
        PROCESS_INFORMATION pi{};
        BOOL launched = FALSE;
        DWORD launchErr = 0;
        {
            const std::lock_guard<std::mutex> k_Lock(Detail::SpawnMutex());
            const DWORD k_Flags = EXTENDED_STARTUPINFO_PRESENT | (consoleStdin ? 0 : CREATE_NO_WINDOW) |
                                  CREATE_UNICODE_ENVIRONMENT | (tunePriority ? CREATE_SUSPENDED : 0);
            launched = CreateProcessW(appNamePtr, wideCmd->data(), nullptr, nullptr, TRUE, k_Flags,
                                      static_cast<void*>(envBlock.data()), nullptr, &si.StartupInfo, &pi);
            if (!launched)
            {
                launchErr = GetLastError();
            }
        }
        if (!launched)
        {
            return std::unexpected("cannot launch " + arguments[0] + " (win32 error " + std::to_string(launchErr) +
                                   ")");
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
    // Pipe write ends and duplicated stdin are closed now; start draining both
    // output pipes concurrently while waiting for the child.
    std::atomic<bool> stopReading{false};
    std::atomic<int> activeReaders{2};
    std::thread outThread(
        [handle = k_OutRead.Get(), &outSink, watch, &stopReading, &activeReaders]
        {
            DrainWindowsPipe(handle, outSink, watch, stopReading, activeReaders);
        });
    std::thread errThread(
        [handle = k_ErrRead.Get(), &errSink, &stopReading, &activeReaders]
        {
            DrainWindowsPipe(handle, errSink, nullptr, stopReading, activeReaders);
        });
    const DWORD k_WaitLimit = timeoutMs == 0 ? INFINITE : static_cast<DWORD>(timeoutMs);
    const bool k_Late = WaitForSingleObject(childProcess.Get(), k_WaitLimit) != WAIT_OBJECT_0;
    if (k_Late)
    {
        TerminateProcess(childProcess.Get(), 1);
        WaitForSingleObject(childProcess.Get(), INFINITE);
        stopReading.store(true, std::memory_order_release);
        while (activeReaders.load(std::memory_order_acquire) > 0)
        {
            CancelIoEx(k_OutRead.Get(), nullptr);
            CancelIoEx(k_ErrRead.Get(), nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        outThread.join();
        errThread.join();
        return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
    }
    DWORD code = 0;
    GetExitCodeProcess(childProcess.Get(), &code);
    status = static_cast<int>(code);
    outThread.join();
    errThread.join();
#else
    auto outPipe = CreateCapturePipe();
    if (!outPipe)
    {
        return std::unexpected(outPipe.error());
    }
    auto errPipe = CreateCapturePipe();
    if (!errPipe)
    {
        return std::unexpected(errPipe.error());
    }
    std::vector<std::string> mutableArgs(arguments.begin(), arguments.end());
    std::vector<char*> argv;
    argv.reserve(mutableArgs.size() + 1);
    for (auto& arg : mutableArgs)
    {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    std::vector<std::string> envEntries = Detail::BuildPosixEnvironment(unsetEnvironment, setEnvironment);
    std::vector<char*> envp;
    envp.reserve(envEntries.size() + 1);
    for (auto& entry : envEntries)
    {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);
    const std::string k_Executable = Detail::ResolvePosixExecutable(arguments[0], envEntries);
    const int k_OutWrite = outPipe->second.Get();
    const int k_ErrWrite = errPipe->second.Get();
    const int k_InFd = source ? Descriptor(source.get()) : -1;
    if (source)
    {
        std::fflush(source.get());
    }
    pid_t pid = -1;
    const auto k_Spawn = [&]
    {
        const std::lock_guard<std::mutex> k_Lock(Detail::SpawnMutex());
        pid = fork();
        if (pid == 0)
        {
            const int k_SafeIn = (k_InFd >= 0 && k_InFd < 3) ? ::fcntl(k_InFd, F_DUPFD_CLOEXEC, 3) : k_InFd;
            const int k_SafeOut = k_OutWrite < 3 ? ::fcntl(k_OutWrite, F_DUPFD_CLOEXEC, 3) : k_OutWrite;
            const int k_SafeErr = k_ErrWrite < 3 ? ::fcntl(k_ErrWrite, F_DUPFD_CLOEXEC, 3) : k_ErrWrite;
            if ((k_InFd >= 0 && k_SafeIn < 0) || k_SafeOut < 0 || k_SafeErr < 0)
            {
                _exit(127);
            }
            if (k_SafeIn >= 0 && dup2(k_SafeIn, 0) < 0)
            {
                _exit(127);
            }
            if (dup2(k_SafeOut, 1) < 0 || dup2(k_SafeErr, 2) < 0)
            {
                _exit(127);
            }
            if (tunePriority)
            {
                TuneChild(nullptr);
            }
            execve(k_Executable.c_str(), argv.data(), envp.data());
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
    outPipe->second.Reset();
    errPipe->second.Reset();
    std::atomic<bool> stopReading{false};
    std::thread outThread(
        [fd = outPipe->first.Get(), &outSink, watch, &stopReading]
        {
            DrainPosixPipe(fd, outSink, watch, stopReading);
        });
    std::thread errThread(
        [fd = errPipe->first.Get(), &errSink, &stopReading]
        {
            DrainPosixPipe(fd, errSink, nullptr, stopReading);
        });
    int waitStatus = 0;
    if (timeoutMs != 0)
    {
        const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;)
        {
            const auto k_Done = waitpid(pid, &waitStatus, WNOHANG);
            if (k_Done < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                stopReading.store(true, std::memory_order_release);
                outThread.join();
                errThread.join();
                return std::unexpected("waitpid failed");
            }
            if (k_Done == pid)
            {
                break;
            }
            if (std::chrono::steady_clock::now() >= k_Deadline)
            {
                kill(pid, SIGKILL);
                while (waitpid(pid, &waitStatus, 0) < 0 && errno == EINTR)
                {
                }
                stopReading.store(true, std::memory_order_release);
                outThread.join();
                errThread.join();
                return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    else
    {
        for (;;)
        {
            if (waitpid(pid, &waitStatus, 0) >= 0)
            {
                break;
            }
            if (errno != EINTR)
            {
                stopReading.store(true, std::memory_order_release);
                outThread.join();
                errThread.join();
                return std::unexpected("waitpid failed");
            }
        }
    }
    status = WIFEXITED(waitStatus) ? WEXITSTATUS(waitStatus) : 128 + WTERMSIG(waitStatus);
    outThread.join();
    errThread.join();
#endif
    if (!outSink.Error().empty())
    {
        return std::unexpected(outSink.Error());
    }
    if (!errSink.Error().empty())
    {
        return std::unexpected(errSink.Error());
    }
    const bool k_Truncated = outSink.Truncated() || errSink.Truncated();
    return ProcessOutput{status, outSink.Finish(), errSink.Finish(), k_Truncated};
}
} // namespace

auto TryCaptureProcess(const std::vector<std::string>& arguments, size_t limit, bool tail, unsigned timeoutMs,
                       const std::string* input, const std::vector<std::string>* unsetEnvironment,
                       const std::vector<std::pair<std::string, std::string>>* setEnvironment,
                       const std::function<void(std::string_view)>* watch, bool tunePriority, bool userProgram,
                       bool inheritStdin) -> std::expected<ProcessOutput, std::string>
{
    return CaptureImpl(arguments, limit, tail, timeoutMs, input, unsetEnvironment, setEnvironment, watch, tunePriority,
                       userProgram, inheritStdin, 0);
}

auto TryCaptureLinker(const std::vector<std::string>& arguments, size_t cpuBudget)
    -> std::expected<ProcessOutput, std::string>
{
    return CaptureImpl(arguments, SIZE_MAX, false, 0, nullptr, nullptr, nullptr, nullptr, true, false, false,
                       cpuBudget);
}
} // namespace Agni
