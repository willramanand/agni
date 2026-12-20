#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"
#include "syntax/Layout.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::syntax_internal {

void Parser::ParseConstDeclaration(Module& m, Function& f) {
  bool assoc_const = false;
  auto name = ParseIdentifier();
  if (stopped_) {
    return;
  }
  if (At(".")) {
    // R4-11 (D1011): `const T.NAME: X = v;` = a conformance's associated
    // constant, an ordinary constant named `T.NAME`.
    Take();
    name.text += '.' + ParseIdentifier().text;
    if (stopped_) {
      return;
    }
    assoc_const = true;
  }
  std::vector<BuiltinAnnotation> const_anns;
  AttachBuiltins(const_anns, assoc_const ? 0U : annotations::kConstant);
  if (stopped_) {
    return;
  }
  Expect(Pending::Kind::kConstant, name.text);
  Need(":");
  auto ty = ParseType();
  Need("=");
  auto value = ParseExpression();
  auto end = Need(";");
  if (stopped_) {
    return;
  }
  m.constants.push_back({name.text,
                         {},
                         ty,
                         std::move(value),
                         {f.span.m_Start, end.span.m_End},
                         f.public_symbol});
  m.constants.back().target_conditions = std::move(f.target_conditions);
}

void Parser::ParseTypeOrAssocDeclaration(Module& m, Function& f) {
  auto name = ParseIdentifier();
  if (stopped_) {
    return;
  }
  // R5c.1 slice 3 (as `fn Owner<T>.m`): the formatter keeps written owner
  // args (E0419 in the checker), so their tokens go through the layout as
  // type args; skip_owner_args alone moves past them unrecorded and `agni
  // fmt` dropped them.
  auto owner_args_at = [&]() {
    const size_t owner_start = position_;
    auto args = SkipOwnerArgs();
    if (args && layout_) {
      position_ = owner_start;
      ParseTypeArguments();
    }
    return args;
  };
  auto owner_args = owner_args_at();
  if (stopped_) {
    return;
  }
  if (At(".") || At("::")) {
    RefuseUnattached();
    if (stopped_) {
      return;
    }
    // IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;`,
    // `type T.I<A>.Name = X;`, `type q::Sq.Name = X;`.
    if (f.public_symbol) {
      Fail("E0003",
           "an associated type definition has no 'pub'; exposure follows the "
           "conformance",
           f.span);
      return;
    }
    AssociatedDefinition definition;
    std::string owner = name.text;
    std::string written = name.text;
    while (!owner_args && Eat("::")) {
      const auto part = ParseIdentifier().text;
      if (stopped_) {
        return;
      }
      owner += '.' + part;
      written += "::" + part;
    }
    if (!owner_args) {
      owner_args = owner_args_at();
      if (stopped_) {
        return;
      }
    }
    definition.owner = Type{owner};
    const size_t tail_start = position_;
    auto tail = ParseReceiverTail();
    if (stopped_) {
      return;
    }
    RecordOwnerArgs(m, owner_args, "type", written, tail_start);
    definition.interface = std::move(tail.qualifier);
    definition.name = tail.name.text;
    Need("=");
    if (stopped_) {
      return;
    }
    // RF2.d.6 (F-045): `type W.T = B.T;` forwards a generic owner's
    // param's associated type (the owner's params, like a method's).
    type_parameter_names_.clear();
    if (const auto* names = owner.find('.') == std::string::npos
                                ? OwnerParams(owner)
                                : nullptr) {
      type_parameter_names_ = *names;
    }
    definition.type = ParseType();
    type_parameter_names_.clear();
    const auto semi = Need(";");
    if (stopped_) {
      return;
    }
    definition.span = {f.span.m_Start, semi.span.m_End};
    definition.target_conditions = std::move(f.target_conditions);
    m.associated_definitions.push_back(std::move(definition));
    return;
  }
  std::vector<BuiltinAnnotation> alias_anns;
  AttachBuiltins(alias_anns, annotations::kTypeAlias);
  if (stopped_) {
    return;
  }
  Expect(Pending::Kind::kAlias, name.text);
  auto generics = ParseGenericParams();
  Need("=");
  auto target = ParseType();
  auto end = Need(";");
  if (stopped_) {
    return;
  }
  TypeAlias alias{
      name.text, target, {f.span.m_Start, end.span.m_End}, f.public_symbol};
  alias.target_conditions = std::move(f.target_conditions);
  alias.generics = std::move(generics);
  m.aliases.push_back(std::move(alias));
}

void Parser::ParseEnumDeclaration(Module& m, Function& f, bool linear_enum,
                                  bool ref_enum) {
  Enumeration enumeration;
  enumeration.ref_enum = ref_enum;
  enumeration.linear = linear_enum;
  enumeration.span.m_Start = f.span.m_Start;
  const auto enumeration_name = ParseIdentifier();
  if (stopped_) {
    return;
  }
  enumeration.name = enumeration_name.text;
  Expect(Pending::Kind::kEnumeration, enumeration.name);
  enumeration.module_name = m.name;
  enumeration.public_symbol = f.public_symbol;
  enumeration.target_conditions = std::move(f.target_conditions);
  AttachBuiltins(enumeration.annotations, annotations::kEnum);
  if (stopped_) {
    return;
  }
  AttachUserAnnotations(enumeration.user_annotations);
  enumeration.generics = ParseGenericParams();
  if (stopped_) {
    return;
  }
  if (Eat(":")) {
    const size_t repr_start = Peek().span.m_Start;
    enumeration.repr_type = ParseType();
    if (stopped_) {
      return;
    }
    enumeration.repr_span = {repr_start, tokens_[position_ - 1].span.m_End};
  }
  if (Eat("impl")) {
    ParseConformanceList(m, Type{enumeration.name}, enumeration_name.span,
                         false, enumeration.target_conditions,
                         m.enumerations.size(), true);
    if (stopped_) {
      return;
    }
  }
  auto open = Need("{");
  if (stopped_) {
    return;
  }
  Mark(open, SyntaxLayout::kEnum);
  while (!At("}") && Peek().kind != Token::kEnd) {
    // H5.4b: `@build::feature("d3d12") d3d12 { .. },` gates one variant;
    // UA.1: user annotations may attach to variants too.
    std::vector<TargetPredicate> variant_conditions;
    std::vector<BuiltinAnnotation> variant_builtins;
    std::vector<UserAnnotation> variant_users;
    const size_t variant_start = Peek().span.m_Start;
    if (At("@")) {
      variant_conditions = ParseTargetAnnotations();
      AttachBuiltins(variant_builtins, annotations::kVariant);
      if (stopped_) {
        return;
      }
      AttachUserAnnotations(variant_users);
    }
    auto name = ParseIdentifier();
    if (stopped_) {
      return;
    }
    Variant variant{name.text, name.span, {}};
    if (!variant_conditions.empty() || !variant_users.empty() ||
        !variant_builtins.empty()) {
      variant.span.m_Start = variant_start;
      variant.target_conditions = std::move(variant_conditions);
      variant.user_annotations = std::move(variant_users);
    }
    if (At("wraps")) {
      // R4b b3 (spec 8): contextual `name wraps E` = one field `cause:
      // E`.
      auto keyword = Need("wraps");
      auto cause = ParseType();
      if (stopped_) {
        return;
      }
      variant.fields.push_back({"cause", cause, keyword.span, true});
      variant.wraps = true;
    } else if (Eat("{")) {
      MarkPrevious(SyntaxLayout::kList);
      if (!At("}")) {
        do {
          auto field_users = ParseVariantFieldAnnotations();
          bool visible = ParseVisibility();
          auto field = ParseIdentifier();
          Need(":");
          auto field_type = ParseType();
          if (stopped_) {
            return;
          }
          variant.fields.push_back(
              {field.text, field_type, field.span, visible});
          variant.fields.back().user_annotations = std::move(field_users);
        } while (Eat(",") && !At("}"));
      }
      variant.span.m_End = Need("}").span.m_End;
      if (stopped_) {
        return;
      }
    } else if (Eat("=")) {
      {
        AstArenaPauseGuard pause;
        variant.discriminant = to_shared_expr(ParseExpression());
      }
      if (stopped_) {
        return;
      }
      variant.span.m_End = variant.discriminant->span.m_End;
      if (At("wraps") || At("{")) {
        Fail("E0003",
             "a variant with a discriminant cannot have payload fields",
             Peek().span);
        return;
      }
    }
    enumeration.variants.push_back(std::move(variant));
    if (!Eat(",")) {
      break;
    }
  }
  enumeration.span.m_End = Need("}").span.m_End;
  if (stopped_) {
    return;
  }
  m.enumerations.push_back(std::move(enumeration));
}

void Parser::ParseDistinctDeclaration(Module& m, Function& f) {
  // H3.1c (spec section 5, section 20 `distinct`): `[pub] distinct D: T;`
  // = a record of one hidden field `repr: T` the checker / lowering treat
  // as T.
  Structure structure;
  structure.distinct = true;
  structure.span.m_Start = f.span.m_Start;
  const auto distinct_name = ParseIdentifier();
  if (stopped_) {
    return;
  }
  structure.name = distinct_name.text;
  Expect(Pending::Kind::kStructure, structure.name);
  structure.module_name = m.name;
  structure.public_symbol = f.public_symbol;
  structure.target_conditions = std::move(f.target_conditions);
  AttachBuiltins(structure.annotations, annotations::kDistinct);
  Need(":");
  const auto repr_start = Peek().span.m_Start;
  auto repr = ParseType();
  const auto end = Need(";");
  if (stopped_) {
    return;
  }
  structure.fields.push_back(
      {"repr", repr, {repr_start, end.span.m_Start}, false});
  structure.span.m_End = end.span.m_End;
  m.structures.push_back(std::move(structure));
}

void Parser::ParseCTypeDeclaration(Module& m, Function& f, bool c_enum,
                                   bool c_opaque) {
  Structure structure;
  structure.distinct = c_enum;
  structure.c_enum = c_enum;
  structure.c_opaque = c_opaque;
  structure.span.m_Start = f.span.m_Start;
  const auto declared = ParseIdentifier();
  if (stopped_) {
    return;
  }
  structure.name = declared.text;
  Expect(Pending::Kind::kStructure, structure.name);
  structure.module_name = m.name;
  structure.public_symbol = f.public_symbol;
  structure.target_conditions = std::move(f.target_conditions);
  AttachBuiltins(structure.annotations, annotations::kDistinct);
  if (stopped_) {
    return;
  }
  if (c_opaque) {
    structure.span.m_End = Need(";").span.m_End;
    if (stopped_) {
      return;
    }
    m.structures.push_back(std::move(structure));
    return;
  }
  Span repr_span = declared.span;
  Type repr{"c_int"};
  if (Eat(":")) {
    const auto repr_start = Peek().span.m_Start;
    repr = ParseType();
    if (stopped_) {
      return;
    }
    repr_span = {repr_start, tokens_[position_ - 1].span.m_End};
  }
  structure.fields.push_back({"repr", repr, repr_span, false});
  if (Eat("impl")) {
    ParseConformanceList(m, Type{structure.name}, declared.span, false,
                         structure.target_conditions, m.structures.size());
    if (stopped_) {
      return;
    }
  }
  auto open = Need("{");
  if (stopped_) {
    return;
  }
  Mark(open, SyntaxLayout::kEnum);
  while (!At("}") && Peek().kind != Token::kEnd) {
    const auto member = ParseIdentifier();
    Need("=");
    if (stopped_) {
      return;
    }
    std::string value;
    if (At("-")) {
      Mark(Take(), SyntaxLayout::kPrefix);
      value = "-";
    }
    const auto number = Take();
    if (number.kind != Token::kNumber) {
      Fail("E0003", "a c enum constant takes an integer literal", number.span);
      return;
    }
    value += number.text;
    structure.c_enum_members.push_back(
        {member.text, value, {member.span.m_Start, number.span.m_End}});
    if (!Eat(",")) {
      break;
    }
  }
  structure.span.m_End = Need("}").span.m_End;
  if (stopped_) {
    return;
  }
  m.structures.push_back(std::move(structure));
}

void Parser::ParseStructDeclaration(Module& m, Function& f, bool reflect_struct,
                                    bool c_struct, bool c_union,
                                    bool ref_struct, bool linear_struct) {
  Structure structure;
  structure.c_layout = c_struct || c_union;
  structure.c_union = c_union;
  structure.reflect = reflect_struct;
  structure.ref_struct = ref_struct;
  structure.linear = linear_struct;
  structure.span.m_Start = f.span.m_Start;
  const auto structure_name = ParseIdentifier();
  if (stopped_) {
    return;
  }
  structure.name = structure_name.text;
  Expect(Pending::Kind::kStructure, structure.name);
  structure.module_name = m.name;
  structure.public_symbol = f.public_symbol;
  structure.target_conditions = std::move(f.target_conditions);
  AttachBuiltins(structure.annotations, c_union    ? annotations::kCUnion
                                        : c_struct ? annotations::kCStruct
                                                   : annotations::kStruct);
  if (stopped_) {
    return;
  }
  if (c_union) {
    RefuseUnattached();
  } else {
    AttachUserAnnotations(structure.user_annotations);
  }
  structure.generics = ParseGenericParams();
  if (stopped_) {
    return;
  }
  if (reflect_struct && !structure.generics.empty()) {
    Fail("E0901", "reflect of a generic struct is not implemented",
         structure_name.span);
    return;
  }
  if (At(":")) {
    // IS1 A2 (D706, D712): the legacy-list code is retired; `:` after a
    // type name is only a c enum representation.
    Fail("E0003",
         "legacy conformance list (`struct T: I`); write `struct T impl I`",
         Peek().span);
    return;
  }
  if (Eat("impl")) {
    ParseConformanceList(m, Type{structure.name}, structure_name.span, false,
                         structure.target_conditions, m.structures.size());
    if (stopped_) {
      return;
    }
  }
  auto open = Need("{");
  if (stopped_) {
    return;
  }
  Mark(open, SyntaxLayout::kMembers);
  // RF2.d.2 (F-030): field types may project the struct's params
  // (`B.Device`).
  type_parameter_names_.clear();
  for (const auto& g : structure.generics) {
    type_parameter_names_.push_back(g.name);
  }
  const bool gpu_record = std::any_of(
      structure.annotations.begin(), structure.annotations.end(),
      [](const BuiltinAnnotation& a) {
        return a.space == "layout" && a.name == "gpu";
      });
  while (!At("}") && Peek().kind != Token::kEnd) {
    std::vector<UserAnnotation> field_users;
    auto field_annotations = ParseFieldBuiltins(gpu_record, c_struct && !c_union,
                                                !c_union, &field_users);
    bool package = false;
    bool visible = ParseVisibility(nullptr, &package);
    auto name = ParseIdentifier();
    Need(":");
    auto field_type = ParseType();
    if (stopped_) {
      type_parameter_names_.clear();
      return;
    }
    E default_value;
    if (At("=")) {  // RF1.a: `name: T = const_expr;` (spec section 9)
      if (!structure.generics.empty()) {
        type_parameter_names_.clear();
        Fail("E0901",
             "field defaults on a generic struct are not supported yet",
             Peek().span);
        return;
      }
      Take();
      default_value = ParseExpression();
      if (stopped_) {
        type_parameter_names_.clear();
        return;
      }
    }
    auto end = Need(";");
    if (stopped_) {
      type_parameter_names_.clear();
      return;
    }
    structure.fields.push_back(
        {name.text, field_type, {name.span.m_Start, end.span.m_End}, visible});
    structure.fields.back().package_only = package;
    structure.fields.back().annotations = std::move(field_annotations);
    structure.fields.back().user_annotations = std::move(field_users);
    if (default_value) {
      structure.fields.back().has_default = true;
      const Span at = default_value->span;
      m.constants.push_back({default_constant_name(structure.name, name.text),
                             {},
                             field_type,
                             std::move(default_value),
                             at,
                             false});
      m.constants.back().target_conditions = structure.target_conditions;
    }
  }
  type_parameter_names_.clear();
  structure.span.m_End = Need("}").span.m_End;
  if (stopped_) {
    return;
  }
  m.structures.push_back(std::move(structure));
}

void Parser::ParseInterfaceMember(Interface& interface) {
  if (Eat("type")) {
    const size_t head = tokens_[position_ - 1].span.m_Start;
    auto assoc = ParseAssociatedType(false);
    if (stopped_) {
      return;
    }
    interface.types.push_back(std::move(assoc));
    interface.types.back().head = head;
    return;
  }
  // R4-11 (D1011): `const NAME: T;` (each conformance gives it).
  if (Eat("const")) {
    AssociatedConst c;
    c.head = tokens_[position_ - 1].span.m_Start;
    auto name = ParseIdentifier();
    c.name = name.text;
    c.span = name.span;
    Need(":");
    c.type = ParseType();
    if (stopped_) {
      return;
    }
    if (At("=")) {
      Fail("E0901",
           "a default value for an interface constant is not supported; each "
           "conformance writes `const T." +
               c.name + ": .. = ..;`",
           Peek().span);
      return;
    }
    c.span.m_End = Need(";").span.m_End;
    if (stopped_) {
      return;
    }
    interface.constants.push_back(std::move(c));
    return;
  }
  // DF.3b (D124): `ref type X;` lets a conformance's X borrow.
  if (At("ref") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == "type") {
    const size_t head = tokens_[position_].span.m_Start;
    Take();
    Take();
    auto assoc = ParseAssociatedType(false);
    if (stopped_) {
      return;
    }
    interface.types.push_back(std::move(assoc));
    interface.types.back().ref = true;
    interface.types.back().head = head;
    return;
  }
  Function requirement;
  requirement.span = Peek().span;
  bool req_async = false;
  if (At("async") && position_ + 1 < tokens_.size() &&
      (tokens_[position_ + 1].text == "fn" ||
       tokens_[position_ + 1].text == "unsafe" ||
       (tokens_[position_ + 1].text == "gen" &&
        position_ + 2 < tokens_.size() &&
        tokens_[position_ + 2].text == "fn"))) {
    const Span async_span = Take().span;
    if (At("gen") && position_ + 1 < tokens_.size() &&
        tokens_[position_ + 1].text == "fn") {
      Span gen_span = async_span;
      gen_span.m_End = Take().span.m_End;
      FailAsyncGenerator(gen_span, "`async gen fn` has been removed");
      return;
    }
    req_async = true;
  }
  requirement.unsafe_function = Eat("unsafe");
  if (!req_async && At("async") && position_ + 1 < tokens_.size() &&
      (tokens_[position_ + 1].text == "fn" ||
       (tokens_[position_ + 1].text == "gen" &&
        position_ + 2 < tokens_.size() &&
        tokens_[position_ + 2].text == "fn"))) {
    const Span async_span = Take().span;
    if (At("gen") && position_ + 1 < tokens_.size() &&
        tokens_[position_ + 1].text == "fn") {
      Span gen_span = async_span;
      gen_span.m_End = Take().span.m_End;
      FailAsyncGenerator(gen_span, "`async gen fn` has been removed");
      return;
    }
    req_async = true;
  }
  if (At("gen") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == "fn") {
    const Span gen_span = Take().span;
    FailNote("E0901", "`gen fn` has been removed", gen_span,
             "implement `std::iter::Iterator` with `type Item = ...;` instead");
    return;
  }
  Need("fn");
  auto name = ParseIdentifier();
  if (stopped_) {
    return;
  }
  requirement.name = name.text;
  ParseSignature(requirement);
  if (stopped_) {
    return;
  }
  if (!requirement.parameters.empty() &&
      requirement.parameters.back().params) {
    Fail("E0901", "a `params` interface requirement is not supported yet",
         requirement.parameters.back().span);
    return;
  }
  if (requirement.receiver_view_written) {
    Fail("E0901", "interface requirements cannot declare a receiver view",
         requirement.receiver_view_span);
    return;
  }
  if (At("{")) {
    requirement.body = ParseBlock();
    if (stopped_) {
      return;
    }
    requirement.has_default_body = true;
    requirement.span.m_End = requirement.body->span.m_End;
  } else {
    requirement.span.m_End = Need(";").span.m_End;
    if (stopped_) {
      return;
    }
  }
  requirement.async_function = req_async;
  // A requirement's `<T>` scopes its own signature/body, keeping
  // interface generics.
  type_parameter_names_.clear();
  for (const auto& g : interface.generics) {
    type_parameter_names_.push_back(g.name);
  }
  interface.requirements.push_back(std::move(requirement));
}

void Parser::ParseInterfaceDeclaration(Module& m, Function& f,
                                       bool unsafe_interface) {
  Interface interface;
  AttachBuiltins(interface.annotations, annotations::kInterface);
  if (stopped_) {
    return;
  }
  interface.unsafe_interface = unsafe_interface;
  interface.span.m_Start = f.span.m_Start;
  interface.name = ParseIdentifier().text;
  interface.module_name = m.name;
  interface.public_symbol = f.public_symbol;
  interface.target_conditions = std::move(f.target_conditions);
  interface.generics = ParseGenericParams();
  if (stopped_) {
    return;
  }
  const size_t open = position_;
  auto lbrace = Need("{");
  if (stopped_) {
    return;
  }
  Mark(lbrace, SyntaxLayout::kMembers);
  while (!At("}") && Peek().kind != Token::kEnd) {
    const size_t member_start = position_;
    ParseInterfaceMember(interface);
    if (stopped_) {
      // c2 slice 4: a failed member resyncs to the next one; the
      // interface stays poisoned so impls and uses of it stay quiet.
      type_parameter_names_.clear();
      for (const auto& g : interface.generics) {
        type_parameter_names_.push_back(g.name);
      }
      if (RecoverMember(open, member_start) == Recovery::kPropagate) {
        return;
      }
      stopped_ = false;
      interface.poisoned = interface.placeholder = true;
    }
  }
  type_parameter_names_.clear();
  // An interface cut off by the end of input stays by name, poisoned (D227).
  if (!At("}")) {
    interface.poisoned = interface.placeholder = true;
  }
  m.interfaces.push_back(std::move(interface));
  auto rbrace = Need("}");
  if (stopped_) {
    return;
  }
  m.interfaces.back().span.m_End = rbrace.span.m_End;
}

}  // namespace Agni::syntax_internal
