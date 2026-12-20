#include "platform/Subprocess.hpp"

#include <expected>
#include <string>
#include <vector>

#include "platform/ProcessTuning.hpp"

#ifdef _WIN32
#include <process.h>

#include <bit>
#include <cstddef>
// Process wait / kill for the timed RunProcess() (no <windows.h>: its macros
// clash here).
extern "C"
{
    __declspec(dllimport) auto __stdcall WaitForSingleObject(void*, unsigned long) -> unsigned long;
    __declspec(dllimport) auto __stdcall TerminateProcess(void*, unsigned) -> int;
    __declspec(dllimport) auto __stdcall GetExitCodeProcess(void*, unsigned long*) -> int;
    __declspec(dllimport) auto __stdcall CloseHandle(void*) -> int;
}
#else
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>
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
} // namespace
auto TryRunProcess(const std::vector<std::string>& arguments, unsigned timeoutMs, bool tool)
    -> std::expected<int, std::string>
{
    if (arguments.empty())
    {
        return std::unexpected("cannot launch empty command");
    }
    // Direct argv invocation: source paths are never interpreted by a shell.
#ifdef _WIN32
    // MS CRT spawn joins argv without quoting: protect whitespace and quotes.
    std::vector<std::string> quoted;
    quoted.reserve(arguments.size());
    for (const auto& a : arguments)
    {
        std::string q = "\"";
        size_t slashes = 0;
        for (const char k_C : a)
        {
            if (k_C == '\\')
            {
                ++slashes;
                continue;
            }
            q.append(slashes * (k_C == '"' ? 2 : 1), '\\');
            slashes = 0;
            if (k_C == '"')
            {
                q += '\\';
            }
            q += k_C;
        }
        q.append(slashes * 2, '\\');
        q += '"';
        quoted.push_back(q);
    }
    std::vector<const char*> argv;
    argv.reserve(quoted.size() + 1);
    for (const auto& a : quoted)
    {
        argv.push_back(a.c_str());
    }
    argv.push_back(nullptr);
    if (timeoutMs == 0 && !tool)
    {
        const auto k_Status = _spawnv(_P_WAIT, arguments[0].c_str(), argv.data());
        if (k_Status == -1)
        {
            return std::unexpected("cannot launch " + arguments[0]);
        }
        return static_cast<int>(k_Status);
    }
    // H1.6b (D524): bounded wait; a child past the deadline is terminated.
    const auto k_Handle = _spawnv(_P_NOWAIT, arguments[0].c_str(), argv.data());
    if (k_Handle == -1)
    {
        return std::unexpected("cannot launch " + arguments[0]);
    }
    // _spawnv(_P_NOWAIT) returns the process HANDLE as an intptr_t: the cast is
    // the documented API.
    static_assert(sizeof(void*) == sizeof(k_Handle));
    auto* const k_Child = std::bit_cast<void*>(k_Handle);
    if (tool)
    {
        // P2 a6: Windows infers EcoQoS per process; a child of a high-QoS build is
        // not exempt.
        TuneChild(k_Child);
    }
    const bool k_Late = WaitForSingleObject(k_Child, timeoutMs == 0 ? 0xFFFFFFFFul : timeoutMs) != 0; // WAIT_OBJECT_0
    unsigned long code = 0;
    if (k_Late)
    {
        TerminateProcess(k_Child, 1);
        WaitForSingleObject(k_Child, 0xFFFFFFFFul);
    }
    else
    {
        GetExitCodeProcess(k_Child, &code);
    }
    CloseHandle(k_Child);
    if (k_Late)
    {
        return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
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
    const auto k_Pid = fork();
    if (k_Pid < 0)
    {
        return std::unexpected("fork failed");
    }
    if (k_Pid == 0)
    {
        if (tool)
        {
            TuneChild(nullptr);
        }
        execv(posixArgv[0], posixArgv.data());
        _exit(127);
    }
    int status = 0;
    if (timeoutMs != 0)
    {
        // H1.6b (D524): poll until the deadline, then SIGKILL + reap.
        const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;)
        {
            const auto k_Done = waitpid(k_Pid, &status, WNOHANG);
            if (k_Done < 0)
            {
                return std::unexpected("waitpid failed");
            }
            if (k_Done == k_Pid)
            {
                break;
            }
            if (std::chrono::steady_clock::now() >= k_Deadline)
            {
                kill(k_Pid, SIGKILL);
                waitpid(k_Pid, &status, 0);
                return std::unexpected(arguments[0] + " timed out after " + TimeoutText(timeoutMs));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    if (waitpid(k_Pid, &status, 0) < 0)
    {
        return std::unexpected("waitpid failed");
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

} // namespace Agni
