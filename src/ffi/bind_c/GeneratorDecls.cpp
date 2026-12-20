#include "ffi/bind_c/Generator.hpp"
#include "ffi/bind_c/BindC.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::bind_c {

// `pub c enum E: T { a = 1, .. }` (R6a.7 slice 3): T = the enum's integer
// type on this target, values exact.
void Generator::EnumDecl(CXCursor cursor, const std::string& source_name) {
  const Location where = CursorLocation(cursor);
  if (enums_.contains(where)) {
    return;
  }
  enums_[where] = "";
  if (!AsciiCIdentifier(source_name)) {
    Skip("enum", source_name, "name is not an ASCII C identifier");
    return;
  }
  std::string reason;
  auto members = EnumMembers(cursor, reason);
  if (!members) {
    Skip("enum", source_name, reason);
    return;
  }
  const std::string agni_name = AgniName(source_name);
  if (!Claim(agni_name, "enum", source_name)) {
    return;
  }
  enums_[where] = agni_name;
  std::string item =
      "pub c enum " + agni_name + ": " + members->first + " {\n";
  for (size_t i = 0; i < members->second.size(); ++i) {
    const auto& [name, value] = members->second[i];
    item += "    " + AgniName(name) + " = " + value;
    item += i + 1 < members->second.size() ? ",\n" : "\n";
  }
  items_.push_back(item + "}\n");
  Note("enum", agni_name, source_name, Origin(cursor),
       "repr = " + TomlQuote(members->first) + "\n");
}

// An anonymous enum's constants as `pub const NAME: T = v;` (C uses them as
// plain ints).
void Generator::EnumConstants(CXCursor cursor) {
  std::string reason;
  auto members = EnumMembers(cursor, reason);
  if (!members) {
    Skip("enum", "", reason);
    return;
  }
  for (const auto& [name, value] : members->second) {
    // C11 6.4.4.3: an enumeration constant has type `int` (clang extension:
    // wider values keep the enum's integer type).
    const long long number = std::stoll(value.front() == '-' ? value : "0");
    const bool fits =
        value.front() == '-'
            ? number >= INT32_MIN
            : value.size() < 10 || std::stoull(value) <= INT32_MAX;
    const std::string type = fits ? "c_int" : members->first;
    if (Claim(AgniName(name), "enum constant", name)) {
      enum_constant_values_[AgniName(name)] = value;
      std::string item = "pub const " + AgniName(name);
      item += ": ";
      item += type;
      item += " = ";
      item += value;
      item += ";\n";
      constants_.push_back(std::move(item));
      constant_notes_.push_back({AgniName(name), name, type});
    }
  }
}

std::optional<Generator::Members> Generator::EnumMembers(CXCursor cursor, std::string& reason) {
  const CXType integer = clang_.clang_getCanonicalType(
      clang_.clang_getEnumDeclIntegerType(cursor));
  const char* repr = Scalar(integer.kind);
  if (!repr || integer.kind == kCxTypeBool || integer.kind == kCxTypeInt128 ||
      integer.kind == kCxTypeUInt128) {
    reason = std::string("enum integer type has no ") +
             std::string(BrandTitle()) + " c enum form";
    return std::nullopt;
  }
  const bool is_unsigned =
      integer.kind == kCxTypeUChar || integer.kind == kCxTypeUShort ||
      integer.kind == kCxTypeUInt || integer.kind == kCxTypeULong ||
      integer.kind == kCxTypeULongLong || integer.kind == kCxTypeCharU;
  struct State {
    Generator* self;
    bool is_unsigned;
    Members members;
    std::set<std::string> names;
    std::string reason;
  } state{this, is_unsigned, {repr, {}}, {}, {}};
  clang_.clang_visitChildren(
      cursor,
      [](CXCursor child, CXCursor, CXClientData data) {
        auto& s = *static_cast<State*>(data);
        if (child.kind != kCxCursorEnumConstantDecl) {
          return kCxChildVisitContinue;
        }
        Generator& g = *s.self;
        const std::string name = g.Spelling(child);
        if (!AsciiCIdentifier(name) ||
            !s.names.insert(AgniName(name)).second) {
          s.reason =
              "a constant name is not an ASCII C identifier or clashes";
          return kCxChildVisitBreak;
        }
        const std::string value =
            s.is_unsigned
                ? std::to_string(
                      g.clang_.clang_getEnumConstantDeclUnsignedValue(child))
                : std::to_string(
                      g.clang_.clang_getEnumConstantDeclValue(child));
        s.members.second.emplace_back(name, value);
        return kCxChildVisitContinue;
      },
      &state);
  if (!state.reason.empty()) {
    reason = state.reason;
    return std::nullopt;
  }
  if (state.members.second.empty()) {
    reason = "an enum without constants";
    return std::nullopt;
  }
  return state.members;
}

void Generator::BindFunction(CXCursor cursor, const std::string& name) {
  if (!seen_functions_.insert(name).second) {
    return;
  }
  if (!AsciiCIdentifier(name)) {
    Skip("function", name, "name is not an ASCII C identifier");
    return;
  }
  if (clang_.clang_getCursorLinkage(cursor) != 4) {  // CXLinkage_External
    Skip("function", name, "no external linkage (static / inline)");
    return;
  }
  std::string logical = name;
  const bool stripped = !strip_prefix_.empty() &&
                        logical.starts_with(strip_prefix_) &&
                        logical.size() > strip_prefix_.size();
  if (stripped) {
    logical = logical.substr(strip_prefix_.size());
  }
  if (logical == "main" || logical.starts_with("crux_")) {
    Skip("function", name,
         "symbol reserved by the " + std::string(BrandTitle()) + " runtime");
    return;
  }
  // unwrap: a calling-convention attribute (`__cdecl`, `ms_abi`) makes
  // libclang report an attributed type, not the prototype, once
  // IncludeAttributedTypes is on.
  const CXType type = Unwrap(clang_.clang_getCursorType(cursor));
  if (type.kind != kCxTypeFunctionProto) {
    Skip("function", name, "declared without a prototype");
    return;
  }
  if (clang_.clang_isFunctionTypeVariadic(type)) {
    Skip("function", name, "variadic functions are not supported by bind-c");
    return;
  }
  const char* abi = CConvention(type);
  if (!abi) {
    Skip("function", name,
         "calling convention has no " + std::string(BrandTitle()) +
             " ABI name");
    return;
  }
  std::string reason;
  std::ostringstream params;
  std::ostringstream types;  // the parameter types alone (dylib table field)
  std::string layout;        // manifest `params`
  std::set<std::string> param_names;
  const int count = clang_.clang_getNumArgTypes(type);
  // H9.3a: SAL sites between the name and each parameter's end belong to it;
  // a result annotation sits between the previous function and the name.
  const Location here = CursorLocation(cursor);
  const auto& sites = sal_[here.file];
  const int named = clang_.clang_Cursor_getNumArguments(cursor);
  std::set<std::string> c_params;
  for (int i = 0; i < named; ++i) {
    c_params.insert(
        Spelling(clang_.clang_Cursor_getArgument(cursor, unsigned(i))));
  }
  const auto* stated = overlay_ && overlay_->params.contains(name)
                           ? &overlay_->params.at(name)
                           : nullptr;
  if (stated) {
    for (const auto& [stated_param, ignored] : *stated) {
      if (!c_params.contains(stated_param)) {
        Skip("overlay", name,
             "parameter " + stated_param +
                 " does not exist: the overlay entry is not applied");
      }
    }
  }
  unsigned window = here.offset;
  std::optional<Contract> result_contract;
  if (const unsigned floor = sal_floor_[here.file]; floor < here.offset) {
    for (auto site = sites.lower_bound(floor);
         site != sites.end() && site->first < here.offset; ++site) {
      if (std::string_view(SalKind(site->second.name)) == "nullable") {
        result_contract = Contract{"nullable", ""};
      }
    }
  }
  if (overlay_ && overlay_->results.contains(name)) {
    result_contract = MergeContract(name + " result", result_contract,
                                    Contract{overlay_->results.at(name), ""});
  }
  sal_floor_[here.file] = OffsetOf(
      clang_.clang_getRangeEnd(clang_.clang_getCursorExtent(cursor)));
  for (int i = 0; i < count; ++i) {
    std::optional<Contract> contract;
    const std::string c_param =
        i < named
            ? Spelling(clang_.clang_Cursor_getArgument(cursor, unsigned(i)))
            : "";
    if (i < named) {
      const unsigned end =
          OffsetOf(clang_.clang_getRangeEnd(clang_.clang_getCursorExtent(
              clang_.clang_Cursor_getArgument(cursor, unsigned(i)))));
      for (auto site = sites.upper_bound(window);
           site != sites.end() && site->first <= end; ++site) {
        if (std::string_view(SalKind(site->second.name)) == "nullable") {
          continue;
        }
        std::string why;
        contract = SalContract(site->second, c_params, why);
        if (!why.empty()) {
          Skip("contract", name,
               Cat("parameter ", c_param, ": ", why,
                   " (raw declaration only)"));
        }
      }
      window = std::max(window, end);
    }
    if (stated && stated->contains(c_param)) {
      Contract over = stated->at(c_param);
      if ((over.kind.starts_with("reads") ||
           over.kind.starts_with("writes")) &&
          !SalLength(over.len, c_params)) {
        Skip("contract", name,
             "parameter " + c_param + ": overlay length " + over.len +
                 " names no parameter (raw declaration only)");
        over = {"unknown", ""};
      }
      contract = MergeContract(Cat(name, ".", c_param), contract, over);
    }
    if (contract && contract->kind == "unknown" && stated &&
        stated->contains(c_param) && stated->at(c_param).kind == "unknown") {
      Skip("contract", name,
           "parameter " + c_param +
               ": overlay marks it unknown (raw declaration only)");
    }
    const auto mapped = MapParam(
        clang_.clang_getArgType(type, static_cast<unsigned>(i)), reason);
    if (!mapped) {
      Skip("function", name, reason);
      return;
    }
    std::string param;
    if (i < clang_.clang_Cursor_getNumArguments(cursor)) {
      param = Spelling(
          clang_.clang_Cursor_getArgument(cursor, static_cast<unsigned>(i)));
    }
    param = AsciiCIdentifier(param) ? AgniName(param) : "";
    if (param.empty() || !param_names.insert(param).second) {
      param = "arg" + std::to_string(i);
      param_names.insert(param);
    }
    params << (i ? ", " : "") << param << ": " << *mapped;
    types << (i ? ", " : "") << *mapped;
    layout +=
        (i ? ", " : "") +
        Part(param, clang_.clang_getArgType(type, static_cast<unsigned>(i)),
             contract);
  }
  std::string result;
  const CXType result_type = clang_.clang_getResultType(type);
  if (clang_.clang_getCanonicalType(result_type).kind != kCxTypeVoid) {
    const auto mapped = MapType(result_type, Use::kValue, reason);
    if (!mapped) {
      Skip("function", name, reason);
      return;
    }
    result = ": " + *mapped;
  }
  const std::string agni_name = AgniName(logical);
  if (!Claim(agni_name, "function", name)) {
    return;
  }
  std::ostringstream item;
  if (agni_name != name) {
    item << "@link::name(\"" << name << "\")\n";
  }
  item << "pub extern " << abi << " fn " << agni_name << "(" << params.str()
       << ")" << result << ";\n";
  items_.push_back(item.str());
  if (!dylib_table_.empty()) {
    TableField(agni_name, name, abi, types.str(), result);
  }
  // Ownership of pointers is not in a C header: always "unknown" (a 9e
  // overlay may say).
  std::string conv = abi;
  std::ranges::transform(conv, conv.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  std::string extra = "linkage = \"external\"\nconv = \"" + conv +
                      "\"\nownership = \"unknown\"\n";
  extra += "params = [" + layout + "]\n";
  if (const std::string null = Nullability(result_type); !null.empty()) {
    extra += "result_nullability = " + TomlQuote(null) + "\n";
  }
  if (result_contract) {
    extra += "result_contract = " + TomlQuote(result_contract->kind) + "\n";
  }
  Note("function", agni_name, name, Origin(cursor), extra);
}

// `c struct` / `c union` for a record definition; `agni_name` is its Agni
// name (the typedef name for an anonymous `typedef struct { .. } T;`). A
// bit-field binds as `@layout::bits(N)` (H3 storage layout = the C layout,
// D-C253). RF1.e: the first named field of a record, looking through leading
// anonymous members; it sits at the record's offset 0, so the enclosing
// record's offset of it is the member's.
std::string Generator::FirstLeafField(CXCursor record_cursor) {
  std::pair<Generator*, std::string> state{this, {}};
  clang_.clang_visitChildren(
      record_cursor,
      [](CXCursor child, CXCursor, CXClientData data) {
        auto& s = *static_cast<std::pair<Generator*, std::string>*>(data);
        if (child.kind == kCxCursorFieldDecl) {
          s.second = s.first->Spelling(child);
          return kCxChildVisitBreak;
        }
        if ((child.kind == kCxCursorStructDecl ||
             child.kind == kCxCursorUnionDecl) &&
            s.first->clang_.clang_Cursor_isAnonymousRecordDecl(child)) {
          s.second = s.first->FirstLeafField(child);
          return kCxChildVisitBreak;
        }
        return kCxChildVisitContinue;
      },
      &state);
  return state.second;
}

void Generator::Record(CXCursor cursor, const std::string& c_name,
            const std::string& source_name) {
  const Location where = CursorLocation(cursor);
  if (records_.contains(where)) {
    return;
  }
  const std::string kind =
      cursor.kind == kCxCursorUnionDecl ? "union" : "struct";
  if (!AsciiCIdentifier(source_name)) {
    records_[where] = "";
    Skip(kind, source_name, "name is not an ASCII C identifier");
    return;
  }
  if (com_ && kind == "struct" && source_name == "_GUID") {
    // H9.3b: the SDK GUID is std::os::windows::com::Guid (same C layout), so
    // IIDs and `REFIID` parameters meet `Interface.iid()` without a cast.
    records_[where] = "com::Guid";
    com_guid_ = true;
    return;
  }
  const std::string agni_name = AgniName(source_name);
  // Registered first so a self-referential field (`struct Node* next`)
  // resolves.
  records_[where] = agni_name;
  // H9.3b: `XVtbl` in COM mode: its function-pointer fields are X's method
  // slots.
  const std::string vtbl_of = com_ && kind == "struct" &&
                                      agni_name.size() > 4 &&
                                      agni_name.ends_with("Vtbl")
                                  ? agni_name.substr(0, agni_name.size() - 4)
                                  : std::string();
  struct Fields {
    Generator* self;
    std::ostringstream body;
    std::string layout;  // manifest `fields`
    std::string reason;
    std::set<std::string> names;
    bool in_union;
    bool ok = true;
    long long natural_align =
        1;  // max field alignment (C natural record alignment)
    struct Placed {
      CXType type;
      long long offset_bits;
      long long width;  // bit-field width, -1 for an ordinary field
    };
    std::vector<Placed> offsets;
    std::string vtbl_of;         // H9.3b: the interface whose vtable this is
    std::vector<ComSlot> slots;  // its method slots
    std::string
        agni_name;      // this record's Agni name (anonymous members' prefix)
    int anonymous = 0;  // anonymous members so far
    bool partial = false;  // H9.3d: a slot bound as untyped `void*?`
  } fields{this, {},   {}, {},      {}, cursor.kind == kCxCursorUnionDecl,
           true, 1,    {}, vtbl_of, {}, agni_name,
           0,    false};
  clang_.clang_visitChildren(
      cursor,
      [](CXCursor child, CXCursor parent, CXClientData data) {
        auto& state = *static_cast<Fields*>(data);
        Generator& g = *state.self;
        if ((child.kind == kCxCursorStructDecl ||
             child.kind == kCxCursorUnionDecl) &&
            g.clang_.clang_Cursor_isAnonymousRecordDecl(child)) {
          // RF1.e (D-C375): a C11 anonymous member (`union { WORD AllFlags;
          // struct
          // {..}; };`) has no FieldDecl here (dropping it would shift every
          // later field). It binds as a synthesized named record `Outer_N` in
          // a field `anonymous` / `anonymousN`, at its first leaf field's
          // offset.
          const int index = state.anonymous++;
          const std::string inner_source =
              state.agni_name + "_" + std::to_string(index);
          g.Record(child, "", inner_source);
          const std::string inner = g.records_[g.CursorLocation(child)];
          if (inner.empty()) {
            state.reason = "anonymous member " + inner_source +
                           " is not bound (see its line)";
            state.ok = false;
            return kCxChildVisitBreak;
          }
          const std::string leaf = g.FirstLeafField(child);
          const long long offset =
              leaf.empty()
                  ? -1
                  : g.clang_.clang_Type_getOffsetOf(
                        g.clang_.clang_getCursorType(parent), leaf.c_str());
          const std::string name =
              index == 0 ? "anonymous" : "anonymous" + std::to_string(index);
          if (offset < 0 || !state.names.insert(name).second) {
            state.reason =
                "anonymous member " + inner_source + " has no field slot";
            state.ok = false;
            return kCxChildVisitBreak;
          }
          const CXType inner_type = g.clang_.clang_getCursorType(child);
          state.natural_align =
              std::max(state.natural_align,
                       g.clang_.clang_Type_getAlignOf(inner_type));
          state.offsets.push_back({inner_type, offset, -1});
          state.body << "    pub " << name << ": " << inner << ";\n";
          state.layout += (state.layout.empty() ? "" : ", ") +
                          std::string("{ name = ") + TomlQuote(name) +
                          ", offset_bits = " + std::to_string(offset) + " }";
          return kCxChildVisitContinue;
        }
        if (child.kind != kCxCursorFieldDecl) {
          return kCxChildVisitContinue;
        }
        const std::string field = g.Spelling(child);
        std::string bits;
        if (g.clang_.clang_Cursor_isBitField(child)) {
          if (field.empty()) {
            state.reason = "an unnamed (padding) bit-field is not bound yet";
            state.ok = false;
            return kCxChildVisitBreak;
          }
          if (state.in_union) {
            // E0801: `@layout::bits` is for struct / c struct fields only.
            state.reason = "a bit-field in a union is not bound yet";
            state.ok = false;
            return kCxChildVisitBreak;
          }
          bits = "@layout::bits(" +
                 std::to_string(g.clang_.clang_getFieldDeclBitWidth(child)) +
                 ") ";
        }
        if (!AsciiCIdentifier(field)) {
          state.reason = "a field name is not an ASCII C identifier";
          state.ok = false;
          return kCxChildVisitBreak;
        }
        const CXType field_type = g.clang_.clang_getCursorType(child);
        std::optional<std::string> mapped;
        const CXType canonical = g.clang_.clang_getCanonicalType(field_type);
        if (!bits.empty() && canonical.kind == kCxTypeEnum) {
          // E0842: `bits` needs an integer field type, so a bit-field of enum
          // type binds as the enum's integer type (same storage in C).
          const char* integer = Scalar(
              g.clang_
                  .clang_getCanonicalType(
                      g.clang_.clang_getEnumDeclIntegerType(
                          g.clang_.clang_getTypeDeclaration(canonical)))
                  .kind);
          if (integer && std::string_view(integer) != "c_bool") {
            mapped = integer;
          } else {
            state.reason = "an enum bit-field has no " +
                           std::string(BrandTitle()) + " integer type";
          }
        } else if (!state.vtbl_of.empty() &&
                   canonical.kind == kCxTypePointer &&
                   g.clang_.clang_getCanonicalType(
                               g.clang_.clang_getPointeeType(canonical))
                           .kind == kCxTypeFunctionProto) {
          // H9.3b: a method slot: never null in a live vtable, `this`
          // non-null.
          const CXType function =
              g.Unwrap(g.clang_.clang_getPointeeType(field_type));
          g.com_this_ = state.vtbl_of;
          g.com_slot_ = true;
          std::vector<std::string> types;
          mapped = g.FnPointer(function, state.reason, &types);
          g.com_slot_ = false;
          g.com_this_.clear();
          const bool typed = mapped.has_value();
          if (!typed) {
            // One unbindable method (an unbound parameter type) must not drop
            // the interface: every slot is one pointer, so the slot stays as
            // an untyped `void*?` (same layout) and only that method gets no
            // wrapper.
            g.Skip("method", field,
                   "of " + state.vtbl_of + ": " + state.reason);
            state.reason.clear();
            mapped = "void*?";
            state.partial = true;
            state.body
                << "    /// Not bound (see the skip line); layout only.\n";
          }
          const Location at = g.CursorLocation(child);
          ComSlot slot{field, function,        {}, at.file, at.offset,
                       {},    std::move(types)};
          std::pair<Generator*, ComSlot*> names{&g, &slot};
          g.clang_.clang_visitChildren(
              child,
              [](CXCursor parm, CXCursor, CXClientData data) {
                auto& s =
                    *static_cast<std::pair<Generator*, ComSlot*>*>(data);
                if (parm.kind == kCxCursorParmDecl) {
                  s.second->params.push_back(s.first->Spelling(parm));
                  const unsigned from = s.second->windows.empty()
                                            ? s.second->begin
                                            : s.second->windows.back().second;
                  s.second->windows.emplace_back(
                      from,
                      s.first->OffsetOf(s.first->clang_.clang_getRangeEnd(
                          s.first->clang_.clang_getCursorExtent(parm))));
                }
                return kCxChildVisitContinue;
              },
              &names);
          if (typed) {
            state.slots.push_back(std::move(slot));
          }
        } else {
          // RF1.e (D-C375): a named field of an unnamed record type (`struct
          // { UINT Slot; } VertexBuffer;`, also an array of one) binds that
          // record as `Outer_field` first, so map_type finds it.
          CXType element = canonical;
          while (element.kind == kCxTypeConstantArray) {
            element = g.clang_.clang_getCanonicalType(
                g.clang_.clang_getArrayElementType(element));
          }
          if (element.kind == kCxTypeRecord) {
            const CXCursor definition = g.clang_.clang_getCursorDefinition(
                g.clang_.clang_getTypeDeclaration(element));
            if (!g.Invalid(definition) &&
                g.clang_.clang_Cursor_isAnonymous(definition) &&
                !g.clang_.clang_Cursor_isAnonymousRecordDecl(definition)) {
              g.Record(definition, "", state.agni_name + "_" + field);
            }
          }
          mapped = g.MapType(field_type, Use::kField, state.reason);
          if (!mapped && canonical.kind == kCxTypePointer) {
            const CXType pointee = g.clang_.clang_getCanonicalType(
                g.clang_.clang_getPointeeType(canonical));
            if (pointee.kind == kCxTypeFunctionProto &&
                g.clang_.clang_isFunctionTypeVariadic(pointee)) {
              state.reason.clear();
              mapped = "void*?";
              state.body << "    /// Not bound (variadic function pointer); "
                            "layout only.\n";
            }
          }
        }
        if (!mapped) {
          state.ok = false;
          return kCxChildVisitBreak;
        }
        const std::string name = AgniName(field);
        if (!state.names.insert(name).second) {
          state.reason = "field " + field + " maps to a " +
                         std::string(BrandTitle()) + " name already taken";
          state.ok = false;
          return kCxChildVisitBreak;
        }
        state.natural_align = std::max(
            state.natural_align, g.clang_.clang_Type_getAlignOf(field_type));
        state.offsets.push_back(
            {field_type, g.clang_.clang_Cursor_getOffsetOfField(child),
             bits.empty() ? -1 : g.clang_.clang_getFieldDeclBitWidth(child)});
        state.body << "    " << bits << "pub " << name << ": " << *mapped
                   << ";\n";
        std::string entry =
            "{ name = " + TomlQuote(name) + ", offset_bits = " +
            std::to_string(g.clang_.clang_Cursor_getOffsetOfField(child));
        if (!bits.empty()) {
          entry += ", bits = " +
                   std::to_string(g.clang_.clang_getFieldDeclBitWidth(child));
        }
        if (const std::string null = g.Nullability(field_type);
            !null.empty()) {
          entry += ", nullability = " + TomlQuote(null);
        }
        state.layout += (state.layout.empty() ? "" : ", ") + entry + " }";
        return kCxChildVisitContinue;
      },
      &fields);
  if (fields.ok && fields.body.str().empty()) {
    fields.reason = "a record without fields has no C layout";
    fields.ok = false;
  }
  // R6a.9d: `__declspec(align(16))` / `_Alignas` on the record ->
  // `@layout::align(N)`,
  // `#pragma pack(N)` -> `@layout::packed(N)`. Then every non-bit-field
  // offset and the size must be the natural layout under that rule; else (an
  // aligned field) skip, never emit a record whose Agni layout differs from
  // clang's.
  const CXType record_type = clang_.clang_getCursorType(cursor);
  const long long size = clang_.clang_Type_getSizeOf(record_type);
  const long long align = clang_.clang_Type_getAlignOf(record_type);
  std::string directive;
  long long cap = 0;
  if (fields.ok && align > fields.natural_align) {
    directive = "@layout::align(" + std::to_string(align) + ")\n";
  } else if (fields.ok && align < fields.natural_align) {
    directive = "@layout::packed(" + std::to_string(align) + ")\n";
    cap = align;
    if (kind == "union") {
      // E0801: `@layout::packed` is for struct / c struct only, and an
      // unpacked union would claim a larger alignment than C's (RF1.e:
      // `#pragma pack` anonymous unions in winnt.h).
      fields.reason = "a packed union is not bound yet";
      fields.ok = false;
    }
  }
  if (fields.ok) {
    // In bits. An ordinary field sits exactly at the next aligned offset; a
    // bit-field may share a unit, so it only must not start past the next
    // aligned unit (a larger gap = a member clang has but the visit did not
    // see, e.g. an MS anonymous `TOUCHPAD_PARAMETERS_V1;` member). The end,
    // rounded to the alignment, is the size.
    long long end = 0;
    for (const auto& placed : fields.offsets) {
      long long field_align = clang_.clang_Type_getAlignOf(placed.type);
      if (cap) {
        field_align = std::min(field_align, cap);
      }
      const long long unit = field_align * 8;
      const long long next =
          fields.in_union ? 0 : (end + unit - 1) / unit * unit;
      const bool placed_ok = placed.width < 0 ? placed.offset_bits == next
                                              : placed.offset_bits <= next;
      if (!placed_ok) {
        fields.ok = false;
        break;
      }
      const long long type_bits =
          clang_.clang_Type_getSizeOf(placed.type) * 8;
      if (placed.width < 0) {
        end = std::max(end, placed.offset_bits + type_bits);
      } else if (windows_ && type_bits > 0) {
        // MSVC: a bit-field owns its whole storage unit.
        end = std::max(
            end, placed.offset_bits / type_bits * type_bits + type_bits);
      } else {
        end = std::max(end, placed.offset_bits + placed.width);
      }
    }
    if (fields.ok && ((end + 7) / 8 + align - 1) / align * align != size) {
      fields.ok = false;
    }
    if (!fields.ok) {
      fields.reason =
          "a field alignment attribute or hidden member is not bound yet";
    }
  }
  if (!fields.ok) {
    records_[where] = "";
    Skip(kind, c_name.empty() ? source_name : c_name, fields.reason);
    return;
  }
  if (!Claim(agni_name, kind, source_name)) {
    records_[where] = "";
    return;
  }
  std::string head = "pub c " + kind + " " + agni_name;
  std::string body = fields.body.str();
  if (!vtbl_of.empty()) {
    com_vtbls_[agni_name] = std::move(fields.slots);
    if (fields.partial) {
      com_partial_.insert(agni_name);
    }
  }
  // H9.3b: `X { lpVtbl: XVtbl* }` is a COM interface: the vtable pointer is
  // never null, and with an IID (DEFINE_GUID IID_X) X conforms to
  // com::Interface. H9.3e (D-C352): a sealed plain struct (private fields +
  // com::Sealed -> not constructible, readable or Copy outside this module),
  // so a `&X` is always a live object's interface.
  if (com_ && kind == "struct" &&
      (body == "    pub lpVtbl: (const " + agni_name + "Vtbl*)?;\n" ||
       body == "    pub lpVtbl: " + agni_name + "Vtbl*?;\n")) {
    head = "pub struct " + agni_name;
    body = "    lpVtbl: const " + agni_name +
           "Vtbl*;\n    com_seal: com::Sealed;\n";
    com_interfaces_.push_back(agni_name);
    if (guids_.contains(agni_name) && !bad_guids_.contains(agni_name)) {
      head =
          "/// SAFETY(ffi): The sealed interface belongs to a live COM "
          "object, "
          "its IID is\n/// IID_" +
          agni_name +
          " from the bound headers; the vtable pointer comes first.\n" +
          head + " impl unsafe com::Interface";
      com_with_iid_.insert(agni_name);
    }
  }
  items_.push_back(directive + head + " {\n" + body + "}\n");
  Note(kind, agni_name, c_name.empty() ? source_name : c_name, Origin(cursor),
       "size = " + std::to_string(size) + "\nalign = " +
           std::to_string(align) + "\nfields = [" + fields.layout + "]\n");
}

void Generator::TypedefDecl(CXCursor cursor, const std::string& name) {
  const Location where = CursorLocation(cursor);
  if (typedefs_.contains(where)) {
    return;
  }
  if (WellKnown(name)) {
    typedefs_[where] = WellKnown(name);
    return;
  }
  const CXType declared = clang_.clang_getTypedefDeclUnderlyingType(cursor);
  const CXType underlying = Unwrap(declared);
  if (underlying.kind == kCxTypeRecord) {
    const CXCursor declaration = clang_.clang_getTypeDeclaration(underlying);
    if (clang_.clang_Cursor_isAnonymous(declaration)) {
      // `typedef struct { .. } T;` -> `c struct T` (union alike).
      Record(declaration, "", name);
      typedefs_[where] = records_[CursorLocation(declaration)];
      return;
    }
    const CXCursor definition = clang_.clang_getCursorDefinition(declaration);
    const std::string tag = Spelling(declaration);
    if (Invalid(definition) && AsciiCIdentifier(name) &&
        !opaques_.contains(tag)) {
      // `typedef struct T_s T;` with no definition -> `c opaque T` for both
      // names.
      if (!Claim(AgniName(name), "opaque typedef", name)) {
        typedefs_[where] = "";
        return;
      }
      opaques_[tag] = AgniName(name);
      opaque_names_.insert(AgniName(name));
      typedefs_[where] = AgniName(name);
      items_.push_back("pub c opaque " + AgniName(name) + ";\n");
      Note("opaque", AgniName(name), name, Origin(cursor));
      return;
    }
    if (Invalid(definition) && opaques_.contains(tag) &&
        opaques_[tag] == name) {
      typedefs_[where] = opaques_[tag];
      return;
    }
    if (!Invalid(definition) && Spelling(definition) == name) {
      // `typedef struct T T;`: same name, the record item stands for both.
      Record(definition, name, name);
      if (const std::string& agni_name = records_[CursorLocation(definition)];
          !agni_name.empty()) {
        typedefs_[where] = agni_name;
        return;
      }
    }
  }
  if (underlying.kind == kCxTypeEnum) {
    const CXCursor declaration = clang_.clang_getTypeDeclaration(underlying);
    const CXCursor definition = clang_.clang_getCursorDefinition(declaration);
    if (!Invalid(definition) &&
        (clang_.clang_Cursor_isAnonymous(definition) ||
         Spelling(definition) == name)) {
      // `typedef enum { .. } T;` / `typedef enum T T;` -> `c enum T`.
      EnumDecl(definition, name);
      typedefs_[where] = enums_[CursorLocation(definition)];
      return;
    }
  }
  if (!AsciiCIdentifier(name)) {
    typedefs_[where] = "";
    Skip("typedef", name, "name is not an ASCII C identifier");
    return;
  }
  if (handle_sites_.contains(Expansion(cursor))) {
    // VK_DEFINE_NON_DISPATCHABLE_HANDLE: a 64-bit handle value (a pointer to
    // an opaque struct on 64-bit targets, uint64_t elsewhere), never
    // dereferenced -> `distinct`.
    const std::string agni_name = AgniName(name);
    if (clang_.clang_Type_getSizeOf(underlying) != 8) {
      typedefs_[where] = "";
      Skip("typedef", name, "handle is not 64 bits wide");
      return;
    }
    if (!Claim(agni_name, "handle", name)) {
      typedefs_[where] = "";
      return;
    }
    typedefs_[where] = agni_name;
    distincts_.insert(agni_name);
    items_.push_back("pub distinct " + agni_name + ": u64;\n");
    Note("handle", agni_name, name, Origin(cursor), "repr = \"u64\"\n");
    return;
  }
  std::string reason;
  // A typedef of an incomplete record (`typedef struct T_s T;`, or chained
  // `typedef T U;`) aliases the opaque type and stays pointer-only.
  const CXType canon_underlying = clang_.clang_getCanonicalType(underlying);
  const bool opaque_alias =
      canon_underlying.kind == kCxTypeRecord &&
      Invalid(clang_.clang_getCursorDefinition(
          clang_.clang_getTypeDeclaration(canon_underlying)));
  const auto mapped =
      FixedHresult(name, underlying)
          ? std::optional<std::string>{"i32"}
          : MapType(underlying, opaque_alias ? Use::kPointee : Use::kAlias,
                    reason);
  if (!mapped) {
    typedefs_[where] = "";
    Skip("typedef", name, reason);
    return;
  }
  const std::string agni_name = AgniName(name);
  // C11 6.7p3: a typedef may be restated with the same type (windows.h `INT`,
  // `__C_ASSERT__`); the restatement aliases the first item, a different type
  // is E0611. Same type = same mapped text or same canonical C type (wtypes.h
  // `typedef USHORT LANGID;` vs winnt.h `typedef WORD LANGID;`, both
  // `unsigned short`).
  const std::string canonical = Text(
      clang_,
      clang_.clang_getTypeSpelling(clang_.clang_getCanonicalType(declared)));
  if (const auto it = typedef_texts_.find(agni_name);
      it != typedef_texts_.end() &&
      (it->second == *mapped ||
       typedef_canonical_.at(agni_name) == canonical)) {
    typedefs_[where] = agni_name;
    return;
  }
  if (!Claim(agni_name, "typedef", name)) {
    typedefs_[where] = "";
    return;
  }
  typedef_texts_[agni_name] = *mapped;
  typedef_canonical_[agni_name] = canonical;
  if (opaque_alias) {
    opaque_names_.insert(agni_name);
  }
  typedefs_[where] = agni_name;
  items_.push_back("pub type " + agni_name + " = " + *mapped + ";\n");
  const std::string null = Nullability(declared);
  Note("typedef", agni_name, name, Origin(cursor),
       null.empty() ? std::string()
                    : "nullability = " + TomlQuote(null) + "\n");
}


}  // namespace Agni::bind_c
