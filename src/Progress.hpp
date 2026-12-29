// Live build / test progress (`--progress=auto|always|never`, AGNI_PROGRESS): one updating
// stderr line on a terminal (`[ 37/412] checking std.hash`), one plain line per finished stage
// otherwise (`progress: check 412/412 31 ms`). Off (the default off a terminal) = every hook is
// one relaxed atomic load; no thread, no clock, no output. Workers only bump atomics; one ticker
// thread renders at most 10 times a second. Off-terminal output stays byte-identical.
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Agni
{
struct PassReport;
} // namespace Agni
namespace Agni::Progress
{
// Capture the current request at a driver call site. The borrowed sinks
// remain valid until the caller leaves its work, timing and progress scopes.
[[nodiscard]]
auto CurrentPassReport() -> PassReport;
enum class Stage : uint8_t
{
    None,
    Load,
    Check,
    Borrow,
    Codegen,
    Link,
    Tests
};
enum class Mode : uint8_t
{
    Off,
    Tty,
    Plain
};

struct State
{
    std::atomic<bool> m_On{false};
    std::atomic<uint8_t> m_Stage{0};
    std::atomic<uint64_t> m_Done{0}, m_Total{0}, m_Failed{0}, m_Skipped{0}, m_Cached{0};
    // What a worker is on now: a unit's module name or source path (shown as its file stem).
    // Points into a Program that outlives the stage; a Scope nulls it under the render lock.
    std::atomic<const std::string*> m_Item{nullptr};
    std::atomic<const char*> m_Phase{nullptr}; // a checker phase name (static text)
};
inline State g_State; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables) -- shared progress atomic state.

inline auto Enabled() -> bool
{
    return g_State.m_On.load(std::memory_order_relaxed);
}
// One unit of the current stage done (`item` = what it was, when known).
inline void Advance(const std::string* item = nullptr)
{
    if (!Enabled())
    {
        return;
    }
    if (item)
    {
        g_State.m_Item.store(item, std::memory_order_relaxed);
    }
    g_State.m_Done.fetch_add(1, std::memory_order_relaxed);
}
// The item a worker starts on (without counting it).
inline void WorkingOn(const std::string* item)
{
    if (Enabled())
    {
        g_State.m_Item.store(item, std::memory_order_relaxed);
    }
}
// RAII: shows `item` now and counts it done when the scope ends (any exit).
class Step
{
public:
    explicit Step(const std::string* item)
    {
        WorkingOn(item);
    }
    Step(const Step&) = delete;
    auto operator=(const Step&) -> Step& = delete;
    ~Step()
    {
        Advance();
    }
};
inline void Phase(const char* name)
{
    if (Enabled())
    {
        g_State.m_Phase.store(name, std::memory_order_relaxed);
    }
}
inline void Add(std::atomic<uint64_t>& counter, uint64_t count = 1)
{
    if (Enabled())
    {
        counter.fetch_add(count, std::memory_order_relaxed);
    }
}

// Starts `stage` (the previous one ends first: its plain line prints). `total` 0 = unknown.
void Begin(Stage stage, uint64_t total);
// Ends `stage` when it is still the current one (plain mode prints its line); drops its item.
void End(Stage stage) noexcept;
inline auto BeginScope(Stage stage, uint64_t total) -> bool
{
    if (!Enabled() || g_State.m_Stage.load(std::memory_order_relaxed) == static_cast<uint8_t>(stage))
    {
        return false;
    }
    Begin(stage, total);
    return true;
}
// RAII stage: Begin on construction, End on destruction (exceptions included), so no item
// pointer outlives the units it points into.
class Scope
{
public:
    Scope(Stage stage, uint64_t total) : m_Stage(stage), m_Active(BeginScope(stage, total))
    {
    }
    Scope(const Scope&) = delete;
    auto operator=(const Scope&) -> Scope& = delete;
    ~Scope()
    {
        if (m_Active)
        {
            End(m_Stage);
        }
    }

private:
    Stage m_Stage;
    bool m_Active;
};
// Re-sets the current stage's total and done count (a serial rerun after a parallel attempt).
void ResetCounts(uint64_t total, uint64_t done = 0);

// `flag` (--progress=VALUE, empty = not given) else AGNI_PROGRESS else auto. auto = a terminal
// stderr, no CI, TERM not dumb, not JSON output. always = a terminal line on a terminal, plain
// lines elsewhere. nullopt = a value that is none of auto / always / never.
auto Resolve(std::string_view flag, bool json) -> std::optional<Mode>;
// Whether VALUE is a --progress / AGNI_PROGRESS spelling.
auto ValidValue(std::string_view value) -> bool;
// Whether this process's stderr is an interactive terminal (a Windows console, a POSIX tty).
auto StderrTerminal() -> bool;
// Turns progress on. `console` (tty mode only): draw on the process's terminal device
// (CONOUT$ / /dev/tty) instead of stderr: used when the driver captures stderr. False
// when that device cannot be opened (progress stays off).
auto Start(Mode mode, bool console = false) -> bool;
// Clears the line, ends the stage, stops the ticker; progress is off afterwards. Idempotent.
void Stop() noexcept;
auto CurrentMode() -> Mode;
// Whether the terminal line is drawn on this process's stderr (children inherit it).
auto DrawsOnStderr() -> bool;
// RAII: clears the terminal line and holds the renderer while the caller prints to stdout /
// stderr (or another process owns the terminal); the line redraws after.
class Hold
{
public:
    Hold();
    Hold(const Hold&) = delete;
    auto operator=(const Hold&) -> Hold& = delete;
    ~Hold();

private:
    bool m_Active;
};
// Test-only (AGNI_INTERNAL_PROGRESS_CONSOLE=stderr): draws the line at every stage start too,
// not only on the ticker, so a short build shows it.
void DrawAtBegin(bool on);
// Daemon mode: route plain progress output through `std::cerr` (for capture) and suppress tty
// ticker draws that would overwrite buffered output.
void SetCaptureStderr(bool on);
// Prints one whole line to stderr (cleared terminal line first): a final summary.
void PrintLine(const std::string& line);
// RAII for a compiler run: stops progress on every exit path.
class Session
{
public:
    Session() = default;
    Session(const Session&) = delete;
    auto operator=(const Session&) -> Session& = delete;
    ~Session()
    {
        Stop();
    }
};
} // namespace Agni::Progress
