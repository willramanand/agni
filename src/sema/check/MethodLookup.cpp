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
    return e.kind == Expr::Call && e.module_segments == 0;
}
bool Checker::char_from_u32(const Expr& e) const {
    return simple_type_member_call(e) && e.text == "char.from_u32" && !scopes.HasLocalRoot(e.text);
}
// D687 (H2.5, was D556 std-only): `StringView.from_utf8_unchecked(bytes)` is an ordinary
// unsafe operation (history.md#raw-memory list item 9) wherever `StringView` names the std
// type: imported (any alias) or, inside the shipped std, by its bare name.
bool Checker::retype_primitive(const Expr& e) const {
    constexpr std::string_view member = ".from_utf8_unchecked";
    if (!simple_type_member_call(e) || e.type_args || !e.text.ends_with(member) ||
        scopes.HasLocalRoot(e.text)) {
        return false;
    }
    const auto root = e.text.substr(0, e.text.size() - member.size());
    if (const auto found = unit.builtin_types.find(root); found != unit.builtin_types.end()) {
        return found->second == LangItem::StringView && program.lang_struct(found->second);
    }
    const auto* view = program.lang_struct(LangItem::StringView);
    return unit.shipped_std && view && root == view->name;
}
// H2.2c (D573): `Slice.from_raw_parts(..)` / `SliceMut.from_raw_parts_mut(..)`; DF.3c
// (D772): the split anchor `SliceMut.from_raw_parts_split(anchor, ..)`.
// RF1.j (F-016): `Slice<u8>.from_raw_parts(..)` writes the element type on the type.
bool Checker::raw_view_call(const Expr& e) const {
    return simple_type_member_call(e) && (!e.type_args || e.type_args_on_type) &&
           (e.text == "Slice.from_raw_parts" || e.text == "SliceMut.from_raw_parts_mut" ||
            e.text == "SliceMut.from_raw_parts_split") &&
           !scopes.HasLocalRoot(e.text);
}
void Checker::expand_name(E& e) {
    if (e->kind != Expr::Name || e->text.find('.') == std::string::npos ||
        !scopes.HasLocalRoot(e->text)) {
        return;
    }
    auto text = e->text;
    auto span = e->span;
    size_t dot = text.find('.');
    auto base = make_expr();
    base->kind = Expr::Name;
    base->text = text.substr(0, dot);
    base->span = span;
    while (dot != std::string::npos) {
        size_t start = dot + 1;
        dot = text.find('.', start);
        auto member = make_expr();
        member->kind = Expr::Member;
        member->text = text.substr(start, dot - start);
        member->span = span;
        member->args.push_back(std::move(base));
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
    const auto dot = e.text.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || (e.type_args && e.type_args_on_type)) {
        return nullptr;
    }
    Module* owner = nullptr;
    return FindTemplate(program, unit, e.text.substr(0, dot), &owner).second;
}
std::optional<Type> Checker::infer_literal(E& e, const std::optional<Type>& expected,
                                  std::vector<bool>& checked) {
    if (e->type_args || e->text.empty() || e->args.empty()) {
        return {};
    }
    Module* owner = nullptr;
    // A variant payload `Opt.some { v: .. }` infers the enum's instance the same way.
    Enumeration* variant_of = nullptr;
    const std::vector<Field>* fields = nullptr;
    std::string template_name = e->text;
    if (const auto dot = e->text.find_last_of('.'); dot != std::string::npos && dot != 0) {
        if (auto* en = FindTemplate(program, unit, e->text.substr(0, dot), &owner).second) {
            for (const auto& v : en->variants) {
                if (v.name == e->text.substr(dot + 1)) {
                    variant_of = en;
                    fields = &v.fields;
                    template_name = e->text.substr(0, dot);
                }
            }
        }
    }
    Structure* generic =
        variant_of ? nullptr : FindTemplate(program, unit, e->text, &owner).first;
    // A re-export in an incomplete std::ops overlay cannot redirect range syntax.
    if (e->text == k_RangeAlias || e->text == k_InclusiveRangeAlias) {
        const auto role = e->text == k_RangeAlias ? LangItem::Range : LangItem::RangeInclusive;
        if (!program.is_lang_item(role, generic)) {
            fail_nonthrowing(
                s, "E0801",
                "missing shipped lang item '" + std::string(LangItemSpec(role).Name()) + "'",
                e->span);
            return {};
        }
    }
    if (!generic && !variant_of) {
        return {};
    }
    if (generic) {
        fields = &generic->fields;
    }
    if (expected) {
        const void* of = nullptr;
        if (auto found = program.structures->find(expected->name);
            found != program.structures->end()) {
            of = found->second->instance_of;
        } else if (auto en = program.enumerations->find(expected->name);
                   en != program.enumerations->end()) {
            of = en->second->instance_of;
        }
        if (of && (of == generic || of == variant_of)) {
            return {};
        }
    }
    const auto& generics = generic ? generic->generics : variant_of->generics;
    for (const auto& p : generics) {
        if (p.const_type) {
            return {};
        }
    }
    Function shape;
    shape.generics = generics;
    Bindings bound(shape.generics.size());
    checked.assign(e->args.size(), false);
    const auto pattern_of = [&](size_t i) -> const Type* {
        for (const auto& f : *fields) {
            if (f.name == e->field_names[i]) {
                return &f.type;
            }
        }
        return nullptr;
    };
    for (size_t i = 0; i < e->args.size(); ++i) {
        const Type* pattern = pattern_of(i);
        if (!pattern || !mentions_unbound(shape, *pattern, bound)) {
            continue;
        }
        Bindings trial = bound;
        std::optional<Type> told;
        {
            const bool outer = infer_hint;
            infer_hint = true;
            told = hint(e->args[i]);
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
        expression(e->args[i]);
        if (aborted()) {
            return {};
        }
        checked[i] = true;
        const bool unified = unify(shape, *pattern, e->args[i]->type, bound);
        if (aborted()) {
            return {};
        }
        if (!unified) {
            fail_nonthrowing(s, "E0102",
                             "field '" + e->field_names[i] + "' of '" + e->text + "' is " +
                                 display_type(e->args[i]->type) + ", which does not fit " +
                                 display_type(*pattern),
                             e->args[i]->span);
            return {};
        }
    }
    std::vector<Type> args;
    for (size_t i = 0; i < bound.size(); ++i) {
        if (!bound[i]) {
            std::string message = "cannot infer type parameter '" + shape.generics[i].name +
                                  "' of '" + template_name + "' from its fields; write ";
            message += template_name;
            message += "<..>";
            message += e->text.substr(template_name.size());
            message += " { .. }";
            fail_nonthrowing(s, "E0102", message, e->span);
            return {};
        }
        if (!shape.generics[i].ref && !shape.generics[i].owned_bound &&
            !shape.generics[i].fn_signature && stores_borrow(*bound[i])) {
            RejectBorrowedArgument(program, s, e->span, generics[i], *bound[i], template_name,
                                     BoundOwner(program, generics), false);
            return {};
        } else if (!shape.generics[i].ref && shape.generics[i].fn_signature &&
                   shape.generics[i].transfer_bound && stores_borrow(*bound[i])) {
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::borrow_transfer_capture, e->span,
                "closure for '" + shape.generics[i].name + "' in '" + template_name +
                    "' borrows its captures, but a Transfer closure may outlive this frame "
                    "(move them in with `fn [move x, ..]`)",
                "pass-closure",
                "Pass a closure whose captures own their data for the lifetime of the task.");
            diagnostic.m_Facts->m_Place = shape.generics[i].name;
            record_stop(s, std::move(diagnostic));
            return {};
        }
        args.push_back(*bound[i]);
    }
    const Type result =
        InstantiateType(program, generic, variant_of, std::move(args), &unit, e->span);
    if (aborted()) {
        return {};
    }
    return result;
}
Type Checker::literal_type(const Expr& e, const std::optional<Type>& expected) {
    Type written{e.text};
    if (e.type_args && !e.type_args_on_type) {
        written.args = e.type_args;
        return ResolveType(program, unit, written, e.span);
    }
    Module* owner = nullptr;
    if (auto* generic = FindTemplate(program, unit, e.text, &owner).first;
        generic && expected) {
        if (auto found = program.structures->find(expected->name);
            found != program.structures->end() && found->second->instance_of == generic) {
            return *expected;
        }
    }
    return ResolveType(program, unit, written, e.span);
}
bool Checker::template_path(const Expr& e) {
    if (e.kind != Expr::Name && e.kind != Expr::Initializer) {
        return false;
    }
    Module* owner = nullptr;
    // D477: a generic alias names its target's instance in a literal / variant path
    // (`Twin<u8> { .. }`, `OptA<u8>.some { .. }`); what it expands to is checked there.
    if (!e.type_args_on_type) {
        return e.kind == Expr::Initializer &&
               (FindTemplate(program, unit, e.text, &owner).first ||
                FindGenericAlias(program, unit, e.text, &owner));
    }
    const auto dot = e.text.find_last_of('.');
    return dot != std::string::npos && dot != 0 &&
           (FindTemplate(program, unit, e.text.substr(0, dot), &owner).second ||
            FindGenericAlias(program, unit, e.text.substr(0, dot), &owner));
}
// c5 slice 6 (D483): `Twin<u8>.make()` through a generic alias calls the target template's
// method on the expanded instance (`Pair<u8, u8>.make()`). An alias whose target template
// lives in another module keeps E0901.
// The text naming `name` of module `module_name` from this unit (own module, an imported
// symbol, or an imported module's alias), or "" when it has none.
std::string Checker::spelling_from_unit(const std::string& module_name, const std::string& name) {
    if (module_name == module.name) {
        return name;
    }
    if (const auto* symbol = FindImportedSymbol(unit, name);
        symbol && symbol->name == name &&
        program.units[symbol->unit]->module.name == module_name) {
        return name;
    }
    for (const auto& [alias, index] : unit.imports) {
        if (program.units[index]->module.name == module_name) {
            std::string spelled = alias;
            spelled += '.';
            spelled += name;
            return spelled;
        }
    }
    // F-031: reached through an alias only (neither the target nor its module imported).
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (program.units[index]->module.name == module_name) {
            return HiddenUnitPrefix(index) + '.' + name;
        }
    }
    return {};
}
// D476 + RF2.d.2 (F-031): `Alias<A>.m()` / `Alias.m()` through a type alias calls the
// target's method: the text becomes the target's template (`Flags.empty`) and its args
// move onto the type, as if written `Flags<Feature>.empty()`.
void Checker::alias_owner_call(const E& e) {
    if (e->kind != Expr::Call || (e->type_args && !e->type_args_on_type)) {
        return;
    }
    const auto dot = e->text.find_last_of('.');
    if (dot == std::string::npos || dot == 0) {
        return;
    }
    const auto head = e->text.substr(0, e->text.find('.'));
    for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
        if (i->contains(head)) {
            return; // a local value, not a type
        }
    }
    Module* owner = nullptr;
    TypeAlias* alias =
        FindGenericAlias(program, unit, e->text.substr(0, dot), &owner, !e->type_args);
    if (!alias || !owner || (alias->generics.empty() != !e->type_args)) {
        return;
    }
    Type written{e->text.substr(0, dot)};
    written.args = e->type_args;
    const Type instance = ResolveLocalType(program, unit, scopes, written, e->span);
    if (aborted()) {
        return;
    }
    if (!e->type_args) {
        const std::string* name = nullptr;
        const std::string* module_name = nullptr;
        const std::vector<Type>* args = nullptr;
        if (auto st = program.structures->find(instance.name);
            st != program.structures->end()) {
            const auto* own = st->second->instance_of ? st->second->instance_of : st->second;
            name = &own->name;
            module_name = &own->module_name;
            args = st->second->instance_of ? &st->second->instance_args : nullptr;
        } else if (auto en = program.enumerations->find(instance.name);
                   en != program.enumerations->end()) {
            const auto* own = en->second->instance_of ? en->second->instance_of : en->second;
            name = &own->name;
            module_name = &own->module_name;
            args = en->second->instance_of ? &en->second->instance_args : nullptr;
        }
        if (!name) {
            return;
        }
        const auto spelled = spelling_from_unit(*module_name, *name);
        if (spelled.empty()) {
            return;
        }
        e->text = spelled + e->text.substr(dot);
        if (HiddenUnitIndex(spelled.substr(0, spelled.find('.')))) {
            e->module_segments = 1; // the hidden prefix is the module path
        }
        if (args) {
            auto rewritten = std::make_shared<TypeArguments>();
            for (const auto& a : *args) {
                rewritten->push_back(TypeArgument{a, nullptr, e->span, true});
            }
            e->type_args = std::move(rewritten);
            e->type_args_on_type = true;
        }
        return;
    }
    const std::string* name = nullptr;
    const std::string* module_name = nullptr;
    const std::vector<Type>* args = nullptr;
    if (auto st = program.structures->find(instance.name);
        st != program.structures->end() && st->second->instance_of) {
        name = &st->second->instance_of->name;
        module_name = &st->second->instance_of->module_name;
        args = &st->second->instance_args;
    } else if (auto en = program.enumerations->find(instance.name);
               en != program.enumerations->end() && en->second->instance_of) {
        name = &en->second->instance_of->name;
        module_name = &en->second->instance_of->module_name;
        args = &en->second->instance_args;
    }
    if (!name || *module_name != owner->name) {
        return;
    }
    const auto start = dot > 1 ? e->text.rfind('.', dot - 1) : std::string::npos;
    const auto prefix =
        start == std::string::npos ? std::string() : e->text.substr(0, start + 1);
    e->text = prefix + *name + e->text.substr(dot);
    auto rewritten = std::make_shared<TypeArguments>();
    for (const auto& a : *args) {
        rewritten->push_back(TypeArgument{a, nullptr, e->span, true});
    }
    e->type_args = std::move(rewritten);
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
        const std::string name = qualifier.name.str();
        const Module* home = &unit.module;
        std::string local = name;
        if (auto member = FindModuleMember(program, unit, name)) {
            home = member->first;
            local = member->second;
        }
        return std::ranges::any_of(home->interfaces,
                                   [&](const auto& i) { return i.name == local; });
    }();
    // The qualifier may name an interface only the owner's module sees
    // (`m::Vec3.Mul<m::Vec3>`): its name read there, its args here.
    std::optional<std::string> wanted_there;
    if (auto member =
            caller_interface ? std::nullopt : FindModuleMember(program, unit, owner_text)) {
        Unit* there = FindDeclaringUnit(program, *member->first);
        auto name =
            there ? SpellingKey(program, *there, Type{qualifier.name.str()}) : std::nullopt;
        auto args = SpellingKey(program, unit, qualifier);
        const auto open = args ? args->find('<') : std::string::npos;
        if (name && args) {
            wanted_there = *name + (open == std::string::npos ? "" : args->substr(open));
        }
    }
    const auto search = [&](Unit& u, const std::string& prefix) -> std::string {
        for (const auto& f : u.module.functions) {
            if (!f.conformance_qualifier || f.poisoned) {
                continue;
            }
            const auto dot = f.name.rfind('.');
            if (dot == std::string::npos || f.name.substr(dot + 1) != method ||
                SpellingKey(program, u, Type{f.name.substr(0, dot)}) != owner) {
                continue;
            }
            const auto q = SpellingKey(program, u, *f.conformance_qualifier);
            if (q && (q == wanted || (wanted_there && q == wanted_there))) {
                return prefix + qualified_member_name(f);
            }
        }
        return {};
    };
    std::vector<std::pair<std::string, std::string>> hits; // (callee text, module)
    if (auto found = search(unit, ""); !found.empty()) {
        hits.emplace_back(std::move(found), unit.module.name);
    }
    for (const auto& [alias, index] : unit.imports) {
        Unit& there = *program.units[index];
        if (auto found = search(there, alias + '.'); !found.empty()) {
            if (std::ranges::none_of(
                    hits, [&](const auto& h) { return h.second == there.module.name; })) {
                hits.emplace_back(std::move(found), there.module.name);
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
    if (e->kind != Expr::Call || !e->type_args || !e->type_args_on_type) {
        return;
    }
    const auto last = e->text.rfind('.');
    if (last == std::string::npos || last == 0) {
        return;
    }
    const auto mid = e->text.rfind('.', last - 1);
    if (mid == std::string::npos || mid == 0) {
        return;
    }
    Type qualifier{e->text.substr(mid + 1, last - mid - 1)};
    qualifier.args = e->type_args;
    auto key = e->text.substr(0, mid + 1) + qualifier_text(qualifier) + e->text.substr(last);
    if (!functions.contains(key)) {
        key = resolved_qualified_call(e->text.substr(0, mid), qualifier,
                                      e->text.substr(last + 1), e->span);
        if (aborted() || key.empty()) {
            return;
        }
    }
    e->text = std::move(key);
    e->type_args = nullptr;
    e->type_args_on_type = false;
}
// H4.3: `m::S.rest` / `m::S.rest(..)` with `S` another module's static -> a member /
// method chain on the place `m::S` (a qualified constant's members stay a value path).
void Checker::static_path(Expr& e) {
    if ((e.kind != Expr::Name && e.kind != Expr::Call) || e.module_segments == 0) {
        return;
    }
    size_t boundary = e.text.find('.');
    for (size_t i = 1; i < e.module_segments && boundary != std::string::npos; ++i) {
        boundary = e.text.find('.', boundary + 1);
    }
    const auto member_end =
        boundary == std::string::npos ? boundary : e.text.find('.', boundary + 1);
    if (member_end == std::string::npos) {
        return;
    }
    const auto path = e.text.substr(0, member_end);
    const auto imported = FindModuleMember(program, unit, path);
    if (!imported || !imported->first) {
        return;
    }
    const auto& [target, member] = *imported;
    const bool is_static = std::ranges::any_of(
        target->globals, [&](const auto& g) { return g.is_static && g.name == member; });
    if (!is_static) {
        return;
    }
    auto chain = make_expr();
    chain->kind = Expr::Name;
    chain->text = path;
    chain->module_segments = e.module_segments;
    chain->span = e.span;
    std::string rest = e.text.substr(member_end + 1);
    std::string method;
    if (e.kind == Expr::Call) {
        const auto last = rest.rfind('.');
        method = last == std::string::npos ? rest : rest.substr(last + 1);
        rest = last == std::string::npos ? std::string() : rest.substr(0, last);
    }
    size_t start = 0;
    while (!rest.empty() && start <= rest.size()) {
        const auto end = std::min(rest.find('.', start), rest.size());
        auto field = make_expr();
        field->kind = Expr::Member;
        field->text = rest.substr(start, end - start);
        field->span = e.span;
        field->args.push_back(std::move(chain));
        chain = std::move(field);
        start = end + 1;
    }
    if (e.kind == Expr::Call) {
        e.args.insert(e.args.begin(), std::move(chain));
        e.kind = Expr::MethodCall;
        e.text = method;
        e.module_segments = 0;
    } else {
        e = std::move(*chain);
    }
}
void Checker::validate_qualification(const E& e) {
    static_path(*e);
    if (e->kind == Expr::Call &&
        (payloadless_variant_receiver(*e) || imported_constant_receiver(*e))) {
        // Call the method on the variant or constant value.
        const auto dot = e->text.find_last_of('.');
        auto object = make_expr();
        object->kind = Expr::Name;
        object->text = e->text.substr(0, dot);
        object->module_segments = e->module_segments;
        object->span = e->span;
        e->module_segments = 0;
        e->text = e->text.substr(dot + 1);
        e->kind = Expr::MethodCall;
        e->args.insert(e->args.begin(), std::move(object));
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
        const auto dot = e->text.find_last_of('.');
        Module* owner = nullptr;
        if (dot == std::string::npos) {
            return false;
        }
        // is1-a6b review: `Bx<i32>.Score.score(&b)` -> the args are the owner's (`Bx`),
        // the callee the qualified member's key `Bx.Score.score` (D719).
        auto owner_end = dot;
        if (auto [generic, generic_enum] =
                FindTemplate(program, unit, e->text.substr(0, dot), &owner);
            !generic && !generic_enum) {
            const auto mid = dot > 1 ? e->text.rfind('.', dot - 1) : std::string::npos;
            if (mid == std::string::npos || mid == 0) {
                return false;
            }
            if (auto [g, ge] = FindTemplate(program, unit, e->text.substr(0, mid), &owner);
                !g && !ge) {
                return false;
            }
            owner_end = mid;
        }
        // A local template with no matching method is not a module alias.
        if (owner == &module && !functions.contains(e->text) && !module_import(e->text) &&
            !static_bound_param(e->text)) {
            return false;
        }
        const auto* f = find_function(e->text, e->span);
        if (aborted()) {
            return false;
        }
        return f && f->owner_generics &&
               (owner_end == dot ||
                (f->conformance_qualifier && qualified_member_name(*f) == e->text));
    };
    // D-C369: `f<A>` / `Type<A>.m` as a value binds its args where the Name resolves
    // (generic_function_value).
    const auto fn_value = [&] {
        if (aborted()) {
            return false;
        }
        return e->kind == Expr::Name && !scopes.HasLocalRoot(e->text) &&
               (e->type_args_on_type ? owner_args()
                                     : find_function(e->text, e->span) != nullptr);
    };
    const auto call = [&] {
        if (aborted() || e->kind != Expr::Call) {
            return false;
        }
        if (e->type_args_on_type && !owner_args()) {
            return false;
        }
        if (scopes.HasLocalRoot(e->text)) {
            // A binding shadows any function of the same name. Only a
            // method on the bound value can take its own type arguments.
            return e->text.find('.') != std::string::npos;
        }
        return memory_intrinsic_name(e->text) || find_function(e->text, e->span);
    };
    if (e->type_args && !template_path(*e) && e->kind != Expr::MethodCall && !fn_value() &&
        !raw_view_call(*e) && !call()) {
        if (aborted()) {
            return;
        }
        const auto path = GenericPath(*e);
        const auto at = GenericNameSpan(s, path, *e->type_args, e->span);
        if (scopes.HasLocalRoot(path)) {
            fail_nonthrowing(s, "E0102",
                             "binding '" + path + "' is not generic; drop the type arguments", at);
            return;
        }
        if (e->kind == Expr::Initializer || e->type_args_on_type) {
            // A qualifier like Vec.Mul<u8>.mul names a member, not a module
            // or a type called Vec.Mul. A failed qualifier lookup stays here.
            if (static_cast<size_t>(std::ranges::count(path, '.')) == e->module_segments) {
                Type owner{path};
                owner.args = e->type_args;
                ResolveType(program, unit, owner, at);
                if (aborted()) {
                    return;
                }
                if (path.size() < e->text.size() && !e->type_args->empty()) {
                    const auto member = e->text.substr(path.size() + 1);
                    const auto where = IdentifierSpan(
                        s.m_Text, {e->type_args->back().span.m_End, e->span.m_End}, member);
                    fail_nonthrowing(s, "E0100",
                                     "unknown member '" + member + "' on type '" + path + "'",
                                     where.m_End ? where : at);
                    return;
                }
            }
            fail_nonthrowing(s, "E0100",
                             "unknown member '" + e->text + "' for these type arguments", at);
            return;
        }
        const bool nullary =
            e->kind == Expr::Call && e->args.empty() && e->type_args->size() == 1;
        FailLookup(program, unit, path, at,
                    nullary ? MissingLookup::kNullaryGenericCall : MissingLookup::kFunction);
        return;
    }
    if (aborted()) {
        return;
    }
    if (e->kind != Expr::Name && e->kind != Expr::Call && e->kind != Expr::Initializer) {
        return;
    }
    const auto dot = e->text.find('.');
    if (dot == std::string::npos || char_from_u32(*e) || int_static(*e) || simd_static(*e) ||
        retype_primitive(*e) || raw_view_call(*e)) {
        return;
    }
    const auto root = e->text.substr(0, dot);
    const bool local = scopes.HasLocalRoot(e->text);
    if (e->module_segments) {
        size_t boundary = dot;
        for (size_t i = 1; i < e->module_segments; ++i) {
            boundary = e->text.find('.', boundary + 1);
        }
        if (local) {
            fail_nonthrowing(s, "E0003", "use '.' for value members; '::' qualifies modules",
                             e->span);
            return;
        }
        const auto prefix = e->text.substr(0, boundary);
        const auto member_end = e->text.find('.', boundary + 1);
        const bool explicit_symbol = unit.symbol_paths.contains(e->text.substr(0, member_end));
        if (!ExactModule(program, unit, prefix) && !explicit_symbol) {
            if (ExactModule(program, unit, root) || IsImportedType(unit, prefix) ||
                IsImportedType(unit, root) ||
                program.structures->contains(module.name + '.' + root) ||
                program.enumerations->contains(module.name + '.' + root)) {
                fail_nonthrowing(s, "E0003",
                                 "use '.' for type members; '::' qualifies imported modules",
                                 e->span);
                return;
            }
            record_stop(s, diagnostic_rules::with_subject(
                               s, "E0110", "unknown or unimported module path '" + prefix + "'",
                               e->span, MissingModule{prefix}));
            return;
        }
    } else if (!local && !program.structures->contains(module.name + '.' + root) &&
               !program.enumerations->contains(module.name + '.' + root) &&
               !IsImportedType(unit, root) && !unit.builtin_types.contains(root) &&
               module_import(e->text) && qualified_value_end(e->text) == std::string::npos) {
        fail_nonthrowing(s, "E0003",
                         "module access uses '::', not '.'; migrate this qualified expression",
                         e->span);
        return;
    }
}
bool Checker::module_import(const std::string& name) {
    return FindModuleMember(program, unit, name).has_value();
}
void Checker::dereference_one(E& e) {
    if (e->type.owned_closure()) {
        fail_nonthrowing(s, "E0102",
                         "an owned closure " + display(e->type) +
                             " has no readable referent; call it or borrow the closure directly",
                         e->span);
        return;
    }
    if (is_owned_interface_type(e->type)) {
        fail_nonthrowing(s, "E0102",
                         "an owned interface object " + display(e->type) +
                             " has no readable referent; call its methods",
                         e->span);
        return;
    }
    if (e->type.interface_reference()) {
        fail_nonthrowing(s, "E0102",
                         "an interface reference " + display(e->type) +
                             " has no readable referent; call its methods",
                         e->span);
        return;
    }
    if (e->type.form == Type::Owner && !e->is_place) {
        auto temporary = make_expr();
        temporary->kind = Expr::Temporary;
        temporary->span = e->span;
        temporary->type = e->type;
        temporary->symbol = symbols_.FreshId(temporary->span);
        if (aborted() || temporary->symbol < 0) {
            return;
        }
        temporary->is_place = temporary->mutable_place = true;
        temporary->args.push_back(std::move(e));
        e = std::move(temporary);
    }
    auto deref = make_expr();
    deref->kind = Expr::Dereference;
    deref->span = e->span;
    deref->type = *e->type.element;
    deref->is_place = true;
    deref->mutable_place = e->type.form == Type::Owner
                               ? e->mutable_place
                               : e->type.form == Type::MutableReference && !through_shared(*e);
    deref->args.push_back(std::move(e));
    e = std::move(deref);
}
void Checker::dereference(E& e) {
    while (e->type.reference() || e->type.form == Type::Owner) {
        dereference_one(e);
        if (aborted()) {
            return;
        }
    }
}
std::pair<const Field*, size_t> Checker::field(const Type& type, const std::string& name, Span span,
                                      bool fail_missing) {
    auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        ProbeMember(program, unit, type, name);
        fail_nonthrowing(s, "E0102", "type '" + display_type(type) + "' has no fields", span);
        return {nullptr, 0};
    }
    const auto& structure = *found->second;
    if (structure.poisoned) {
        record_poisoned();
        return {nullptr, 0};
    }
    if (structure.c_opaque) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        fail_nonthrowing(s, "E0607",
                         "c opaque type '" + structure.name +
                             "' has no fields; use its owner library's functions",
                         span);
        return {nullptr, 0};
    }
    if (structure.c_enum) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        fail_nonthrowing(s, "E0102",
                         "c enum '" + structure.name + "' has no fields; use '" + structure.name +
                             ".from_raw(value)', its constants and '.raw()'",
                         span);
        return {nullptr, 0};
    }
    if (structure.distinct) {
        if (!fail_missing) {
            return {nullptr, 0};
        }
        // H3.1c (D-C63): no fields, no initializer; the conversions are explicit.
        fail_nonthrowing(s, "E0102",
                         "distinct type '" + structure.name + "' has no fields; build it with '" +
                             structure.name + ".from_repr(value)' and read it with '.repr()'",
                         span);
        return {nullptr, 0};
    }
    if (structure.module_name != module.name && !structure.public_symbol) {
        fail_nonthrowing(s, "E0111",
                         "containing type is private to module " + structure.module_name, span);
        return {nullptr, 0};
    }
    for (size_t i = 0; i < structure.fields.size(); ++i) {
        const auto& f = structure.fields[i];
        if (f.name == name) {
            if ((!f.public_symbol || PackageHidden(program, unit, f, structure.module_name)) &&
                structure.module_name != module.name) {
                fail_nonthrowing(s, "E0111",
                                 "field '" + name + "' is private to module " +
                                     structure.module_name,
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
    if (structure.tuple) {
        const bool digits =
            !name.empty() && std::all_of(name.begin(), name.end(),
                                         [](unsigned char c) { return std::isdigit(c) != 0; });
        fail_nonthrowing(s, "E0100",
                         digits ? "tuple '" + display_type(type) + "' has no element '." + name +
                                      "' (length " + std::to_string(structure.fields.size()) + ")"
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
                       std::ranges::any_of(target->globals, [&](const auto& g) {
                           return g.is_static && g.name == base;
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
    if (function->poisoned) {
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
        if (!p.const_type && name.compare(0, dot, p.name) == 0 && p.name.size() == dot) {
            // R4-2: `T.Dev.make(..)` on a bounded projection calls Dev's bound.
            for (const auto& q : p.projections) {
                if (name.size() > q.name.size() && name.starts_with(q.name) &&
                    name[q.name.size()] == '.') {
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
    for (const auto& p : current_function->generics) {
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
    const auto dot = e.text.find('.');
    if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos ||
        e.text.find("::") != std::string::npos || scopes.HasLocalRoot(e.text)) {
        return false;
    }
    const auto name = e.text.substr(dot + 1);
    if (const auto* param = static_bound_param(e.text)) {
        const Interface* owner = nullptr;
        const AssociatedConst* declared = nullptr;
        Unit* declared_unit = nullptr;
        for (const auto& [unit_of, interface] : param->interfaces) {
            for (const auto& c : interface->constants) {
                if (c.name != name) {
                    continue;
                }
                if (declared) {
                    fail_nonthrowing(s, "E0416",
                                     "bounds of '" + param->name + "' declare constant '" + name +
                                         "' more than once",
                                     e.span);
                    return true;
                }
                declared = &c;
                owner = interface;
                declared_unit = unit_of;
            }
        }
        if (!declared && std::ranges::any_of(param->interfaces, [&](const auto& bound) {
                return std::ranges::any_of(bound.second->requirements,
                                           [&](const Function& r) { return r.name == name; });
            })) {
            return false; // a requirement named as a value: the function path decides
        }
        if (!declared) {
            fail_nonthrowing(
                s, "E0100",
                "type parameter '" + param->name + "' has no associated constant '" + name +
                    "': no interface in its bounds declares `const " + name + ": ..;`",
                e.span);
            return true;
        }
        if (!declared->resolved) {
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
                ResolveType(program, *declared_unit, declared->type, declared->span);
            if (aborted()) {
                return true;
            }
            const_cast<AssociatedConst*>(declared)->resolved = resolved_const;
        }
        if (index) {
            links_.IndexName(e);
        }
        e.type = *declared->resolved;
        e.bound_interface = owner;
        e.symbol = -1;
        e.link_name = "crux_assoc$" + owner->module_name + '$' + owner->name + '$' + name;
        e.is_place = true;
        e.mutable_place = false;
        return true;
    }
    const Constant* found = LookupConstantOrAbort(module, e.text);
    if (aborted() || !found) {
        return false;
    }
    if (found->poisoned) {
        record_poisoned();
        return true;
    }
    WarnConstantDeprecated(program, unit, s, &unit, *found, e.span);
    if (index) {
        links_.IndexName(e);
    }
    if (static_view_literal(*found)) {
        view_constant_use(e, *found);
        return true;
    }
    e.type = found->type;
    e.symbol = found->symbol;
    e.constant = found->expr->constant;
    e.floating_constant = found->expr->floating_constant;
    e.link_name = found->link_name;
    e.is_place = true;
    e.mutable_place = false;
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
    if (!root.integer() && !root.floating() && root != Type{"bool"} && !root.character()) {
        return nullptr;
    }
    std::vector<Module*> homes{&module};
    for (const auto& [alias, index] : unit.imports) {
        homes.push_back(&program.units[index]->module);
    }
    for (const auto& [sym_name, sym] : unit.imported_symbols) {
        homes.push_back(&program.units[sym.unit]->module);
    }
    Function* match = nullptr;
    const Module* match_home = nullptr;
    const auto* ci = program.check_index ? program.check_index->BodyDeclarations() : nullptr;
    for (auto* home : homes) {
        auto visit = [&](Function& f) {
            if (f.name != name || f.receiver || &f == match ||
                (home != &module && !f.public_symbol)) {
                return;
            }
            if (match) {
                fail_nonthrowing(s, "E0101",
                                 "function '" + name + "' is ambiguous: declared in modules " +
                                     match_home->name + " and " + home->name,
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
            for (auto& f : home->functions) {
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
        const auto member = name.substr(param->name.size() + 1);
        const auto dot = member.find('.');
        return bound_method(param->type,
                            dot == std::string::npos ? member : member.substr(dot + 1), span,
                            dot == std::string::npos ? nullptr : &member);
    }
    if (name.find('.') == std::string::npos) {
        const auto* symbol = FindImportedSymbol(unit, name);
        if (!symbol || symbol->kind != Unit::ImportedSymbol::Function) {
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
        for (const auto& f : target->functions) {
            if (f.conformance_qualifier && qualified_member_name(f) == member) {
                keyed = &f;
            }
        }
    }
    if (member.find('.') != std::string::npos) {
        // A generic struct's method (`m::Pair<u8>.make()`, D476): the bare template is no
        // type, so only its visibility checks (the method's own E0111 below).
        Module* owner = nullptr;
        const auto suffix = keyed ? member.substr(keyed->name.rfind('.')) : std::string();
        const auto prefix = keyed && name.ends_with(suffix)
                                ? name.substr(0, name.size() - suffix.size())
                                : name.substr(0, name.find_last_of('.'));
        if (auto [generic, generic_enum] = FindTemplate(program, unit, prefix, &owner);
            generic || generic_enum) {
            if ((generic ? generic->module_name : generic_enum->module_name) != module.name &&
                !(generic ? generic->public_symbol : generic_enum->public_symbol)) {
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
        program.check_index ? program.check_index->BodyDeclarations() : nullptr;
    if (!keyed && body_index) {
        for (Function* fp : body_index->FunctionsNamed(target, member)) {
            // Only match functions from target->functions (not synthesized_methods),
            // preserving exact find_function semantics.
            if (DeclarationIndex::IsDeclaredFunction(*target, fp)) {
                if (target != &module && !fp->public_symbol) {
                    record_stop(
                        s, diagnostic_rules::with_subject(
                               s, "E0111",
                               "function '" + name + "' is private to module " + target->name, span,
                               PrivateDeclaration{target->name, fp->name, fp->span}));
                    return nullptr;
                }
                RequireVisibleMember(program, unit, *target, fp->name, name, span);
                if (aborted()) {
                    return nullptr;
                }
                return usable(fp);
            }
        }
        return nullptr;
    }
    for (auto& f : target->functions) {
        if (keyed ? &f == keyed : f.name == member) {
            if (target != &module && !f.public_symbol) {
                record_stop(
                    s, diagnostic_rules::with_subject(
                           s, "E0111",
                           "function '" + name + "' is private to module " + target->name, span,
                           PrivateDeclaration{target->name, f.name, f.span}));
                return nullptr;
            }
            RequireVisibleMember(program, unit, *target, f.name, name, span);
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
    if (auto e = program.enumerations->find(type.name); e != program.enumerations->end()) {
        if (e->second->module_name != module.name && !e->second->public_symbol) {
            fail_nonthrowing(s, "E0111",
                             "containing type is private to module " + e->second->module_name,
                             span);
            return nullptr;
        }
        std::vector<Module*> enum_homes;
        const auto add_enum_home = [&](Module* m) {
            if (m != &module && std::ranges::find(enum_homes, m) == enum_homes.end()) {
                enum_homes.push_back(m);
            }
        };
        if (program.check_index) {
            for (Unit* u : program.check_index->Declarations().UnitsNamed(
                     e->second->module_name)) {
                add_enum_home(&u->module);
            }
        } else {
            for (const auto& u : program.units) {
                if (u->module.name == e->second->module_name) {
                    add_enum_home(&u->module);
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
    const auto* ci = program.check_index ? program.check_index->BodyDeclarations() : nullptr;
    for (auto* home : homes) {
        auto visit_fn = [&](Function& g) {
            const bool target_match =
                g.method_type &&
                (*g.method_type == type ||
                 (type.form == Type::Optional && g.method_type->form == Type::Optional &&
                  g.owner_generics == 1) ||
                 (type.form == Type::Result && g.method_type->form == Type::Result &&
                  g.owner_generics == 2));
            if (!g.conformance_statement || !target_match || &g == match) {
                return;
            }
            if (g.conformance_qualifier) {
                if (std::ranges::find(qualified, &g) == qualified.end()) {
                    qualified.push_back(&g);
                    qualified_home = qualified_home ? qualified_home : home;
                }
                return;
            }
            if (match) {
                fail_nonthrowing(s, "E0101",
                                 "method '" + name + "' of " + display_type(type) +
                                     " is ambiguous: impls in modules " + match_home->name +
                                     " and " + home->name,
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
                    if (g.conformance_statement &&
                        std::string_view(g.name).substr(g.name.rfind('.') + 1) == name) {
                        visit_fn(g);
                        if (aborted()) {
                            return;
                        }
                    }
                }
            };
            scan_impl(home->functions);
            if (aborted()) {
                return nullptr;
            }
            scan_impl(home->synthesized_methods);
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
        (!match->public_symbol || foreign_package_only(*match, *match_home))) {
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
    auto e = program.enumerations->find(type.name);
    if (e == program.enumerations->end()) {
        return nullptr;
    }
    const auto* named = e->second->instance_of ? e->second->instance_of : e->second;
    const auto qualified_name = named->name + '.' + name;
    const auto* ci = program.check_index ? &program.check_index->Declarations() : nullptr;
    auto check_target = [&](Unit* target) -> Function* {
        std::vector<Function*> qualified;
        Function* direct = nullptr;
        auto visit_fn = [&](Function& f) {
            // An instance also takes its template's impl methods (local only, D479).
            if ((f.conformance_statement && !e->second->instance_of) ||
                f.name != qualified_name) {
                return;
            }
            if (e->second->module_name != module.name && !e->second->public_symbol) {
                fail_nonthrowing(s, "E0111",
                                 "containing type is private to module " + named->module_name,
                                 span);
                return;
            }
            // A qualified member (IS1 A6) answers `v.m()` like find_method's (D719).
            if (f.conformance_qualifier) {
                qualified.push_back(&f);
                return;
            }
            if (&target->module != &module &&
                (!f.public_symbol || (f.package_only && !same_package(*target, unit)))) {
                fail_nonthrowing(s, "E0111", "method '" + qualified_name + "' is private", span);
                return;
            }
            if (!direct) {
                direct = usable(&f);
            }
        };
        if (ci && ci->BodiesReady()) {
            for (Function* f : ci->FunctionsNamed(&target->module, qualified_name)) {
                visit_fn(*f);
                if (aborted()) {
                    return nullptr;
                }
            }
        } else {
            for (auto& f : target->module.functions) {
                visit_fn(f);
                if (aborted()) {
                    return nullptr;
                }
            }
            for (auto& fp : target->module.synthesized_methods) {
                visit_fn(*fp);
                if (aborted()) {
                    return nullptr;
                }
            }
        }
        if (direct) {
            return direct;
        }
        if (auto* f = qualified_candidate(qualified, target->module, named->name, name, span)) {
            return f;
        }
        return nullptr;
    };
    if (ci) {
        for (Unit* target : ci->UnitsNamed(named->module_name)) {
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
    for (const auto& target : program.units) {
        if (target->module.name != named->module_name) {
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
        if (f->poisoned) {
            poisoned = true;
            continue;
        }
        if (keys.insert(qualified_member_name(*f)).second) {
            distinct.push_back(f);
        }
    }
    if (distinct.size() > 1) {
        std::string options;
        for (const auto* f : distinct) {
            options +=
                (options.empty() ? "call " : " or ") + qualified_member_name(*f) + "(..)";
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
        (!distinct[0]->public_symbol || foreign_package_only(*distinct[0], owner))) {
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
    const bool view = type.form == Type::Array;
    const bool optional = type.form == Type::Optional; // RF1.l: `fn Option.m` on any `T?`
    const bool is_result = type.form == Type::Result;  // L7.5: `fn Result.m` on any `T fails E`
    if (!view && !optional && !is_result &&
        !(type.form == Type::Named &&
          (type.numeric() || type.name == "bool" || type.character() || type.string_view()))) {
        return nullptr;
    }
    const auto found = program.sealed_methods.find(name);
    if (found == program.sealed_methods.end()) {
        return nullptr;
    }
    for (auto* f : found->second) {
        if (view        ? f->method_type->form == Type::Array
            : optional  ? f->method_type->form == Type::Optional
            : is_result ? f->method_type->form == Type::Result
                        : *f->method_type == type) {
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
    if (const auto open = program.std_overlays.find(std_module);
        open != program.std_overlays.end()) {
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
        program.units, [&](const auto& unit) { return unit->module.name == std_module; });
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
    while (tp->reference() || tp->form == Type::Owner) {
        mutable_view = tp->form == Type::MutableReference;
        tp = tp->element.get();
    }
    const Type& type = *tp;
    if (type.form == Type::Parameter) {
        return bound_method(type, name, span, nullptr, fail_missing);
    }
    if (type.form == Type::Named && name == "poll") {
        // R9 step 4: an async fn's operation polls by hand too (an executor, a test).
        if (auto found = program.structures->find(type.name.str());
            found != program.structures->end()) {
            if (found->second->async_fn && found->second->async_fn->async_poll) {
                return found->second->async_fn->async_poll;
            }
            if (found->second->instance_of && found->second->instance_of->async_fn &&
                found->second->instance_of->async_fn->async_poll) {
                return found->second->instance_of->async_fn
                    ->async_poll; // R9 s5 (owner generics)
            }
        }
    }
    const auto* ci = program.check_index ? &program.check_index->Declarations() : nullptr;
    if (auto* f = sealed_method(type, name)) {
        // Precedence (R5c.1): a sealed method answers before a conformance / enum method;
        // std keeps their names apart, so a scalar clash (`u32.eq` sealed + `ops::Eq`) is a
        // std bug reported here instead of a silent shadow.
        if (f->method_type->form == Type::Named) {
            bool clash = false;
            if (ci && ci->BodiesReady()) {
                clash = ci->HasConformanceMethod(type.name.str(), name);
            } else {
                for (const auto& [key, value] : program.conformance_methods) {
                    if (std::get<1>(key) == type.name && std::get<3>(key) == name) {
                        clash = true;
                        break;
                    }
                }
            }
            if (clash) {
                std::string message = "method '";
                message += name;
                message += "' of ";
                message += type.name;
                message += " is both a sealed std method and a conformance method";
                fail_nonthrowing(s, "E0416", message, span);
                return nullptr;
            }
        }
        return usable(f);
    }
    auto structure = program.structures->find(type.name);
    if (structure == program.structures->end()) {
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
        if (type.form == Type::Optional) {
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
        if (type.form == Type::Result) {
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
        if (type.form == Type::Array && type.element) {
            if (!fail_missing) {
                return nullptr;
            }
            // sv-std3 (sv-std2b debt): a view / array receiver's std methods live in
            // std::slice (sealed, R5c.1): the same import hint as StringView's (D779).
            std::string shown = display_type(type);
            if (type.length == Type::unsized) {
                shown = mutable_view ? "SliceMut<" : "Slice<";
                shown += display_type(*type.element);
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
    if (structure->second->poisoned) {
        record_poisoned();
        return nullptr;
    }
    if (structure->second->module_name != module.name && !structure->second->public_symbol) {
        fail_nonthrowing(s, "E0111",
                         "containing type is private to module " + structure->second->module_name,
                         span);
        return nullptr;
    }
    const auto* named =
        structure->second->instance_of ? structure->second->instance_of : structure->second;
    const auto qualified_name = named->name + '.' + name;
    auto check_target = [&](Unit* target) -> Function* {
        // IS1 A6 (D701): qualified members `fn T.I<A>.m` answer `v.m()` only when one
        // is the sole candidate; two -> E0416 naming the qualified call.
        std::vector<Function*> qualified;
        Function* direct = nullptr;
        auto visit_fn = [&](Function& f) {
            if (f.name != qualified_name) {
                return;
            }
            if (f.conformance_qualifier) {
                qualified.push_back(&f);
                return;
            }
            if (&target->module != &module &&
                (!f.public_symbol || (f.package_only && !same_package(*target, unit)))) {
                fail_nonthrowing(s, "E0111", "method '" + qualified_name + "' is private", span);
                return;
            }
            if (!direct) {
                direct = usable(&f);
            }
        };
        if (ci && ci->BodiesReady()) {
            for (Function* f : ci->FunctionsNamed(&target->module, qualified_name)) {
                visit_fn(*f);
                if (aborted()) {
                    return nullptr;
                }
            }
        } else {
            for (auto& f : target->module.functions) {
                visit_fn(f);
                if (aborted()) {
                    return nullptr;
                }
            }
            for (auto& fp : target->module.synthesized_methods) {
                visit_fn(*fp);
                if (aborted()) {
                    return nullptr;
                }
            }
        }
        if (direct) {
            return direct;
        }
        if (auto* f = qualified_candidate(qualified, target->module, named->name, name, span)) {
            return f;
        }
        if (aborted()) {
            return nullptr;
        }
        for (const auto& f : structure->second->fields) {
            if (f.name != name) {
                continue;
            }
            auto is_callable_field = [&](Type ft) {
                while (ft.reference() || ft.form == Type::Owner) {
                    if (ft.interface_reference() && ft.element->fn_interface()) {
                        return true;
                    }
                    if (!ft.element) {
                        break;
                    }
                    ft = *ft.element;
                }
                if (ft.fn_pointer() || ft.owned_closure() || fn_bounded(ft) != nullptr) {
                    return true;
                }
                if (ft.form == Type::Named) {
                    if (const auto st = program.structures->find(ft.name.str());
                        st != program.structures->end() && st->second->closure) {
                        return true;
                    }
                }
                return false;
            };
            if (callable_field_probe && is_callable_field(f.type)) {
                *callable_field_probe = &f; // D-CI3-2: the caller calls through it
                return nullptr;
            }
            std::string message = "field '" + name + "' is not callable: its type is " +
                                  display_type(f.type) + ", not a function pointer";
            if (f.type.form == Type::Optional && f.type.element &&
                f.type.element->fn_pointer()) {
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
        for (Unit* target : ci->UnitsNamed(structure->second->module_name)) {
            auto* f = check_target(target);
            if (aborted()) {
                return nullptr;
            }
            if (f) {
                return f;
            }
        }
    } else {
        for (const auto& target : program.units) {
            if (target->module.name != structure->second->module_name) {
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
        tables{structure->second->interface_methods.get(),
               named != structure->second ? named->interface_methods.get() : nullptr};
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
    if (type.string_view() && !match) {
        if (!fail_missing) {
            return nullptr;
        }
        sealed_missing_method("StringView", "std.string", {"StringView"}, name, span);
        return nullptr;
    }
    if (type.c_string() && !match) {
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
                if (entry.second.first && entry.second.first->conformance_qualifier &&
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
                qualified_candidate(qualified, module, structure->second->name, name, span);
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
        if (home != &module && (!f->public_symbol || foreign_package_only(*f, *home))) {
            fail_nonthrowing(s, "E0111",
                             "method '" + structure->second->name + '.' + name + "' is private",
                             span);
            return nullptr;
        }
        // The caller imports the impl's module, so its deep interface hash (cache key)
        // covers the impl (D569). L-DX.8: an impl in the receiver type's defining module is
        // reached via receiver-driven lookup without importing that module.
        bool imported = home == &module || home->name == named->module_name ||
                        home->name == structure->second->module_name;
        for (const auto& [alias, index] : unit.imports) {
            imported = imported || &program.units[index]->module == home;
        }
        if (!imported) {
            fail_nonthrowing(s, "E0102",
                             "method '" + structure->second->name + '.' + name +
                                 "' comes from an impl in module " + home->name + "; import " +
                                 home->name + " to call it",
                             span);
            return nullptr;
        }
        note_import_use(home);
        return usable(f);
    }
}

}  // namespace Agni
