#include "cli/Relay.hpp"

#include <ostream>
#include <string>
#ifdef _WIN32
#include <cstddef>
#endif

namespace Agni::Cli
{
// Writes captured child output to one of our streams. On Windows the stream is
// text mode (it turns '\n' into CRLF) while the compiler already wrote CRLF
// through its own text-mode streams, so a CR before '\n' is dropped here: each
// relayed line ends in exactly one CRLF, not `\r\r\n`.
void Relay(std::ostream& stream, const std::string& text)
{
#ifdef _WIN32
    std::string lines;
    lines.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] != '\r' || i + 1 >= text.size() || text[i + 1] != '\n')
        {
            lines += text[i];
        }
    }
    stream << lines;
#else
    stream << text;
#endif
}
} // namespace Agni::Cli
