// Systems hover blocks (R3d.4, D262). Read-only over the checked program:
// layouts come from the checker's nominal_layouts memo, so offsets here are the
// ones lowering uses.
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "ir/TypeStorage.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Systems.hpp"
#include "model/StorageLayout.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/ReceiverView.hpp"
#include "source/Span.hpp"
#include "syntax/Selection.hpp"

namespace Agni::lsp {
namespace {
std::string WideText(Wide value) {
  const bool negative = value < 0;
  auto magnitude = static_cast<unsigned __int128>(value);
  if (negative) {
    magnitude = ~magnitude + 1;
  }
  std::string digits;
  do {
    digits.insert(digits.begin(),
                  static_cast<char>('0' + static_cast<int>(magnitude % 10)));
    magnitude /= 10;
  } while (magnitude != 0);
  return negative ? "-" + digits : digits;
}
std::string HexText(Wide value) {
  auto magnitude = static_cast<unsigned __int128>(value);
  std::string digits;
  do {
    digits.insert(digits.begin(),
                  "0123456789abcdef"[static_cast<int>(magnitude % 16)]);
    magnitude /= 16;
  } while (magnitude != 0);
  return "0x" + digits;
}
std::string FloatingText(double value) {
  std::array<char, 40> buffer{};
  const auto done =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  return std::string(buffer.data(), done.ptr);
}
const Unit* UnitAt(const Program& program, const std::string& path) {
  for (const auto& unit : program.m_Units) {
    if (unit->m_Source && unit->m_Source->m_Path == path) {
      return unit.get();
    }
  }
  return nullptr;
}
bool Holds(Span outer, Span inner) {
  return outer.m_Start <= inner.m_Start && inner.m_End <= outer.m_End;
}
std::string Plural(uint64_t bytes) {
  return std::to_string(bytes) + (bytes == 1 ? " byte" : " bytes");
}
// The checker's nominal layout of `module.name`, when it has one inside the
// storage limit.
std::optional<StorageLayout> Nominal(const Program& program,
                                     const std::string& module,
                                     const std::string& name) {
  if (!program.m_NominalLayouts) {
    return std::nullopt;
  }
  const auto found = program.m_NominalLayouts->find(module + "." + name);
  if (found == program.m_NominalLayouts->end() ||
      found->second.m_Size > k_StorageLimit) {
    return std::nullopt;
  }
  return found->second;
}
std::string Conditions(const std::vector<TargetPredicate>& list,
                       const std::string& target) {
  if (list.empty()) {
    return {};
  }
  std::string text;
  for (const auto& condition : list) {
    text += std::string(text.empty() ? "`" : " + `") +
            TargetAnnotationText(condition) + "`";
  }
  return text + ": active for target '" + target + "'";
}
std::string StructureLayout(const Program& program, const Structure& structure,
                            StorageLayout total, const std::string& target) {
  std::string out = "size " + std::to_string(total.m_Size) + ", align " +
                    std::to_string(total.m_Align) + " (" + target + ")";
  uint64_t end = 0;
  for (const auto& field : structure.m_Fields) {
    bool missing = false;
    const StorageLayout part = Layout::LayoutWith(
        field.m_Type, [&](const Type& named) -> StorageLayout {
          if (!program.m_NominalLayouts) {
            missing = true;
            return {};
          }
          const auto found = program.m_NominalLayouts->find(named.m_Name);
          if (found == program.m_NominalLayouts->end()) {
            missing = true;
            return {};
          }
          return found->second;
        });
    if (missing) {
      return out;  // a field whose type has no layout (unchecked): totals only
    }
    const auto align = std::max<uint64_t>(part.m_Align, 1);
    const auto at = (end + align - 1) / align * align;
    if (at > end) {
      out += "\n- " + Plural(at - end) + " padding at " + std::to_string(end);
    }
    out += "\n- `" + field.m_Name + "`: offset " + std::to_string(at) +
           ", size " + std::to_string(part.m_Size) + ", align " +
           std::to_string(align);
    end = at + part.m_Size;
  }
  if (total.m_Size > end) {
    out += "\n- " + Plural(total.m_Size - end) + " padding at " +
           std::to_string(end);
  }
  return out;
}
}  // namespace
std::string SystemsBlock(const Analysis& analysis,
                         const SymbolReference& found) {
  if (!analysis.program || found.m_Target.empty()) {
    return {};
  }
  const auto& program = *analysis.program;
  const auto* unit = UnitAt(program, found.m_Target);
  if (!unit) {
    return {};
  }
  const auto& module = unit->m_Module;
  const auto& target = analysis.target;
  std::string facts, active;
  switch (found.m_Kind) {
    case SymbolReference::Kind::Structure:
      for (const auto& structure : module.m_Structures) {
        if (!Holds(structure.m_Span, found.m_Declaration)) {
          continue;
        }
        active = Conditions(structure.m_TargetConditions, target);
        if (structure.m_Poisoned || structure.m_Placeholder) {
          break;
        }
        if (const auto total =
                Nominal(program, structure.m_ModuleName, structure.m_Name)) {
          facts = StructureLayout(program, structure, *total, target);
        }
        break;
      }
      break;
    case SymbolReference::Kind::Enumeration:
      for (const auto& enumeration : module.m_Enumerations) {
        if (!Holds(enumeration.m_Span, found.m_Declaration)) {
          continue;
        }
        active = Conditions(enumeration.m_TargetConditions, target);
        if (enumeration.m_Poisoned || enumeration.m_Placeholder) {
          break;
        }
        if (const auto total =
                Nominal(program, enumeration.m_ModuleName, enumeration.m_Name)) {
          facts = "size " + std::to_string(total->m_Size) + ", align " +
                  std::to_string(total->m_Align) + " (" + target + ")";
        }
        break;
      }
      break;
    case SymbolReference::Kind::Constant:
      for (const auto& constant : module.m_Constants) {
        if (!Holds(constant.m_Span, found.m_Declaration)) {
          continue;
        }
        active = Conditions(constant.m_TargetConditions, target);
        if (constant.m_Poisoned || constant.m_Placeholder || !constant.m_Expr) {
          break;
        }
        const auto& value = *constant.m_Expr;
        if (value.m_Constant) {
          const auto number = *value.m_Constant;
          if (value.m_Type.m_Name ==
              "bool") {  // the checked type: an alias of bool too
            facts = std::string("value ") + (number != 0 ? "true" : "false");
          } else if (value.m_Type.m_Name == "char" && number >= 0 &&
                     number <= 0x10ffff) {
            // c-debt-batch1: a char constant shows its scalar like a char
            // literal.
            char scalar[16];
            std::snprintf(scalar, sizeof scalar, "U+%04X",
                          static_cast<unsigned>(number));
            facts =
                std::string("value ") + scalar + " (" + WideText(number) + ")";
          } else {
            facts = "value " + WideText(number);
            if (number >= 10) {
              facts += " (" + HexText(number) + ")";
            }
          }
        } else if (value.m_FloatingConstant) {
          facts = "value " + FloatingText(*value.m_FloatingConstant);
        }
        break;
      }
      break;
    case SymbolReference::Kind::Function:
    case SymbolReference::Kind::Method:
      for (const auto& function : module.m_Functions) {
        if (Holds(function.m_Span, found.m_Declaration)) {
          active = Conditions(function.m_TargetConditions, target);
          if (function.m_InferredReceiverView.m_Active) {
            const std::string formatted = FormatReceiverView(
                program, function, function.m_InferredReceiverView);
            if (!formatted.empty()) {
              facts = "receiver view: `" + formatted + "`";
            }
          }
          break;
        }
      }
      break;
    case SymbolReference::Kind::Alias:
      for (const auto& alias : module.m_Aliases) {
        if (Holds(alias.m_Span, found.m_Declaration)) {
          active = Conditions(alias.m_TargetConditions, target);
          break;
        }
      }
      break;
    default:
      break;
  }
  if (facts.empty()) {
    return active;
  }
  return active.empty() ? facts : facts + "\n\n" + active;
}
std::string NewAllocation(const Analysis& analysis, const SymbolReference& type,
                          std::string_view spelled) {
  if (!analysis.program || type.m_Target.empty() ||
      (type.m_Kind != SymbolReference::Kind::Structure &&
       type.m_Kind != SymbolReference::Kind::Enumeration)) {
    return {};
  }
  const auto& program = *analysis.program;
  const auto* unit = UnitAt(program, type.m_Target);
  if (!unit) {
    return {};
  }
  const auto& module = unit->m_Module;
  const auto allocation = [&](const std::string& module_name,
                              const std::string& name) {
    const auto total = Nominal(program, module_name, name);
    return total ? "allocates own " +
                       (spelled.empty() ? name : std::string(spelled)) + " (" +
                       Plural(total->m_Size) + ")"
                 : std::string();
  };
  for (const auto& structure : module.m_Structures) {
    if (Holds(structure.m_Span, type.m_Declaration)) {
      return allocation(structure.m_ModuleName, structure.m_Name);
    }
  }
  for (const auto& enumeration : module.m_Enumerations) {
    if (Holds(enumeration.m_Span, type.m_Declaration)) {
      return allocation(enumeration.m_ModuleName, enumeration.m_Name);
    }
  }
  return {};
}
}  // namespace Agni::lsp
