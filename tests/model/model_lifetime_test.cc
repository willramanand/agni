#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

#include "language/builtin_roles.h"
#include "language/lang_items.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "source/source_file.h"

namespace {
using crux::AstArena;
using crux::BuiltinFamily;
using crux::Expr;
using crux::Function;
using crux::Program;
using crux::Type;

static_assert(sizeof(crux::TypeName) == sizeof(void*));
static_assert(sizeof(crux::CompactType) == sizeof(void*));
static_assert(sizeof(crux::E) == sizeof(void*));
static_assert(alignof(crux::WideConstant) == 16);
static_assert(!std::is_copy_constructible_v<crux::E>);
static_assert(std::is_nothrow_move_constructible_v<crux::E>);
static_assert(!std::is_move_constructible_v<AstArena>);
static_assert(std::is_aggregate_v<Program>);

bool TypeIdentity() {
  crux::reset_type_interning();
  Type lane("i32");
  const auto first = Type::array(lane, 4);
  const auto second = Type::array(lane, 4);
  if (first.element != second.element || first.length != 4 || !first.element ||
      first.element->name != "i32") {
    return false;
  }
  Type text("example.Text");
  if (text.string_view()) {
    return false;
  }
  text.traits = std::make_shared<crux::TypeTraits>();
  text.traits->literal = crux::LiteralRole::Text;
  auto result = Type::result(first, text);
  crux::reset_type_interning();
  return crux::interned_type_name_bytes() == 0 && result.element &&
         result.element->element == first.element && result.error &&
         result.error->string_view() && !result.error->c_string();
}

bool DeclarationIdentity() {
  Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<crux::Unit>());
  unit.storage = std::make_unique<crux::Source>();
  unit.source = unit.storage.get();
  auto& declarations = unit.module.functions;
  declarations.resize(2);
  for (Function& fn : declarations) {
    fn.name = crux::builtin_roles.front().name;
    fn.builtin = true;
    fn.builtin_slot = 0;
  }
  const Function* original = &declarations.front();
  program.builtin_declarations[0] = original;
  auto& interfaces = unit.module.interfaces;
  interfaces.resize(2);
  constexpr auto kRole = crux::LangItem::Add;
  program.lang_interfaces[static_cast<std::size_t>(kRole)] = &interfaces[0];

  Program moved = std::move(program);
  if (moved.units.front().get() != &unit || unit.source != unit.storage.get() ||
      moved.builtin_family(*original) != BuiltinFamily::Memory ||
      moved.builtin_family(declarations.back()) != BuiltinFamily::None ||
      moved.operator_role(&interfaces[0]) != kRole ||
      moved.operator_role(&interfaces[1]) != crux::LangItem::Count) {
    return false;
  }
  // A recheck can bind the same slot to a different declaration.
  moved.builtin_declarations[0] = &declarations.back();
  return moved.builtin_family(*original) == BuiltinFamily::None &&
         moved.builtin_family(declarations.back()) == BuiltinFamily::Memory;
}

bool ArenaLifetime() {
  std::weak_ptr<AstArena> current;
  std::weak_ptr<AstArena> retained;
  bool released_before_arenas = false;
  {
    crux::Module module;
    current = crux::ensure_arena(module);
    retained =
        module.retained_arenas.emplace_back(std::make_shared<AstArena>());
    auto& function = module.functions.emplace_back();
    {
      crux::AstArenaScope scope(module.arena.get());
      function.body = crux::make_stmt();
      function.body->kind = crux::Stmt::Return;
      function.body->expr = crux::make_expr();
      function.body->expr->kind = Expr::Integer;
      function.body->expr->text = "7";
    }
    auto* node = function.body->expr.get();
    // Heap-owned nodes must be destroyed while both arenas still exist.
    auto& root = module.constants.emplace_back().expr;
    root = crux::make_expr();
    root->count =
        std::shared_ptr<const Expr>(new Expr(), [&](const Expr* expr) {
          released_before_arenas = !current.expired() && !retained.expired();
          delete expr;
        });
    crux::Module moved = std::move(module);
    auto& body = moved.functions.front().body;
    if (!body.is_arena() || body->expr.get() != node || node->text != "7" ||
        moved.constants.front().expr.is_arena()) {
      return false;
    }
  }
  return released_before_arenas && current.expired() && retained.expired();
}
}  // namespace

int main() {
  try {
    if (!TypeIdentity()) {
      std::fputs("type identity or reset lifetime failed\n", stderr);
      return 1;
    }
    if (!DeclarationIdentity()) {
      std::fputs("declaration binding failed\n", stderr);
      return 1;
    }
    if (!ArenaLifetime()) {
      std::fputs("module arena lifetime failed\n", stderr);
      return 1;
    }
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
