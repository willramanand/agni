#include "Progress.hpp"

#include "analysis/PassReport.hpp"
#include "base/OriginWork.hpp"
#include "platform/Environment.hpp"
#include "platform/FaultLine.hpp"
#include "StageTimer.hpp"
#include "WorkCounts.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace Agni::Progress
{
namespace
{
using Clock = std::chrono::steady_clock;
// The terminal line is redrawn at most this often (and only when its text changed).
constexpr auto k_Tick = std::chrono::milliseconds(100);

struct Renderer
{
    std::mutex m_Mutex;
    std::condition_variable m_Wake;
    std::thread m_Ticker;
    bool m_Stopping = false;
    enum Mode m_Mode = Mode::Off;
    int m_Holds = 0;
    size_t m_Drawn = 0;  // width of the text on the terminal line now (0 = clear)
    std::string m_Shown; // that text (an unchanged line is not rewritten)
    Clock::time_point m_StageStart;
#ifdef _WIN32
    HANDLE m_Console = INVALID_HANDLE_VALUE; // CONOUT$ when drawing on the process's console
#else
    int m_Console = -1; // /dev/tty
#endif
};
auto EagerDraw() -> std::atomic<bool>&
{
    static std::atomic<bool> flag{false};
    return flag;
}
auto CaptureStderrMode() -> std::atomic<bool>&
{
    static std::atomic<bool> flag{false};
    return flag;
}

auto Renderer() -> Renderer&
{
    static struct Renderer instance;
    return instance;
}

auto Verb(Stage stage) -> const char*
{
    switch (stage)
    {
    case Stage::Load:
        return "loading";
    case Stage::Check:
        return "checking";
    case Stage::Borrow:
        return "borrow-checking";
    case Stage::Codegen:
        return "codegen";
    case Stage::Link:
        return "linking";
    case Stage::Tests:
        return "testing";
    case Stage::None:
        break;
    }
    return "";
}
auto Key(Stage stage) -> const char*
{
    switch (stage)
    {
    case Stage::Load:
        return "load";
    case Stage::Check:
        return "check";
    case Stage::Borrow:
        return "borrow";
    case Stage::Codegen:
        return "codegen";
    case Stage::Link:
        return "link";
    case Stage::Tests:
        return "tests";
    case Stage::None:
        break;
    }
    return "";
}
// A source path shows as its file stem; a module name as itself.
auto DisplayItem(const std::string& item) -> std::string
{
    const auto k_Slash = item.find_last_of("/\\");
    if (k_Slash == std::string::npos)
    {
        return item;
    }
    auto name = item.substr(k_Slash + 1);
    if (name.ends_with(".agni"))
    {
        name.resize(name.size() - 5);
    }
    return name;
}
auto SecondsText(Clock::duration spent) -> std::string
{
    const auto k_Tenths = std::chrono::duration_cast<std::chrono::milliseconds>(spent).count() / 100;
    return std::to_string(k_Tenths / 10) + "." + std::to_string(k_Tenths % 10) + "s";
}
auto Extras(Stage stage) -> std::string
{
    std::string text;
    const auto k_Cached = g_State.m_Cached.load(std::memory_order_relaxed);
    const auto k_Failed = g_State.m_Failed.load(std::memory_order_relaxed);
    const auto k_Skipped = g_State.m_Skipped.load(std::memory_order_relaxed);
    if (stage == Stage::Codegen && k_Cached)
    {
        text += " (" + std::to_string(k_Cached) + " cached)";
    }
    if (k_Failed)
    {
        text += "  " + std::to_string(k_Failed) + " failed";
    }
    if (k_Skipped)
    {
        text += "  " + std::to_string(k_Skipped) + " skipped";
    }
    return text;
}
// The terminal line for the current stage (empty = nothing to show). Render lock held.
auto LineLocked(const struct Renderer& r) -> std::string
{
    const auto k_Stage = static_cast<Stage>(g_State.m_Stage.load(std::memory_order_relaxed));
    if (k_Stage == Stage::None)
    {
        return {};
    }
    const auto k_Total = g_State.m_Total.load(std::memory_order_relaxed);
    auto done = g_State.m_Done.load(std::memory_order_relaxed);
    std::string counter;
    if (k_Total)
    {
        done = std::min(done, k_Total);
        const auto k_Width = std::to_string(k_Total).size();
        auto const k_Count = std::to_string(done);
        counter = "[" + std::string(k_Width - std::min(k_Width, k_Count.size()), ' ') + k_Count + "/" +
                  std::to_string(k_Total) + "] ";
    }
    else
    {
        counter = "[" + std::to_string(done) + "] ";
    }
    std::string text = counter + Verb(k_Stage);
    if (const auto* item = g_State.m_Item.load(std::memory_order_relaxed))
    {
        text += " " + DisplayItem(*item);
    }
    else if (const auto* name = g_State.m_Phase.load(std::memory_order_relaxed))
    {
        text += std::string(" (") + name + ")";
    }
    text += Extras(k_Stage);
    if (k_Stage == Stage::Tests)
    {
        text += "  " + SecondsText(Clock::now() - r.m_StageStart);
    }
    return text;
}
#ifdef _WIN32
auto TargetHandle(const struct Renderer& r) -> HANDLE
{
    if (r.m_Console != INVALID_HANDLE_VALUE)
    {
        return r.m_Console;
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr,cppcoreguidelines-pro-type-reinterpret-cast) -- Win32 fd to HANDLE.
    return reinterpret_cast<HANDLE>(_get_osfhandle(2));
}
#endif
auto TerminalWidth(const struct Renderer& r) -> size_t
{
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (GetConsoleScreenBufferInfo(TargetHandle(r), &info))
    {
        const int k_Width = info.srWindow.Right - info.srWindow.Left + 1;
        if (k_Width > 1)
        {
            return static_cast<size_t>(k_Width);
        }
    }
#else
    winsize size{};
    if (ioctl(r.m_Console >= 0 ? r.m_Console : 2, TIOCGWINSZ, &size) == 0 && size.ws_col > 1)
    {
        return size.ws_col;
    }
#endif
    return 80;
}
void WriteTerminal(const struct Renderer& r, const std::string& text)
{
#ifdef _WIN32
    if (r.m_Console != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(r.m_Console, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
        return;
    }
#else
    if (r.m_Console >= 0)
    {
        for (size_t at = 0; at < text.size();)
        {
            const auto k_Wrote = ::write(r.m_Console, text.data() + at, text.size() - at);
            if (k_Wrote <= 0)
            {
                return;
            }
            at += static_cast<size_t>(k_Wrote);
        }
        return;
    }
#endif
    if (CaptureStderrMode().load(std::memory_order_acquire))
    {
        std::cerr.write(text.data(), static_cast<std::streamsize>(text.size()));
        std::cerr.flush();
        return;
    }
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
}
// No escape sequences: `\r`, the text, blanks over what was longer. Works on any console.
void ClearLocked(struct Renderer& r)
{
    if (r.m_Mode != Mode::Tty || r.m_Drawn == 0)
    {
        return;
    }
    WriteTerminal(r, "\r" + std::string(r.m_Drawn, ' ') + "\r");
    r.m_Drawn = 0;
    SetFaultLineWidth(0);
    r.m_Shown.clear();
}
void DrawLocked(struct Renderer& r)
{
    if (r.m_Mode != Mode::Tty || r.m_Holds || FaultReported())
    {
        return;
    }
    auto text = LineLocked(r);
    if (text.empty() || text == r.m_Shown)
    {
        return;
    }
    // Never wrap: a wrapped line cannot be redrawn in place.
    const auto k_Width = TerminalWidth(r) - 1;
    if (text.size() > k_Width)
    {
        text.resize(k_Width);
    }
    std::string out = "\r" + text;
    if (r.m_Drawn > text.size())
    {
        out += std::string(r.m_Drawn - text.size(), ' ');
    }
    WriteTerminal(r, out);
    r.m_Drawn = std::max(r.m_Drawn, text.size());
    SetFaultLineWidth(r.m_Drawn);
    r.m_Shown = std::move(text);
}
// The plain line for the stage that just ended. Render lock held.
void FinishLocked(struct Renderer const& r)
{
    const auto k_Stage = static_cast<Stage>(g_State.m_Stage.load(std::memory_order_relaxed));
    if (k_Stage == Stage::None)
    {
        return;
    }
    if (r.m_Mode == Mode::Plain)
    {
        const auto k_Done = g_State.m_Done.load(std::memory_order_relaxed);
        auto total = g_State.m_Total.load(std::memory_order_relaxed);
        total = total ? total : k_Done;
        const auto k_Spent = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - r.m_StageStart);
        const auto k_Text = std::string("progress: ") + Key(k_Stage) + " " + std::to_string(std::min(k_Done, total)) +
                            "/" + std::to_string(total) + " " + std::to_string(k_Spent.count()) + " ms" +
                            Extras(k_Stage) + "\n";
        if (CaptureStderrMode().load(std::memory_order_acquire))
        {
            std::cerr.write(k_Text.data(), static_cast<std::streamsize>(k_Text.size()));
            std::cerr.flush();
        }
        else
        {
            std::fwrite(k_Text.data(), 1, k_Text.size(), stderr);
            std::fflush(stderr);
        }
    }
    g_State.m_Stage.store(static_cast<uint8_t>(Stage::None), std::memory_order_relaxed);
    g_State.m_Item.store(nullptr, std::memory_order_relaxed);
    g_State.m_Phase.store(nullptr, std::memory_order_relaxed);
}
void RunTicker()
{
    auto& r = Renderer();
    std::unique_lock lock(r.m_Mutex);
    while (!r.m_Stopping)
    {
        r.m_Wake.wait_for(lock, k_Tick);
        if (!r.m_Stopping)
        {
            DrawLocked(r);
        }
    }
}
auto TruthyEnvironment(const char* name) -> bool
{
    const auto k_Value = TryEnvironmentValue(name);
    return k_Value && *k_Value && !(*k_Value)->empty() && **k_Value != "0" && **k_Value != "false";
}
void StopProgress();
} // namespace

namespace
{
class PassProgress final : public IPassProgress
{
    static auto StageFor(AnalysisPass pass) noexcept -> Stage
    {
        return pass == AnalysisPass::Check ? Stage::Check : Stage::Borrow;
    }

public:
    [[nodiscard]]
    auto Begin(AnalysisPass pass, std::size_t total) const -> bool override
    {
        return BeginScope(StageFor(pass), total);
    }
    void End(AnalysisPass pass) const noexcept override
    {
        Agni::Progress::End(StageFor(pass));
    }
    void Reset(std::size_t total) const noexcept override
    {
        ResetCounts(total);
    }
    void Phase(const char* name) const noexcept override
    {
        Agni::Progress::Phase(name);
    }
    void StartUnit(const std::string& name) const noexcept override
    {
        WorkingOn(&name);
    }
    void FinishUnit() const noexcept override
    {
        Advance();
    }
};
constexpr PassProgress k_PassProgress;
} // namespace

auto CurrentPassReport() -> PassReport
{
    const auto k_Counters =
        g_ActiveWork ? OriginCounters{&g_ActiveWork->m_User, &g_ActiveWork->m_Standard} : OriginCounters{};
    return {k_Counters, g_ActiveStages, Enabled() ? &k_PassProgress : nullptr};
}

auto ValidValue(std::string_view value) -> bool
{
    return value == "auto" || value == "always" || value == "never";
}
auto StderrTerminal() -> bool
{
    return Agni::StderrIsTerminal();
}
auto Resolve(std::string_view flag, bool json) -> std::optional<Mode>
{
    std::string value(flag);
    if (value.empty())
    {
        if (const auto k_Env = TryAgniEnv("PROGRESS"); k_Env && *k_Env)
        {
            value = **k_Env;
        }
        if (!ValidValue(value))
        {
            value = "auto"; // a stray environment value never fails a build
        }
    }
    if (!ValidValue(value))
    {
        return std::nullopt;
    }
    if (value == "never")
    {
        return Mode::Off;
    }
    const bool k_Terminal = StderrTerminal();
    if (value == "always")
    {
        return k_Terminal ? Mode::Tty : Mode::Plain;
    }
    const auto k_Term = TryEnvironmentValue("TERM");
    const bool k_Dumb = k_Term && *k_Term == "dumb";
    return k_Terminal && !json && !k_Dumb && !TruthyEnvironment("CI") ? Mode::Tty : Mode::Off;
}
auto Start(Mode mode, bool console) -> bool
{
    Stop();
    if (mode == Mode::Off)
    {
        return true;
    }
    if (CaptureStderrMode().load(std::memory_order_acquire) && mode == Mode::Tty)
    {
        return true;
    }
    auto& r = Renderer();
    if (mode == Mode::Tty && console)
    {
#ifdef _WIN32
        r.m_Console = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        DWORD consoleMode = 0;
        if (r.m_Console != INVALID_HANDLE_VALUE && !GetConsoleMode(r.m_Console, &consoleMode))
        {
            CloseHandle(r.m_Console);
            r.m_Console = INVALID_HANDLE_VALUE;
        }
        if (r.m_Console == INVALID_HANDLE_VALUE)
        {
            return false;
        }
#else
        r.m_Console = ::open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
        if (r.m_Console < 0)
        {
            return false;
        }
#endif
    }
    {
        const std::lock_guard k_Lock(r.m_Mutex);
        r.m_Mode = mode;
        r.m_Stopping = false;
        r.m_Holds = 0;
        r.m_Drawn = 0;
        r.m_Shown.clear();
        SetFaultLineWidth(0);
#ifdef _WIN32
        SetFaultConsole(r.m_Console == INVALID_HANDLE_VALUE ? nullptr : r.m_Console);
#else
        SetFaultConsole(r.m_Console);
#endif
        g_State.m_Stage.store(static_cast<uint8_t>(Stage::None), std::memory_order_relaxed);
        g_State.m_On.store(true, std::memory_order_relaxed);
    }
    if (mode == Mode::Tty)
    {
        r.m_Ticker = std::thread(RunTicker);
    }
    return true;
}
// Destructors call stop() / end(): a lock or join failure there only loses the last redraw.
void Stop() noexcept
{
    StopProgress();
}
namespace
{
void StopProgress()
{
    if (!Enabled())
    {
        return;
    }
    auto& r = Renderer();
    {
        const std::lock_guard k_Lock(r.m_Mutex);
        FinishLocked(r);
        ClearLocked(r);
        g_State.m_On.store(false, std::memory_order_relaxed);
        r.m_Stopping = true;
    }
    r.m_Wake.notify_all();
    if (r.m_Ticker.joinable())
    {
        r.m_Ticker.join();
    }
    const std::lock_guard k_Lock(r.m_Mutex);
    r.m_Mode = Mode::Off;
    SetFaultLineWidth(0);
#ifdef _WIN32
    SetFaultConsole(nullptr);
#else
    SetFaultConsole(-1);
#endif
#ifdef _WIN32
    if (r.m_Console != INVALID_HANDLE_VALUE)
    {
        CloseHandle(r.m_Console);
        r.m_Console = INVALID_HANDLE_VALUE;
    }
#else
    if (r.m_Console >= 0)
    {
        ::close(r.m_Console);
        r.m_Console = -1;
    }
#endif
}
} // namespace
auto CurrentMode() -> Mode
{
    auto& r = Renderer();
    const std::lock_guard k_Lock(r.m_Mutex);
    return r.m_Mode;
}
void Begin(Stage stage, uint64_t total)
{
    if (!Enabled())
    {
        return;
    }
    auto& r = Renderer();
    const std::lock_guard k_Lock(r.m_Mutex);
    FinishLocked(r);
    g_State.m_Done.store(0, std::memory_order_relaxed);
    g_State.m_Total.store(total, std::memory_order_relaxed);
    g_State.m_Failed.store(0, std::memory_order_relaxed);
    g_State.m_Skipped.store(0, std::memory_order_relaxed);
    g_State.m_Cached.store(0, std::memory_order_relaxed);
    r.m_StageStart = Clock::now();
    g_State.m_Stage.store(static_cast<uint8_t>(stage), std::memory_order_relaxed);
    if (EagerDraw().load(std::memory_order_relaxed))
    {
        DrawLocked(r);
    }
}
void DrawAtBegin(bool on)
{
    EagerDraw().store(on, std::memory_order_relaxed);
}
void SetCaptureStderr(bool on)
{
    CaptureStderrMode().store(on, std::memory_order_release);
}
void End(Stage stage) noexcept
{
    if (!Enabled())
    {
        return;
    }
    auto& r = Renderer();
    const std::lock_guard k_Lock(r.m_Mutex);
    if (g_State.m_Stage.load(std::memory_order_relaxed) == static_cast<uint8_t>(stage))
    {
        FinishLocked(r);
    }
}
auto DrawsOnStderr() -> bool
{
    if (!Enabled())
    {
        return false;
    }
    auto& r = Renderer();
    const std::lock_guard k_Lock(r.m_Mutex);
#ifdef _WIN32
    return r.m_Mode == Mode::Tty && r.m_Console == INVALID_HANDLE_VALUE;
#else
    return r.m_Mode == Mode::Tty && r.m_Console < 0;
#endif
}
void ResetCounts(uint64_t total, uint64_t done)
{
    if (!Enabled())
    {
        return;
    }
    g_State.m_Total.store(total, std::memory_order_relaxed);
    g_State.m_Done.store(done, std::memory_order_relaxed);
}
Hold::Hold() : m_Active(Enabled())
{
    if (!m_Active)
    {
        return;
    }
    auto& r = Renderer();
    const std::lock_guard k_Lock(r.m_Mutex);
    ClearLocked(r);
    ++r.m_Holds;
}
Hold::~Hold()
{
    if (!m_Active)
    {
        return;
    }
    auto& r = Renderer();
    const std::lock_guard k_Lock(r.m_Mutex);
    r.m_Holds = std::max(0, r.m_Holds - 1);
}
void PrintLine(const std::string& line)
{
    auto& r = Renderer();
    const std::lock_guard k_Lock(r.m_Mutex);
    ClearLocked(r);
    const auto k_Text = line + "\n";
    if (CaptureStderrMode().load(std::memory_order_acquire))
    {
        std::cerr.write(k_Text.data(), static_cast<std::streamsize>(k_Text.size()));
        std::cerr.flush();
        return;
    }
    std::fwrite(k_Text.data(), 1, k_Text.size(), stderr);
    std::fflush(stderr);
}
} // namespace Agni::Progress
