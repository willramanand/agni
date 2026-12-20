#include "cli/terminal_menu.h"

#include "diagnostic_render.hpp"
#include "platform/environment.h"
#include "package/discovery.h"
#include "package/error.h"
#include <filesystem>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace crux::project {
namespace fs = std::filesystem;
namespace {
struct Size {
    int width, height;
    bool operator==(const Size&) const = default;
};

enum class Key {
    idle,
    previous,
    next,
    first,
    last,
    number,
    hover,
    click,
    accept,
    guide,
    back,
    focus,
    quit,
    interrupt
};
struct Event {
    Key key = Key::idle;
    int x = 0, y = 0; // one-based terminal cells
};

Event character(int ch) {
    if (ch >= '1' && ch <= '7') {
        return {Key::number, ch - '1'};
    }
    switch (ch) {
    case 'K':
    case 'k':
        return {Key::previous};
    case 'J':
    case 'j':
    case '\t':
        return {Key::next};
    case '\n':
    case '\r':
        return {Key::accept};
    case '?':
        return {Key::guide};
    case 27:
        return {Key::back};
    case 3:
        return {Key::interrupt, 130};
    case 4:
    case 26:
    case 'q':
    case 'Q':
        return {Key::quit};
    default:
        return {};
    }
}

#ifndef _WIN32
// The handler only records the request. All terminal cleanup runs on the main thread.
volatile std::sig_atomic_t interrupted = 0;
void interrupt_menu(int number) {
    interrupted = number;
}

int read_byte(int timeout) {
    pollfd input{STDIN_FILENO, POLLIN, 0};
    const int ready = ::poll(&input, 1, timeout);
    if (ready == 0 || (ready < 0 && errno == EINTR)) {
        return -1;
    }
    unsigned char byte = 0;
    if (ready < 0 || ::read(STDIN_FILENO, &byte, 1) != 1) {
        return -2;
    }
    return byte;
}

// Only accept complete SGR mouse reports. Reject unknown modifiers, releases and drag clicks.
Event mouse(std::string_view sequence) {
    const char* it = sequence.data() + 1;
    const char* end = sequence.data() + sequence.size() - 1;
    int button = 0, x = 0, y = 0;
    for (int* field : {&button, &x, &y}) {
        const auto parsed = std::from_chars(it, end, *field);
        if (parsed.ec != std::errc{} || *field < 0) {
            return {};
        }
        it = parsed.ptr;
        if (field != &y && (it == end || *it++ != ';')) {
            return {};
        }
    }
    if (it != end || x == 0 || y == 0) {
        return {};
    }
    switch (button) {
    case 0:
        return {Key::click, x, y};
    case 35:
        return {Key::hover, x, y};
    case 64:
        return {Key::previous};
    case 65:
        return {Key::next};
    default:
        return {};
    }
}

Event escape_key(bool& pasting) {
    const int prefix = read_byte(50);
    if (prefix != '[' && prefix != 'O') {
        return {Key::back};
    }
    char bytes[40];
    size_t n = 0;
    while (n < sizeof(bytes)) {
        const int c = read_byte(50);
        if (c < 0) {
            return {};
        }
        bytes[n++] = static_cast<char>(c);
        if (c >= 0x40 && c <= 0x7e) {
            break;
        }
    }
    const std::string_view seq(bytes, n);
    if (seq == "200~" || seq == "201~") {
        pasting = seq == "200~";
        return {};
    }
    if (seq == "P" || seq == "11~") {
        return {Key::guide};
    }
    if (seq == "I" || seq == "O") {
        return {Key::focus};
    }
    if (seq == "A" || seq == "Z") {
        return {Key::previous};
    }
    if (seq == "B") {
        return {Key::next};
    }
    if (seq == "H" || seq == "1~") {
        return {Key::first};
    }
    if (seq == "F" || seq == "4~") {
        return {Key::last};
    }
    return seq.starts_with('<') && seq.ends_with('M') ? mouse(seq) : Event{};
}
#endif

bool write_frame(std::string_view text) {
    return std::fwrite(text.data(), 1, text.size(), stdout) == text.size() &&
           std::fflush(stdout) == 0;
}

// Own mode changes even if an intermediate operation fails.
class Screen {
#ifdef _WIN32
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD old_input = 0, old_output = 0;
    bool saved = false;
    bool pressed = false;
#else
    termios saved{};
    bool raw = false, pasting = false;
    static constexpr std::array signals{SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
    std::array<struct sigaction, signals.size()> old{};
    size_t installed = 0;
#endif
    bool visible = false;

  public:
    Screen() = default;
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;

    bool open() {
        if (!stdout_terminal() || EnvironmentValue("TERM") == "dumb") {
            return false;
        }
#ifdef _WIN32
        if (!GetConsoleMode(input, &old_input) || !GetConsoleMode(output, &old_output)) {
            return false;
        }
        saved = true;
        if (!enable_terminal_vt(true) ||
            !SetConsoleMode(input,
                            ENABLE_MOUSE_INPUT | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS)) {
            return false;
        }
#else
        const auto foreground = ::tcgetpgrp(STDIN_FILENO);
        if (::tcgetattr(STDIN_FILENO, &saved) != 0 ||
            (foreground > 0 && foreground != ::getpgrp())) {
            return false;
        }
        interrupted = 0;
        struct sigaction action{};
        action.sa_handler = interrupt_menu;
        ::sigemptyset(&action.sa_mask);
        for (int signum : signals) {
            if (::sigaction(signum, &action, &old[installed]) != 0) {
                return false;
            }
            ++installed;
        }
        termios mode = saved;
        mode.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG | IEXTEN);
        mode.c_iflag &= ~static_cast<tcflag_t>(IXON);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
        if (::tcsetattr(STDIN_FILENO, TCSANOW, &mode) != 0) {
            return false;
        }
        raw = true;
#endif
        const auto size = dimensions();
        if (size.width <= 0 || size.height <= 0) {
            return false;
        }
        visible = true;
        return write_frame("\033[?1049h\033[?25l"
#ifndef _WIN32
                           "\033[?1003h\033[?1006h\033[?2004h\033[?1004h"
#endif
        );
    }

    ~Screen() {
        if (visible) {
            write_frame(
#ifndef _WIN32
                "\033[?1004l\033[?2004l\033[?1006l\033[?1003l"
#endif
                "\033[0m\033[?25h\033[?1049l");
        }
#ifdef _WIN32
        if (saved) {
            SetConsoleMode(input, old_input);
            SetConsoleMode(output, old_output);
        }
#else
        if (raw) {
            while (::tcsetattr(STDIN_FILENO, TCSANOW, &saved) < 0 && errno == EINTR) {}
        }
        while (installed != 0) {
            --installed;
            ::sigaction(signals[installed], &old[installed], nullptr);
        }
#endif
    }

    Size dimensions() const {
#ifdef _WIN32
        CONSOLE_SCREEN_BUFFER_INFO info{};
        if (GetConsoleScreenBufferInfo(output, &info)) {
            const auto& area = info.srWindow;
            return {area.Right - area.Left + 1, area.Bottom - area.Top + 1};
        }
#else
        winsize area{};
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &area) == 0) {
            return {area.ws_col, area.ws_row};
        }
#endif
        return {};
    }

    Event read() {
#ifdef _WIN32
        INPUT_RECORD record{};
        DWORD count = 0;
        if (!ReadConsoleInputW(input, &record, 1, &count) || count == 0) {
            return {Key::quit};
        }
        if (record.EventType == FOCUS_EVENT || record.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            pressed = false;
            return {Key::focus};
        }
        if (record.EventType == KEY_EVENT && record.Event.KeyEvent.bKeyDown) {
            const auto& key = record.Event.KeyEvent;
            switch (key.wVirtualKeyCode) {
            case VK_F1:
                return {Key::guide};
            case VK_UP:
                return {Key::previous};
            case VK_DOWN:
                return {Key::next};
            case VK_TAB:
                return {(key.dwControlKeyState & SHIFT_PRESSED) ? Key::previous : Key::next};
            case VK_HOME:
                return {Key::first};
            case VK_END:
                return {Key::last};
            default:
                return character(key.uChar.UnicodeChar);
            }
        }
        if (record.EventType == MOUSE_EVENT) {
            const auto& m = record.Event.MouseEvent;
            const bool down = (m.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
            const bool click = down && !pressed && m.dwEventFlags == 0;
            pressed = down;
            if (m.dwEventFlags == MOUSE_WHEELED) {
                return {static_cast<SHORT>(HIWORD(m.dwButtonState)) > 0 ? Key::previous
                                                                        : Key::next};
            }
            CONSOLE_SCREEN_BUFFER_INFO info{};
            if (GetConsoleScreenBufferInfo(output, &info)) {
                return {click ? Key::click : Key::hover,
                        m.dwMousePosition.X - info.srWindow.Left + 1,
                        m.dwMousePosition.Y - info.srWindow.Top + 1};
            }
        }
        return {};
#else
        if (interrupted != 0) {
            return {Key::interrupt, 128 + interrupted};
        }
        const int ch = read_byte(120);
        if (ch == -2) {
            return {Key::quit};
        }
        const auto event = ch == 27 ? escape_key(pasting) : character(ch);
        if (interrupted != 0) {
            return {Key::interrupt, 128 + interrupted};
        }
        return pasting && ch != 3 ? Event{} : event;
#endif
    }
};

struct Action {
    std::string_view name;
    const char* command;
    std::string_view summary, goal, result;
};

constexpr std::array actions{
    Action{"Check", "check", "Check types and ownership", "Find issues before building.",
           "No program is launched."},
    Action{"Build", "build", "Compile the project", "Produce a development build.",
           "Run it later with agni run."},
    Action{"Test", "test", "Run the test suite", "Build and run package tests.",
           "Read failures in the terminal."},
    Action{"Run", "run", "Build and run the program", "Start the package entry point.",
           "The program owns the terminal."},
    Action{"Lint", "lint", "Inspect code quality", "Review compiler warnings.",
           "No fixes are applied."},
    Action{"Help", "--help", "See commands and options", "Print all command options.",
           "No package is needed."},
    Action{"Version", "--version", "Show the tool version", "Print the installed version.",
           "No package is needed."},
};

struct Context {
    int first;
    std::string title;
};

Context context() {
    constexpr int help = 5;
    fs::path root;
    try {
        root = Discover(".");
    } catch (const Error&) {
        return {help, "No package / agni new NAME"};
    } catch (const fs::filesystem_error&) {
        return {help, "Cannot read this directory"};
    }
    try {
        if (VirtualWorkspaceRoot(root)) {
            return {help, "Open a workspace member"};
        }
        return {0, "Package / " + ManifestPackageName(root)};
    } catch (const fs::filesystem_error&) {
        return {help, "Cannot read this workspace"};
    } catch (const Error&) {
        // Leave the original diagnostic and its source spans to the check command.
        return {0, "Check the project manifest"};
    }
}

constexpr int action_count = static_cast<int>(actions.size());
constexpr int launch = action_count, close_menu = action_count + 1, guide_button = action_count + 2;
constexpr std::string_view open_label = "[Enter] Launch";
constexpr std::string_view guide_label = "[?] Guide";

struct Layout {
    int first, left, top, width, rows, footer;
    bool usable;

    Layout(Size size, int start)
        : first(start), left(std::max(1, (size.width - 76) / 2 + 1)),
          top(std::max(1, (size.height - (action_count - start + 7)) / 2 + 1)),
          width(std::min(size.width - 1, 76)), rows(top + 3),
          footer(rows + action_count - start + 2),
          usable(width >= 32 && size.height >= action_count - start + 6) {}

    int guide_col() const {
        return width - static_cast<int>(guide_label.size()) - 1;
    }

    int hit(Event where, bool guide) const {
        const int col = where.x - left;
        if (!usable || col < 0 || col >= width) {
            return -1;
        }
        if (where.y == top && col >= guide_col()) {
            return guide_button;
        }
        if (where.y == footer) {
            if (col <= static_cast<int>(open_label.size())) {
                return launch;
            }
            if (col >= 17 && col <= (guide ? 27 : 28)) {
                return close_menu;
            }
        }
        return !guide && where.y >= rows && where.y < rows + action_count - first
                   ? first + where.y - rows
                   : -1;
    }

    std::string draw(const Context& page, int selected, int hover, bool color, bool clear,
                     bool guide) const {
        std::string frame = clear ? "\033[H\033[2J" : "";
        frame.reserve(1600);
        auto paint = [&](int y, int x, std::string_view text, const char* style = "") {
            if (x >= width) {
                return;
            }
            frame += "\033[" + std::to_string(y) + ";" + std::to_string(left + x) + "H";
            if (x == 0 && (y == footer - 1 || y == top + 2)) {
                frame += "\033[K";
            }
            if (color) {
                frame += style;
            }
            frame += text.substr(0, static_cast<size_t>(width - x));
            if (color) {
                frame += "\033[0m";
            }
        };
        if (!usable) {
            paint(1, 0, "Resize or Esc to close");
            return frame;
        }
        const auto& current = actions[static_cast<size_t>(selected)];
        auto button = [&](int y, int col, int id, std::string_view label) {
            paint(y, col, hover == id ? "*" : " ");
            paint(y, col + 1, label, hover == id ? "\033[7m" : "\033[1m");
        };
        const std::string rule(static_cast<size_t>(width), '-');
        paint(top, 0, "AGNI", "\033[1;33m");
        // All titles use validated ASCII metadata. Keep both ends of long names.
        std::string_view title = page.title;
        const auto room = static_cast<size_t>(guide_col() - 8);
        if (title.size() > room && title.starts_with("Package / ")) {
            title.remove_prefix(10);
        } else if (title.size() > room) {
            title = title.starts_with("No package") ? "No package"
                    : title.starts_with("Open a")   ? "Open a member"
                    : title.starts_with("Check")    ? "Bad manifest"
                                                    : "Read failed";
        }
        if (title.size() > room) {
            paint(top, 7,
                  std::string(title.substr(0, room - 8)) + "..." +
                      std::string(title.substr(title.size() - 5)));
        } else {
            paint(top, 7, title);
        }
        button(top, guide_col(), guide_button, guide ? "[?] Back " : guide_label);
        paint(top + 1, 0, rule, "\033[2m");
        if (guide) {
            paint(top + 2, 0, "Guide / " + std::string(current.name), "\033[1;33m");
            paint(rows, 0, current.goal, "\033[1m");
            paint(rows + 1, 0, current.result);
            if (rows + 6 < footer - 2) {
                paint(rows + 3, 0, "Shortcuts", "\033[1;36m");
                paint(rows + 4, 0, "Up / Down    Wheel or K / J");
                paint(rows + 5, 0, "1 - 7        Select an action");
                paint(rows + 6, 0, "Tab          Next action");
            } else if (width >= 50) {
                paint(rows, 32, "J / K    Move", "\033[1;36m");
                paint(rows + 1, 32, "1 - 2    Select", "\033[1;36m");
            }
        } else {
            for (int i = first; i < action_count; ++i) {
                const auto& action = actions[static_cast<size_t>(i)];
                std::string row = selected == i ? ">" : " ";
                row += hover == i ? "* " : "  ";
                row += std::to_string(i - first + 1) + "  ";
                row += action.name;
                row.resize(17, ' ');
                if (width >= 46) {
                    row += action.summary;
                }
                row.resize(static_cast<size_t>(width), ' ');
                paint(rows + i - first, 0, row,
                      i == selected ? "\033[1;30;46m"
                      : i == hover  ? "\033[4;36m"
                                    : "");
            }
            if (width < 46) {
                paint(top + 2, 0, current.summary);
            } else {
                paint(top + 2, 0, "   #  Action     Description", "\033[2m");
            }
        }
        paint(footer - 2, 0, rule, "\033[2m");
        paint(footer - 1, 0, "  $ agni " + std::string(current.command), "\033[1;36m");
        button(footer, 0, launch, open_label);
        button(footer, 17, close_menu, guide ? "[Esc] Back" : "[Esc] Close");
        if (width >= 56) {
            paint(footer, 32, "Up/Down or wheel to move", "\033[2m");
        }
        if (width >= 70) {
            paint(footer, 60, first == 0 ? "1-7 select" : "1-2 select", "\033[1;33m");
        }
        return frame;
    }
};
} // namespace

MenuResult terminal_menu(std::string_view color_flag) {
    Screen screen;
    if (!screen.open()) {
        return {"--help", 0};
    }
    const bool color = resolve_color(color_flag, false, true);
    const auto page = context();
    Size size{};
    int selected = page.first, hover = -1;
    bool dirty = true, guide = false, clear = false;
    for (;;) {
        const auto current = screen.dimensions();
        if (current.width <= 0 || current.height <= 0) {
            return {nullptr, 1};
        }
        const bool resized = current != size;
        if (resized) {
            size = current;
            hover = -1;
            dirty = true;
        }
        const Layout view(size, page.first);
        if (dirty &&
            !write_frame(view.draw(page, selected, hover, color, resized || clear, guide))) {
            return {nullptr, 1};
        }
        dirty = false;
        clear = false;
        const auto event = screen.read();
        if (event.key == Key::quit || event.key == Key::interrupt) {
            return {nullptr, event.x};
        }
        if (event.key == Key::back && (!guide || !view.usable)) {
            return {nullptr, 0};
        }
        if (event.key == Key::focus) {
            hover = -1;
            clear = dirty = true;
            continue;
        }
        if (!view.usable || event.key == Key::idle || screen.dimensions() != size) {
            continue;
        }
        const int before = selected, pointer = hover;
        hover = -1;
        switch (event.key) {
        case Key::guide:
        case Key::back:
            guide = !guide;
            clear = true;
            break;
        case Key::first:
            selected = page.first;
            break;
        case Key::last:
            selected = action_count - 1;
            break;
        case Key::previous:
            selected = std::max(page.first, selected - 1);
            break;
        case Key::next:
            selected = std::min(action_count - 1, selected + 1);
            break;
        case Key::number:
            if (page.first + event.x < action_count) {
                selected = page.first + event.x;
            }
            break;
        case Key::click:
        case Key::hover:
            hover = view.hit(event, guide);
            if (event.key == Key::hover) {
                break;
            }
            if (hover == guide_button || (hover == close_menu && guide)) {
                guide = !guide;
                clear = true;
                hover = -1;
                break;
            }
            if (hover == close_menu) {
                return {nullptr, 0};
            }
            if (hover != launch) {
                if (hover >= 0) {
                    selected = hover;
                }
                break;
            }
            [[fallthrough]];
        case Key::accept:
            return {actions[static_cast<size_t>(selected)].command, 0};
        default:
            break;
        }
        clear = clear || (guide && before != selected);
        dirty = clear || pointer != hover || before != selected;
    }
}
} // namespace crux::project
