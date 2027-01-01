#include "cli/TerminalMenu.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

#include "DiagnosticRender.hpp"
#include "package/Discovery.hpp"
#include "package/Error.hpp"
#include "platform/Environment.hpp"

#ifdef _WIN32
#include <atomic>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <csignal>
#include <system_error>
#endif

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{
struct Size
{
    int m_Width, m_Height;
    auto operator==(const Size&) const -> bool = default;
};

enum class Key
{
    Idle,
    Previous,
    Next,
    First,
    Last,
    Number,
    Hover,
    Click,
    Accept,
    Guide,
    Back,
    Focus,
    Quit,
    Interrupt
};
struct Event
{
    Key m_Key = Key::Idle;
    int m_X = 0, m_Y = 0; // one-based terminal cells
};

auto Character(int ch) -> Event
{
    if (ch >= '1' && ch <= '7')
    {
        return {Key::Number, ch - '1'};
    }
    switch (ch)
    {
    case 'K':
    case 'k':
        return {Key::Previous};
    case 'J':
    case 'j':
    case '\t':
        return {Key::Next};
    case '\n':
    case '\r':
        return {Key::Accept};
    case '?':
        return {Key::Guide};
    case 27:
        return {Key::Back};
    case 3:
        return {Key::Interrupt, 130};
    case 4:
    case 26:
    case 'q':
    case 'Q':
        return {Key::Quit};
    default:
        return {};
    }
}

#ifdef _WIN32
auto ConsoleInterrupted() -> std::atomic<int>&
{
    static std::atomic<int> state{0};
    return state;
}
auto WINAPI ConsoleInterrupt(DWORD event) -> BOOL
{
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT)
    {
        ConsoleInterrupted().store(130, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}
#else
// The handler only records the request. All terminal cleanup runs on the main
// thread.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
volatile std::sig_atomic_t g_Interrupted = 0;
void InterruptMenu(int number)
{
    g_Interrupted = number;
}

// Return byte [0, 255], -1 on timeout/EINTR, -2 on clean EOF, or -3 on read error.
auto ReadByte(int timeout) -> int
{
    pollfd input{STDIN_FILENO, POLLIN, 0};
    const int k_Ready = ::poll(&input, 1, timeout);
    if (k_Ready == 0 || (k_Ready < 0 && errno == EINTR))
    {
        return -1;
    }
    if (k_Ready < 0 || (static_cast<unsigned>(input.revents) & static_cast<unsigned>(POLLNVAL)) != 0U)
    {
        return -3;
    }
    unsigned char byte = 0;
    const ssize_t k_Count = ::read(STDIN_FILENO, &byte, 1);
    if (k_Count == 0)
    {
        return -2;
    }
    if (k_Count < 0)
    {
        return errno == EINTR ? -1 : -3;
    }
    return byte;
}

// Only accept complete SGR mouse reports. Reject unknown modifiers, releases
// and drag clicks.
auto Mouse(std::string_view sequence) -> Event
{
    const char* it = sequence.data() + 1;
    const char* const k_End = sequence.data() + sequence.size() - 1;
    int button = 0;
    int x = 0;
    int y = 0;
    for (int* field : {&button, &x, &y})
    {
        const auto k_Parsed = std::from_chars(it, k_End, *field);
        if (k_Parsed.ec != std::errc{} || *field < 0)
        {
            return {};
        }
        it = k_Parsed.ptr;
        if (field != &y)
        {
            if (it == k_End || *it != ';')
            {
                return {};
            }
            ++it;
        }
    }
    if (it != k_End || x == 0 || y == 0)
    {
        return {};
    }
    switch (button)
    {
    case 0:
        return {Key::Click, x, y};
    case 35:
        return {Key::Hover, x, y};
    case 64:
        return {Key::Previous};
    case 65:
        return {Key::Next};
    default:
        return {};
    }
}

auto EscapeKey(bool& pasting) -> Event
{
    const int k_Prefix = ReadByte(50);
    if (k_Prefix == -3)
    {
        return {Key::Quit, 1};
    }
    if (k_Prefix != '[' && k_Prefix != 'O')
    {
        return {Key::Back};
    }
    char bytes[40];
    size_t n = 0;
    while (n < sizeof(bytes))
    {
        const int k_C = ReadByte(50);
        if (k_C == -3)
        {
            return {Key::Quit, 1};
        }
        if (k_C < 0)
        {
            return {};
        }
        bytes[n++] = static_cast<char>(k_C);
        if (k_C >= 0x40 && k_C <= 0x7e)
        {
            break;
        }
    }
    const std::string_view k_Seq(bytes, n);
    if (k_Seq == "200~" || k_Seq == "201~")
    {
        pasting = k_Seq == "200~";
        return {};
    }
    if (k_Seq == "P" || k_Seq == "11~")
    {
        return {Key::Guide};
    }
    if (k_Seq == "I" || k_Seq == "O")
    {
        return {Key::Focus};
    }
    if (k_Seq == "A" || k_Seq == "Z")
    {
        return {Key::Previous};
    }
    if (k_Seq == "B")
    {
        return {Key::Next};
    }
    if (k_Seq == "H" || k_Seq == "1~")
    {
        return {Key::First};
    }
    if (k_Seq == "F" || k_Seq == "4~")
    {
        return {Key::Last};
    }
    return k_Seq.starts_with('<') && k_Seq.ends_with('M') ? Mouse(k_Seq) : Event{};
}
#endif

auto WriteFrame(std::string_view text) -> bool
{
    return std::fwrite(text.data(), 1, text.size(), stdout) == text.size() && std::fflush(stdout) == 0;
}

// Own mode changes even if an intermediate operation fails.
class Screen
{
#ifdef _WIN32
    HANDLE m_Input = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE m_Output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD m_OldInput = 0, m_OldOutput = 0;
    bool m_Saved = false;
    bool m_CtrlHandler = false;
    bool m_Pressed = false;
#else
    termios m_Saved{};
    bool m_Raw = false;
    bool m_Pasting = false;
    static constexpr std::array k_Signals{SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
    std::array<struct sigaction, k_Signals.size()> m_Old{};
    size_t m_Installed = 0;
#endif
    bool m_Visible = false;

public:
    Screen() = default;
    Screen(const Screen&) = delete;
    auto operator=(const Screen&) -> Screen& = delete;

    auto Open() -> bool
    {
        if (!StdoutTerminal() || TryEnvironmentValue("TERM").value_or(std::nullopt) == "dumb")
        {
            return false;
        }
#ifdef _WIN32
        if (!GetConsoleMode(m_Input, &m_OldInput) || !GetConsoleMode(m_Output, &m_OldOutput))
        {
            return false;
        }
        m_Saved = true;
        ConsoleInterrupted().store(0, std::memory_order_release);
        if (!SetConsoleCtrlHandler(ConsoleInterrupt, TRUE))
        {
            return false;
        }
        m_CtrlHandler = true;
        if (!EnableTerminalVt(true) ||
            !SetConsoleMode(m_Input, ENABLE_MOUSE_INPUT | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS))
        {
            return false;
        }
#else
        const auto k_Foreground = ::tcgetpgrp(STDIN_FILENO);
        if (::tcgetattr(STDIN_FILENO, &m_Saved) != 0 || (k_Foreground > 0 && k_Foreground != ::getpgrp()))
        {
            return false;
        }
        g_Interrupted = 0;
        struct sigaction action{};
        action.sa_handler = InterruptMenu;
        ::sigemptyset(&action.sa_mask);
        for (const int k_Signum : k_Signals)
        {
            if (::sigaction(k_Signum, &action, &m_Old[m_Installed]) != 0)
            {
                return false;
            }
            ++m_Installed;
        }
        termios mode = m_Saved;
        mode.c_lflag &= ~static_cast<tcflag_t>(static_cast<tcflag_t>(ICANON) | static_cast<tcflag_t>(ECHO) |
                                               static_cast<tcflag_t>(ISIG) | static_cast<tcflag_t>(IEXTEN));
        mode.c_iflag &= ~static_cast<tcflag_t>(IXON);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
        if (::tcsetattr(STDIN_FILENO, TCSANOW, &mode) != 0)
        {
            return false;
        }
        m_Raw = true;
#endif
        const auto k_Size = Dimensions();
        if (k_Size.m_Width <= 0 || k_Size.m_Height <= 0)
        {
            return false;
        }
        m_Visible = true;
        return WriteFrame("\033[?1049h\033[?25l"
#ifndef _WIN32
                          "\033[?1003h\033[?1006h\033[?2004h\033[?1004h"
#endif
        );
    }

    ~Screen()
    {
        if (m_Visible)
        {
            WriteFrame(
#ifndef _WIN32
                "\033[?1004l\033[?2004l\033[?1006l\033[?1003l"
#endif
                "\033[0m\033[?25h\033[?1049l");
        }
#ifdef _WIN32
        if (m_Saved)
        {
            SetConsoleMode(m_Input, m_OldInput);
            SetConsoleMode(m_Output, m_OldOutput);
        }
        if (m_CtrlHandler)
        {
            SetConsoleCtrlHandler(ConsoleInterrupt, FALSE);
        }
#else
        if (m_Raw)
        {
            while (::tcsetattr(STDIN_FILENO, TCSANOW, &m_Saved) < 0 && errno == EINTR)
            {
            }
        }
        while (m_Installed != 0)
        {
            --m_Installed;
            ::sigaction(k_Signals[m_Installed], &m_Old[m_Installed], nullptr);
        }
#endif
    }

    [[nodiscard]]
    auto Dimensions() const -> Size
    {
#ifdef _WIN32
        CONSOLE_SCREEN_BUFFER_INFO info{};
        if (GetConsoleScreenBufferInfo(m_Output, &info))
        {
            const auto& area = info.srWindow;
            return {area.Right - area.Left + 1, area.Bottom - area.Top + 1};
        }
#else
        winsize area{};
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &area) == 0)
        {
            return {area.ws_col, area.ws_row};
        }
#endif
        return {};
    }

    auto Read() -> Event
    {
#ifdef _WIN32
        if (const int k_Signal = ConsoleInterrupted().load(std::memory_order_acquire); k_Signal != 0)
        {
            return {Key::Interrupt, k_Signal};
        }
        const DWORD k_Wait = WaitForSingleObject(m_Input, 120);
        if (const int k_Signal = ConsoleInterrupted().load(std::memory_order_acquire); k_Signal != 0)
        {
            return {Key::Interrupt, k_Signal};
        }
        if (k_Wait == WAIT_TIMEOUT)
        {
            return {};
        }
        if (k_Wait != WAIT_OBJECT_0)
        {
            return {Key::Quit, 1};
        }
        INPUT_RECORD record{};
        DWORD count = 0;
        if (!ReadConsoleInputW(m_Input, &record, 1, &count) || count == 0)
        {
            return {Key::Quit, 1};
        }
        if (record.EventType == FOCUS_EVENT || record.EventType == WINDOW_BUFFER_SIZE_EVENT)
        {
            m_Pressed = false;
            return {Key::Focus};
        }
        if (record.EventType == KEY_EVENT && record.Event.KeyEvent.bKeyDown)
        {
            const auto& key = record.Event.KeyEvent;
            switch (key.wVirtualKeyCode)
            {
            case VK_F1:
                return {Key::Guide};
            case VK_UP:
                return {Key::Previous};
            case VK_DOWN:
                return {Key::Next};
            case VK_TAB:
                return {(key.dwControlKeyState & SHIFT_PRESSED) ? Key::Previous : Key::Next};
            case VK_HOME:
                return {Key::First};
            case VK_END:
                return {Key::Last};
            default:
                return Character(key.uChar.UnicodeChar);
            }
        }
        if (record.EventType == MOUSE_EVENT)
        {
            const auto& m = record.Event.MouseEvent;
            const bool k_Down = (m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
            const bool k_Click = k_Down && !m_Pressed && m.dwEventFlags == 0;
            m_Pressed = k_Down;
            if (m.dwEventFlags == MOUSE_WHEELED)
            {
                return {static_cast<SHORT>(HIWORD(m.dwButtonState)) > 0 ? Key::Previous : Key::Next};
            }
            CONSOLE_SCREEN_BUFFER_INFO info{};
            if (GetConsoleScreenBufferInfo(m_Output, &info))
            {
                return {k_Click ? Key::Click : Key::Hover, m.dwMousePosition.X - info.srWindow.Left + 1,
                        m.dwMousePosition.Y - info.srWindow.Top + 1};
            }
        }
        return {};
#else
        if (g_Interrupted != 0)
        {
            return {Key::Interrupt, 128 + g_Interrupted};
        }
        const int k_Ch = ReadByte(120);
        if (k_Ch == -2)
        {
            return {Key::Quit, 0};
        }
        if (k_Ch == -3)
        {
            return g_Interrupted != 0 ? Event{Key::Interrupt, 128 + g_Interrupted} : Event{Key::Quit, 1};
        }
        const auto k_Event = k_Ch == 27 ? EscapeKey(m_Pasting) : Character(k_Ch);
        if (g_Interrupted != 0)
        {
            return {Key::Interrupt, 128 + g_Interrupted};
        }
        if (k_Event.m_Key == Key::Quit && k_Event.m_X != 0)
        {
            return k_Event;
        }
        return m_Pasting && k_Ch != 3 ? Event{} : k_Event;
#endif
    }
};

struct Action
{
    std::string_view m_Name;
    const char* m_Command;
    std::string_view m_Summary, m_Goal, m_Result;
};

constexpr std::array k_Actions{
    Action{"Check", "check", "Check types and ownership", "Find issues before building.", "No program is launched."},
    Action{"Build", "build", "Compile the project", "Produce a development build.", "Run it later with agni run."},
    Action{"Test", "test", "Run the test suite", "Build and run package tests.", "Read failures in the terminal."},
    Action{"Run", "run", "Build and run the program", "Start the package entry point.",
           "The program owns the terminal."},
    Action{"Lint", "lint", "Inspect code quality", "Review compiler warnings.", "No fixes are applied."},
    Action{"Help", "--help", "See commands and options", "Print all command options.", "No package is needed."},
    Action{"Version", "--version", "Show the tool version", "Print the installed version.", "No package is needed."},
};

struct Context
{
    int m_First;
    std::string m_Title;
};

auto ReadMenuContext() -> Context
{
    constexpr int k_Help = 5;
    const auto k_Root = TryDiscover(".");
    if (!k_Root)
    {
        return {k_Help, "No package / agni new NAME"};
    }
    const auto k_VirtualWs = TryVirtualWorkspaceRoot(*k_Root);
    if (!k_VirtualWs)
    {
        // Leave the original diagnostic and its source spans to the check command.
        return {0, "Check the project manifest"};
    }
    if (*k_VirtualWs)
    {
        return {k_Help, "Open a workspace member"};
    }
    const auto k_Name = TryManifestPackageName(*k_Root);
    if (!k_Name)
    {
        // Leave the original diagnostic and its source spans to the check command.
        return {0, "Check the project manifest"};
    }
    return {0, "Package / " + *k_Name};
}

constexpr int k_ActionCount = static_cast<int>(k_Actions.size());
constexpr int k_Launch = k_ActionCount, k_CloseMenu = k_ActionCount + 1, k_GuideButton = k_ActionCount + 2;
constexpr std::string_view k_OpenLabel = "[Enter] Launch";
constexpr std::string_view k_GuideLabel = "[?] Guide";

struct Layout
{
    int m_First, m_Left, m_Top, m_Width, m_Rows, m_Footer;
    bool m_Usable;

    Layout(Size size, int start)
        : m_First(start), m_Left(std::max(1, (size.m_Width - 76) / 2 + 1)),
          m_Top(std::max(1, (size.m_Height - (k_ActionCount - start + 7)) / 2 + 1)),
          m_Width(std::min(size.m_Width - 1, 76)), m_Rows(m_Top + 3), m_Footer(m_Rows + k_ActionCount - start + 2),
          m_Usable(m_Width >= 32 && size.m_Height >= k_ActionCount - start + 6)
    {
    }

    [[nodiscard]]
    auto GuideCol() const -> int
    {
        return m_Width - static_cast<int>(k_GuideLabel.size()) - 1;
    }

    [[nodiscard]]
    auto Hit(Event where, bool guide) const -> int
    {
        const int k_Col = where.m_X - m_Left;
        if (!m_Usable || k_Col < 0 || k_Col >= m_Width)
        {
            return -1;
        }
        if (where.m_Y == m_Top && k_Col >= GuideCol())
        {
            return k_GuideButton;
        }
        if (where.m_Y == m_Footer)
        {
            if (k_Col <= static_cast<int>(k_OpenLabel.size()))
            {
                return k_Launch;
            }
            if (k_Col >= 17 && k_Col <= (guide ? 27 : 28))
            {
                return k_CloseMenu;
            }
        }
        return !guide && where.m_Y >= m_Rows && where.m_Y < m_Rows + k_ActionCount - m_First
                   ? m_First + where.m_Y - m_Rows
                   : -1;
    }

    [[nodiscard]]
    auto Draw(const Context& page, int selected, int hover, bool color, bool clear, bool guide) const -> std::string
    {
        std::string frame = clear ? "\033[H\033[2J" : "";
        frame.reserve(1600);
        auto paint = [&](int y, int x, std::string_view text, const char* style = "")
        {
            if (x >= m_Width)
            {
                return;
            }
            frame += "\033[" + std::to_string(y) + ";" + std::to_string(m_Left + x) + "H";
            if (x == 0 && (y == m_Footer - 1 || y == m_Top + 2))
            {
                frame += "\033[K";
            }
            if (color)
            {
                frame += style;
            }
            frame += text.substr(0, static_cast<size_t>(m_Width - x));
            if (color)
            {
                frame += "\033[0m";
            }
        };
        if (!m_Usable)
        {
            paint(1, 0, "Resize or Esc to close");
            return frame;
        }
        const auto& current = k_Actions[static_cast<size_t>(selected)];
        const auto k_Button = [&](int y, int col, int id, std::string_view label)
        {
            paint(y, col, hover == id ? "*" : " ");
            paint(y, col + 1, label, hover == id ? "\033[7m" : "\033[1m");
        };
        const std::string k_Rule(static_cast<size_t>(m_Width), '-');
        paint(m_Top, 0, "AGNI", "\033[1;33m");
        // All titles use validated ASCII metadata. Keep both ends of long names.
        std::string_view title = page.m_Title;
        const auto k_Room = static_cast<size_t>(GuideCol() - 8);
        if (title.size() > k_Room && title.starts_with("Package / "))
        {
            title.remove_prefix(10);
        }
        else if (title.size() > k_Room)
        {
            title = title.starts_with("No package") ? "No package"
                    : title.starts_with("Open a")   ? "Open a member"
                    : title.starts_with("Check")    ? "Bad manifest"
                                                    : "Read failed";
        }
        if (title.size() > k_Room)
        {
            paint(m_Top, 7,
                  std::string(title.substr(0, k_Room - 8)) + "..." + std::string(title.substr(title.size() - 5)));
        }
        else
        {
            paint(m_Top, 7, title);
        }
        k_Button(m_Top, GuideCol(), k_GuideButton, guide ? "[?] Back " : k_GuideLabel);
        paint(m_Top + 1, 0, k_Rule, "\033[2m");
        if (guide)
        {
            paint(m_Top + 2, 0, "Guide / " + std::string(current.m_Name), "\033[1;33m");
            paint(m_Rows, 0, current.m_Goal, "\033[1m");
            paint(m_Rows + 1, 0, current.m_Result);
            if (m_Rows + 6 < m_Footer - 2)
            {
                paint(m_Rows + 3, 0, "Shortcuts", "\033[1;36m");
                paint(m_Rows + 4, 0, "Up / Down    Wheel or K / J");
                paint(m_Rows + 5, 0, "1 - 7        Select an action");
                paint(m_Rows + 6, 0, "Tab          Next action");
            }
            else if (m_Width >= 50)
            {
                paint(m_Rows, 32, "J / K    Move", "\033[1;36m");
                paint(m_Rows + 1, 32, "1 - 2    Select", "\033[1;36m");
            }
        }
        else
        {
            for (int i = m_First; i < k_ActionCount; ++i)
            {
                const auto& action = k_Actions[static_cast<size_t>(i)];
                std::string row = selected == i ? ">" : " ";
                row += hover == i ? "* " : "  ";
                row += std::to_string(i - m_First + 1) + "  ";
                row += action.m_Name;
                row.resize(17, ' ');
                if (m_Width >= 46)
                {
                    row += action.m_Summary;
                }
                row.resize(static_cast<size_t>(m_Width), ' ');
                paint(m_Rows + i - m_First, 0, row, i == selected ? "\033[1;30;46m" : i == hover ? "\033[4;36m" : "");
            }
            if (m_Width < 46)
            {
                paint(m_Top + 2, 0, current.m_Summary);
            }
            else
            {
                paint(m_Top + 2, 0, "   #  Action     Description", "\033[2m");
            }
        }
        paint(m_Footer - 2, 0, k_Rule, "\033[2m");
        paint(m_Footer - 1, 0, "  $ agni " + std::string(current.m_Command), "\033[1;36m");
        k_Button(m_Footer, 0, k_Launch, k_OpenLabel);
        k_Button(m_Footer, 17, k_CloseMenu, guide ? "[Esc] Back" : "[Esc] Close");
        if (m_Width >= 56)
        {
            paint(m_Footer, 32, "Up/Down or wheel to move", "\033[2m");
        }
        if (m_Width >= 70)
        {
            paint(m_Footer, 60, m_First == 0 ? "1-7 select" : "1-2 select", "\033[1;33m");
        }
        return frame;
    }
};
} // namespace

auto TerminalMenu(std::string_view colorFlag) -> MenuResult
{
    Screen screen;
    if (!screen.Open())
    {
        return {"--help", 0};
    }
    const bool k_Color = ResolveColor(colorFlag, false, true);
    const auto k_Page = ReadMenuContext();
    Size size{};
    int selected = k_Page.m_First;
    int hover = -1;
    bool dirty = true;
    bool guide = false;
    bool clear = false;
    for (;;)
    {
        const auto k_Current = screen.Dimensions();
        if (k_Current.m_Width <= 0 || k_Current.m_Height <= 0)
        {
            return {nullptr, 1};
        }
        const bool k_Resized = k_Current != size;
        if (k_Resized)
        {
            size = k_Current;
            hover = -1;
            dirty = true;
        }
        const Layout k_View(size, k_Page.m_First);
        if (dirty && !WriteFrame(k_View.Draw(k_Page, selected, hover, k_Color, k_Resized || clear, guide)))
        {
            return {nullptr, 1};
        }
        dirty = false;
        clear = false;
        const auto k_Event = screen.Read();
        if (k_Event.m_Key == Key::Quit || k_Event.m_Key == Key::Interrupt)
        {
            return {nullptr, k_Event.m_X};
        }
        if (k_Event.m_Key == Key::Back && (!guide || !k_View.m_Usable))
        {
            return {nullptr, 0};
        }
        if (k_Event.m_Key == Key::Focus)
        {
            hover = -1;
            clear = dirty = true;
            continue;
        }
        if (!k_View.m_Usable || k_Event.m_Key == Key::Idle || screen.Dimensions() != size)
        {
            continue;
        }
        const int k_Before = selected;
        const int k_Pointer = hover;
        hover = -1;
        switch (k_Event.m_Key)
        {
        case Key::Idle:
        case Key::Focus:
        case Key::Quit:
        case Key::Interrupt:
            break;
        case Key::Guide:
        case Key::Back:
            guide = !guide;
            clear = true;
            break;
        case Key::First:
            selected = k_Page.m_First;
            break;
        case Key::Last:
            selected = k_ActionCount - 1;
            break;
        case Key::Previous:
            selected = std::max(k_Page.m_First, selected - 1);
            break;
        case Key::Next:
            selected = std::min(k_ActionCount - 1, selected + 1);
            break;
        case Key::Number:
            if (k_Page.m_First + k_Event.m_X < k_ActionCount)
            {
                selected = k_Page.m_First + k_Event.m_X;
            }
            break;
        case Key::Click:
        case Key::Hover:
            hover = k_View.Hit(k_Event, guide);
            if (k_Event.m_Key == Key::Hover)
            {
                break;
            }
            if (hover == k_GuideButton || (hover == k_CloseMenu && guide))
            {
                guide = !guide;
                clear = true;
                hover = -1;
                break;
            }
            if (hover == k_CloseMenu)
            {
                return {nullptr, 0};
            }
            if (hover != k_Launch)
            {
                if (hover >= 0)
                {
                    selected = hover;
                }
                break;
            }
            [[fallthrough]];
        case Key::Accept:
            return {k_Actions[static_cast<size_t>(selected)].m_Command, 0};
        }
        clear = clear || (guide && k_Before != selected);
        dirty = clear || k_Pointer != hover || k_Before != selected;
    }
}
} // namespace Agni::Project
