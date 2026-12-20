#pragma once

#include <cstddef>
#include <string>

namespace Agni {
struct Unit;
bool can_import_name(const Unit& unit, const std::string& name);
// The parser gives flat imports a declaration span, but a grouped import
// has a separate span for each item. Never insert inside a group.
struct ImportInsertion {
    size_t at = 0;
    bool top = false;
    bool crlf = false;
    bool inline_code = false;
    std::string line(const std::string& import) const {
        const std::string newline = crlf ? "\r\n" : "\n";
        return top ? import + newline : newline + import + (inline_code ? newline : "");
    }
};
ImportInsertion import_position(const std::string& text, size_t last_import_end);
} // namespace Agni
