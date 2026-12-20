#include <cstddef>
#include <string>

#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "abi/CallingConvention.hpp"

namespace Agni {

namespace {
// Use the same spelling for pointers, slices, tuples and other wrappers in
// diagnostics and editor displays. Only generated nominal names need context.
std::string RenderType(const Type& type, const auto& named) {
  const auto nested = [&](const Type& child) {
    return RenderType(child, named);
  };
  switch (type.form) {
    case Type::Parameter:
      return type.name.str();
    case Type::Interface:
      if (type.fn_interface()) {  // R4d d3 slice 3: `Fn(A): R`
        const std::string& spelled = type.name.str();
        std::string text = spelled.substr(0, spelled.find('(') + 1);
        for (size_t i = 0; i < type.params->size(); ++i) {
          text += (i ? ", " : "") + nested((*type.params)[i]);
        }
        text += ')';
        return type.element->name == "void"
                   ? text
                   : text + ": " + nested(*type.element);
      }
      return DisplayName(type.name.str());
    case Type::Tuple: {
      std::string text = "(";
      for (size_t i = 0; type.params && i < type.params->size(); ++i) {
        text += (i ? ", " : "") + nested((*type.params)[i]);
      }
      text += ')';
      return text;
    }
    case Type::Named:
      if (type.params) {
        std::string text = "(";
        for (size_t i = 0; i < type.params->size(); ++i) {
          text += (i ? ", " : "") + nested((*type.params)[i]);
        }
        text += ')';
        return text;
      }
      // String literals have type StringView without an import: show the short
      // name.
      if (type.string_view()) {
        return "StringView";
      }
      if (type.literal_role() == LiteralRole::CText) {
        return "CStr";  // SA.5: the lang item's short name, like StringView
      }
      if (type.literal_role() == LiteralRole::WText) {
        return "WStr";
      }
      return named(type);
    case Type::Optional:
      return type.element->form == Type::Optional ||
                     type.element->form == Type::ConstPointer ||
                     type.element->fn_pointer()
                 ? '(' + nested(*type.element) + ")?"
                 : nested(*type.element) + '?';
    case Type::Pointer:
    case Type::ConstPointer: {
      const auto& element = *type.element;
      auto text = nested(element);
      if (element.form == Type::Optional || element.reference() ||
          element.form == Type::Owner ||
          (type.form == Type::ConstPointer && element.pointer())) {
        text = '(' + text + ')';
      }
      return (type.form == Type::ConstPointer ? "const " : "") + text + '*';
    }
    case Type::SharedReference:
      if (type.slice()) {
        return "Slice<" + nested(*type.element->element) + '>';
      }
      return '&' + nested(*type.element);
    case Type::MutableReference:
      if (type.slice()) {
        return "SliceMut<" + nested(*type.element->element) + '>';
      }
      return "&mut " + nested(*type.element);
    case Type::Array: {
      // `T[N]`; a reference, optional or owner element is parenthesized, as in
      // the source.
      const auto& element = *type.element;
      auto text = nested(element);
      if (element.form == Type::Optional || element.reference() ||
          element.form == Type::Owner || element.fn_pointer()) {
        text = '(' + text + ')';
      }
      if (type.length == Type::unsized) {
        return text + "[]";
      }
      return text + '[' +
             (type.length_text.Empty() ? std::to_string(type.length)
                                       : type.length_text.Str()) +
             ']';
    }
    case Type::Owner:
      return "own " + nested(*type.element);
    case Type::Result:
      return "Result<" + nested(*type.element) + ", " + nested(*type.error) +
             '>';
    case Type::FnPointer: {
      std::string text =
          type.c_fn_pointer()
              ? std::string("extern ") + Agni::AbiName(type.fn_abi()) + " fn("
              : "fn(";
      for (size_t i = 0; i < type.params->size(); ++i) {
        text += (i ? ", " : "") + nested((*type.params)[i]);
      }
      text += ')';
      return type.element->name == "void" ? text
                                          : text + ": " + nested(*type.element);
    }
  }
  return DisplayName(type.name.str());
}
// A closure environment is a compiler-created struct. Point to the literal that
// created it, including when explaining a failing capture in a structural
// bound.
std::string DiagnosticName(const Program& program, const Type& type) {
  if (program.structures && type.name.str().find('$') != std::string::npos) {
    // The ordinary spelling of a generic embeds the internal names of its
    // arguments. Render those arguments from the checked types instead.
    const auto instance = [&](const auto& value) {
      std::string text = display_type(value.instance_of->type) + "<";
      for (size_t i = 0; i < value.instance_args.size(); ++i) {
        text += (i ? ", " : "") +
                display_diagnostic_type(program, value.instance_args[i]);
      }
      return text + ">";
    };
    const auto found = program.structures->find(type.name);
    if (found != program.structures->end()) {
      const auto& st = *found->second;
      const auto& root = st.instance_of ? *st.instance_of : st;
      if (root.closure) {
        for (const auto& unit : program.units) {
          if (unit && unit->source && unit->module.name == root.module_name) {
            const Source& source = *unit->source;
            const auto [line, column] = source.Position(root.span.m_Start);
            auto file = source.m_Path.substr(source.m_Path.find_last_of("/\\") + 1);
            return "closure at " + file + ":" + std::to_string(line) + ":" +
                   std::to_string(column);
          }
        }
        return "closure";
      }
      if (root.async_fn) {
        const auto& f = *root.async_fn;
        return std::string("operation from ") +
               DisplayName(root.module_name + "." + f.name);
      }
      if (st.instance_of) {
        return instance(st);
      }
    } else if (program.enumerations) {
      const auto e = program.enumerations->find(type.name);
      if (e != program.enumerations->end() && e->second->instance_of) {
        return instance(*e->second);
      }
    }
  }
  return DisplayName(type.name.str());
}
}  // namespace
std::string display_type(const Type& type) {
  return RenderType(
      type, [](const Type& named) { return DisplayName(named.name.str()); });
}
std::string display_diagnostic_type(const Program& program, const Type& type) {
  return RenderType(
      type, [&](const Type& named) { return DiagnosticName(program, named); });
}

}  // namespace Agni
