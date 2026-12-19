#include "protocol/json_string.h"

#include <iomanip>
#include <sstream>
#include <string>

namespace crux {

std::string json_string(const std::string& value) {
    std::ostringstream out;
    out << '"';
    for (char raw : value) {
        auto c = static_cast<unsigned char>(raw);
        switch (c) {
        case '"':
            out << "\\\"";
            break;
        case '\\':
            out << "\\\\";
            break;
        case '\n':
            out << "\\n";
            break;
        case '\r':
            out << "\\r";
            break;
        case '\t':
            out << "\\t";
            break;
        default:
            if (c < 32) {
                out << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
                    << static_cast<int>(c) << std::dec;
            } else {
                out << static_cast<char>(c);
            }
        }
    }
    return out.str() + '"';
}

} // namespace crux
