#include "ir/Builder.hpp"

#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "ir/Sink.hpp"

namespace Agni::Lowering {
namespace {
bool integer(IrType type) { return type->kind == IrTypeNode::Int; }
bool floating(IrType type) {
  return type->kind == IrTypeNode::Float || type->kind == IrTypeNode::Double ||
         type->kind == IrTypeNode::Half || type->kind == IrTypeNode::BFloat;
}
}  // namespace
// Every byte as `\hh`, then the terminating NUL.
static std::string escape_bytes(const std::string& bytes) {
  std::ostringstream out;
  for (char raw : bytes) {
    out << '\\' << std::hex << std::setw(2) << std::setfill('0')
        << static_cast<unsigned>(static_cast<unsigned char>(raw));
  }
  out << "\\00";
  return out.str();
}
static void init_mismatch(const IrTypes& types, const std::string& expected,
                          IrType got) {
  types.fail("internal error: IR type mismatch: initializer: expected " +
             expected + ", got " + got.text());
}
bool check_init(const IrTypes& types, IrType type, const Init& init) {
  if (types.has_error()) {
    return false;
  }
  if (!type) {
    types.fail_null_type();
    return false;
  }
  switch (init.kind) {
    case Init::Kind::Integer:
      if (!integer(type)) {
        init_mismatch(types, "an integer type", type);
        return false;
      }
      return true;
    case Init::Kind::Floating:
      if (!floating(type)) {
        init_mismatch(types, "float or double", type);
        return false;
      }
      return true;
    case Init::Kind::Zero:
      if (type->kind == IrTypeNode::Void) {
        init_mismatch(types, "a sized type", type);
        return false;
      }
      return true;
    case Init::Kind::Bytes:
      if (type->kind != IrTypeNode::Array || type->element != types.i8() ||
          type->length != init.text.size() + 1) {
        init_mismatch(
            types, "[" + std::to_string(init.text.size() + 1) + " x i8]", type);
        return false;
      }
      return true;
    case Init::Kind::Array:
      if (type->kind != IrTypeNode::Array || type->element != init.element ||
          type->length != init.elements.size()) {
        init_mismatch(
            types,
            "[" + std::to_string(init.elements.size()) + " x " +
                (init.element ? init.element.text() : std::string("nothing")) +
                "]",
            type);
        return false;
      }
      for (const auto& element : init.elements) {
        if (!check_init(types, init.element, element)) {
          return false;
        }
      }
      return true;
    case Init::Kind::Address:
      if (type != types.ptr()) {
        init_mismatch(types, "ptr", type);
        return false;
      }
      return true;
    case Init::Kind::Struct:
      if (!init.element || init.element->kind != IrTypeNode::Struct ||
          type != init.element || type->fields.size() != init.elements.size()) {
        init_mismatch(
            types, init.element ? init.element.text() : std::string("struct"),
            type);
        return false;
      }
      for (size_t i = 0; i < init.elements.size(); ++i) {
        if (!check_init(types, type->fields[i], init.elements[i])) {
          return false;
        }
      }
      return true;
  }
  types.fail("internal error: unknown initializer kind");
  return false;
}
std::optional<std::string> init_spelling(const Init& init) {
  switch (init.kind) {
    case Init::Kind::Integer:
    case Init::Kind::Floating:
      return init.text;
    case Init::Kind::Zero:
      return std::string("zeroinitializer");
    case Init::Kind::Bytes:
      return "c\"" + escape_bytes(init.text) + "\"";
    case Init::Kind::Array: {
      std::string text = "[";
      for (size_t i = 0; i < init.elements.size(); ++i) {
        const auto element = init_spelling(init.elements[i]);
        if (!element) {
          return std::nullopt;
        }
        text.append(i ? ", " : "")
            .append(init.element.text())
            .append(" ")
            .append(*element);
      }
      return text + "]";
    }
    case Init::Kind::Address:
      return init.text;
    case Init::Kind::Struct: {
      std::string text = "{ ";
      for (size_t i = 0; i < init.elements.size(); ++i) {
        const auto field = init_spelling(init.elements[i]);
        if (!field) {
          return std::nullopt;
        }
        text.append(i ? ", " : "")
            .append(init.element->fields[i].text())
            .append(" ")
            .append(*field);
      }
      return text + " }";
    }
  }
  return std::nullopt;
}
std::string init_text(const IrTypes& types, IrType type, const Init& init) {
  if (!check_init(types, type, init)) {
    return {};
  }
  const auto spelled = init_spelling(init);
  if (!spelled) {
    types.fail("internal error: unknown initializer kind");
    return {};
  }
  return *spelled;
}
Addr ModuleBuilder::global(const std::string& name, const std::string& linkage,
                           IrType type, const Init& init) {
  if (!check_init(types, type, init)) {
    return {};
  }
  const auto ref = sink.global(name, linkage, type, init);
  return {ref, type, ref};
}
Addr ModuleBuilder::external_global(const std::string& name, IrType type,
                                    bool dllimport) {
  if (has_error()) {
    return {};
  }
  if (!type) {
    types.fail_null_type();
    return {};
  }
  const auto ref = sink.external_global(name, type, dllimport);
  return {ref, type, ref};
}
Addr ModuleBuilder::static_storage(const std::string& name, IrType value,
                                   uint64_t size, const std::string* image,
                                   bool define, bool writable, uint64_t align,
                                   ThreadLocal tls) {
  if (has_error()) {
    return {};
  }
  if (!value) {
    types.fail_null_type();
    return {};
  }
  const auto storage = types.array(size, types.i8());
  // The image byte by byte (Init::bytes would append a NUL); an empty image is
  // all zero.
  Init init = Init::zero();
  if (image && !image->empty()) {
    std::vector<Init> bytes;
    bytes.reserve(image->size());
    for (const char byte : *image) {
      bytes.push_back(
          Init::integer(std::to_string(static_cast<unsigned char>(byte))));
    }
    init = Init::array(types.i8(), std::move(bytes));
  }
  if (define && !check_init(types, storage, init)) {
    return {};
  }
  const auto ref = sink.static_storage(name, storage, define ? &init : nullptr,
                                       writable, align, tls);
  return {ref, value, ref};
}
Addr ModuleBuilder::vtable(const std::string& name, bool comdat,
                           const std::vector<Callee>& slots,
                           const std::vector<uint64_t>& words) {
  if (has_error()) {
    return {};
  }
  const auto type = types.array(slots.size() + words.size(), types.ptr());
  const auto ref = sink.vtable(name, comdat, slots, words);
  return {ref, type, ref};
}
Value ModuleBuilder::function_address(const Callee& callee) {
  if (has_error()) {
    return {};
  }
  return {types.ptr(), sink.function_address(callee)};
}
void ModuleBuilder::entry_point(const Callee& main, const StartupHooks& hooks) {
  if (has_error()) {
    return;
  }
  const bool returns_status =
      main.result && main.result->kind == IrTypeNode::Int;
  if (!main.params.empty() || main.sret ||
      (!returns_status && main.result != types.void_type())) {
    type_mismatch(types, "entry point @" + main.name,
                  "() -> void or an integer",
                  main.result ? main.result.text() : "nothing", "main");
    return;
  }
  // `define i32 @main()`: the call and the `ret`, plus one call per startup
  // hook.
  ++counted.functions;
  const bool converts =
      returns_status && main.result->bits != 32;  // sext / zext / trunc
  counted.instructions += 2 + static_cast<size_t>(converts) +
                          static_cast<size_t>(hooks.args) +
                          static_cast<size_t>(hooks.ignore_sigpipe) +
                          static_cast<size_t>(hooks.main_thread) +
                          static_cast<size_t>(hooks.executable) +
                          static_cast<size_t>(!hooks.panic_hook.empty());
  sink.entry_point(main, every_function, hooks);
}
void ModuleBuilder::test_entry_point(const std::vector<Callee>& tests,
                                     const std::string& list) {
  if (has_error()) {
    return;
  }
  for (const auto& test : tests) {
    if (!test.params.empty() || test.sret || test.result != types.void_type()) {
      type_mismatch(types, "test @" + test.name, "() -> void",
                    test.result ? test.result.text() : "nothing", "main");
      return;
    }
  }
  // `define i32 @main(i32, ptr)`: the runtime call and the `ret`; the table +
  // list globals.
  ++counted.functions;
  counted.instructions += 2;
  sink.test_entry_point(tests, list, every_function);
}
void ModuleBuilder::bench_entry_point(const std::vector<Callee>& benches,
                                      const std::string& list) {
  if (has_error()) {
    return;
  }
  for (const auto& bench : benches) {
    if (bench.params.size() != 1 || bench.params[0] != types.ptr() ||
        bench.sret || bench.result != types.void_type()) {
      type_mismatch(types, "bench @" + bench.name, "(ptr) -> void",
                    bench.result ? bench.result.text() : "nothing", "main");
      return;
    }
  }
  ++counted.functions;
  counted.instructions += 2;
  sink.bench_entry_point(benches, list, every_function);
}
void ModuleBuilder::fuzz_entry_point(const Callee& target) {
  if (has_error()) {
    return;
  }
  // A Slice<u8> view parameter is split into `(ptr, i64)`.
  if (target.params.size() != 2 || target.params[0] != types.ptr() ||
      target.params[1] != types.i64() || target.sret ||
      target.result != types.void_type()) {
    type_mismatch(types, "fuzz target @" + target.name, "(ptr, i64) -> void",
                  target.result ? target.result.text() : "nothing",
                  "LLVMFuzzerTestOneInput");
    return;
  }
  // The call and the `ret`.
  ++counted.functions;
  counted.instructions += 2;
  sink.fuzz_entry_point(target, every_function);
}
void ModuleBuilder::define_type(IrType named, IrType body) {
  if (has_error()) {
    return;
  }
  if (!named || !body) {
    types.fail_null_type();
    return;
  }
  const auto* fields = types.fields(body);
  if (!fields || body->named) {
    types.fail("internal error: IR type mismatch: body of " + named.text() +
               ": expected a literal struct, got " + body.text());
    return;
  }
  types.set_body(named, *fields);
  if (has_error()) {
    return;
  }
  sink.named_type(named, body);
}
void ModuleBuilder::declare(const Callee& callee) {
  if (has_error()) {
    return;
  }
  auto [found, inserted] = callees.emplace(callee.name, callee);
  if (!inserted && !(found->second == callee)) {
    types.fail("internal error: IR type mismatch: two signatures for @" +
               callee.name);
  }
}
const Callee& ModuleBuilder::callee(const std::string& name) {
  if (has_error()) {
    return invalid_callee_;
  }
  auto found = callees.find(name);
  if (found == callees.end()) {
    auto external = resolve ? resolve(name) : std::nullopt;
    if (!external) {
      // RF1.i (D-C376): resolve may instead register a definition of this
      // module itself (a whole-program function lowered on first reference).
      if (const auto local = callees.find(name); local != callees.end()) {
        return local->second;
      }
      types.fail("internal error: IR type mismatch: call to undeclared @" +
                 name);
      return invalid_callee_;
    }
    // resolve() may register further signatures (none under this name): emplace
    // after it.
    found = callees.emplace(name, std::move(*external)).first;
    sink.declare_external(found->second);
  }
  return found->second;
}
const Callee& ModuleBuilder::external(const Callee& callee) {
  if (has_error()) {
    return invalid_callee_;
  }
  auto [found, inserted] = callees.emplace(callee.name, callee);
  if (inserted) {
    sink.declare_external(callee);
  } else if (!(found->second == callee)) {
    types.fail("internal error: IR type mismatch: two signatures for @" +
               callee.name);
    return invalid_callee_;
  }
  return found->second;
}
const Callee& ModuleBuilder::intrinsic(const Callee& callee) {
  if (has_error()) {
    return invalid_callee_;
  }
  auto [found, inserted] = callees.emplace(callee.name, callee);
  if (inserted) {
    sink.declare(callee);
  } else if (!(found->second == callee)) {
    types.fail("internal error: IR type mismatch: two signatures for @" +
               callee.name);
    return invalid_callee_;
  }
  return found->second;
}
}  // namespace Agni::Lowering
