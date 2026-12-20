#include "driver/layout_report.h"

#include <cstddef>
#include <map>
#include <string>

#include "ir/data_layout.h"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni {

std::string LayoutReport(const Program& program) {
  std::map<std::string, std::string> records;
  for (const auto& unit : program.units) {
    const auto& module = unit->module;
    if (module.name == "std" || module.name.starts_with("std::") ||
        module.name.starts_with("std.")) {
      continue;
    }
    for (const auto& structure : module.structures) {
      const std::string key = structure.type.name.str();
      if (!structure.generics.empty() || structure.poisoned ||
          !program.nominal_layouts || !program.nominal_layouts->contains(key)) {
        continue;
      }
      const auto laid = record_layout(program, structure);
      const auto whole = laid.whole;
      std::string fields;
      for (size_t i = 0; i < structure.fields.size(); ++i) {
        const auto& field = structure.fields[i];
        const auto& place = laid.fields[i];
        std::string bits;
        if (place.bit_width != 0) {
          bits = ",\"bit_offset\":" + std::to_string(place.bit_offset) +
                 ",\"bit_width\":" + std::to_string(place.bit_width);
        }
        fields += std::string(fields.empty() ? "" : ",") +
                  "{\"name\":" + Agni::Support::JsonString(field.name) +
                  ",\"offset\":" + std::to_string(place.offset) + bits +
                  ",\"size\":" + std::to_string(place.storage.size) +
                  ",\"align\":" + std::to_string(place.storage.align) + "}";
      }
      const char* kind = structure.c_union    ? "c union"
                         : structure.c_layout ? "c struct"
                         : structure.distinct ? "distinct"
                                              : "struct";
      records[key] = "{\"name\":" + Agni::Support::JsonString(key) + ",\"kind\":\"" + kind +
                     "\",\"size\":" + std::to_string(whole.size) +
                     ",\"align\":" + std::to_string(whole.align) +
                     ",\"fields\":[" + fields + "]}";
    }
  }
  std::string out = "{\"records\":[";
  bool first = true;
  for (const auto& [name, record] : records) {
    out += (first ? "" : ",") + record;
    first = false;
  }
  return out + "]}\n";
}

}  // namespace Agni
