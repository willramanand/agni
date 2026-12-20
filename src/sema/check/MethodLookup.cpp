#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Agni {

// These shortcuts take one unqualified type and a member. The parser keeps
// both separators as dots in text, but `::` always requires module lookup.
bool Checker::simple_type_member_call(const Expr& e) {
    return e.m_Kind == Expr::Kind::Call && e.m_ModuleSegments == 0;
}
bool Checker::char_from_u32(const Expr& e) const {
    return simple_type_member_call(e) && e.m_Text == "char.from_u32" && !scopes.HasLocalRoot(e.m_Text);
}
// D687 (H2.5, was D556 std-only): `StringView.from_utf8_unchecked(bytes)` is an ordinary
// unsafe operation (history.md#raw-memory list item 9) wherever `StringView` names the std
// type: imported (any alias) or, inside the shipped std, by its bare name.
bool Checker::retype_primitive(const Expr& e) const {
    constexpr std::string_view member = ".from_utf8_unchecked";
    if (!simple_type_member_call(e) || e.m_TypeArgs || !e.m_Text.ends_with(member) ||
        scopes.HasLocalRoot(e.m_Text)) {
        return false;
    }
    const auto root = e.m_Text.substr(0, e.m_Text.size() - member.size());
    if (const auto found = unit.m_BuiltinTypes.find(root); found != unit.m_BuiltinTypes.end()) {
        return found->second == LangItem::StringView && program.LangStruct(found->second);
    }
    const auto* view = program.LangStruct(LangItem::StringView);
    return unit.m_ShippedStd && view && root == view->m_Name;
}
// H2.2c (D573): `Slice.from_raw_parts(..)` / `SliceMut.from_raw_parts_mut(..)`; DF.3c
// (D772): the split anchor `SliceMut.from_raw_parts_split(anchor, ..)`.
// RF1.j (F-016): `Slice<u8>.from_raw_parts(..)` writes the element type on the type.
bool Checker::raw_view_call(const Expr& e) const {
    return simple_type_member_call(e) && (!e.m_TypeArgs || e.m_TypeArgsOnType) &&
           (e.m_Text == "Slice.from_raw_parts" || e.m_Text == "SliceMut.from_raw_parts_mut" ||
            e.m_Text == "SliceMut.from_raw_parts_split") &&
           !scopes.HasLocalRoot(e.m_Text);
}
void Checker::expand_name(E& e) {
    if (e->m_Kind != Expr::Kind::Name || e->m_Text.find('.') == std::string::npos ||
        !scopes.HasLocalRoot(e->m_Text)) {
        return;
    }
    auto text = e->m_Text;
    auto span = e->m_Span;
    size_t dot = text.find('.');
    auto base = make_expr();
    base->m_Kind = Expr::Kind::Name;
    base->m_Text = text.substr(0, dot);
    base->m_Span = span;
    while (dot != std::string::npos) {
        size_t start = dot + 1;
        dot = text.find('.', start);
        auto member = make_expr();
        member->m_Kind = Expr::Kind::Member;
        member->m_Text = text.substr(start, dot - start);
        member->m_Span = span;
        member->m_Args.push_back(std::move(base));
        base = std::move(member);
    }
    e = std::move(base);
}
// R4c c5 (D472): `Pair<u8, u64> { .. }` / `new Pair<..> { .. }` (args on a struct
// literal) and `Opt<u8>.some { .. }` / `Opt<u8>.none` (args on a generic enum's variant
// path) name instances; other args on a type (`Pair<u8>.make()`) wait for slice 2.
// A struct literal's written type: its args (`Pair<u8, u64> { .. }`), or for a bare
// generic name the expected instance of that template (`let p: Pair<u8, u64> = Pair {..}`).
// c5 slice 7 (D485): a bare generic literal (`Pair { a: 1u8, b: 2 }`) with no expected
// instance infers the template's params from its field values like a generic call infers
// from its args: a value that tells its type (name, borrow, typed literal) without being
// checked binds first, anything else is checked alone (`2` -> i32) and coerced after.
// `checked` marks the args already checked. Templates with const params need args.
// `Opt.some { .. }` naming a generic enum template bare (no `Opt<u8>.some`).
const Enumeration* Checker::bare_generic_variant(const Expr& e) {
    const auto dot = e.m_Text.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || (e.m_TypeArgs && e.m_TypeArgsOnType)) {
        return nullptr;
    }
    Module* owner = nullptr;
    return FindTemplate(program, unit, e.m_Text.substr(0, dot), &owner).second;
}
std::optional<Type> Checker::infer_literal(E& e, const std::optional<Type>& expected,
                                  std::vector<bool>& checked) {
    if (e->m_TypeArgs || e->m_Text.empty() || e->m_Args.empty()) {
        return {};
    }
    Module* owner = nullptr;
    // A variant payload `Opt.some { v: .. }` infers the enum's instance the same way.
    Enumeration* variant_of = nullptr;
    const std::vector<Field>* fields = nullptr;
    std::string template_name = e->m_Text;
    if (const auto dot = e->m_Text.find_last_of('.'); dot != std::string::npos && dot != 0) {
        if (auto* en = FindTemplate(program, unit, e->m_Text.substr(0, dot), &owner).second) {
            for (const auto& v : en->m_Variants) {
                if (v.m_Name == e->m_Text.substr(dot + 1)) {
                    variant_of = en;
                    fields = &v.m_Fields;
                    template_name = e->m_Text.substr(0, dot);
                }
            }
        }
    }
    Structure* generic =
        variant_of ? nullptr : FindTemplate(program, unit, e->m_Text, &owner).first;
    // A re-export in an incomplete std::ops overlay cannot redirect range syntax.
    if (e->m_Text == k_RangeAlias || e->m_Text == k_InclusiveRangeAlias) {
        const auto role = e->m_Text == k_RangeAlias ? LangItem::Range : LangItem::RangeInclusive;
        if (!program.IsLangItem(role, generic)) {
            fail_nonthrowing(
                s, "E0801",
                "missing shipped lang item '" + std::string(LangItemSpec(role).Name()) + "'",
                e->m_Span);
            return {};
        }
    }
    if (!generic && !variant_of) {
        return {};
    }
    if (generic) {
        fields = &generic->m_Fields;
    }
    if (expected) {
        const void* of = nullptr;
        if (auto found = program.m_Structures->find(expected->m_Name);
            found != program.m_Structures->end()) {
            of = found->second->m_InstanceOf;
        } else if (auto en = program.m_Enumerations->find(expected->m_Name);
                   en != program.m_Enumerations->end()) {
            of = en->second->m_InstanceOf;
        }
        if (of && (of == generic || of == variant_of)) {
            return {};
        }
    }
    const auto& generics = generic ? generic->m_Generics : variant_of->m_Generics;
    for (const auto& p : generics) {
        if (p.m_ConstType) {
            return {};
        }
    }
    Function shape;
    shape.m_Generics = generics;
    Bindings bound(shape.m_Generics.size());
    checked.assign(e->m_Args.size(), false);
    const auto pattern_of = [&](size_t i) -> const Type* {
        for (const auto& f : *fields) {
            if (f.m_Name == e->m_FieldNames[i]) {
                return &f.m_Type;
            }
        }
        return nullptr;
    };
    for (size_t i = 0; i < e->m_Args.size(); ++i) {
        const Type* pattern = pattern_of(i);
        if (!pattern || !mentions_unbound(shape, *pattern, bound)) {
            continue;
        }
        Bindings trial = bound;
        std::optional<Type> told;
        {
            const bool outer = infer_hint;
            infer_hint = true;
            told = hint(e->m_Args[i]);
            infer_hint = outer;
            if (aborted()) {
                return {};
            }
        }
        if (told && unify(shape, *pattern, *told, trial)) {
            bound = std::move(trial);
        }
        if (aborted()) {
            return {};
        }
        if (!mentions_unbound(shape, *pattern, bound)) {
            continue;
        }
        expression(e->m_Args[i]);
        if (aborted()) {
            return {};
        }
        checked[i] = true;
        const bool unified = unify(shape, *pattern, e->m_Args[i]->m_Type, bound);
        if (aborted()) {
            return {};
        }
        if (!unified) {
            fail_nonthrowing(s, "E0102",
                             "field '" + e->m_FieldNames[i] + "' of '" + e->m_Text + "' is " +
                                 display_type(e->m_Args[i]->m_Type) + ", which does not fit " +
                                 display_type(*pattern),
                             e->m_Args[i]->m_Span);
            return {};
        }
    }
    std::vector<Type> args;
    for (size_t i = 0; i < bound.size(); ++i) {
        if (!bound[i]) {
            std::string message = "cannot infer type parameter '" + shape.m_Generics[i].m_Name +
                                  "' of '" + template_name + "' from its fields; write ";
            message += template_name;
            message += "<..>";
            message += e->m_Text.substr(template_name.size());
            message += " { .. }";
            fail_nonthrowing(s, "E0102", message, e->m_Span);
            return {};
        }
        if (!shape.m_Generics[i].m_Ref && !shape.m_Generics[i].m_OwnedBound &&
            !shape.m_Generics[i].m_FnSignature && StoresBorrow(*bound[i])) {
            RejectBorrowedArgument(program, s, e->m_Span, generics[i], *bound[i], template_name,
                                     BoundOwner(program, generics), false);
            return {};
        } else if (!shape.m_Generics[i].m_Ref && shape.m_Generics[i].m_FnSignature &&
                   shape.m_Generics[i].m_TransferBound && StoresBorrow(*bound[i])) {
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::borrow_transfer_capture, e->m_Span,
                "closure for '" + shape.m_Generics[i].m_Name + "' in '" + template_name +
                    "' borrows its captures, but a Transfer closure may outlive this frame "
                    "(move them in with `fn [move x, ..]`)",
                "pass-closure",
                "Pass a closure whose captures own their data for the lifetime of the task.");
            diagnostic.m_Facts->m_Place = shape.m_Generics[i].m_Name;
            record_stop(s, std::move(diagnostic));
            return {};
        }
        args.push_back(*bound[i]);
    }
    const Type result =
        InstantiateType(program, generic, variant_of, std::move(args), &unit, e->m_Span);
    if (aborted()) {
        return {};
    }
    return result;
}
Type Checker::literal_type(const Expr& e, const std::optional<Type>& expected) {
    Type written{e.m_Text};
    if (e.m_TypeArgs && !e.m_TypeArgsOnType) {
        written.m_Args = e.m_TypeArgs;
        return ResolveType(program, unit, written, e.m_Span);
    }
    Module* owner = nullptr;
    if (auto* generic = FindTemplate(program, unit, e.m_Text, &owner).first;
        generic && expected) {
        if (auto found = program.m_Structures->find(expected->m_Name);
            found != program.m_Structures->end() && found->second->m_InstanceOf == generic) {
            return *expected;
        }
    }
    return ResolveType(program, unit, written, e.m_Span);
}
bool Checker::template_path(const Expr& e) {
    if (e.m_Kind != Expr::Kind::Name && e.m_Kind != Expr::Kind::Initializer) {
        return false;
    }
    Module* owner = nullptr;
    // D477: a generic alias names its target's instance in a literal / variant path
    // (`Twin<u8> { .. }`, `OptA<u8>.some { .. }`); what it expands to is checked there.
    if (!e.m_TypeArgsOnType) {
        return e.m_Kind == Expr::Kind::Initializer &&
               (FindTemplate(program, unit, e.m_Text, &owner).first ||
                FindGenericAlias(program, unit, e.m_Text, &owner));
    }
    const auto dot = e.m_Text.find_last_of('.');
    return dot != std::string::npos && dot != 0 &&
           (FindTemplate(program, unit, e.m_Text.substr(0, dot), &owner).second ||
            FindGenericAlias(program, unit, e.m_Text.substr(0, dot), &owner));
}
// c5 slice 6 (D483): `Twin<u8>.make()` through a generic alias calls the target template's
// method on the expanded instance (`Pair<u8, u8>.make()`). An alias whose target template
// lives in another module keeps E0901.
// The text naming `name` of module `module_name` from this unit (own module, an imported
// symbol, or an imported module's alias), or "" when it has none.
std::string Checker::spelling_from_unit(const std::string& module_name, const std::string& name) {
    if (module_name == module.m_Name) {
        return name;
    }
    if (const auto* symbol = FindImportedSymbol(unit, name);
        symbol && symbol->m_Name == name &&
        program.m_Units[symbol->m_Unit]->m_Module.m_Name == module_name) {
        return name;
    }
    for (const auto& [alias, index] : unit.m_Imports) {
        if (program.m_Units[index]->m_Module.m_Name == module_name) {
            std::string spelled = alias;
            spelled += '.';
            spelled += name;
            return spelled;
        }
    }
    // F-031: reached through an alias only (neither the target nor its module imported).
    for (size_t index = 0; index < program.m_Units.size(); ++index) {
        if (program.m_Units[index]->m_Module.m_Name == module_name) {
            return HiddenUnitPrefix(index) + '.' + name;
        }
    }
    return {};
}
// D476 + RF2.d.2 (F-031): `Alias<A>.m()` / `Alias.m()` through a type alias calls the
// target's method: the text becomes the target's template (`Flags.empty`) and its args
// move onto the type, as if written `Flags<Feature>.empty()`.
void Checker::alias_owner_call(const E& e) {
    if (e->m_Kind != Expr::Kind::Call || (e->m_TypeArgs && !e->m_TypeArgsOnType)) {
        return;
    }
    const auto dot = e->m_Text.find_last_of('.');
    if (dot == std::string::npos || dot == 0) {
        return;
    }
    const auto head = e->m_Text.substr(0, e->m_Text.find('.'));
    for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
        if (i->contains(head)) {
            return; // a local value, not a type
        }
    }
    Module* owner = nullptr;
    TypeAlias* alias =
        FindGenericAlias(program, unit, e->m_Text.substr(0, dot), &owner, !e->m_TypeArgs);
    if (!alias || !owner || (alias->m_Generics.empty() != !e->m_TypeArgs)) {
        return;
    }
    Type written{e->m_Text.substr(0, dot)};
    written.m_Args = e->m_TypeArgs;
    const Type instance = ResolveLocalType(program, unit, scopes, written, e->m_Span);
    if (aborted()) {
        return;
    }
    if (!e->m_TypeArgs) {
        const std::string* name = nullptr;
        const std::string* module_name = nullptr;
        const std::vector<Type>* args = nullptr;
        if (auto st = program.m_Structures->find(instance.m_Name);
            st != program.m_Structures->end()) {
            const auto* own = st->second->m_InstanceOf ? st->second->m_InstanceOf : st->second;
            name = &own->m_Name;
            module_name = &own->m_ModuleName;
            args = st->second->m_InstanceOf ? &st->second->m_InstanceArgs : nullptr;
        } else if (auto en = program.m_Enumerations->find(instance.m_Name);
                   en != program.m_Enumerations->end()) {
            const auto* own = en->second->m_InstanceOf ? en->second->m_InstanceOf : en->second;
            name = &own->m_Name;
            module_name = &own->m_ModuleName;
            args = en->second->m_InstanceOf ? &en->second->m_InstanceArgs : nullptr;
        }
        if (!name) {
            return;
        }
        const auto spelled = spelling_from_unit(*module_name, *name);
        if (spelled.empty()) {
            return;
        }
        e->m_Text = spelled + e->m_Text.substr(dot);
        if (HiddenUnitIndex(spelled.substr(0, spelled.find('.')))) {
            e->m_ModuleSegments = 1; // the hidden prefix is the module path
        }
        if (args) {
            auto rewritten = std::make_shared<TypeArguments>();
            for (const auto& a : *args) {
                rewritten->push_back(TypeArgument{a, nullptr, e->m_Span, true});
            }
            e->m_TypeArgs = std::move(rewritten);
            e->m_TypeArgsOnType = true;
        }
        return;
    }
    const std::string* name = nullptr;
    const std::string* module_name = nullptr;
    const std::vector<Type>* args = nullptr;
    if (auto st = program.m_Structures->find(instance.m_Name);
        st != program.m_Structures->end() && st->second->m_InstanceOf) {
        name = &st->second->m_InstanceOf->m_Name;
        module_name = &st->second->m_InstanceOf->m_ModuleName;
        args = &st->second->m_InstanceArgs;
    } else if (auto en = program.m_Enumerations->find(instance.m_Name);
               en != program.m_Enumerations->end() && en->second->m_InstanceOf) {
        name = &en->second->m_InstanceOf->m_Name;
        module_name = &en->second->m_InstanceOf->m_ModuleName;
        args = &en->second->m_InstanceArgs;
    }
    if (!name || *module_name != owner->m_Name) {
        return;
    }
    const auto start = dot > 1 ? e->m_Text.rfind('.', dot - 1) : std::string::npos;
    const auto prefix =
        start == std::string::npos ? std::string() : e->m_Text.substr(0, start + 1);
    e->m_Text = prefix + *name + e->m_Text.substr(dot);
    auto rewritten = std::make_shared<TypeArguments>();
    for (const auto& a : *args) {
        rewritten->push_back(TypeArgument{a, nullptr, e->m_Span, true});
    }
    e->m_TypeArgs = std::move(rewritten);
}
// IS1 A6 slice 2 (D720): `Vec3.Mul<f32>.mul(v, x)` calls the qualified member declared as
// `Vec3.Mul<f32>.mul` (the parser leaves `Vec3.Mul.mul` with the args on the type; a
// non-generic qualifier `Sq.Score.score(s)` is already its key). The written spelling must
// match the declaration's (D719); anything else keeps the generic-call path.
// D726: `m::Vec3.Mul<f32>.mul`, `Vec3.Mul<F>.mul` (module path, import alias, type
// alias): the qualified member of this module or an import whose owner and qualifier
// read the same once canonical. Returns the callee text find_function reads (the key,
// behind the import's alias when foreign), or "" (the generic-call path).
// is1-a7b review: the caller's reading of the qualifier wins; the owner's module reads it
// only when the caller names no interface by it (a local `interface Mul` shadows). Members
// of one canonical owner + qualifier in two modules -> E0416.
std::string Checker::resolved_qualified_call(const std::string& owner_text, const Type& qualifier,
                                    const std::string& method, Span span) {
    const auto owner = SpellingKey(program, unit, Type{owner_text});
    if (!owner) {
        return {};
    }
    const auto wanted = SpellingKey(program, unit, qualifier);
    const bool caller_interface = [&] {
        const std::string name = qualifier.m_Name.Str();
        const Module* home = &unit.m_Module;
        std::string local = name;
        if (auto member = FindModuleMember(program, unit, name)) {
            home = member->first;
            local = member->second;
        }
        return std::ranges::any_of(home->m_Interfaces,
                                   [&](const auto& i) { return i.m_Name == local; });
    }();
    // The qualifier may name an interface only the owner's module sees
    // (`m::Vec3.Mul<m::Vec3>`): its name read there, its args here.
    std::optional<std::string> wanted_there;
    if (auto member =
            caller_interface ? std::nullopt : FindModuleMember(program, unit, owner_text)) {
        Unit* there = FindDeclaringUnit(program, *member->first);
        auto name =
            there ? SpellingKey(program, *there, Type{qualifier.m_Name.Str()}) : std::nullopt;
        auto args = SpellingKey(program, unit, qualifier);
        const auto open = args ? args->find('<') : std::string::npos;
        if (name && args) {
            wanted_there = *name + (open == std::string::npos ? "" : args->substr(open));
        }
    }
    const auto search = [&](Unit& u, const std::string& prefix) -> std::string {
        for (const auto& f : u.m_Module.m_Functions) {
            if (!f.m_ConformanceQualifier || f.m_Poisoned) {
                continue;
            }
            const auto dot = f.m_Name.rfind('.');
            if (dot == std::string::npos || f.m_Name.substr(dot + 1) != method ||
                SpellingKey(program, u, Type{f.m_Name.substr(0, dot)}) != owner) {
                continue;
            }
            const auto q = SpellingKey(program, u, *f.m_ConformanceQualifier);
            if (q && (q == wanted || (wanted_there && q == wanted_there))) {
                return prefix + QualifiedMemberName(f);
            }
        }
        return {};
    };
    std::vector<std::pair<std::string, std::string>> hits; // (callee text, module)
    if (auto found = search(unit, ""); !found.empty()) {
        hits.emplace_back(std::move(found), unit.m_Module.m_Name);
    }
    for (const auto& [alias, index] : unit.m_Imports) {
        Unit& there = *program.m_Units[index];
        if (auto found = search(there, alias + '.'); !found.empty()) {
            if (std::ranges::none_of(
                    hits, [&](const auto& h) { return h.second == there.m_Module.m_Name; })) {
                hits.emplace_back(std::move(found), there.m_Module.m_Name);
            }
        }
    }
    if (hits.size() > 1) {
        std::string modules;
        for (const auto& h : hits) {
            modules += (modules.empty() ? "" : " and ") + ("module " + h.second);
        }
        fail_nonthrowing(s, "E0416",
                         "method '" + method + "' of " + owner_text +
                             " is ambiguous between conformances; members in " + modules,
                         span);
        return {};
    }
    return hits.empty() ? std::string() : hits[0].first;
}
void Checker::qualified_member_call(const E& e) {
    if (e->m_Kind != Expr::Kind::Call || !e->m_TypeArgs || !e->m_TypeArgsOnType) {
        return;
    }
    const auto last = e->m_Text.rfind('.');
    if (last == std::string::npos || last == 0) {
        return;
    }
    const auto mid = e->m_Text.rfind('.', last - 1);
    if (mid == std::string::npos || mid == 0) {
        return;
    }
    Type qualifier{e->m_Text.substr(mid + 1, last - mid - 1)};
    qualifier.m_Args = e->m_TypeArgs;
    auto key = e->m_Text.substr(0, mid + 1) + QualifierText(qualifier) + e->m_Text.substr(last);
    if (!functions.contains(key)) {
        key = resolved_qualified_call(e->m_Text.substr(0, mid), qualifier,
                                      e->m_Text.substr(last + 1), e->m_Span);
        if (aborted() || key.empty()) {
            return;
        }
    }
    e->m_Text = std::move(key);
    e->m_TypeArgs = nullptr;
    e->m_TypeArgsOnType = false;
}
// H4.3: `m::S.rest` / `m::S.rest(..)` with `S` another module's static -> a member /
// method chain on the place `m::S` (a qualified constant's members stay a value path).
void Checker::static_path(Expr& e) {
    if ((e.m_Kind != Expr::Kind::Name && e.m_Kind != Expr::Kind::Call) || e.m_ModuleSegments == 0) {
        return;
    }
    size_t boundary = e.m_Text.find('.');
    for (size_t i = 1; i < e.m_ModuleSegments && boundary != std::string::npos; ++i) {
        boundary = e.m_Text.find('.', boundary + 1);
    }
    const auto member_end =
        boundary == std::string::npos ? boundary : e.m_Text.find('.', boundary + 1);
    if (member_end == std::string::npos) {
        return;
    }
    const auto path = e.m_Text.substr(0, member_end);
    const auto imported = FindModuleMember(program, unit, path);
    if (!imported || !imported->first) {
        return;
    }
    const auto& [target, member] = *imported;
    const bool is_static = std::ranges::any_of(
        target->m_Globals, [&](const auto& g) { return g.m_IsStatic && g.m_Name == member; });
    if (!is_static) {
        return;
    }
    auto chain = make_expr();
    chain->m_Kind = Expr::Kind::Name;
    chain->m_Text = path;
    chain->m_ModuleSegments = e.m_ModuleSegments;
    chain->m_Span = e.m_Span;
    std::string rest = e.m_Text.substr(member_end + 1);
    std::string method;
    if (e.m_Kind == Expr::Kind::Call) {
        const auto last = rest.rfind('.');
        method = last == std::string::npos ? rest : rest.substr(last + 1);
        rest = last == std::string::npos ? std::string() : rest.substr(0, last);
    }
    size_t start = 0;
    while (!rest.empty() && start <= rest.size()) {
        const auto end = std::min(rest.find('.', start), rest.size());
        auto field = make_expr();
        field->m_Kind = Expr::Kind::Member;
        field->m_Text = rest.substr(start, end - start);
        field->m_Span = e.m_Span;
        field->m_Args.push_back(std::move(chain));
        chain = std::move(field);
        start = end + 1;
    }
    if (e.m_Kind == Expr::Kind::Call) {
        e.m_Args.insert(e.m_Args.begin(), std::move(chain));
        e.m_Kind = Expr::Kind::MethodCall;
        e.m_Text = method;
        e.m_ModuleSegments = 0;
    } else {
        e = std::move(*chain);
    }
}
void Checker::validate_qualification(const E& e) {
    static_path(*e);
    if (e->m_Kind == Expr::Kind::Call &&
        (payloadless_variant_receiver(*e) || imported_constant_receiver(*e))) {
        // Call the method on the variant or constant value.
        const auto dot = e->m_Text.find_last_of('.');
        auto object = make_expr();
        object->m_Kind = Expr::Kind::Name;
        object->m_Text = e->m_Text.substr(0, dot);
        object->m_ModuleSegments = e->m_ModuleSegments;
        object->m_Span = e->m_Span;
        e->m_ModuleSegments = 0;
        e->m_Text = e->m_Text.substr(dot + 1);
        e->m_Kind = Expr::Kind::MethodCall;
        e->m_Args.insert(e->m_Args.begin(), std::move(object));
    }
    qualified_member_call(e);
    if (aborted()) {
        return;
    }
    alias_owner_call(e);
    if (aborted()) {
        return;
    }
    // Explicit arguments on a resolved callee are checked in generic_call.
    // A method of a call result (`p.f().cast<u8>()`) resolves its args like `v.m<T>()`.
    // D476: `Pair<u8>.make()` binds a generic struct's params on its method.
    const auto owner_args = [&] {
        const auto dot = e->m_Text.find_last_of('.');
        Module* owner = nullptr;
        if (dot == std::string::npos) {
            return false;
        }
        // is1-a6b review: `Bx<i32>.Score.score(&b)` -> the args are the owner's (`Bx`),
        // the callee the qualified member's key `Bx.Score.score` (D719).
        auto owner_end = dot;
        if (auto [generic, generic_enum] =
                FindTemplate(program, unit, e->m_Text.substr(0, dot), &owner);
            !generic && !generic_enum) {
            const auto mid = dot > 1 ? e->m_Text.rfind('.', dot - 1) : std::string::npos;
            if (mid == std::string::npos || mid == 0) {
                return false;
            }
            if (auto [g, ge] = FindTemplate(program, unit, e->m_Text.substr(0, mid), &owner);
                !g && !ge) {
                return false;
            }
            owner_end = mid;
        }
        // A local template with no matching method is not a module alias.
        if (owner == &module && !functions.contains(e->m_Text) && !module_import(e->m_Text) &&
            !static_bound_param(e->m_Text)) {
            return false;
        }
        const auto* f = find_function(e->m_Text, e->m_Span);
        if (aborted()) {
            return false;
        }
        return f && f->m_OwnerGenerics &&
               (owner_end == dot ||
                (f->m_ConformanceQualifier && QualifiedMemberName(*f) == e->m_Text));
    };
    // D-C369: `f<A>` / `Type<A>.m` as a value binds its args where the Name resolves
    // (generic_function_value).
    const auto fn_value = [&] {
        if (aborted()) {
            return false;
        }
        return e->m_Kind == Expr::Kind::Name && !scopes.HasLocalRoot(e->m_Text) &&
               (e->m_TypeArgsOnType ? owner_args()
                                     : find_function(e->m_Text, e->m_Span) != nullptr);
    };
    const auto call = [&] {
        if (aborted() || e->m_Kind != Expr::Kind::Call) {
            return false;
        }
        if (e->m_TypeArgsOnType && !owner_args()) {
            return false;
        }
        if (scopes.HasLocalRoot(e->m_Text)) {
            // A binding shadows any function of the same name. Only a
            // method on the bound value can take its own type arguments.
            return e->m_Text.find('.') != std::string::npos;
        }
        return memory_intrinsic_name(e->m_Text) || find_function(e->m_Text, e->m_Span);
    };
    if (e->m_TypeArgs && !template_path(*e) && e->m_Kind != Expr::Kind::MethodCall && !fn_value() &&
        !raw_view_call(*e) && !call()) {
        if (aborted()) {
            return;
        }
        const auto path = GenericPath(*e);
        const auto at = GenericNameSpan(s, path, *e->m_TypeArgs, e->m_Span);
        if (scopes.HasLocalRoot(path)) {
            fail_nonthrowing(s, "E0102",
                             "binding '" + path + "' is not generic; drop the type arguments", at);
            return;
        }
        if (e->m_Kind == Expr::Kind::Initializer || e->m_TypeArgsOnType) {
            // A qualifier like Vec.Mul<u8>.mul names a member, not a module
            // or a type called Vec.Mul. A failed qualifier lookup stays here.
            if (static_cast<size_t>(std::ranges::count(path, '.')) == e->m_ModuleSegments) {
                Type owner{path};
                owner.m_Args = e->m_TypeArgs;
                ResolveType(program, unit, owner, at);
                if (aborted()) {
                    return;
                }
                if (path.size() < e->m_Text.size() && !e->m_TypeArgs->empty()) {
                    const auto member = e->m_Text.substr(path.size() + 1);
                    const auto where = IdentifierSpan(
                        s.m_Text, {e->m_TypeArgs->back().m_Span.m_End, e->m_Span.m_End}, member);
                    fail_nonthrowing(s, "E0100",
                                     "unknown member '" + member + "' on type '" + path + "'",
                                     where.m_End ? where : at);
                    return;
                }
            }
            fail_nonthrowing(s, "E0100",
                             "unknown member '" + e->m_Text + "' for these type arguments", at);
            return;
        }
        const bool nullary =
            e->m_Kind == Expr::Kind::Call && e->m_Args.empty() && e->m_TypeArgs->size() == 1;
        FailLookup(program, unit, path, at,
                    nullary ? MissingLookup::kNullaryGenericCall : MissingLookup::kFunction);
        return;
    }
    if (aborted()) {
        return;
    }
    if (e->m_Kind != Expr::Kind::Name && e->m_Kind != Expr::Kind::Call && e->m_Kind != Expr::Kind::Initializer) {
        return;
    }
    const auto dot = e->m_Text.find('.');
    if (dot == std::string::npos || char_from_u32(*e) || int_static(*e) || simd_static(*e) ||
        retype_primitive(*e) || raw_view_call(*e)) {
        return;
    }
    const auto root = e->m_Text.substr(0, dot);
    const bool local = scopes.HasLocalRoot(e->m_Text);
    if (e->m_ModuleSegments) {
        size_t boundary = dot;
        for (size_t i = 1; i < e->m_ModuleSegments; ++i) {
            boundary = e->m_Text.find('.', boundary + 1);
        }
        if (local) {
            fail_nonthrowing(s, "E0003", "use '.' for value members; '::' qualifies modules",
                             e->m_Span);
            return;
        }
        const auto prefix = e->m_Text.substr(0, boundary);
        const auto member_end = e->m_Text.find('.', boundary + 1);
        const bool explicit_symbol = unit.m_SymbolPaths.contains(e->m_Text.substr(0, member_end));
        if (!ExactModule(program, unit, prefix) && !explicit_symbol) {
            if (ExactModule(program, unit, root) || IsImportedType(unit, prefix) ||
                IsImportedType(unit, root) ||
                program.m_Structures->contains(module.m_Name + '.' + root) ||
                program.m_Enumerations->contains(module.m_Name + '.' + root)) {
                fail_nonthrowing(s, "E0003",
                                 "use '.' for type members; '::' qualifies imported modules",
                                 e->m_Span);
                return;
            }
            record_stop(s, diagnostic_rules::with_subject(
                               s, "E0110", "unknown or unimported module path '" + prefix + "'",
                               e->m_Span, MissingModule{prefix}));
            return;
        }
    } else if (!local && !program.m_Structures->contains(module.m_Name + '.' + root) &&
               !program.m_Enumerations->contains(module.m_Name + '.' + root) &&
               !IsImportedType(unit, root) && !unit.m_BuiltinTypes.contains(root) &&
               module_import(e->m_Text) && qualified_value_end(e->m_Text) == std::string::npos) {
        fail_nonthrowing(s, "E0003",
                         "module access uses '::', not '.'; migrate this qualified expression",
                         e->m_Span);
        return;
    }
}
bool Checker::module_import(const std::string& name) {
    return FindModuleMember(program, unit, name).has_value();
}
void Checker::dereference_one(E& e) {
    if (e->m_Type.OwnedClosure()) {
        fail_nonthrowing(s, "E0102",
                         "an owned closure " + display(e->m_Type) +
                             " has no readable referent; call it or borrow the closure directly",
                         e->m_Span);
        return;
    }
    if (IsOwnedInterfaceType(e->m_Type)) {
        fail_nonthrowing(s, "E0102",
                         "an owned interface object " + display(e->m_Type) +
                             " has no readable referent; call its methods",
                         e->m_Span);
        return;
    }
    if (e->m_Type.InterfaceReference()) {
        fail_nonthrowing(s, "E0102",
                         "an interface reference " + display(e->m_Type) +
                             " has no readable referent; call its methods",
                         e->m_Span);
        return;
    }
    if (e->m_Type.m_Form == Type::Form::Owner && !e->m_IsPlace) {
        auto temporary = make_expr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Span;
        temporary->m_Type = e->m_Type;
        temporary->m_Symbol = symbols_.FreshId(temporary->m_Span);
        if (aborted() || temporary->m_Symbol < 0) {
            return;
        }
        temporary->m_IsPlace = temporary->m_MutablePlace = true;
        temporary->m_Args.push_back(std::move(e));
        e = std::move(temporary);
    }
    auto deref = make_expr();
    deref->m_Kind = Expr::Kind::Dereference;
    deref->m_Span = e->m_Span;
    deref->m_Type = *e->m_Type.m_Element;
    deref->m_IsPlace = true;
    deref->m_MutablePlace = e->m_Type.m_Form == Type::Form::Owner
                               ? e->m_MutablePlace
                               : e->m_Type.m_Form == Type::Form::MutableReference && !through_shared(*e);
    deref->m_Args.push_back(std::move(e));
    e = std::move(deref);
}
void Checker::dereference(E& e) {
    while (e->m_Type.Reference() || e->m_Type.m_Form == Type::Form::Owner) {
        dereference_one(e);
        if (aborted()) {
            return;
        }
    }
}
std::pair<const Field*, size_t> Checker::field(const Type& type, const std::string& name, Span span,
                                      bool fail_missing) {
    auto found = program.m_Structures->find(type.m_Name);
    if (found == program.m_Structures->end()) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        ProbeMember(program, unit, type, name);
        fail_nonthrowing(s, "E0102", "type '" + display_type(type) + "' has no fields", span);
        return {nullptr, 0};
    }
    const auto& structure = *found->second;
    if (structure.m_Poisoned) {
        record_poisoned();
        return {nullptr, 0};
    }
    if (structure.m_COpaque) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        fail_nonthrowing(s, "E0607",
                         "c opaque type '" + structure.m_Name +
                             "' has no fields; use its owner library's functions",
                         span);
        return {nullptr, 0};
    }
    if (structure.m_CEnum) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        fail_nonthrowing(s, "E0102",
                         "c enum '" + structure.m_Name + "' has no fields; use '" + structure.m_Name +
                             ".from_raw(value)', its constants and '.raw()'",
                         span);
        return {nullptr, 0};
    }
    if (structure.m_Distinct) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        // H3.1c (D-C63): no fields, no initializer; the conversions are explicit.
        fail_nonthrowing(s, "E0102",
                         "distinct type '" + structure.m_Name + "' has no fields; build it with '" +
                             structure.m_Name + ".from_repr(value)' and read it with '.repr()'",
                         span);
        return {nullptr, 0};
    }
    if (structure.m_ModuleName != module.m_Name && !structure.m_PublicSymbol) {
        fail_nonthrowing(s, "E0111",
                         "containing type is private to module " + structure.m_ModuleName, span);
        return {nullptr, 0};
    }
    for (size_t i = 0; i < structure.m_Fields.size(); ++i) {
        const auto& f = structure.m_Fields[i];
        if (f.m_Name == name) {
            if ((!f.m_PublicSymbol || PackageHidden(program, unit, f, structure.m_ModuleName)) &&
                structure.m_ModuleName != module.m_Name) {
                fail_nonthrowing(s, "E0111",
                                 "field '" + name + "' is private to module " +
                                     structure.m_ModuleName,
                                 span);
                return {nullptr, 0};
            }
            return {&f, i};
        }
    }
    if (!fail_missing) {
        return {nullptr, 0};
    }
    ProbeMember(program, unit, type, name);
    if (structure.m_Tuple) {
        const bool digits =
            !name.empty() && std::all_of(name.begin(), name.end(),
                                         [](unsigned char c) { return std::isdigit(c) != 0; });
        fail_nonthrowing(s, "E0100",
                         digits ? "tuple '" + display_type(type) + "' has no element '." + name +
                                      "' (length " + std::to_string(structure.m_Fields.size()) + ")"
                                : "tuple '" + display_type(type) + "' has no field '" + name +
                                      "'; access tuple elements by index (e.g. '.0')",
                         span);
        return {nullptr, 0};
    }
    fail_nonthrowing(s, "E0100", "unknown field '" + name + "' on " + display_type(type), span);
    return {nullptr, 0};
}
// `m.C.x.y` (as `m::C.x.y` folds): where `m.C` ends when `m` is a module and `C` one of its
// constants or statics while `C.x.y` is no member of it; else npos.
size_t Checker::qualified_value_end(const std::string& name) {
    if (name.find('.') == std::string::npos || scopes.HasLocalRoot(name)) {
        return std::string::npos;
    }
    const auto imported = FindModuleMember(program, unit, name);
    if (!imported) {
        return std::string::npos;
    }
    const auto& [target, member] = *imported;
    const auto dot = member.find('.');
    if (dot == std::string::npos) {
        return std::string::npos;
    }
    if (LookupConstantOrAbort(*target, member)) {
        return std::string::npos;
    }
    const auto base = member.substr(0, dot);
    const bool value = LookupConstantOrAbort(*target, base) ||
                       std::ranges::any_of(target->m_Globals, [&](const auto& g) {
                           return g.m_IsStatic && g.m_Name == base;
                       });
    return value ? name.size() - member.size() + dot : std::string::npos;
}
std::pair<Module*, std::string> Checker::qualified(const std::string& name, Span span) {
    auto dot = name.find('.');
    auto alias = name.substr(0, dot);
    for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
        if (i->contains(alias)) {
            fail_nonthrowing(s, "E0102", "binding '" + alias + "' is not a module", span);
            return {nullptr, {}};
        }
    }
    auto imported = FindModuleMember(program, unit, name);
    if (!imported) {
        ProbeName(program, unit, scopes, symbols_, name);
        if (alias == "memory" && dot != std::string::npos &&
            MemoryLayoutQuery(std::string_view(name).substr(dot + 1))) {
            const auto at = IdentifierSpan(s.m_Text, span, alias);
            record_stop(s, diagnostic_rules::with_subject(
                               s, "E0110",
                               "unknown module alias 'memory': add `import std::memory;`",
                               at.m_End ? at : span, MissingModule{alias}));
            return {nullptr, {}};
        }
        record_stop(s, diagnostic_rules::with_subject(
                           s, "E0110", "unknown module alias '" + alias + "'", span,
                           MissingModule{alias}));
        return {nullptr, {}};
    }
    return *imported;
}
// A failed signature makes every call silent (D201).
Function* Checker::usable(Function* function) {
    if (function->m_Poisoned) {
        record_poisoned();
        return nullptr;
    }
    return function;
}
// R4-1 (D946): `T.name(..)` / `T.I.name(..)` with T a type parameter of the current fn
// (owner params included): its bound param, else nullptr (a local `T` wins).
const GenericParam* Checker::static_bound_param(const std::string& name) const {
    const auto dot = name.find('.');
    if (dot == std::string::npos || scopes.HasLocalRoot(name)) {
        return nullptr;
    }
    auto match_in = [&](const GenericParam& p) -> const GenericParam* {
        if (!p.m_ConstType && name.compare(0, dot, p.m_Name) == 0 && p.m_Name.size() == dot) {
            // R4-2: `T.Dev.make(..)` on a bounded projection calls Dev's bound.
            for (const auto& q : p.m_Projections) {
                if (name.size() > q.m_Name.size() && name.starts_with(q.m_Name) &&
                    name[q.m_Name.size()] == '.') {
                    return &q;
                }
            }
            return &p;
        }
        return nullptr;
    };
    for (auto it = const_for_params.rbegin(); it != const_for_params.rend(); ++it) {
        if (const auto* hit = match_in(**it)) {
            return hit;
        }
    }
    if (!current_function) {
        return nullptr;
    }
    for (const auto& p : current_function->m_Generics) {
        if (const auto* hit = match_in(p)) {
            return hit;
        }
    }
    return nullptr;
}
// R4-11 (D1011): `T.NAME` on a type parameter bounded by an interface declaring `const
// NAME: X;` is an X whose value each instance takes from its conformance (instances.cpp
// clone: bound_interface on a Name); `X.NAME` on a local type reads the conformance's
// constant `X.NAME` like any constant. False when the name is neither. `index` = record
// the name for the editor (false from hint(), which expression() follows).
bool Checker::associated_constant(Expr& e, bool index) {
    const auto dot = e.m_Text.find('.');
    if (dot == std::string::npos || e.m_Text.find('.', dot + 1) != std::string::npos ||
        e.m_Text.find("::") != std::string::npos || scopes.HasLocalRoot(e.m_Text)) {
        return false;
    }
    const auto name = e.m_Text.substr(dot + 1);
    if (const auto* param = static_bound_param(e.m_Text)) {
        const Interface* owner = nullptr;
        const AssociatedConst* declared = nullptr;
        Unit* declared_unit = nullptr;
        for (const auto& [unit_of, interface] : param->m_Interfaces) {
            for (const auto& c : interface->m_Constants) {
                if (c.m_Name != name) {
                    continue;
                }
                if (declared) {
                    fail_nonthrowing(s, "E0416",
                                     "bounds of '" + param->m_Name + "' declare constant '" + name +
                                         "' more than once",
                                     e.m_Span);
                    return true;
                }
                declared = &c;
                owner = interface;
                declared_unit = unit_of;
            }
        }
        if (!declared && std::ranges::any_of(param->m_Interfaces, [&](const auto& bound) {
                return std::ranges::any_of(bound.second->m_Requirements,
                                           [&](const Function& r) { return r.m_Name == name; });
            })) {
            return false; // a requirement named as a value: the function path decides
        }
        if (!declared) {
            fail_nonthrowing(
                s, "E0100",
                "type parameter '" + param->m_Name + "' has no associated constant '" + name +
                    "': no interface in its bounds declares `const " + name + ": ..;`",
                e.m_Span);
            return true;
        }
        if (!declared->m_Resolved) {
            if (active_body_ctx && active_body_ctx->speculative) {
                DeferNonInstanceTask();
                if (aborted()) {
                    return true;
                }
            }
            const auto* scope = ActiveTypeParameters(program);
            SetActiveTypeParameters(program, nullptr);
            struct Restore {
                Program& program;
                const std::vector<GenericParam>* scope;
                ~Restore() {
                    SetActiveTypeParameters(program, scope);
                }
            } restore{program, scope};
            const Type resolved_const =
                ResolveType(program, *declared_unit, declared->m_Type, declared->m_Span);
            if (aborted()) {
                return true;
            }
            const_cast<AssociatedConst*>(declared)->m_Resolved = resolved_const;
        }
        if (index) {
            links_.IndexName(e);
        }
        e.m_Type = *declared->m_Resolved;
        e.m_BoundInterface = owner;
        e.m_Symbol = -1;
        e.m_LinkName = "crux_assoc$" + owner->m_ModuleName + '$' + owner->m_Name + '$' + name;
        e.m_IsPlace = true;
        e.m_MutablePlace = false;
        return true;
    }
    const Constant* found = LookupConstantOrAbort(module, e.m_Text);
    if (aborted() || !found) {
        return false;
    }
    if (found->m_Poisoned) {
        record_poisoned();
        return true;
    }
    WarnConstantDeprecated(program, unit, s, &unit, *found, e.m_Span);
    if (index) {
        links_.IndexName(e);
    }
    if (StaticViewLiteral(*found)) {
        view_constant_use(e, *found);
        return true;
    }
    e.m_Type = found->m_Type;
    e.m_Symbol = found->m_Symbol;
    e.m_Constant = found->m_Expr->m_Constant;
    e.m_FloatingConstant = found->m_Expr->m_FloatingConstant;
    e.m_LinkName = found->m_LinkName;
    e.m_IsPlace = true;
    e.m_MutablePlace = false;
    return true;
}
// D1113: `f32.from_bits(b)` = a static fn a module declares on a scalar type (`pub fn
// f32.from_bits(..)` in std::math), found in this module or an imported one (as impl_method
// scans); none -> nullptr and the dotted name stays a module path. Two homes = E0101.
Function* Checker::scalar_static(const std::string& name, Span span) {
    const auto dot = name.find('.');
    if (dot == std::string::npos || name.find('.', dot + 1) != std::string::npos ||
        scopes.HasLocalRoot(name)) {
        return nullptr;
    }
    const Type root{name.substr(0, dot)};
    if (!root.Integer() && !root.Floating() && root != Type{"bool"} && !root.Character()) {
        return nullptr;
    }
    std::vector<Module*> homes{&module};
    for (const auto& [alias, index] : unit.m_Imports) {
        homes.push_back(&program.m_Units[index]->m_Module);
    }
    for (const auto& [sym_name, sym] : unit.m_ImportedSymbols) {
        homes.push_back(&program.m_Units[sym.m_Unit]->m_Module);
    }
    Function* match = nullptr;
    const Module* match_home = nullptr;
    const auto* ci = program.m_CheckIndex ? program.m_CheckIndex->BodyDeclarations() : nullptr;
    for (auto* home : homes) {
        auto visit = [&](Function& f) {
            if (f.m_Name != name || f.m_Receiver || &f == match ||
                (home != &module && !f.m_PublicSymbol)) {
                return;
            }
            if (match) {
                fail_nonthrowing(s, "E0101",
                                 "function '" + name + "' is ambiguous: declared in modules " +
                                     match_home->m_Name + " and " + home->m_Name,
                                 span);
                return;
            }
            match = &f;
            match_home = home;
        };
        if (ci) {
            for (Function* f : ci->FunctionsNamed(home, name)) {
                if (DeclarationIndex::IsDeclaredFunction(*home, f)) {
                    visit(*f);
                    if (aborted()) {
                        return nullptr;
                    }
                }
            }
        } else {
            for (auto& f : home->m_Functions) {
                visit(f);
                if (aborted()) {
                    return nullptr;
                }
            }
        }
    }
    return match;
}
Function* Checker::find_function(const std::string& name, Span span) {
    // A type param shadows a same-named global type (like a local `T`): checked first.
    const auto* param = static_bound_param(name);
    if (!param) {
        if (const auto found = functions.find(name); found != functions.end()) {
            return usable(found->second);
        }
    }
    if (param) {
        // R4-1 (D946): a requirement called on the type parameter, static dispatch.
        const auto member = name.substr(param->m_Name.size() + 1);
        const auto dot = member.find('.');
        return bound_method(param->m_Type,
                            dot == std::string::npos ? member : member.substr(dot + 1), span,
                            dot == std::string::npos ? nullptr : &member);
    }
    if (name.find('.') == std::string::npos) {
        const auto* symbol = FindImportedSymbol(unit, name);
        if (!symbol || symbol->m_Kind != Unit::ImportedSymbol::Kind::Function) {
            return nullptr;
        }
    }
    if (auto* scalar = scalar_static(name, span)) {
        return usable(scalar);
    }
    if (aborted()) {
        return nullptr;
    }
    auto [target, member] = qualified(name, span);
    if (aborted() || !target) {
        return nullptr;
    }
    // D726: a foreign qualified member by its key (`m::Vec3.Mul<f32>.mul`); the owner
    // type is the text before the qualifier.
    const Function* keyed = nullptr;
    if (std::ranges::count(member, '.') >= 2) { // `Owner.Qualifier.m`
        for (const auto& f : target->m_Functions) {
            if (f.m_ConformanceQualifier && QualifiedMemberName(f) == member) {
                keyed = &f;
            }
        }
    }
    if (member.find('.') != std::string::npos) {
        // A generic struct's method (`m::Pair<u8>.make()`, D476): the bare template is no
        // type, so only its visibility checks (the method's own E0111 below).
        Module* owner = nullptr;
        const auto suffix = keyed ? member.substr(keyed->m_Name.rfind('.')) : std::string();
        const auto prefix = keyed && name.ends_with(suffix)
                                ? name.substr(0, name.size() - suffix.size())
                                : name.substr(0, name.find_last_of('.'));
        if (auto [generic, generic_enum] = FindTemplate(program, unit, prefix, &owner);
            generic || generic_enum) {
            if ((generic ? generic->m_ModuleName : generic_enum->m_ModuleName) != module.m_Name &&
                !(generic ? generic->m_PublicSymbol : generic_enum->m_PublicSymbol)) {
                fail_nonthrowing(s, "E0111",
                                 (generic ? "struct '" : "enum '") + prefix + "' is private", span);
                return nullptr;
            }
        } else {
            ResolveType(program, unit, Type{prefix}, span);
            if (aborted()) {
                return nullptr;
            }
        }
    }
    const auto* body_index =
        program.m_CheckIndex ? program.m_CheckIndex->BodyDeclarations() : nullptr;
    if (!keyed && body_index) {
        for (Function* fp : body_index->FunctionsNamed(target, member)) {
            // Only match functions from target->functions (not synthesized_methods),
            // preserving exact find_function semantics.
            if (DeclarationIndex::IsDeclaredFunction(*target, fp)) {
                if (target != &module && !fp->m_PublicSymbol) {
                    record_stop(
                        s, diagnostic_rules::with_subject(
                               s, "E0111",
                               "function '" + name + "' is private to module " + target->m_Name, span,
                               PrivateDeclaration{target->m_Name, fp->m_Name, fp->m_Span}));
                    return nullptr;
                }
                RequireVisibleMember(program, unit, *target, fp->m_Name, name, span);
                if (aborted()) {
                    return nullptr;
                }
                return usable(fp);
            }
        }
        return nullptr;
    }
    for (auto& f : target->m_Functions) {
        if (keyed ? &f == keyed : f.m_Name == member) {
            if (target != &module && !f.m_PublicSymbol) {
                record_stop(
                    s, diagnostic_rules::with_subject(
                           s, "E0111",
                           "function '" + name + "' is private to module " + target->m_Name, span,
                           PrivateDeclaration{target->m_Name, f.m_Name, f.m_Span}));
                return nullptr;
            }
            RequireVisibleMember(program, unit, *target, f.m_Name, name, span);
            if (aborted()) {
                return nullptr;
            }
            return usable(&f);
        }
    }
    return nullptr;
} // R4d d1: `&I` call callees
// R4c c3 slice 2 (D115, D459-D461): a call to a generic fn. Each type parameter binds from
// the explicit `f<..>` arguments, else the expected result type, else the arguments (left to
// right); each binding must satisfy its bounds. Returns the substituted result type.
// R4c c2 slice 4 (D570): every method of an enum or a primitive comes from an impl. Lookup
// searches this module, the enum's module and this module's imports (coherence keeps each
// impl in the interface's or the type's module), never other modules; two matches = E0101.
Function* Checker::impl_method(const Type& type, const std::string& name, Span span,
                      bool allow_miss) {
    const auto& base_homes = reexport_homes();
    std::vector<Module*> extra_homes;
    const std::vector<Module*>* homes_ptr = &base_homes;
    if (auto e = program.m_Enumerations->find(type.m_Name); e != program.m_Enumerations->end()) {
        if (e->second->m_ModuleName != module.m_Name && !e->second->m_PublicSymbol) {
            fail_nonthrowing(s, "E0111",
                             "containing type is private to module " + e->second->m_ModuleName,
                             span);
            return nullptr;
        }
        std::vector<Module*> enum_homes;
        const auto add_enum_home = [&](Module* m) {
            if (m != &module && std::ranges::find(enum_homes, m) == enum_homes.end()) {
                enum_homes.push_back(m);
            }
        };
        if (program.m_CheckIndex) {
            for (Unit* u : program.m_CheckIndex->Declarations().UnitsNamed(
                     e->second->m_ModuleName)) {
                add_enum_home(&u->m_Module);
            }
        } else {
            for (const auto& u : program.m_Units) {
                if (u->m_Module.m_Name == e->second->m_ModuleName) {
                    add_enum_home(&u->m_Module);
                }
            }
        }
        const bool already_first =
            enum_homes.empty() || (enum_homes.size() == 1 && base_homes.size() >= 2 &&
                                   base_homes[1] == enum_homes[0]);
        if (!already_first) {
            extra_homes.reserve(base_homes.size() + enum_homes.size());
            extra_homes.push_back(&module);
            for (Module* m : enum_homes) {
                extra_homes.push_back(m);
            }
            for (Module* h : base_homes) {
                if (std::ranges::find(extra_homes, h) == extra_homes.end()) {
                    extra_homes.push_back(h);
                }
            }
            homes_ptr = &extra_homes;
        }
    }
    const auto& homes = *homes_ptr;
    Function* match = nullptr;
    const Module* match_home = nullptr;
    // IS1 A6 slice 3: a statement's qualified members answer `v.m()` like find_method's
    // (D719): only with no plain match, one key -> it, several -> E0416.
    std::vector<Function*> qualified;
    const Module* qualified_home = nullptr;
    const auto* ci = program.m_CheckIndex ? program.m_CheckIndex->BodyDeclarations() : nullptr;
    for (auto* home : homes) {
        auto visit_fn = [&](Function& g) {
            const bool target_match =
                g.m_MethodType &&
                (*g.m_MethodType == type ||
                 (type.m_Form == Type::Form::Optional && g.m_MethodType->m_Form == Type::Form::Optional &&
                  g.m_OwnerGenerics == 1) ||
                 (type.m_Form == Type::Form::Result && g.m_MethodType->m_Form == Type::Form::Result &&
                  g.m_OwnerGenerics == 2));
            if (!g.m_ConformanceStatement || !target_match || &g == match) {
                return;
            }
            if (g.m_ConformanceQualifier) {
                if (std::ranges::find(qualified, &g) == qualified.end()) {
                    qualified.push_back(&g);
                    qualified_home = qualified_home ? qualified_home : home;
                }
                return;
            }
            if (match) {
                fail_nonthrowing(s, "E0101",
                                 "method '" + name + "' of " + display_type(type) +
                                     " is ambiguous: impls in modules " + match_home->m_Name +
                                     " and " + home->m_Name,
                                 span);
                return;
            }
            match = &g;
            match_home = home;
        };
        if (ci) {
            for (Function* g : ci->ImplementationsNamed(home, name)) {
                visit_fn(*g);
                if (aborted()) {
                    return nullptr;
                }
            }
        } else {
            auto scan_impl = [&](auto& list) {
                for (auto& item : list) {
                    Function& g = [&]() -> Function& {
                        if constexpr (std::is_same_v<std::decay_t<decltype(item)>, Function>) {
                            return item;
                        } else {
                            return *item;
                        }
                    }();
                    if (g.m_ConformanceStatement &&
                        std::string_view(g.m_Name).substr(g.m_Name.rfind('.') + 1) == name) {
                        visit_fn(g);
                        if (aborted()) {
                            return;
                        }
                    }
                }
            };
            scan_impl(home->m_Functions);
            if (aborted()) {
                return nullptr;
            }
            scan_impl(home->m_SynthesizedMethods);
            if (aborted()) {
                return nullptr;
            }
        }
    }
    if (!match && !qualified.empty() && qualified_home) {
        auto* f = qualified_candidate(qualified, *qualified_home, display_type(type), name, span);
        if (aborted()) {
            return nullptr;
        }
        if (f) {
            note_import_use(qualified_home);
            return usable(f);
        }
    }
    if (!match) {
        if (allow_miss) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102",
                         "type '" + display_type(type) + "' has no method '" + name + "'", span);
        return nullptr;
    }
    if (match_home != &module &&
        (!match->m_PublicSymbol || foreign_package_only(*match, *match_home))) {
        fail_nonthrowing(s, "E0111", "method '" + display_type(type) + '.' + name + "' is private",
                         span);
        return nullptr;
    }
    note_import_use(match_home);
    return usable(match);
}
// c5 slice 4: an inherent `fn Opt.m` of an enum (an instance's = its template's), in the
// enum's module; nullptr when there is none (impl methods are impl_method's).
Function* Checker::enum_method(const Type& type, const std::string& name, Span span) {
    auto e = program.m_Enumerations->find(type.m_Name);
    if (e == program.m_Enumerations->end()) {
        return nullptr;
    }
    const auto* named = e->second->m_InstanceOf ? e->second->m_InstanceOf : e->second;
    const auto qualified_name = named->m_Name + '.' + name;
    const auto* ci = program.m_CheckIndex ? &program.m_CheckIndex->Declarations() : nullptr;
    auto check_target = [&](Unit* target) -> Function* {
        std::vector<Function*> qualified;
        Function* direct = nullptr;
        auto visit_fn = [&](Function& f) {
            // An instance also takes its template's impl methods (local only, D479).
            if ((f.m_ConformanceStatement && !e->second->m_InstanceOf) ||
                f.m_Name != qualified_name) {
                return;
            }
            if (e->second->m_ModuleName != module.m_Name && !e->second->m_PublicSymbol) {
                fail_nonthrowing(s, "E0111",
                                 "containing type is private to module " + named->m_ModuleName,
                                 span);
                return;
            }
            // A qualified member (IS1 A6) answers `v.m()` like find_method's (D719).
            if (f.m_ConformanceQualifier) {
                qualified.push_back(&f);
                return;
            }
            if (&target->m_Module != &module &&
                (!f.m_PublicSymbol || (f.m_PackageOnly && !SamePackage(*target, unit)))) {
                fail_nonthrowing(s, "E0111", "method '" + qualified_name + "' is private", span);
                return;
            }
            if (!direct) {
                direct = usable(&f);
            }
        };
        if (ci && ci->BodiesReady()) {
            for (Function* f : ci->FunctionsNamed(&target->m_Module, qualified_name)) {
                visit_fn(*f);
                if (aborted()) {
                    return nullptr;
                }
            }
        } else {
            for (auto& f : target->m_Module.m_Functions) {
                visit_fn(f);
                if (aborted()) {
                    return nullptr;
                }
            }
            for (auto& fp : target->m_Module.m_SynthesizedMethods) {
                visit_fn(*fp);
                if (aborted()) {
                    return nullptr;
                }
            }
        }
        if (direct) {
            return direct;
        }
        if (auto* f = qualified_candidate(qualified, target->m_Module, named->m_Name, name, span)) {
            return f;
        }
        return nullptr;
    };
    if (ci) {
        for (Unit* target : ci->UnitsNamed(named->m_ModuleName)) {
            auto* f = check_target(target);
            if (aborted()) {
                return nullptr;
            }
            if (f) {
                return f;
            }
        }
        return nullptr;
    }
    for (const auto& target : program.m_Units) {
        if (target->m_Module.m_Name != named->m_ModuleName) {
            continue;
        }
        auto* f = check_target(target.get());
        if (aborted()) {
            return nullptr;
        }
        if (f) {
            return f;
        }
    }
    return nullptr;
}
// IS1 A6 (D719): the qualified members `fn T.I<A>.m` named `T.m` answer `v.m()` when one
// distinct key is left (poisoned / duplicate-key members skipped); several -> E0416 naming
// each qualified call. nullptr when there is none.
Function* Checker::qualified_candidate(const std::vector<Function*>& qualified, const Module& owner,
                              const std::string& type_name, const std::string& name,
                              Span span) {
    std::vector<Function*> distinct;
    std::set<std::string> keys;
    bool poisoned = false;
    for (auto* f : qualified) {
        if (f->m_Poisoned) {
            poisoned = true;
            continue;
        }
        if (keys.insert(QualifiedMemberName(*f)).second) {
            distinct.push_back(f);
        }
    }
    if (distinct.size() > 1) {
        std::string options;
        for (const auto* f : distinct) {
            options +=
                (options.empty() ? "call " : " or ") + QualifiedMemberName(*f) + "(..)";
        }
        std::string message = "method '" + name + "' of " + type_name;
        message += " is ambiguous between conformances; ";
        message += options;
        fail_nonthrowing(s, "E0416", message, span);
        return nullptr;
    }
    if (distinct.empty()) {
        if (poisoned) {
            record_poisoned();
        }
        return nullptr;
    }
    if (&owner != &module &&
        (!distinct[0]->m_PublicSymbol || foreign_package_only(*distinct[0], owner))) {
        fail_nonthrowing(s, "E0111", "method '" + type_name + '.' + name + "' is private", span);
        return nullptr;
    }
    return distinct[0];
}
// R5c.1 (D-R5c.10): a sealed std method of a built-in receiver (`type` with references
// stripped): a view (`Slice` / `SliceMut` methods both answer, the receiver's mutability
// is checked as an argument), an int / float or StringView. Any loaded std unit counts
// (D-C292); lookup goes through the signature pass's name index (`program.sealed_methods`).
Function* Checker::sealed_method(const Type& type, const std::string& name) {
    // A sized array receiver (`xs.is_empty()` on `u32[2]`) answers too: it auto-views.
    const bool view = type.m_Form == Type::Form::Array;
    const bool optional = type.m_Form == Type::Form::Optional; // RF1.l: `fn Option.m` on any `T?`
    const bool is_result = type.m_Form == Type::Form::Result;  // L7.5: `fn Result.m` on any `T fails E`
    if (!view && !optional && !is_result &&
        !(type.m_Form == Type::Form::Named &&
          (type.Numeric() || type.m_Name == "bool" || type.Character() || type.StringView()))) {
        return nullptr;
    }
    const auto found = program.m_SealedMethods.find(name);
    if (found == program.m_SealedMethods.end()) {
        return nullptr;
    }
    for (auto* f : found->second) {
        if (view        ? f->m_MethodType->m_Form == Type::Form::Array
            : optional  ? f->m_MethodType->m_Form == Type::Form::Optional
            : is_result ? f->m_MethodType->m_Form == Type::Form::Result
                        : *f->m_MethodType == type) {
            return f;
        }
    }
    return nullptr;
}
// D779 / sv-std3: whether the shipped std `module` (one of sealed_method_modules) declares
// `fn <owner>.<name>` (a bounded owner `fn Slice<T: ops::Eq>.name` too), read from its source
// on this error path only (the module is not loaded): the editor's open text first (the
// loader's SourceProvider overlay), else the disk file.
bool Checker::std_module_defines(std::string_view std_module, std::string_view owner,
                        std::string_view name) const {
    std::string text;
    if (const auto open = program.m_StdOverlays.find(std_module);
        open != program.m_StdOverlays.end()) {
        text = open->second;
    } else {
        std::string relative(std_module);
        std::replace(relative.begin(), relative.end(), '.', '/');
        text = ShippedStdText(relative + ".agni");
    }
    std::string head = "fn ";
    head += owner;
    for (auto at = text.find(head); at != std::string::npos; at = text.find(head, at + 1)) {
        auto rest = std::string_view(text).substr(at + head.size());
        if (rest.starts_with('<')) {
            // Skip the owner's generics, nested bounds included (`<T: Foo<U>>`); the '>'
            // of a `->` inside a bound (`<F: Fn(T) -> U>`) closes nothing.
            size_t depth = 0;
            size_t at_close = 0;
            for (; at_close < rest.size(); ++at_close) {
                if (rest[at_close] == '<') {
                    ++depth;
                } else if (rest[at_close] == '>' && at_close > 0 && rest[at_close - 1] == '-') {
                    continue;
                } else if (rest[at_close] == '>' && --depth == 0) {
                    break;
                }
            }
            rest = at_close < rest.size() ? rest.substr(at_close + 1) : std::string_view{};
        }
        if (rest.starts_with('.') && rest.substr(1).starts_with(name) &&
            (rest.substr(1 + name.size()).starts_with('(') ||
             rest.substr(1 + name.size()).starts_with('<'))) {
            return true;
        }
    }
    return false;
}
// D779: an unknown method on a sealed owner (the StringView lang item, a Slice / SliceMut
// view). Its std methods are sealed (D778, R5c.1) and answer only once their module is
// loaded (D-C292): a name the module declares gets the import hint, any other the plain
// unknown method (a typo).
void Checker::sealed_missing_method(const std::string& shown, std::string_view std_module,
                                        std::initializer_list<std::string_view> owners,
                                        const std::string& name, Span span) {
    std::string message = "type '";
    message += shown;
    message += "' has no method '";
    message += name;
    message += '\'';
    const bool loaded = std::ranges::any_of(
        program.m_Units, [&](const auto& unit) { return unit->m_Module.m_Name == std_module; });
    if (!loaded && std::ranges::any_of(owners, [&](std::string_view owner) {
            return std_module_defines(std_module, owner, name);
        })) {
        std::string spelled(std_module);
        for (auto dot = spelled.find('.'); dot != std::string::npos; dot = spelled.find('.')) {
            spelled.replace(dot, 1, "::");
        }
        message += " here; its std methods live in ";
        message += spelled;
        message += ": add `import ";
        message += spelled;
        message += ";`";
    }
    fail_nonthrowing(s, "E0102", message, span);
}
Function* Checker::find_method(const Type& receiver_type, const std::string& name, Span span,
                      bool fail_missing) {
    bool mutable_view = false; // the innermost reference was `&mut` (a SliceMut receiver)
    const Type* tp = &receiver_type;
    while (tp->Reference() || tp->m_Form == Type::Form::Owner) {
        mutable_view = tp->m_Form == Type::Form::MutableReference;
        tp = tp->m_Element.get();
    }
    const Type& type = *tp;
    if (type.m_Form == Type::Form::Parameter) {
        return bound_method(type, name, span, nullptr, fail_missing);
    }
    if (type.m_Form == Type::Form::Named && name == "poll") {
        // R9 step 4: an async fn's operation polls by hand too (an executor, a test).
        if (auto found = program.m_Structures->find(type.m_Name.Str());
            found != program.m_Structures->end()) {
            if (found->second->m_AsyncFn && found->second->m_AsyncFn->m_AsyncPoll) {
                return found->second->m_AsyncFn->m_AsyncPoll;
            }
            if (found->second->m_InstanceOf && found->second->m_InstanceOf->m_AsyncFn &&
                found->second->m_InstanceOf->m_AsyncFn->m_AsyncPoll) {
                return found->second->m_InstanceOf->m_AsyncFn
                    ->m_AsyncPoll; // R9 s5 (owner generics)
            }
        }
    }
    const auto* ci = program.m_CheckIndex ? &program.m_CheckIndex->Declarations() : nullptr;
    if (auto* f = sealed_method(type, name)) {
        // Precedence (R5c.1): a sealed method answers before a conformance / enum method;
        // std keeps their names apart, so a scalar clash (`u32.eq` sealed + `ops::Eq`) is a
        // std bug reported here instead of a silent shadow.
        if (f->m_MethodType->m_Form == Type::Form::Named) {
            bool clash = false;
            if (ci && ci->BodiesReady()) {
                clash = ci->HasConformanceMethod(type.m_Name.Str(), name);
            } else {
                for (const auto& [key, value] : program.m_ConformanceMethods) {
                    if (std::get<1>(key) == type.m_Name && std::get<3>(key) == name) {
                        clash = true;
                        break;
                    }
                }
            }
            if (clash) {
                std::string message = "method '";
                message += name;
                message += "' of ";
                message += type.m_Name;
                message += " is both a sealed std method and a conformance method";
                fail_nonthrowing(s, "E0416", message, span);
                return nullptr;
            }
        }
        return usable(f);
    }
    auto structure = program.m_Structures->find(type.m_Name);
    if (structure == program.m_Structures->end()) {
        if (auto* f = enum_method(type, name, span)) {
            if (IsStatementMethodTarget(program, type)) {
                auto* imp = impl_method(type, name, span, true);
                if (aborted()) {
                    return nullptr;
                }
                if (imp && imp != f) {
                    fail_nonthrowing(
                        s, "E0416",
                        "method '" + name + "' of " + display_type(type) +
                            " is ambiguous between inherent method and conformance impl",
                        span);
                    return nullptr;
                }
            }
            return f;
        }
        if (aborted()) {
            return nullptr;
        }
        if (type.m_Form == Type::Form::Optional) {
            if (auto* f = impl_method(type, name, span, true)) {
                return f;
            }
            if (aborted() || !fail_missing) {
                return nullptr;
            }
            // RF1.l: `T?` methods (`ok_or`) live in std::option.
            sealed_missing_method(display_type(type), "std.option", {"Option"}, name, span);
            return nullptr;
        }
        if (type.m_Form == Type::Form::Result) {
            if (auto* f = impl_method(type, name, span, true)) {
                return f;
            }
            if (aborted() || !fail_missing) {
                return nullptr;
            }
            // L7.5: `T fails E` methods (`map_err`, `or_err`, ...) live in std::result.
            sealed_missing_method(display_type(type), "std.result", {"Result"}, name, span);
            return nullptr;
        }
        if (IsStatementMethodTarget(program, type)) {
            return impl_method(type, name, span, !fail_missing);
        }
        if (type.m_Form == Type::Form::Array && type.m_Element) {
            if (!fail_missing) {
                return nullptr;
            }
            // sv-std3 (sv-std2b debt): a view / array receiver's std methods live in
            // std::slice (sealed, R5c.1): the same import hint as StringView's (D779).
            std::string shown = display_type(type);
            if (type.m_Length == Type::k_Unsized) {
                shown = mutable_view ? "SliceMut<" : "Slice<";
                shown += display_type(*type.m_Element);
                shown += '>';
            }
            sealed_missing_method(shown, "std.slice", {"Slice", "SliceMut"}, name, span);
            return nullptr;
        }
        if (!fail_missing) {
            return nullptr;
        }
        fail_nonthrowing(s, "E0102", "type '" + display_type(type) + "' has no methods", span);
        return nullptr;
    }
    if (structure->second->m_Poisoned) {
        record_poisoned();
        return nullptr;
    }
    if (structure->second->m_ModuleName != module.m_Name && !structure->second->m_PublicSymbol) {
        fail_nonthrowing(s, "E0111",
                         "containing type is private to module " + structure->second->m_ModuleName,
                         span);
        return nullptr;
    }
    const auto* named =
        structure->second->m_InstanceOf ? structure->second->m_InstanceOf : structure->second;
    const auto qualified_name = named->m_Name + '.' + name;
    auto check_target = [&](Unit* target) -> Function* {
        // IS1 A6 (D701): qualified members `fn T.I<A>.m` answer `v.m()` only when one
        // is the sole candidate; two -> E0416 naming the qualified call.
        std::vector<Function*> qualified;
        Function* direct = nullptr;
        auto visit_fn = [&](Function& f) {
            if (f.m_Name != qualified_name) {
                return;
            }
            if (f.m_ConformanceQualifier) {
                qualified.push_back(&f);
                return;
            }
            if (&target->m_Module != &module &&
                (!f.m_PublicSymbol || (f.m_PackageOnly && !SamePackage(*target, unit)))) {
                fail_nonthrowing(s, "E0111", "method '" + qualified_name + "' is private", span);
                return;
            }
            if (!direct) {
                direct = usable(&f);
            }
        };
        if (ci && ci->BodiesReady()) {
            for (Function* f : ci->FunctionsNamed(&target->m_Module, qualified_name)) {
                visit_fn(*f);
                if (aborted()) {
                    return nullptr;
                }
            }
        } else {
            for (auto& f : target->m_Module.m_Functions) {
                visit_fn(f);
                if (aborted()) {
                    return nullptr;
                }
            }
            for (auto& fp : target->m_Module.m_SynthesizedMethods) {
                visit_fn(*fp);
                if (aborted()) {
                    return nullptr;
                }
            }
        }
        if (direct) {
            return direct;
        }
        if (auto* f = qualified_candidate(qualified, target->m_Module, named->m_Name, name, span)) {
            return f;
        }
        if (aborted()) {
            return nullptr;
        }
        for (const auto& f : structure->second->m_Fields) {
            if (f.m_Name != name) {
                continue;
            }
            auto is_callable_field = [&](Type ft) {
                while (ft.Reference() || ft.m_Form == Type::Form::Owner) {
                    if (ft.InterfaceReference() && ft.m_Element->FnInterface()) {
                        return true;
                    }
                    if (!ft.m_Element) {
                        break;
                    }
                    ft = *ft.m_Element;
                }
                if (ft.FnPointer() || ft.OwnedClosure() || fn_bounded(ft) != nullptr) {
                    return true;
                }
                if (ft.m_Form == Type::Form::Named) {
                    if (const auto st = program.m_Structures->find(ft.m_Name.Str());
                        st != program.m_Structures->end() && st->second->m_Closure) {
                        return true;
                    }
                }
                return false;
            };
            if (callable_field_probe && is_callable_field(f.m_Type)) {
                *callable_field_probe = &f; // D-CI3-2: the caller calls through it
                return nullptr;
            }
            std::string message = "field '" + name + "' is not callable: its type is " +
                                  display_type(f.m_Type) + ", not a function pointer";
            if (f.m_Type.m_Form == Type::Form::Optional && f.m_Type.m_Element &&
                f.m_Type.m_Element->FnPointer()) {
                message += "; an optional fn pointer may be null: unwrap it first (`if let "
                           "g = v." +
                           name + " { g(..) }`)";
            }
            fail_nonthrowing(s, "E0102", message, span);
            return nullptr;
        }
        return nullptr;
    };
    if (ci) {
        for (Unit* target : ci->UnitsNamed(structure->second->m_ModuleName)) {
            auto* f = check_target(target);
            if (aborted()) {
                return nullptr;
            }
            if (f) {
                return f;
            }
        }
    } else {
        for (const auto& target : program.m_Units) {
            if (target->m_Module.m_Name != structure->second->m_ModuleName) {
                continue;
            }
            auto* f = check_target(target.get());
            if (aborted()) {
                return nullptr;
            }
            if (f) {
                return f;
            }
        }
    }
    // An impl of an interface for this type in the interface's or defining module (R4c c2,
    // L-DX.8). Search both the instance's table and (for generic instances) the template's.
    const std::array<const std::map<std::string, std::pair<Function*, const Module*>>*, 2>
        tables{structure->second->m_InterfaceMethods.get(),
               named != structure->second ? named->m_InterfaceMethods.get() : nullptr};
    std::optional<std::pair<Function*, const Module*>> match;
    for (const auto* table : tables) {
        if (!table) {
            continue;
        }
        if (auto found = table->find(name); found != table->end()) {
            match = found->second;
            break;
        }
    }
    if (type.StringView() && !match) {
        if (!fail_missing) {
            return nullptr;
        }
        sealed_missing_method("StringView", "std.string", {"StringView"}, name, span);
        return nullptr;
    }
    if (type.CString() && !match) {
        if (!fail_missing) {
            return nullptr;
        }
        // SA.5: CStr / WStr methods all live in their (always loaded) leaf: no hint.
        std::string message = "type '";
        message += display_type(type);
        message += "' has no method '";
        message += name;
        message += '\'';
        fail_nonthrowing(s, "E0102", message, span);
        return nullptr;
    }
    if (!match) {
        // is1-a7 (debt :893): two qualified statement members (`Mul<f32>.mul`,
        // `Mul<u8>.mul`) drop the plain alias -> E0416 naming each qualified call.
        std::vector<Function*> qualified;
        std::pair<Function*, const Module*> last_qualified{nullptr, nullptr};
        for (const auto* table : tables) {
            if (!table) {
                continue;
            }
            for (const auto& entry : *table) {
                if (entry.second.first && entry.second.first->m_ConformanceQualifier &&
                    entry.first.ends_with('.' + name)) {
                    qualified.push_back(entry.second.first);
                    last_qualified = entry.second;
                }
            }
        }
        if (qualified.size() > 1) {
            // Fails E0416 for two distinct keys; else the one left. Entries may come from
            // different modules: the privacy + import checks below use the chosen entry's
            // own home (is1-a7 review), so the inner check is skipped (owner = module).
            auto* only =
                qualified_candidate(qualified, module, structure->second->m_Name, name, span);
            if (aborted()) {
                return nullptr;
            }
            if (only) {
                for (const auto* table : tables) {
                    if (!table) {
                        continue;
                    }
                    auto hit = std::ranges::find_if(
                        *table, [&](const auto& m) { return m.second.first == only; });
                    if (hit != table->end()) {
                        match = hit->second;
                        break;
                    }
                }
            }
        } else if (qualified.size() == 1) {
            match = last_qualified;
        }
        if (!match) {
            return nullptr;
        }
    }
    {
        auto [f, home] = *match;
        if (home != &module && (!f->m_PublicSymbol || foreign_package_only(*f, *home))) {
            fail_nonthrowing(s, "E0111",
                             "method '" + structure->second->m_Name + '.' + name + "' is private",
                             span);
            return nullptr;
        }
        // The caller imports the impl's module, so its deep interface hash (cache key)
        // covers the impl (D569). L-DX.8: an impl in the receiver type's defining module is
        // reached via receiver-driven lookup without importing that module.
        bool imported = home == &module || home->m_Name == named->m_ModuleName ||
                        home->m_Name == structure->second->m_ModuleName;
        for (const auto& [alias, index] : unit.m_Imports) {
            imported = imported || &program.m_Units[index]->m_Module == home;
        }
        if (!imported) {
            fail_nonthrowing(s, "E0102",
                             "method '" + structure->second->m_Name + '.' + name +
                                 "' comes from an impl in module " + home->m_Name + "; import " +
                                 home->m_Name + " to call it",
                             span);
            return nullptr;
        }
        note_import_use(home);
        return usable(f);
    }
}

}  // namespace Agni
