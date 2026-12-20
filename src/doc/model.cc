#include "doc/model.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "language/BuiltinRoles.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"

namespace Agni::doc {
namespace {

bool Blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

std::string_view Trim(std::string_view text) {
  while (!text.empty() && Blank(text.front())) {
    text.remove_prefix(1);
  }
  while (!text.empty() && Blank(text.back())) {
    text.remove_suffix(1);
  }
  return text;
}

// One word starting at `at` of `text` (stops at a blank, newline or `stop`).
size_t WordEnd(std::string_view text, size_t at, char stop) {
  while (at < text.size() && !Blank(text[at]) && text[at] != '\n' &&
         text[at] != stop) {
    ++at;
  }
  return at;
}

bool HasItem(const Module& module, std::string_view name) {
  auto named = [&](const auto& items) {
    return std::any_of(items.begin(), items.end(),
                       [&](const auto& item) { return item.name == name; });
  };
  return named(module.functions) || named(module.structures) ||
         named(module.enumerations) || named(module.constants) ||
         named(module.aliases) || named(module.globals);
}

bool HasDataMember(const Module& module, const std::string& owner,
                   std::string_view member) {
  for (const auto& structure : module.structures) {
    if (structure.name == owner &&
        std::any_of(structure.fields.begin(), structure.fields.end(),
                    [&](const Field& field) { return field.name == member; })) {
      return true;
    }
  }
  for (const auto& enumeration : module.enumerations) {
    if (enumeration.name == owner &&
        std::any_of(
            enumeration.variants.begin(), enumeration.variants.end(),
            [&](const Variant& variant) { return variant.name == member; })) {
      return true;
    }
  }
  return false;
}

std::optional<std::string> MemberName(const Module& module,
                                      const std::string& owner,
                                      std::string_view member) {
  const bool call = member.ends_with("()");
  if (call) {
    member.remove_suffix(2);
  }
  const auto dot = member.rfind('.');
  const std::string method =
      owner + "." +
      std::string(member.substr(dot == std::string_view::npos ? 0 : dot + 1));
  const bool qualified = dot != std::string_view::npos;
  const bool data =
      HasDataMember(module, owner, method.substr(owner.size() + 1));
  if (data && !call && !qualified) {
    return std::string(member);
  }
  const Function* selected = nullptr;
  size_t matches = 0;
  for (const auto& f : module.functions) {
    if (f.name != method || !f.destructor_target.empty() || f.test) {
      continue;
    }
    ++matches;
    if (qualified) {
      if (f.conformance_qualifier &&
          qualified_member_name(f) == owner + "." + std::string(member)) {
        selected = &f;
      }
    } else if (!f.conformance_qualifier) {
      return method.substr(owner.size() + 1) + (data ? "()" : "");
    }
  }
  // An unqualified link to multiple interface implementations is ambiguous.
  // A qualified link to the sole implementation still uses its short anchor.
  if (matches == 1 && (!qualified || selected)) {
    return method.substr(owner.size() + 1) + (data ? "()" : "");
  }
  if (selected) {
    return std::string(member);
  }
  return std::nullopt;
}

std::optional<size_t> UnitNamed(const Program& program,
                                std::string_view dotted) {
  for (size_t i = 0; i < program.units.size(); ++i) {
    if (program.units[i]->module.name == dotted) {
      return i;
    }
  }
  return std::nullopt;
}

}  // namespace

std::string SpellModule(std::string_view dotted) {
  // User spelling (D328): a source plan's internal package identity -> ``
  // (entry) or `label::`.
  return DisplayName(dotted);
}

std::vector<DocLink> DocLinks(std::string_view text, Span doc) {
  std::vector<DocLink> links;
  bool fence = false;
  bool code =
      false;  // an inline code span opened on an earlier line of the paragraph
  size_t line = doc.m_Start;
  while (line < doc.m_End && line < text.size()) {
    size_t end =
        std::min(text.find('\n', line), std::min<size_t>(doc.m_End, text.size()));
    // D348: every search stops at the line end; an unbounded `find` scanned the
    // rest of the file per doc line (quadratic: +3.6 s on a 100k-line
    // documented file, Debug).
    const std::string_view upto = text.substr(0, end);
    size_t at = upto.find("///", line);
    if (at == std::string_view::npos || at >= end) {
      line = end + 1;
      continue;
    }
    at += 3;
    std::string_view content = text.substr(at, end - at);
    std::string_view stripped = Trim(content);
    if (stripped.starts_with("```")) {
      fence = !fence;
      code = false;
    } else if (stripped.empty() || stripped.starts_with('@')) {
      code =
          false;  // a paragraph / tag ends; Markdown joins only its own lines
    }
    if (!fence && !stripped.starts_with("```")) {
      if (stripped.starts_with("@see") && stripped.size() > 4 &&
          Blank(stripped[4])) {
        size_t start =
            at + static_cast<size_t>(stripped.data() - content.data()) + 4;
        while (start < end && Blank(text[start])) {
          ++start;
        }
        size_t stop = WordEnd(text, start, '\0');
        auto target = text.substr(start, stop - start);
        if (!target.empty() && target.find("://") == std::string_view::npos) {
          links.push_back({std::string(target), "", {start, stop}});
        }
      }
      for (size_t open = upto.find("{@link", at);
           open != std::string_view::npos && open < end;
           open = upto.find("{@link", open + 6)) {
        size_t start = open + 6;
        if (start < end && !Blank(text[start]) && text[start] != '}') {
          continue;  // `{@linkx`
        }
        if (code !=
            (std::count(text.data() + at, text.data() + open, '`') % 2 == 1)) {
          continue;  // inside an inline code span
        }
        while (start < end && Blank(text[start])) {
          ++start;
        }
        size_t stop = WordEnd(text, start, '}');
        size_t close = upto.find('}', stop);
        size_t label_end =
            close == std::string_view::npos || close > end ? end : close;
        links.push_back({std::string(text.substr(start, stop - start)),
                         std::string(Trim(text.substr(stop, label_end - stop))),
                         {start, stop}});
      }
      code = code !=
             (std::count(text.data() + at, text.data() + end, '`') % 2 == 1);
    }
    line = end + 1;
  }
  return links;
}

std::optional<std::string> ResolveLink(const Program& program, size_t from,
                                       std::string_view path) {
  std::string_view head = path, member;
  if (auto dot = path.find('.'); dot != std::string_view::npos) {
    head = path.substr(0, dot);
    member = path.substr(dot + 1);
    if (member.empty()) {
      return std::nullopt;
    }
  }
  std::vector<std::string> segments;
  for (size_t at = 0;;) {
    size_t next = head.find("::", at);
    segments.emplace_back(head.substr(at, next - at));
    if (segments.back().empty()) {
      return std::nullopt;
    }
    if (next == std::string_view::npos) {
      break;
    }
    at = next + 2;
  }
  const Unit& unit = *program.units[from];
  // In package mode the loader names units `<package id>.<module>`
  // (modules/open_unit.cc), so a written `geo::shift` also looks for `<package
  // id>.geo` of the linking unit's package.
  auto module_unit = [&](std::string_view dotted) {
    auto found = UnitNamed(program, dotted);
    if (!found && !unit.package_id.empty()) {
      found = UnitNamed(program, unit.package_id + "." + std::string(dotted));
    }
    return found;
  };
  std::optional<size_t> found;
  std::string name;  // empty = the module itself
  if (segments.size() == 1) {
    const auto& only = segments[0];
    if (HasItem(unit.module, only)) {
      found = from, name = only;
    } else if (auto symbol = unit.imported_symbols.find(only);
               symbol != unit.imported_symbols.end()) {
      found = symbol->second.unit, name = symbol->second.name;
    } else if (auto alias = unit.imports.find(only);
               alias != unit.imports.end()) {
      found = alias->second;
    } else {
      found = module_unit(only);
    }
  } else {
    std::string full;
    auto alias = unit.imports.find(segments[0]);
    full = alias != unit.imports.end()
               ? program.units[alias->second]->module.name
               : segments[0];
    for (size_t i = 1; i < segments.size(); ++i) {
      full += "." + segments[i];
    }
    found = module_unit(full);
    if (!found) {
      auto dot = full.find_last_of('.');
      auto owner = module_unit(std::string_view(full).substr(0, dot));
      if (owner &&
          HasItem(program.units[*owner]->module, full.substr(dot + 1))) {
        found = owner, name = full.substr(dot + 1);
      }
    }
  }
  if (!found) {
    return std::nullopt;
  }
  const Module& module = program.units[*found]->module;
  std::string id = SpellModule(module.name);
  if (!name.empty()) {
    id += "::" + name;
  }
  if (!member.empty()) {
    auto target = MemberName(module, name, member);
    if (name.empty() || !target) {
      return std::nullopt;
    }
    id += "." + *target;
  }
  return id;
}

namespace {

ContractLevel MaxLevel(ContractLevel a, ContractLevel b) {
  return static_cast<uint8_t>(a) >= static_cast<uint8_t>(b) ? a : b;
}

ContractLevel Escalate(ContractLevel inner, bool conditional) {
  if (inner == ContractLevel::kNo) {
    return ContractLevel::kNo;
  }
  return conditional && inner == ContractLevel::kYes ? ContractLevel::kMay
                                                     : inner;
}

void MergeLevel(ContractLevel& dst, ContractLevel found, bool conditional) {
  dst = MaxLevel(dst, Escalate(found, conditional));
}

bool HasAnnotation(const std::vector<BuiltinAnnotation>& annotations,
                   std::string_view space, std::string_view name) {
  return std::any_of(annotations.begin(), annotations.end(),
                     [&](const BuiltinAnnotation& ann) {
                       return ann.space == space && ann.name == name;
                     });
}

bool HasUserAnnotation(const std::vector<UserAnnotation>& annotations,
                       std::string_view space, std::string_view name) {
  const std::string dotted = std::string(space) + "." + std::string(name);
  const std::string scoped = std::string(space) + "::" + std::string(name);
  return std::any_of(annotations.begin(), annotations.end(),
                     [&](const UserAnnotation& ann) {
                       return ann.path == dotted || ann.path == scoped;
                     });
}

std::optional<int> IntegerBitWidth(const Type& t) {
  if (t.form != Type::Named || t.args) {
    return std::nullopt;
  }
  const auto n = t.name.str();
  if (n == "i8" || n == "u8") {
    return 8;
  }
  if (n == "i16" || n == "u16") {
    return 16;
  }
  if (n == "i32" || n == "u32" || n == "c_int" || n == "c_uint") {
    return 32;
  }
  if (n == "i64" || n == "u64" || n == "isize" || n == "usize" ||
      n == "c_long" || n == "c_ulong" || n == "c_longlong" ||
      n == "c_ulonglong") {
    return 64;
  }
  if (n == "i128" || n == "u128") {
    return 128;
  }
  return std::nullopt;
}

bool IsSignedIntName(std::string_view n) {
  return n == "i8" || n == "i16" || n == "i32" || n == "i64" || n == "i128" ||
         n == "isize" || n == "c_int" || n == "c_long" || n == "c_longlong" ||
         n == "c_short" || n == "c_schar";
}

bool IsFloatName(std::string_view n) {
  return n == "f16" || n == "bf16" || n == "f32" || n == "f64";
}

bool IsIntegerType(const Type& t) {
  if (t.form != Type::Named || t.args) {
    return false;
  }
  const auto n = t.name.str();
  return IntegerBitWidth(t).has_value() || n == "c_short" || n == "c_ushort" ||
         n == "c_schar" || n == "c_uchar" || n == "c_char";
}

bool IsPanickingBinaryOp(std::string_view op, const Type& operand_type) {
  if (!IsIntegerType(operand_type)) {
    return false;
  }
  return op == "+" || op == "-" || op == "*" || op == "/" || op == "%" ||
         op == "<<" || op == ">>" || op == "+=" || op == "-=" || op == "*=" ||
         op == "/=" || op == "%=" || op == "<<=" || op == ">>=";
}

bool BinaryCannotPanic(const Expr& e) {
  if (e.args.size() < 2) {
    return false;
  }
  const auto& lhs = *e.args[0];
  const auto& rhs = *e.args[1];
  if (e.text == "/" || e.text == "%") {
    if (!rhs.constant || *rhs.constant == 0) {
      return false;
    }
    const bool signed_lhs =
        lhs.type.form == Type::Named && IsSignedIntName(lhs.type.name.str());
    if (signed_lhs && *rhs.constant == -1) {
      return static_cast<bool>(lhs.constant);
    }
    return true;
  }
  if (e.text == "<<" || e.text == ">>") {
    const auto bits = IntegerBitWidth(lhs.type);
    if (!bits || !rhs.constant) {
      return false;
    }
    return *rhs.constant >= 0 && *rhs.constant < static_cast<Wide>(*bits);
  }
  return false;
}

bool CastMayPanic(const Expr& e) {
  if (e.args.empty()) {
    return false;
  }
  const Type& src = e.args[0]->type;
  const Type& dst = e.type;
  if (e.redundant_cast) {
    return false;
  }
  if (src.form == Type::Named && dst.form == Type::Named) {
    const auto sn = src.name.str();
    const auto dn = dst.name.str();
    if (sn == dn) {
      return false;
    }
    if (IsFloatName(sn) && IsIntegerType(dst)) {
      return true;
    }
    const auto sb = IntegerBitWidth(src);
    const auto db = IntegerBitWidth(dst);
    if (sb && db) {
      const bool ss = IsSignedIntName(sn);
      const bool ds = IsSignedIntName(dn);
      if (*db > *sb && (ss == ds || (!ss && ds))) {
        return false;
      }
      if (e.args[0]->constant) {
        return false;
      }
      return true;
    }
  }
  return false;
}

std::string NormalizeSymbolName(std::string_view raw) {
  if (raw.starts_with("crux_fn_")) {
    raw.remove_prefix(8);
  }
  if (const size_t angle = raw.find('<'); angle != std::string_view::npos) {
    raw = raw.substr(0, angle);
  }
  std::string out(raw);
  for (char& ch : out) {
    if (ch == '$') {
      ch = '.';
    }
  }
  return out;
}

bool IsAllocatingSymbol(std::string_view name) {
  return name == "crux_allocate" || name == "malloc" || name == "calloc" ||
         name == "realloc" || name == "HeapAlloc" ||
         name == "std.memory.core.alloc" || name == "std.memory.core.realloc" ||
         name == "std.memory.alloc_ref.AllocRef.alloc" ||
         name == "std.memory.alloc_ref.AllocRef.realloc" ||
         name == "std.memory.core.Heap.alloc" ||
         name == "std.memory.core.Heap.realloc" ||
         name == "std.memory.Allocator.alloc" ||
         name == "std.memory.Allocator.realloc" ||
         name.ends_with(".Allocator.alloc") ||
         name.ends_with(".Allocator.realloc");
}

bool IsExplicitPanicSymbol(std::string_view name) {
  return name == "crux_panic" || name == "std.panic.panic" ||
         name == "std.panic.unreachable" || name == "panic" ||
         name == "unreachable" || name == "assert" || name == "debug_assert";
}

bool IsBlockingExternSymbol(std::string_view name) {
  // Linux waits through syscall, which also serves nonblocking operations. Mark
  // the stdlib wait boundary so callers inherit the contract without flagging
  // wakes.
  return name == "std.sys.posix.futex_wait" ||
         name == "std.sys.windows.futex_wait" || name == "Sleep" ||
         name == "usleep" || name == "nanosleep" || name == "clock_nanosleep" ||
         name == "WaitForSingleObject" || name == "WaitForMultipleObjects" ||
         name == "WaitOnAddress" || name == "futex" || name == "poll" ||
         name == "epoll_wait" || name == "kevent" || name == "select" ||
         name == "read" || name == "recv" || name == "accept" ||
         name == "connect" || name == "send" || name == "write" ||
         name == "ReadFile" || name == "WriteFile" || name == "pthread_join" ||
         name == "pthread_mutex_lock" || name == "AcquireSRWLockExclusive" ||
         name == "AcquireSRWLockShared" || name == "EnterCriticalSection" ||
         name == "SleepConditionVariableCS" ||
         name == "SleepConditionVariableSRW" || name == "waitpid" ||
         name.starts_with("std.os.wait.") || name == "std.thread.sleep" ||
         name == "std.thread.JoinHandle.join" || name == "std.task.block_on" ||
         name == "std.task.block_on_spin" || name == "std.task.block_on_with" ||
         name == "std.sync.Mutex.lock" || name == "std.sync.RwLock.read" ||
         name == "std.sync.RwLock.write" || name == "std.sync.Condvar.wait" ||
         name == "std.sync.Channel.recv" || name == "std.sync.Channel.send" ||
         name == "std.sync.Once.call_once";
}

const Type* StripWrappers(const Type* type) {
  while (type && (type->reference() || type->form == Type::Optional ||
                  type->form == Type::Owner)) {
    type = type->element.get();
  }
  return type;
}

ThreadContract ThreadFromSignature(const Function& fn) {
  if (HasAnnotation(fn.annotations, "task", "local") ||
      HasUserAnnotation(fn.user_annotations, "task", "local")) {
    return ThreadContract::kLocal;
  }
  bool transfer_only =
      HasAnnotation(fn.annotations, "task", "no_share") ||
      HasUserAnnotation(fn.user_annotations, "task", "no_share");
  if (fn.async_op) {
    const auto op_caps = fn.async_op->type.caps();
    if (!op_caps.m_Transfer) {
      return ThreadContract::kLocal;
    }
    if (!op_caps.m_Share) {
      transfer_only = true;
    }
  }
  auto inspect_type = [&](const Type& raw) {
    const Type* unwrapped = StripWrappers(&raw);
    if (!unwrapped) {
      return false;
    }
    const auto c = unwrapped->caps();
    if (!c.m_Transfer) {
      return true;
    }
    if (raw.form == Type::SharedReference && !c.m_Share) {
      transfer_only = true;
    }
    if (fn.async_function && !c.m_Share) {
      transfer_only = true;
    }
    return false;
  };
  if (inspect_type(fn.result)) {
    return ThreadContract::kLocal;
  }
  for (const auto& param : fn.parameters) {
    if (inspect_type(param.type)) {
      return ThreadContract::kLocal;
    }
  }
  return transfer_only ? ThreadContract::kTransfer : ThreadContract::kAny;
}

class ContractAnalyzer {
 public:
  ContractAnalyzer(const Program& program, ContractIndex& index)
      : program_(program), index_(index) {}

  ContractCard Analyze(const Function& fn) {
    if (auto it = index_.memo.find(&fn); it != index_.memo.end()) {
      return it->second;
    }
    if (!active_.empty()) {
      return AnalyzeInPass(fn);
    }

    // Run a monotonic fixpoint over any recursive/mutually recursive call cycle
    // so a callee returning early from `active_` cannot poison `index_.memo`
    // with cycle-tainted `no`.
    pass_cards_.clear();
    for (size_t iter = 0; iter < 64; ++iter) {
      hit_cycle_ = false;
      changed_ = false;
      done_in_pass_.clear();
      (void)AnalyzeInPass(fn);
      if (!hit_cycle_ || !changed_) {
        break;
      }
    }
    for (const auto& [visited, card] : pass_cards_) {
      index_.memo.try_emplace(visited, card);
    }
    const auto found = index_.memo.find(&fn);
    return found != index_.memo.end()
               ? found->second
               : ContractCard{ContractLevel::kNo, ContractLevel::kNo,
                              ContractLevel::kNo, ThreadFromSignature(fn)};
  }

 private:
  const Program& program_;
  ContractIndex& index_;
  std::unordered_set<const Function*> active_;
  std::unordered_set<const Function*> done_in_pass_;
  std::unordered_map<const Function*, ContractCard> pass_cards_;
  bool hit_cycle_ = false;
  bool changed_ = false;

  ContractCard AnalyzeInPass(const Function& fn) {
    if (auto it = index_.memo.find(&fn); it != index_.memo.end()) {
      return it->second;
    }
    if (!active_.insert(&fn).second) {
      hit_cycle_ = true;
      if (auto it = pass_cards_.find(&fn); it != pass_cards_.end()) {
        return it->second;
      }
      return ContractCard{ContractLevel::kNo, ContractLevel::kNo,
                          ContractLevel::kNo, ThreadFromSignature(fn)};
    }
    if (done_in_pass_.contains(&fn)) {
      active_.erase(&fn);
      return pass_cards_.at(&fn);
    }

    ContractCard card;
    card.thread = ThreadFromSignature(fn);

    const std::string sym = NormalizeSymbolName(
        fn.link_name.empty() ? std::string_view(fn.name)
                             : std::string_view(fn.link_name));
    if (IsAllocatingSymbol(sym)) {
      MergeLevel(card.alloc, ContractLevel::kYes, false);
    }
    if (IsExplicitPanicSymbol(sym)) {
      const bool is_assert =
          sym == "assert" || sym == "debug_assert" || sym.ends_with(".assert");
      MergeLevel(card.panics,
                 is_assert ? ContractLevel::kMay : ContractLevel::kYes, false);
    }
    if (IsBlockingExternSymbol(sym)) {
      MergeLevel(card.blocks, ContractLevel::kMay, false);
    }

    if (fn.builtin) {
      const auto family = program_.builtin_family(fn);
      if (family == BuiltinFamily::Memory &&
          (fn.name == "alloc" || fn.name == "realloc")) {
        card.alloc = ContractLevel::kYes;
      }
    } else if (fn.c_abi != Function::CAbi::Extern) {
      if (fn.body) {
        WalkStmt(*fn.body, card, false);
      }
      if (fn.async_poll && fn.async_poll->body) {
        WalkStmt(*fn.async_poll->body, card, true);
      }
    }

    active_.erase(&fn);
    done_in_pass_.insert(&fn);

    const auto prev = pass_cards_.find(&fn);
    if (prev == pass_cards_.end() || prev->second.alloc != card.alloc ||
        prev->second.panics != card.panics ||
        prev->second.blocks != card.blocks ||
        prev->second.thread != card.thread) {
      pass_cards_[&fn] = card;
      changed_ = true;
    }
    return card;
  }

  void WalkExpr(const Expr& e, ContractCard& card, bool conditional) {
    switch (e.kind) {
      case Expr::New:
        MergeLevel(card.alloc, ContractLevel::kYes, conditional);
        break;
      case Expr::Binary:
        if (IsPanickingBinaryOp(e.text,
                                e.args.empty() ? e.type : e.args[0]->type) &&
            !BinaryCannotPanic(e)) {
          MergeLevel(card.panics, ContractLevel::kMay, conditional);
        }
        break;
      case Expr::Unary:
        if (e.text == "-" && e.type.form == Type::Named &&
            IsSignedIntName(e.type.name.str())) {
          MergeLevel(card.panics, ContractLevel::kMay, conditional);
        }
        break;
      case Expr::Cast:
        if (CastMayPanic(e)) {
          MergeLevel(card.panics, ContractLevel::kMay, conditional);
        }
        break;
      case Expr::Index:
      case Expr::Subslice:
        MergeLevel(card.panics, ContractLevel::kMay, conditional);
        break;
      case Expr::PointerMethod:
        if (e.text == "alloc" || e.text == "realloc") {
          MergeLevel(card.alloc, ContractLevel::kYes, conditional);
        } else if (e.text == "assert" || e.text == "debug_assert") {
          MergeLevel(card.panics, ContractLevel::kMay, conditional);
        }
        break;
      case Expr::Call:
      case Expr::MethodCall: {
        const std::string_view link =
            e.link_name.Empty() ? std::string_view{} : e.link_name.Str();
        if (!link.empty()) {
          const std::string sym = NormalizeSymbolName(link);
          if (IsAllocatingSymbol(sym)) {
            MergeLevel(card.alloc, ContractLevel::kYes, conditional);
          }
          if (IsExplicitPanicSymbol(sym)) {
            const bool is_assert = sym == "assert" || sym == "debug_assert" ||
                                   sym.ends_with(".assert");
            MergeLevel(card.panics,
                       is_assert ? ContractLevel::kMay : ContractLevel::kYes,
                       conditional);
          }
          if (IsBlockingExternSymbol(sym)) {
            MergeLevel(card.blocks, ContractLevel::kMay, conditional);
          }
        }

        if (e.dyn_slot == Expr::fn_pointer_slot) {
          MergeLevel(card.alloc, ContractLevel::kMay, conditional);
          MergeLevel(card.panics, ContractLevel::kMay, conditional);
        } else if (e.bound_interface || e.dyn_interface) {
          const Interface* iface =
              e.bound_interface ? e.bound_interface : e.dyn_interface;
          const std::string_view iname = iface->name;
          if (iname == "Allocator") {
            MergeLevel(card.alloc, ContractLevel::kMay, conditional);
          } else if (iname == "Read" || iname == "Write" || iname == "Flush" ||
                     iname == "Seek") {
            MergeLevel(card.blocks, ContractLevel::kMay, conditional);
            MergeLevel(card.panics, ContractLevel::kMay, conditional);
          } else if (iname != "Eq" && iname != "Order" && iname != "Hash" &&
                     iname != "Describe" && iname != "Copy" &&
                     iname != "Operation") {
            MergeLevel(card.panics, ContractLevel::kMay, conditional);
          }
        }

        const Function* target = nullptr;
        if (e.instance_call && e.instance_call->generic) {
          target = e.instance_call->generic;
        } else if (!link.empty()) {
          if (auto found = index_.by_link_name.find(link);
              found != index_.by_link_name.end()) {
            target = found->second;
          }
        }
        if (link.empty()) {
          // Uninstantiated generic template bodies store the written callee on
          // `e.text` (MethodCall / synthetic Call) or `e.args[0]->text` (parsed
          // Call).
          std::string_view call_text = e.text;
          if (call_text.empty() && e.kind == Expr::Call && !e.args.empty() &&
              e.args[0]) {
            call_text = e.args[0]->text;
          }
          if (!call_text.empty()) {
            const bool is_alloc_fn =
                call_text == "memory.alloc" || call_text == "memory::alloc" ||
                call_text == "memory.realloc" ||
                call_text == "memory::realloc" || call_text == "alloc" ||
                call_text == "realloc" || call_text.ends_with(".alloc") ||
                call_text.ends_with("::alloc") ||
                call_text.ends_with(".realloc") ||
                call_text.ends_with("::realloc") ||
                call_text.ends_with(".with_capacity") ||
                call_text == "Shared.new" || call_text == "AtomicShared.new" ||
                call_text == "String.from" || call_text == "try_reserve" ||
                call_text == "reserve" || call_text == "push" ||
                call_text == "push_str" || call_text == "push_view";
            if (is_alloc_fn) {
              const bool direct_alloc =
                  call_text == "memory.alloc" || call_text == "memory::alloc" ||
                  call_text == "memory.realloc" ||
                  call_text == "memory::realloc" || call_text == "alloc" ||
                  call_text == "realloc" || call_text.ends_with(".alloc") ||
                  call_text.ends_with("::alloc") ||
                  call_text.ends_with(".realloc") ||
                  call_text.ends_with("::realloc");
              MergeLevel(
                  card.alloc,
                  direct_alloc ? ContractLevel::kYes : ContractLevel::kMay,
                  conditional);
            }
            if (call_text == "panic" || call_text == "unreachable" ||
                call_text == "assert" || call_text == "debug_assert") {
              MergeLevel(card.panics,
                         (call_text == "panic" || call_text == "unreachable")
                             ? ContractLevel::kYes
                             : ContractLevel::kMay,
                         conditional);
            }
          }
        }
        if (target) {
          const ContractCard sub = Analyze(*target);
          MergeLevel(card.alloc, sub.alloc, conditional);
          MergeLevel(card.panics, sub.panics, conditional);
          MergeLevel(card.blocks, sub.blocks, conditional);
        }
        break;
      }
      case Expr::Match:
        for (const auto& arg : e.args) {
          if (arg) {
            WalkExpr(*arg, card, conditional);
          }
        }
        for (const auto& arm : e.arms) {
          if (!arm) {
            continue;
          }
          if (arm->guard) {
            WalkExpr(*arm->guard, card, true);
          }
          if (arm->expr) {
            WalkExpr(*arm->expr, card, true);
          }
          if (arm->body) {
            WalkStmt(*arm->body, card, true);
          }
        }
        return;
      case Expr::Try:
        for (const auto& arg : e.args) {
          if (arg) {
            WalkExpr(*arg, card, conditional);
          }
        }
        return;
      default:
        break;
    }
    for (const auto& arg : e.args) {
      if (arg) {
        WalkExpr(*arg, card, conditional);
      }
    }
    for (const auto& arm : e.arms) {
      if (!arm) {
        continue;
      }
      if (arm->guard) {
        WalkExpr(*arm->guard, card, true);
      }
      if (arm->expr) {
        WalkExpr(*arm->expr, card, true);
      }
      if (arm->body) {
        WalkStmt(*arm->body, card, true);
      }
    }
  }

  static bool HasTryOrEarlyReturn(const Stmt& st) {
    if (st.kind == Stmt::Return || st.kind == Stmt::Break ||
        st.kind == Stmt::Continue) {
      return true;
    }
    return st.expr && st.expr->kind == Expr::Try;
  }

  void WalkStmt(const Stmt& st, ContractCard& card, bool conditional) {
    if (st.place) {
      WalkExpr(*st.place, card, conditional);
    }
    if (st.expr) {
      WalkExpr(*st.expr, card, conditional);
    }
    if (st.condition) {
      WalkExpr(*st.condition, card, conditional);
    }
    if (st.kind == Stmt::Assign && st.place &&
        IsPanickingBinaryOp(st.op.Str(), st.place->type)) {
      MergeLevel(card.panics, ContractLevel::kMay, conditional);
    }
    switch (st.kind) {
      case Stmt::Block: {
        bool saw_exit = conditional;
        for (const auto& child : st.statements) {
          if (!child) {
            continue;
          }
          WalkStmt(*child, card, saw_exit);
          if (HasTryOrEarlyReturn(*child)) {
            saw_exit = true;
          }
        }
        return;
      }
      case Stmt::If:
      case Stmt::IfLet:
        if (st.body) {
          WalkStmt(*st.body, card, true);
        }
        if (st.otherwise) {
          WalkStmt(*st.otherwise, card, true);
        }
        return;
      case Stmt::While:
      case Stmt::For:
      case Stmt::ConstFor:
        if (st.init) {
          WalkStmt(*st.init, card, conditional);
        }
        if (st.increment) {
          WalkStmt(*st.increment, card, true);
        }
        if (st.body) {
          WalkStmt(*st.body, card, true);
        }
        return;
      case Stmt::Defer:
        if (st.body) {
          WalkStmt(*st.body, card, conditional);
        }
        return;
      default:
        if (st.body) {
          WalkStmt(*st.body, card, conditional);
        }
        if (st.otherwise) {
          WalkStmt(*st.otherwise, card, true);
        }
        for (const auto& child : st.statements) {
          if (child) {
            WalkStmt(*child, card, conditional);
          }
        }
        return;
    }
  }
};

}  // namespace

ContractIndex BuildContractIndex(const Program& program) {
  ContractIndex index;
  for (const auto& unit : program.units) {
    if (!unit) {
      continue;
    }
    for (const auto& fn : unit->module.functions) {
      if (!fn.link_name.empty()) {
        index.by_link_name.try_emplace(fn.link_name, &fn);
      }
    }
  }
  for (const auto& poll : program.async_polls) {
    if (poll && !poll->link_name.empty()) {
      index.by_link_name.try_emplace(poll->link_name, poll.get());
    }
  }
  return index;
}

ContractCard DeriveContract(const Program& program, const Unit& /*unit*/,
                            const Function& fn, ContractIndex* cache) {
  if (cache) {
    return ContractAnalyzer(program, *cache).Analyze(fn);
  }
  ContractIndex local = BuildContractIndex(program);
  return ContractAnalyzer(program, local).Analyze(fn);
}

ContractCard DeriveSignatureContract(const Program& /*program*/,
                                     const Function& fn) {
  ContractCard card;
  card.thread = ThreadFromSignature(fn);
  return card;
}

const char* ContractLevelName(ContractLevel level) {
  switch (level) {
    case ContractLevel::kNo:
      return "no";
    case ContractLevel::kMay:
      return "may";
    case ContractLevel::kYes:
      return "yes";
  }
  return "no";
}

const char* ThreadContractName(ThreadContract thread) {
  switch (thread) {
    case ThreadContract::kAny:
      return "any";
    case ThreadContract::kTransfer:
      return "transfer";
    case ThreadContract::kLocal:
      return "local";
  }
  return "any";
}

std::string ContractSummaryText(const ContractCard& card) {
  return std::string("`alloc=") + ContractLevelName(card.alloc) +
         "` · `panics=" + ContractLevelName(card.panics) +
         "` · `blocks=" + ContractLevelName(card.blocks) +
         "` · `thread=" + ThreadContractName(card.thread) + "`";
}

}  // namespace Agni::doc
