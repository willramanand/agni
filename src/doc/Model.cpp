#include "doc/Model.hpp"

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
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"

namespace Agni::Doc
{
namespace
{

auto Blank(char c) -> bool
{
    return c == ' ' || c == '\t' || c == '\r';
}

auto Trim(std::string_view text) -> std::string_view
{
    while (!text.empty() && Blank(text.front()))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && Blank(text.back()))
    {
        text.remove_suffix(1);
    }
    return text;
}

// One word starting at `at` of `text` (stops at a blank, newline or `stop`).
auto WordEnd(std::string_view text, size_t at, char stop) -> size_t
{
    while (at < text.size() && !Blank(text[at]) && text[at] != '\n' && text[at] != stop)
    {
        ++at;
    }
    return at;
}

auto HasItem(const Module& module, std::string_view name) -> bool
{
    const auto k_Named = [&](const auto& items)
    {
        return std::any_of(items.begin(), items.end(),
                           [&](const auto& item)
                           {
                               return item.m_Name == name;
                           });
    };
    return k_Named(module.m_Functions) || k_Named(module.m_Structures) || k_Named(module.m_Enumerations) ||
           k_Named(module.m_Constants) || k_Named(module.m_Aliases) || k_Named(module.m_Globals) ||
           (module.m_LanguageMode == LanguageMode::Beta2026 && k_Named(module.m_Interfaces));
}

auto HasDataMember(const Module& module, const std::string& owner, std::string_view member) -> bool
{
    for (const auto& structure : module.m_Structures)
    {
        if (structure.m_Name == owner && std::any_of(structure.m_Fields.begin(), structure.m_Fields.end(),
                                                     [&](const Field& field)
                                                     {
                                                         return field.m_Name == member;
                                                     }))
        {
            return true;
        }
    }
    for (const auto& enumeration : module.m_Enumerations)
    {
        if (enumeration.m_Name == owner && std::any_of(enumeration.m_Variants.begin(), enumeration.m_Variants.end(),
                                                       [&](const Variant& variant)
                                                       {
                                                           return variant.m_Name == member;
                                                       }))
        {
            return true;
        }
    }
    return false;
}

// Returns {anchor/display member name, true when Beta2026 `::` associated function}.
auto ResolveMember(const Module& module, const std::string& owner, std::string_view member, bool colonSyntax)
    -> std::optional<std::pair<std::string, bool>>
{
    const bool k_Beta2026 = module.m_LanguageMode == LanguageMode::Beta2026;
    const bool k_Call = member.ends_with("()");
    if (k_Call)
    {
        member.remove_suffix(2);
    }
    const auto k_Dot = member.rfind('.');
    const std::string_view k_Short = member.substr(k_Dot == std::string_view::npos ? 0 : k_Dot + 1);
    const std::string k_Method = owner + "." + std::string(k_Short);
    const bool k_Qualified = k_Dot != std::string_view::npos;
    const bool k_Data = !colonSyntax && HasDataMember(module, owner, k_Short);
    if (k_Data && !k_Call && !k_Qualified)
    {
        return std::pair<std::string, bool>{std::string(member), false};
    }
    const Function* selected = nullptr;
    const Function* onlyMatch = nullptr;
    size_t matches = 0;
    for (const auto& f : module.m_Functions)
    {
        if (f.m_Name != k_Method || !f.m_DestructorTarget.empty() || f.m_Test)
        {
            continue;
        }
        if (colonSyntax && !f.m_AssociatedSyntax)
        {
            continue;
        }
        ++matches;
        onlyMatch = &f;
        if (k_Qualified)
        {
            if (f.m_ConformanceQualifier && QualifiedMemberName(f) == owner + "." + std::string(member))
            {
                selected = &f;
            }
        }
        else if (!f.m_ConformanceQualifier)
        {
            const bool k_Assoc = k_Beta2026 && f.m_AssociatedSyntax;
            return std::pair<std::string, bool>{
                std::string(k_Short) + (k_Data && !k_Assoc ? "()" : ""), k_Assoc};
        }
    }
    // An unqualified link to multiple interface implementations is ambiguous.
    // A qualified link to the sole implementation still uses its short anchor.
    if (matches == 1 && (!k_Qualified || selected))
    {
        const Function* target = selected ? selected : onlyMatch;
        const bool k_Assoc = k_Beta2026 && target && target->m_AssociatedSyntax;
        return std::pair<std::string, bool>{
            std::string(k_Short) + (k_Data && !k_Assoc ? "()" : ""), k_Assoc};
    }
    if (selected)
    {
        return std::pair<std::string, bool>{std::string(member), false};
    }
    if (k_Beta2026 && !k_Qualified)
    {
        for (const auto& iface : module.m_Interfaces)
        {
            if (iface.m_Name != owner)
            {
                continue;
            }
            for (const auto& req : iface.m_Requirements)
            {
                if (req.m_Name == k_Short && (!colonSyntax || req.m_AssociatedSyntax))
                {
                    return std::pair<std::string, bool>{req.m_Name, req.m_AssociatedSyntax};
                }
            }
        }
    }
    return std::nullopt;
}

auto UnitNamed(const Program& program, std::string_view dotted) -> std::optional<size_t>
{
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i]->m_Module.m_Name == dotted)
        {
            return i;
        }
    }
    return std::nullopt;
}

} // namespace

auto SpellModule(std::string_view dotted) -> std::string
{
    // User spelling (D328): a source plan's internal package identity -> ``
    // (entry) or `label::`.
    return DisplayName(dotted);
}

auto DocLinks(std::string_view text, Span doc) -> std::vector<DocLink>
{
    std::vector<DocLink> links;
    bool fence = false;
    bool code = false; // an inline code span opened on an earlier line of the paragraph
    size_t line = doc.m_Start;
    while (line < doc.m_End && line < text.size())
    {
        const size_t k_End = std::min(text.find('\n', line), std::min<size_t>(doc.m_End, text.size()));
        // D348: every search stops at the line end; an unbounded `find` scanned the
        // rest of the file per doc line (quadratic: +3.6 s on a 100k-line
        // documented file, Debug).
        const std::string_view k_Upto = text.substr(0, k_End);
        size_t at = k_Upto.find("///", line);
        if (at == std::string_view::npos || at >= k_End)
        {
            line = k_End + 1;
            continue;
        }
        at += 3;
        const std::string_view k_Content = text.substr(at, k_End - at);
        const std::string_view k_Stripped = Trim(k_Content);
        if (k_Stripped.starts_with("```"))
        {
            fence = !fence;
            code = false;
        }
        else if (k_Stripped.empty() || k_Stripped.starts_with('@'))
        {
            code = false; // a paragraph / tag ends; Markdown joins only its own lines
        }
        if (!fence && !k_Stripped.starts_with("```"))
        {
            if (k_Stripped.starts_with("@see") && k_Stripped.size() > 4 && Blank(k_Stripped[4]))
            {
                size_t start = at + static_cast<size_t>(k_Stripped.data() - k_Content.data()) + 4;
                while (start < k_End && Blank(text[start]))
                {
                    ++start;
                }
                size_t stop = WordEnd(text, start, '\0');
                const auto k_Target = text.substr(start, stop - start);
                if (!k_Target.empty() && k_Target.find("://") == std::string_view::npos)
                {
                    links.push_back({std::string(k_Target), "", {start, stop}});
                }
            }
            for (size_t open = k_Upto.find("{@link", at); open != std::string_view::npos && open < k_End;
                 open = k_Upto.find("{@link", open + 6))
            {
                size_t start = open + 6;
                if (start < k_End && !Blank(text[start]) && text[start] != '}')
                {
                    continue; // `{@linkx`
                }
                if (code != (std::count(text.data() + at, text.data() + open, '`') % 2 == 1))
                {
                    continue; // inside an inline code span
                }
                while (start < k_End && Blank(text[start]))
                {
                    ++start;
                }
                size_t stop = WordEnd(text, start, '}');
                const size_t k_Close = k_Upto.find('}', stop);
                const size_t k_LabelEnd = k_Close == std::string_view::npos || k_Close > k_End ? k_End : k_Close;
                links.push_back({std::string(text.substr(start, stop - start)),
                                 std::string(Trim(text.substr(stop, k_LabelEnd - stop))),
                                 {start, stop}});
            }
            code = code != (std::count(text.data() + at, text.data() + k_End, '`') % 2 == 1);
        }
        line = k_End + 1;
    }
    return links;
}

auto ResolveLink(const Program& program, size_t from, std::string_view path) -> std::optional<std::string>
{
    std::string_view head = path;
    std::string_view member;
    if (const auto k_Dot = path.find('.'); k_Dot != std::string_view::npos)
    {
        head = path.substr(0, k_Dot);
        member = path.substr(k_Dot + 1);
        if (member.empty())
        {
            return std::nullopt;
        }
    }
    std::vector<std::string> segments;
    for (size_t at = 0;;)
    {
        const size_t k_Next = head.find("::", at);
        segments.emplace_back(head.substr(at, k_Next - at));
        if (segments.back().empty())
        {
            return std::nullopt;
        }
        if (k_Next == std::string_view::npos)
        {
            break;
        }
        at = k_Next + 2;
    }
    const Unit& unit = *program.m_Units[from];
    // In package mode the loader names units `<package id>.<module>`
    // (modules/open_unit.cc), so a written `geo::shift` also looks for `<package
    // id>.geo` of the linking unit's package.
    const auto k_ModuleUnit = [&](std::string_view dotted)
    {
        auto found = UnitNamed(program, dotted);
        if (!found && !unit.m_PackageId.empty())
        {
            found = UnitNamed(program, unit.m_PackageId + "." + std::string(dotted));
        }
        return found;
    };
    std::optional<size_t> found;
    std::string name; // empty = the module itself
    bool colonSyntax = false;
    if (segments.size() == 1)
    {
        const auto& only = segments[0];
        if (HasItem(unit.m_Module, only))
        {
            found = from, name = only;
        }
        else if (const auto k_Symbol = unit.m_ImportedSymbols.find(only); k_Symbol != unit.m_ImportedSymbols.end())
        {
            found = k_Symbol->second.m_Unit, name = k_Symbol->second.m_Name;
        }
        else if (const auto k_Alias = unit.m_Imports.find(only); k_Alias != unit.m_Imports.end())
        {
            found = k_Alias->second;
        }
        else
        {
            found = k_ModuleUnit(only);
        }
    }
    else
    {
        std::string full;
        const auto k_Alias = unit.m_Imports.find(segments[0]);
        full = k_Alias != unit.m_Imports.end() ? program.m_Units[k_Alias->second]->m_Module.m_Name : segments[0];
        for (size_t i = 1; i < segments.size(); ++i)
        {
            full += "." + segments[i];
        }
        found = k_ModuleUnit(full);
        if (!found)
        {
            const auto k_Dot = full.find_last_of('.');
            auto owner = k_ModuleUnit(std::string_view(full).substr(0, k_Dot));
            if (owner && HasItem(program.m_Units[*owner]->m_Module, full.substr(k_Dot + 1)))
            {
                found = owner, name = full.substr(k_Dot + 1);
            }
            else if (member.empty() && segments.size() == 2 && unit.m_Module.m_LanguageMode == LanguageMode::Beta2026)
            {
                if (HasItem(unit.m_Module, segments[0]))
                {
                    found = from, name = segments[0], member = segments[1], colonSyntax = true;
                }
                else if (const auto k_Symbol = unit.m_ImportedSymbols.find(segments[0]);
                         k_Symbol != unit.m_ImportedSymbols.end())
                {
                    found = k_Symbol->second.m_Unit, name = k_Symbol->second.m_Name, member = segments[1],
                    colonSyntax = true;
                }
            }
            else if (member.empty() && segments.size() >= 3)
            {
                const auto k_LastDot = full.find_last_of('.');
                if (k_LastDot != std::string::npos && k_LastDot > 0)
                {
                    const auto k_Prefix = std::string_view(full).substr(0, k_LastDot);
                    const auto k_TypeDot = k_Prefix.find_last_of('.');
                    if (k_TypeDot != std::string_view::npos)
                    {
                        auto ownerMod = k_ModuleUnit(k_Prefix.substr(0, k_TypeDot));
                        const std::string k_TypeName(k_Prefix.substr(k_TypeDot + 1));
                        if (ownerMod &&
                            program.m_Units[*ownerMod]->m_Module.m_LanguageMode == LanguageMode::Beta2026 &&
                            HasItem(program.m_Units[*ownerMod]->m_Module, k_TypeName))
                        {
                            found = ownerMod, name = k_TypeName, member = segments.back(), colonSyntax = true;
                        }
                    }
                }
            }
        }
    }
    if (!found)
    {
        return std::nullopt;
    }
    const Module& module = program.m_Units[*found]->m_Module;
    std::string id = SpellModule(module.m_Name);
    if (!name.empty())
    {
        id += "::" + name;
    }
    if (!member.empty())
    {
        auto target = ResolveMember(module, name, member, colonSyntax);
        if (name.empty() || !target)
        {
            return std::nullopt;
        }
        id += target->second ? "::" : ".";
        id += target->first;
    }
    return id;
}

namespace
{

auto MaxLevel(ContractLevel a, ContractLevel b) -> ContractLevel
{
    return static_cast<uint8_t>(a) >= static_cast<uint8_t>(b) ? a : b;
}

auto Escalate(ContractLevel inner, bool conditional) -> ContractLevel
{
    if (inner == ContractLevel::No)
    {
        return ContractLevel::No;
    }
    return conditional && inner == ContractLevel::Yes ? ContractLevel::May : inner;
}

void MergeLevel(ContractLevel& dst, ContractLevel found, bool conditional)
{
    dst = MaxLevel(dst, Escalate(found, conditional));
}

auto HasAnnotation(const std::vector<BuiltinAnnotation>& annotations, std::string_view space, std::string_view name)
    -> bool
{
    return std::any_of(annotations.begin(), annotations.end(),
                       [&](const BuiltinAnnotation& ann)
                       {
                           return ann.m_Space == space && ann.m_Name == name;
                       });
}

auto HasUserAnnotation(const std::vector<UserAnnotation>& annotations, std::string_view space, std::string_view name)
    -> bool
{
    const std::string k_Dotted = std::string(space) + "." + std::string(name);
    const std::string k_Scoped = std::string(space) + "::" + std::string(name);
    return std::any_of(annotations.begin(), annotations.end(),
                       [&](const UserAnnotation& ann)
                       {
                           return ann.m_Path == k_Dotted || ann.m_Path == k_Scoped;
                       });
}

auto IntegerBitWidth(const Type& t) -> std::optional<int>
{
    if (t.m_Form != Type::Form::Named || t.m_Args)
    {
        return std::nullopt;
    }
    const auto k_N = t.m_Name.Str();
    if (k_N == "i8" || k_N == "u8")
    {
        return 8;
    }
    if (k_N == "i16" || k_N == "u16")
    {
        return 16;
    }
    if (k_N == "i32" || k_N == "u32" || k_N == "c_int" || k_N == "c_uint")
    {
        return 32;
    }
    if (k_N == "i64" || k_N == "u64" || k_N == "isize" || k_N == "usize" || k_N == "c_long" || k_N == "c_ulong" ||
        k_N == "c_longlong" || k_N == "c_ulonglong")
    {
        return 64;
    }
    if (k_N == "i128" || k_N == "u128")
    {
        return 128;
    }
    return std::nullopt;
}

auto IsSignedIntName(std::string_view n) -> bool
{
    return n == "i8" || n == "i16" || n == "i32" || n == "i64" || n == "i128" || n == "isize" || n == "c_int" ||
           n == "c_long" || n == "c_longlong" || n == "c_short" || n == "c_schar";
}

auto IsFloatName(std::string_view n) -> bool
{
    return n == "f16" || n == "bf16" || n == "f32" || n == "f64";
}

auto IsIntegerType(const Type& t) -> bool
{
    if (t.m_Form != Type::Form::Named || t.m_Args)
    {
        return false;
    }
    const auto k_N = t.m_Name.Str();
    return IntegerBitWidth(t).has_value() || k_N == "c_short" || k_N == "c_ushort" || k_N == "c_schar" ||
           k_N == "c_uchar" || k_N == "c_char";
}

auto IsPanickingBinaryOp(std::string_view op, const Type& operandType) -> bool
{
    if (!IsIntegerType(operandType))
    {
        return false;
    }
    return op == "+" || op == "-" || op == "*" || op == "/" || op == "%" || op == "<<" || op == ">>" || op == "+=" ||
           op == "-=" || op == "*=" || op == "/=" || op == "%=" || op == "<<=" || op == ">>=";
}

auto BinaryCannotPanic(const Expr& e) -> bool
{
    if (e.m_Args.size() < 2)
    {
        return false;
    }
    const auto& lhs = *e.m_Args[0];
    const auto& rhs = *e.m_Args[1];
    if (e.m_Text == "/" || e.m_Text == "%")
    {
        if (!rhs.m_Constant || *rhs.m_Constant == 0)
        {
            return false;
        }
        const bool k_SignedLhs = lhs.m_Type.m_Form == Type::Form::Named && IsSignedIntName(lhs.m_Type.m_Name.Str());
        if (k_SignedLhs && *rhs.m_Constant == -1)
        {
            return static_cast<bool>(lhs.m_Constant);
        }
        return true;
    }
    if (e.m_Text == "<<" || e.m_Text == ">>")
    {
        const auto k_Bits = IntegerBitWidth(lhs.m_Type);
        if (!k_Bits || !rhs.m_Constant)
        {
            return false;
        }
        return *rhs.m_Constant >= 0 && *rhs.m_Constant < static_cast<Wide>(*k_Bits);
    }
    return false;
}

auto CastMayPanic(const Expr& e) -> bool
{
    if (e.m_Args.empty())
    {
        return false;
    }
    const Type& src = e.m_Args[0]->m_Type;
    const Type& dst = e.m_Type;
    if (e.m_RedundantCast)
    {
        return false;
    }
    if (src.m_Form == Type::Form::Named && dst.m_Form == Type::Form::Named)
    {
        const auto k_Sn = src.m_Name.Str();
        const auto k_Dn = dst.m_Name.Str();
        if (k_Sn == k_Dn)
        {
            return false;
        }
        if (IsFloatName(k_Sn) && IsIntegerType(dst))
        {
            return true;
        }
        const auto k_Sb = IntegerBitWidth(src);
        const auto k_Db = IntegerBitWidth(dst);
        if (k_Sb && k_Db)
        {
            const bool k_Ss = IsSignedIntName(k_Sn);
            const bool k_Ds = IsSignedIntName(k_Dn);
            if (*k_Db > *k_Sb && (k_Ss == k_Ds || (!k_Ss && k_Ds)))
            {
                return false;
            }
            if (e.m_Args[0]->m_Constant)
            {
                return false;
            }
            return true;
        }
    }
    return false;
}

auto NormalizeSymbolName(std::string_view raw) -> std::string
{
    if (raw.starts_with("agni_fn_"))
    {
        raw.remove_prefix(8);
    }
    if (const size_t k_Angle = raw.find('<'); k_Angle != std::string_view::npos)
    {
        raw = raw.substr(0, k_Angle);
    }
    std::string out(raw);
    for (char& ch : out)
    {
        if (ch == '$')
        {
            ch = '.';
        }
    }
    return out;
}

auto IsAllocatingSymbol(std::string_view name) -> bool
{
    return name == "agni_allocate" || name == "malloc" || name == "calloc" || name == "realloc" ||
           name == "HeapAlloc" || name == "std.memory.core.alloc" || name == "std.memory.core.realloc" ||
           name == "std.memory.alloc_ref.AllocRef.alloc" || name == "std.memory.alloc_ref.AllocRef.realloc" ||
           name == "std.memory.core.Heap.alloc" || name == "std.memory.core.Heap.realloc" ||
           name == "std.memory.Allocator.alloc" || name == "std.memory.Allocator.realloc" ||
           name.ends_with(".Allocator.alloc") || name.ends_with(".Allocator.realloc");
}

auto IsExplicitPanicSymbol(std::string_view name) -> bool
{
    return name == "agni_panic" || name == "std.panic.panic" || name == "std.panic.unreachable" || name == "panic" ||
           name == "unreachable" || name == "assert" || name == "debug_assert";
}

auto IsBlockingExternSymbol(std::string_view name) -> bool
{
    // Linux waits through syscall, which also serves nonblocking operations. Mark
    // the stdlib wait boundary so callers inherit the contract without flagging
    // wakes.
    return name == "std.sys.posix.futex_wait" || name == "std.sys.windows.futex_wait" || name == "Sleep" ||
           name == "usleep" || name == "nanosleep" || name == "clock_nanosleep" || name == "WaitForSingleObject" ||
           name == "WaitForMultipleObjects" || name == "WaitOnAddress" || name == "futex" || name == "poll" ||
           name == "epoll_wait" || name == "kevent" || name == "select" || name == "read" || name == "recv" ||
           name == "accept" || name == "connect" || name == "send" || name == "write" || name == "ReadFile" ||
           name == "WriteFile" || name == "pthread_join" || name == "pthread_mutex_lock" ||
           name == "AcquireSRWLockExclusive" || name == "AcquireSRWLockShared" || name == "EnterCriticalSection" ||
           name == "SleepConditionVariableCS" || name == "SleepConditionVariableSRW" || name == "waitpid" ||
           name.starts_with("std.os.wait.") || name == "std.thread.sleep" || name == "std.thread.JoinHandle.join" ||
           name == "std.task.block_on" || name == "std.task.block_on_spin" || name == "std.task.block_on_with" ||
           name == "std.sync.Mutex.lock" || name == "std.sync.RwLock.read" || name == "std.sync.RwLock.write" ||
           name == "std.sync.Condvar.wait" || name == "std.sync.Channel.recv" || name == "std.sync.Channel.send" ||
           name == "std.sync.Once.call_once";
}

auto StripWrappers(const Type* type) -> const Type*
{
    while (type && (type->Reference() || type->m_Form == Type::Form::Optional || type->m_Form == Type::Form::Owner))
    {
        type = type->m_Element.get();
    }
    return type;
}

auto ThreadFromSignature(const Function& fn) -> ThreadContract
{
    if (HasAnnotation(fn.m_Annotations, "task", "local") || HasUserAnnotation(fn.m_UserAnnotations, "task", "local"))
    {
        return ThreadContract::Local;
    }
    bool transferOnly = HasAnnotation(fn.m_Annotations, "task", "no_share") ||
                        HasUserAnnotation(fn.m_UserAnnotations, "task", "no_share");
    if (fn.m_AsyncOp)
    {
        const auto k_OpCaps = fn.m_AsyncOp->m_Type.Caps();
        if (!k_OpCaps.m_Transfer)
        {
            return ThreadContract::Local;
        }
        if (!k_OpCaps.m_Share)
        {
            transferOnly = true;
        }
    }
    const auto k_InspectType = [&](const Type& raw)
    {
        const Type* unwrapped = StripWrappers(&raw);
        if (!unwrapped)
        {
            return false;
        }
        const auto k_C = unwrapped->Caps();
        if (!k_C.m_Transfer)
        {
            return true;
        }
        if (raw.m_Form == Type::Form::SharedReference && !k_C.m_Share)
        {
            transferOnly = true;
        }
        if (fn.m_AsyncFunction && !k_C.m_Share)
        {
            transferOnly = true;
        }
        return false;
    };
    if (k_InspectType(fn.m_Result))
    {
        return ThreadContract::Local;
    }
    for (const auto& param : fn.m_Parameters)
    {
        if (k_InspectType(param.m_Type))
        {
            return ThreadContract::Local;
        }
    }
    return transferOnly ? ThreadContract::Transfer : ThreadContract::Any;
}

class ContractAnalyzer
{
public:
    ContractAnalyzer(const Program& program, ContractIndex& index) : m_Program(program), m_Index(index)
    {
    }

    auto Analyze(const Function& fn) -> ContractCard
    {
        if (const auto k_It = m_Index.m_Memo.find(&fn); k_It != m_Index.m_Memo.end())
        {
            return k_It->second;
        }
        if (!m_Active.empty())
        {
            return AnalyzeInPass(fn);
        }

        // Run a monotonic fixpoint over any recursive/mutually recursive call cycle
        // so a callee returning early from `active_` cannot poison `index_.memo`
        // with cycle-tainted `no`.
        m_PassCards.clear();
        for (size_t iter = 0; iter < 64; ++iter)
        {
            m_HitCycle = false;
            m_Changed = false;
            m_DoneInPass.clear();
            (void)AnalyzeInPass(fn);
            if (!m_HitCycle || !m_Changed)
            {
                break;
            }
        }
        for (const auto& [k_Visited, k_Card] : m_PassCards)
        {
            m_Index.m_Memo.try_emplace(k_Visited, k_Card);
        }
        const auto k_Found = m_Index.m_Memo.find(&fn);
        return k_Found != m_Index.m_Memo.end()
                   ? k_Found->second
                   : ContractCard{ContractLevel::No, ContractLevel::No, ContractLevel::No, ThreadFromSignature(fn)};
    }

private:
    const Program& m_Program;
    ContractIndex& m_Index;
    std::unordered_set<const Function*> m_Active;
    std::unordered_set<const Function*> m_DoneInPass;
    std::unordered_map<const Function*, ContractCard> m_PassCards;
    bool m_HitCycle = false;
    bool m_Changed = false;

    auto AnalyzeInPass(const Function& fn) -> ContractCard
    {
        if (const auto k_It = m_Index.m_Memo.find(&fn); k_It != m_Index.m_Memo.end())
        {
            return k_It->second;
        }
        if (!m_Active.insert(&fn).second)
        {
            m_HitCycle = true;
            if (const auto k_It = m_PassCards.find(&fn); k_It != m_PassCards.end())
            {
                return k_It->second;
            }
            return ContractCard{ContractLevel::No, ContractLevel::No, ContractLevel::No, ThreadFromSignature(fn)};
        }
        if (m_DoneInPass.contains(&fn))
        {
            m_Active.erase(&fn);
            return m_PassCards.at(&fn);
        }

        ContractCard card;
        card.m_Thread = ThreadFromSignature(fn);

        const std::string k_Sym =
            NormalizeSymbolName(fn.m_LinkName.empty() ? std::string_view(fn.m_Name) : std::string_view(fn.m_LinkName));
        if (IsAllocatingSymbol(k_Sym))
        {
            MergeLevel(card.m_Alloc, ContractLevel::Yes, false);
        }
        if (IsExplicitPanicSymbol(k_Sym))
        {
            const bool k_IsAssert = k_Sym == "assert" || k_Sym == "debug_assert" || k_Sym.ends_with(".assert");
            MergeLevel(card.m_Panics, k_IsAssert ? ContractLevel::May : ContractLevel::Yes, false);
        }
        if (IsBlockingExternSymbol(k_Sym))
        {
            MergeLevel(card.m_Blocks, ContractLevel::May, false);
        }

        if (fn.m_Builtin)
        {
            const auto k_Family = m_Program.BuiltinFamily(fn);
            if (k_Family == BuiltinFamily::Memory && (fn.m_Name == "alloc" || fn.m_Name == "realloc"))
            {
                card.m_Alloc = ContractLevel::Yes;
            }
        }
        else if (fn.m_CAbi != Function::CAbi::Extern)
        {
            if (fn.m_Body)
            {
                WalkStmt(*fn.m_Body, card, false);
            }
            if (fn.m_AsyncPoll && fn.m_AsyncPoll->m_Body)
            {
                WalkStmt(*fn.m_AsyncPoll->m_Body, card, true);
            }
        }

        m_Active.erase(&fn);
        m_DoneInPass.insert(&fn);

        const auto k_Prev = m_PassCards.find(&fn);
        if (k_Prev == m_PassCards.end() || k_Prev->second.m_Alloc != card.m_Alloc ||
            k_Prev->second.m_Panics != card.m_Panics || k_Prev->second.m_Blocks != card.m_Blocks ||
            k_Prev->second.m_Thread != card.m_Thread)
        {
            m_PassCards[&fn] = card;
            m_Changed = true;
        }
        return card;
    }

    void WalkExpr(const Expr& e, ContractCard& card, bool conditional)
    {
        switch (e.m_Kind)
        {
        case Expr::Kind::New:
            MergeLevel(card.m_Alloc, ContractLevel::Yes, conditional);
            break;
        case Expr::Kind::Binary:
            if (IsPanickingBinaryOp(e.m_Text, e.m_Args.empty() ? e.m_Type : e.m_Args[0]->m_Type) &&
                !BinaryCannotPanic(e))
            {
                MergeLevel(card.m_Panics, ContractLevel::May, conditional);
            }
            break;
        case Expr::Kind::Unary:
            if (e.m_Text == "-" && e.m_Type.m_Form == Type::Form::Named && IsSignedIntName(e.m_Type.m_Name.Str()))
            {
                MergeLevel(card.m_Panics, ContractLevel::May, conditional);
            }
            break;
        case Expr::Kind::Cast:
            if (CastMayPanic(e))
            {
                MergeLevel(card.m_Panics, ContractLevel::May, conditional);
            }
            break;
        case Expr::Kind::Index:
        case Expr::Kind::Subslice:
            MergeLevel(card.m_Panics, ContractLevel::May, conditional);
            break;
        case Expr::Kind::PointerMethod:
            if (e.m_Text == "alloc" || e.m_Text == "realloc")
            {
                MergeLevel(card.m_Alloc, ContractLevel::Yes, conditional);
            }
            else if (e.m_Text == "assert" || e.m_Text == "debug_assert")
            {
                MergeLevel(card.m_Panics, ContractLevel::May, conditional);
            }
            break;
        case Expr::Kind::Call:
        case Expr::Kind::MethodCall:
        {
            const std::string_view k_Link = e.m_LinkName.Empty() ? std::string_view{} : e.m_LinkName.Str();
            if (!k_Link.empty())
            {
                const std::string k_Sym = NormalizeSymbolName(k_Link);
                if (IsAllocatingSymbol(k_Sym))
                {
                    MergeLevel(card.m_Alloc, ContractLevel::Yes, conditional);
                }
                if (IsExplicitPanicSymbol(k_Sym))
                {
                    const bool k_IsAssert = k_Sym == "assert" || k_Sym == "debug_assert" || k_Sym.ends_with(".assert");
                    MergeLevel(card.m_Panics, k_IsAssert ? ContractLevel::May : ContractLevel::Yes, conditional);
                }
                if (IsBlockingExternSymbol(k_Sym))
                {
                    MergeLevel(card.m_Blocks, ContractLevel::May, conditional);
                }
            }

            if (e.m_DynSlot == Expr::k_FnPointerSlot)
            {
                MergeLevel(card.m_Alloc, ContractLevel::May, conditional);
                MergeLevel(card.m_Panics, ContractLevel::May, conditional);
            }
            else if (e.m_BoundInterface || e.m_DynInterface)
            {
                const Interface* iface = e.m_BoundInterface ? e.m_BoundInterface : e.m_DynInterface;
                const std::string_view k_Iname = iface->m_Name;
                if (k_Iname == "Allocator")
                {
                    MergeLevel(card.m_Alloc, ContractLevel::May, conditional);
                }
                else if (k_Iname == "Read" || k_Iname == "Write" || k_Iname == "Flush" || k_Iname == "Seek")
                {
                    MergeLevel(card.m_Blocks, ContractLevel::May, conditional);
                    MergeLevel(card.m_Panics, ContractLevel::May, conditional);
                }
                else if (k_Iname != "Eq" && k_Iname != "Order" && k_Iname != "Hash" && k_Iname != "Describe" &&
                         k_Iname != "Copy" && k_Iname != "Operation")
                {
                    MergeLevel(card.m_Panics, ContractLevel::May, conditional);
                }
            }

            const Function* target = nullptr;
            if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
            {
                target = e.m_InstanceCall->m_Generic;
            }
            else if (!k_Link.empty())
            {
                if (const auto k_Found = m_Index.m_ByLinkName.find(k_Link); k_Found != m_Index.m_ByLinkName.end())
                {
                    target = k_Found->second;
                }
            }
            if (k_Link.empty())
            {
                // Uninstantiated generic template bodies store the written callee on
                // `e.text` (MethodCall / synthetic Call) or `e.args[0]->text` (parsed
                // Call).
                std::string_view callText = e.m_Text;
                if (callText.empty() && e.m_Kind == Expr::Kind::Call && !e.m_Args.empty() && e.m_Args[0])
                {
                    callText = e.m_Args[0]->m_Text;
                }
                if (!callText.empty())
                {
                    const bool k_IsAllocFn = callText == "memory.alloc" || callText == "memory::alloc" ||
                                             callText == "memory.realloc" || callText == "memory::realloc" ||
                                             callText == "alloc" || callText == "realloc" ||
                                             callText.ends_with(".alloc") || callText.ends_with("::alloc") ||
                                             callText.ends_with(".realloc") || callText.ends_with("::realloc") ||
                                             callText.ends_with(".with_capacity") || callText == "Shared.new" ||
                                             callText == "AtomicShared.new" || callText == "String.from" ||
                                             callText == "try_reserve" || callText == "reserve" || callText == "push" ||
                                             callText == "push_str" || callText == "push_view";
                    if (k_IsAllocFn)
                    {
                        const bool k_DirectAlloc = callText == "memory.alloc" || callText == "memory::alloc" ||
                                                   callText == "memory.realloc" || callText == "memory::realloc" ||
                                                   callText == "alloc" || callText == "realloc" ||
                                                   callText.ends_with(".alloc") || callText.ends_with("::alloc") ||
                                                   callText.ends_with(".realloc") || callText.ends_with("::realloc");
                        MergeLevel(card.m_Alloc, k_DirectAlloc ? ContractLevel::Yes : ContractLevel::May, conditional);
                    }
                    if (callText == "panic" || callText == "unreachable" || callText == "assert" ||
                        callText == "debug_assert")
                    {
                        MergeLevel(card.m_Panics,
                                   (callText == "panic" || callText == "unreachable") ? ContractLevel::Yes
                                                                                      : ContractLevel::May,
                                   conditional);
                    }
                }
            }
            if (target)
            {
                const ContractCard k_Sub = Analyze(*target);
                MergeLevel(card.m_Alloc, k_Sub.m_Alloc, conditional);
                MergeLevel(card.m_Panics, k_Sub.m_Panics, conditional);
                MergeLevel(card.m_Blocks, k_Sub.m_Blocks, conditional);
            }
            break;
        }
        case Expr::Kind::Match:
            for (const auto& arg : e.m_Args)
            {
                if (arg)
                {
                    WalkExpr(*arg, card, conditional);
                }
            }
            for (const auto& arm : e.m_Arms)
            {
                if (!arm)
                {
                    continue;
                }
                if (arm->m_Guard)
                {
                    WalkExpr(*arm->m_Guard, card, true);
                }
                if (arm->m_Expr)
                {
                    WalkExpr(*arm->m_Expr, card, true);
                }
                if (arm->m_Body)
                {
                    WalkStmt(*arm->m_Body, card, true);
                }
            }
            return;
        case Expr::Kind::Try:
            for (const auto& arg : e.m_Args)
            {
                if (arg)
                {
                    WalkExpr(*arg, card, conditional);
                }
            }
            return;
        case Expr::Kind::Integer:
        case Expr::Kind::Float:
        case Expr::Kind::Boolean:
        case Expr::Kind::Name:
        case Expr::Kind::Initializer:
        case Expr::Kind::Member:
        case Expr::Kind::Null:
        case Expr::Kind::Present:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::Borrow:
        case Expr::Kind::Dereference:
        case Expr::Kind::Move:
        case Expr::Kind::Temporary:
        case Expr::Kind::PlaceValue:
        case Expr::Kind::Variant:
        case Expr::Kind::Await:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
        case Expr::Kind::Length:
        case Expr::Kind::RawAddress:
            break;
        }
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                WalkExpr(*arg, card, conditional);
            }
        }
        for (const auto& arm : e.m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            if (arm->m_Guard)
            {
                WalkExpr(*arm->m_Guard, card, true);
            }
            if (arm->m_Expr)
            {
                WalkExpr(*arm->m_Expr, card, true);
            }
            if (arm->m_Body)
            {
                WalkStmt(*arm->m_Body, card, true);
            }
        }
    }

    static auto HasTryOrEarlyReturn(const Stmt& st) -> bool
    {
        if (st.m_Kind == Stmt::Kind::Return || st.m_Kind == Stmt::Kind::Break || st.m_Kind == Stmt::Kind::Continue)
        {
            return true;
        }
        return st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Try;
    }

    void WalkStmt(const Stmt& st, ContractCard& card, bool conditional)
    {
        if (st.m_Place)
        {
            WalkExpr(*st.m_Place, card, conditional);
        }
        if (st.m_Expr)
        {
            WalkExpr(*st.m_Expr, card, conditional);
        }
        if (st.m_Condition)
        {
            WalkExpr(*st.m_Condition, card, conditional);
        }
        if (st.m_Kind == Stmt::Kind::Assign && st.m_Place && IsPanickingBinaryOp(st.m_Op.Str(), st.m_Place->m_Type))
        {
            MergeLevel(card.m_Panics, ContractLevel::May, conditional);
        }
        switch (st.m_Kind)
        {
        case Stmt::Kind::Block:
        {
            bool sawExit = conditional;
            for (const auto& child : st.m_Statements)
            {
                if (!child)
                {
                    continue;
                }
                WalkStmt(*child, card, sawExit);
                if (HasTryOrEarlyReturn(*child))
                {
                    sawExit = true;
                }
            }
            return;
        }
        case Stmt::Kind::If:
        case Stmt::Kind::IfLet:
            if (st.m_Body)
            {
                WalkStmt(*st.m_Body, card, true);
            }
            if (st.m_Otherwise)
            {
                WalkStmt(*st.m_Otherwise, card, true);
            }
            return;
        case Stmt::Kind::While:
        case Stmt::Kind::For:
        case Stmt::Kind::ConstFor:
            if (st.m_Init)
            {
                WalkStmt(*st.m_Init, card, conditional);
            }
            if (st.m_Increment)
            {
                WalkStmt(*st.m_Increment, card, true);
            }
            if (st.m_Body)
            {
                WalkStmt(*st.m_Body, card, true);
            }
            return;
        case Stmt::Kind::Defer:
            if (st.m_Body)
            {
                WalkStmt(*st.m_Body, card, conditional);
            }
            return;
        case Stmt::Kind::Binding:
        case Stmt::Kind::Expression:
        case Stmt::Kind::Assign:
        case Stmt::Kind::Return:
        case Stmt::Kind::Break:
        case Stmt::Kind::Continue:
        case Stmt::Kind::Match:
        case Stmt::Kind::Discard:
            if (st.m_Body)
            {
                WalkStmt(*st.m_Body, card, conditional);
            }
            if (st.m_Otherwise)
            {
                WalkStmt(*st.m_Otherwise, card, true);
            }
            for (const auto& child : st.m_Statements)
            {
                if (child)
                {
                    WalkStmt(*child, card, conditional);
                }
            }
            return;
        }
    }
};

} // namespace

auto BuildContractIndex(const Program& program) -> ContractIndex
{
    ContractIndex index;
    for (const auto& unit : program.m_Units)
    {
        if (!unit)
        {
            continue;
        }
        for (const auto& fn : unit->m_Module.m_Functions)
        {
            if (!fn.m_LinkName.empty())
            {
                index.m_ByLinkName.try_emplace(fn.m_LinkName, &fn);
            }
        }
    }
    for (const auto& poll : program.m_AsyncPolls)
    {
        if (poll && !poll->m_LinkName.empty())
        {
            index.m_ByLinkName.try_emplace(poll->m_LinkName, poll.get());
        }
    }
    return index;
}

auto DeriveContract(const Program& program, const Unit& /*unit*/, const Function& fn, ContractIndex* cache)
    -> ContractCard
{
    if (cache)
    {
        return ContractAnalyzer(program, *cache).Analyze(fn);
    }
    ContractIndex local = BuildContractIndex(program);
    return ContractAnalyzer(program, local).Analyze(fn);
}

auto DeriveSignatureContract(const Program& /*program*/, const Function& fn) -> ContractCard
{
    ContractCard card;
    card.m_Thread = ThreadFromSignature(fn);
    return card;
}

auto ContractLevelName(ContractLevel level) -> const char*
{
    switch (level)
    {
    case ContractLevel::No:
        return "no";
    case ContractLevel::May:
        return "may";
    case ContractLevel::Yes:
        return "yes";
    }
    return "no";
}

auto ThreadContractName(ThreadContract thread) -> const char*
{
    switch (thread)
    {
    case ThreadContract::Any:
        return "any";
    case ThreadContract::Transfer:
        return "transfer";
    case ThreadContract::Local:
        return "local";
    }
    return "any";
}

auto ContractSummaryText(const ContractCard& card) -> std::string
{
    return std::string("`alloc=") + ContractLevelName(card.m_Alloc) +
           "` · `panics=" + ContractLevelName(card.m_Panics) + "` · `blocks=" + ContractLevelName(card.m_Blocks) +
           "` · `thread=" + ThreadContractName(card.m_Thread) + "`";
}

} // namespace Agni::Doc
