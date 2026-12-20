
#include "ir/reflection.h"

#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "base/StringHash.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "target.hpp"

namespace {

using Agni::Program;
using Agni::Structure;
using Agni::Type;

void Check(bool passed, const char* description) {
  if (!passed) {
    throw std::runtime_error(description);
  }
}

void CheckFailure(const Program& program, const Type& type,
                  std::string_view expected) {
  std::string why;
  Check(!Agni::ReflectDescriptor(program, type, why) && why == expected,
        "unexpected descriptor diagnostic");
}

void CheckFields(Program& program, Structure& record, const Type& type) {
  record.fields.push_back({"private", Type("i32"), {}, false});
  record.fields.push_back({"count", Type("u32"), {}, true});
  record.fields.push_back(
      {"address",
       Type::compose(Type::Optional, Type::compose(Type::Pointer, Type("u8"))),
       {},
       true});
  auto& link = record.fields.back().annotations.emplace_back();
  link.space = "link";
  link.name = "name";
  link.text = "resolve_entry";

  CheckFailure(program, type,
               "Table is not a reflect struct; declare `reflect struct`");
  record.reflect = true;
  // Private fields affect offsets but do not appear in the wire descriptor.
  constexpr char kDescriptor[] =
      "Table\0"
      "16\0"
      "8\0"
      "count\0"
      "4\0"
      "4\0"
      "7\0"
      "0\0"
      "\0"
      "address\0"
      "8\0"
      "8\0"
      "15\0"
      "1\0"
      "resolve_entry\0";
  std::string why;
  Check(Agni::ReflectDescriptor(program, type, why) ==
            std::string_view(kDescriptor, sizeof(kDescriptor) - 1),
        "descriptor wire spelling changed");
  link.text = std::string("symbol\0extra", 12);
  CheckFailure(program, type,
               "field `address` of reflect struct Table has `@link::name` text "
               "that is not a plain ASCII C identifier");
  record.c_union = true;
  CheckFailure(program, type,
               "reflect struct Table has no byte offset per field (a `c union` "
               "or bitfields); v1 reflects plain fields");
}

void CheckKinds(Program& program) {
  auto target = Agni::host_target();
  program.target = &target;
  target.pointer_bits = 32;
  Check(Agni::ReflectKind(program, Type("usize")) == 7 &&
            Agni::ReflectKind(program, Type("isize")) == 3,
        "32-bit integer reflection");
  target.pointer_bits = 64;
  Check(Agni::ReflectKind(program, Type("usize")) == 8 &&
            Agni::ReflectKind(program, Type("isize")) == 4,
        "64-bit integer reflection");
  program.target = &Agni::host_target();
  Check(Agni::ReflectKind(program, Type("Table")) == 11, "record reflection");
  Check(Agni::ReflectTypeName(Type::array(Type("pkg.Widget"), 3)) ==
            "pkg::Widget[3]",
        "qualified names in composed types");
}

}  // namespace

int main() try {
  Structure record;
  record.name = "Table";
  Program program;
  program.structures = std::make_unique<Agni::StringUnorderedMap<Structure*>>();
  program.structures->emplace(record.name, &record);
  CheckFields(program, record, Type("Table"));
  CheckKinds(program);

  // The lookup used by lowering requires an actual enum declaration.
  const Type tag("Tag");
  Check(!program.IsConcreteEnum(tag), "missing enumeration table");
  Agni::Enumeration enumeration;
  program.enumerations =
      std::make_unique<Agni::StringUnorderedMap<Agni::Enumeration*>>();
  program.enumerations->emplace("Tag", &enumeration);
  auto parameter = tag;
  parameter.form = Type::Parameter;
  Check(program.IsConcreteEnum(tag) && !program.IsConcreteEnum(parameter),
        "generic bound treated as a concrete declaration");
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
