#include "ir/RecordLayout.hpp"
#include "lowering/Backend.hpp"
#include "ir/TypeShape.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "utf8.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering {
IrType ir_type(IrTypes& types, const Program& program, const Type& t) {
    auto shape = IrShape(types, t, [&](const Type& named) -> std::optional<IrType> {
        if (named.m_Name == "void") {
            return types.void_type();
        }
        if (program.m_Structures) {
            // H3.1c: `distinct D: T` is T in every position (never a one-field wrapper).
            const auto found = program.m_Structures->find(named.m_Name.Str());
            if (found != program.m_Structures->end() && found->second->m_Distinct) {
                return ir_type(types, program, found->second->m_Fields[0].m_Type);
            }
        }
        if (program.m_Enumerations) {
            const auto found = program.m_Enumerations->find(named.m_Name.Str());
            if (found != program.m_Enumerations->end() && found->second->m_ReprType) {
                return ir_type(types, program, *found->second->m_ReprType);
            }
        }
        return types.named("crux_user_" + named.m_Name);
    });
    if (!shape) {
        types.fail("internal error: unsupported type reached LLVM lowering");
        return {};
    }
    return *shape;
}
IrType Backend::ir(const Type& t) {
    if (t.m_Form == Type::Form::Named && !t.m_Element) {
        const std::string_view key = t.m_Name.Str();
        if (const auto it = ir_named_cache.find(key); it != ir_named_cache.end()) {
            return it->second;
        }
        const IrType resolved = ir_type(types, program, t);
        if (resolved) {
            ir_named_cache.emplace(std::string(key), resolved);
        }
        return resolved;
    }
    if (t.Slice()) {
        return types.slice_type();
    }
    if (t.InterfaceReference() ||
        (t.m_Form == Type::Form::Owner && t.m_Element && t.m_Element->m_Form == Type::Form::Interface)) {
        return types.fat_ptr_type();
    }
    if (t.Reference() || t.m_Form == Type::Form::Owner || t.Pointer() || t.FnPointer() || t.NullNiche()) {
        return types.ptr();
    }
    return ir_type(types, program, t);
}
std::string Backend::ty(const Type& t) {
    return ir(t).text();
}
std::string Backend::text_global_name(const std::string& bytes) {
    auto found = text_constants.find(bytes);
    if (found == text_constants.end()) {
        auto name = "@.text." + std::to_string(text_constants.size());
        auto global = module.global(name, "private unnamed_addr constant",
                                    types.array(bytes.size() + 1, types.i8()), Init::bytes(bytes));
        found = text_constants.emplace(bytes, std::make_pair(global, name)).first;
    }
    return found->second.second;
}
Value Backend::text_view(const std::string& bytes) {
    (void)text_global_name(bytes);
    const auto& global = text_constants.at(bytes).first;
    auto view = fn.insert(fn.poison(types.slice_type()), global.value(types), 0);
    return fn.insert(view, fn.integer(types.i64(), std::to_string(bytes.size())), 1);
}
// R6a.9f: a `w"..."` literal's {ptr, len}: the UTF-8 text re-encoded as UTF-16 units in a
// `[n + 1 x i16]` constant (naturally 2-aligned, NUL unit last); len = n units.
Value Backend::wide_text_view(const std::string& bytes) {
    auto found = wide_constants.find(bytes);
    if (found == wide_constants.end()) {
        std::vector<Init> units;
        const auto* data = reinterpret_cast<const unsigned char*>(bytes.data());
        for (size_t at = 0; at < bytes.size();) {
            const auto scalar = crux_utf8_decode(data + at, bytes.size() - at);
            if (scalar.width == 0) {
                fail_internal("internal error: w\"\" literal is not valid UTF-8");
                return {};
            }
            at += scalar.width;
            if (scalar.value >= 0x10000) {
                const uint32_t v = scalar.value - 0x10000;
                units.push_back(Init::integer(std::to_string(0xD800 + (v >> 10))));
                units.push_back(Init::integer(std::to_string(0xDC00 + (v & 0x3FF))));
            } else {
                units.push_back(Init::integer(std::to_string(scalar.value)));
            }
        }
        units.push_back(Init::integer("0"));
        const auto count = units.size() - 1;
        auto name = "@.wtext." + std::to_string(wide_constants.size());
        const auto unit = types.integer(16);
        auto global = module.global(name, "private unnamed_addr constant",
                                    types.array(units.size(), unit), Init::array(unit, units));
        found = wide_constants.emplace(bytes, std::pair{global, count}).first;
    }
    auto view = fn.insert(fn.poison(types.literal({types.ptr(), types.i64()}, true)),
                          found->second.first.value(types), 0);
    return fn.insert(view, fn.integer(types.i64(), std::to_string(found->second.second)), 1);
}
Value Backend::embed_dir_view(const Expr& e) {
    const size_t count = e.m_Args.size() / 2;
    if (count == 0) {
        if (!embed_dir_empty) {
            embed_dir_empty = module.global("@.embed_dir.empty", "private unnamed_addr constant",
                                            types.i8(), Init::integer("0"));
        }
        auto view = fn.insert(fn.poison(types.literal({types.ptr(), types.i64()}, true)),
                              embed_dir_empty->value(types), 0);
        return fn.insert(view, fn.integer(types.i64(), "0"), 1);
    }
    const Type& elem_type = *e.m_Type.m_Element->m_Element;
    const auto elem_ir = ir(elem_type);
    const auto* elem_fields = types.fields(elem_ir);
    const auto sv_ir = elem_fields->at(0);
    const auto sv_slice_ir = types.fields(sv_ir)->at(0);
    const auto bytes_ir = elem_fields->at(1);
    std::vector<Init> entries;
    entries.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const std::string& path = e.m_Args[2 * i]->m_Text;
        const std::string& bytes = e.m_Args[2 * i + 1]->m_Text;
        const auto path_sym = text_global_name(path);
        const auto bytes_sym = text_global_name(bytes);
        auto sv_init = Init::record(
            sv_ir, {Init::record(sv_slice_ir, {Init::address(path_sym),
                                               Init::integer(std::to_string(path.size()))})});
        auto bytes_init = Init::record(
            bytes_ir, {Init::address(bytes_sym), Init::integer(std::to_string(bytes.size()))});
        entries.push_back(Init::record(elem_ir, {std::move(sv_init), std::move(bytes_init)}));
    }
    auto name = "@.embed_dir." + std::to_string(embed_dir_constants++);
    auto global = module.global(name, "private unnamed_addr constant", types.array(count, elem_ir),
                                Init::array(elem_ir, std::move(entries)));
    auto view = fn.insert(fn.poison(types.literal({types.ptr(), types.i64()}, true)),
                          global.value(types), 0);
    return fn.insert(view, fn.integer(types.i64(), std::to_string(count)), 1);
}
Addr Backend::type_label(const Type& type) {
    auto found = type_labels.find(type.m_Name);
    if (found != type_labels.end()) {
        return found->second;
    }
    auto name = "@.resource_type." + std::to_string(type_labels.size());
    auto label =
        module.global(name, "private unnamed_addr constant",
                      types.array(type.m_Name.Size() + 1, types.i8()), Init::bytes(type.m_Name));
    type_labels[type.m_Name] = label;
    return label;
}
std::string Backend::drop_name(const Type& type) {
    auto found = drop_names.find(type.m_Name);
    if (found != drop_names.end()) {
        return found->second;
    }
    // Named after the type, not a counter: every CGU that drops the type defines the same
    // helper, which the linker folds (D34).
    auto name = "crux_drop$" + type.m_Name;
    drop_names[type.m_Name] = name;
    drop_types.push_back(type);
    module.declare({name, types.void_type(), {types.ptr()}, {ir(type)}, {}});
    return name;
}
// Registers a named body on first use, so field access through the builder is checked, and
// declares it. A field's own named type is defined (recursively) while the body is built; a
// struct reaches itself only through a pointer, which never names the pointee.
void Backend::define_named(IrType named) {
    // `%crux_user_Res`, or `%"crux_user_Opt<i32>"` (llvm_name quotes a generic instance; an Agni
    if (has_failure()) {
        return;
    }
    // type name holds no `"` / `\` / control byte, so nothing inside is escaped).
    static constexpr std::string_view prefix = "%crux_user_";
    static constexpr std::string_view quoted = "%\"crux_user_";
    const auto& spelling = named.text();
    std::string name;
    if (spelling.starts_with(prefix)) {
        name = spelling.substr(prefix.size());
    } else if (spelling.starts_with(quoted) && spelling.size() > quoted.size() &&
               spelling.back() == '"') {
        name = spelling.substr(quoted.size(), spelling.size() - quoted.size() - 1);
    } else {
        fail_internal("internal error: IR type mismatch: unknown named type " + spelling);
        return;
    }
    std::vector<IrType> union_members;
    auto body = NamedBody(
        types, program, name,
        [&](const Type& field) -> std::optional<IrType> {
            // R9 step 4: a void payload field (`task::Poll<void>.ready`) is an empty record.
            if (field.m_Form == Type::Form::Named && field.m_Name == "void") {
                return types.literal({}, false);
            }
            return ir(field);
        },
        &union_members);
    if (!body) {
        if (has_failure()) {
            return;
        }
        fail_internal("internal error: IR type mismatch: no struct or enum " + name);
        return;
    }
    module.define_type(named, *body);
    if (!union_members.empty()) {
        types.set_union(named, std::move(union_members));
    }
    // H3.2a: a packed record's fields keep their own shapes + capped place alignment.
    if (program.m_Structures) {
        const auto found = program.m_Structures->find(name);
        const auto cap = found != program.m_Structures->end() && !found->second->m_CUnion
                             ? Layout::PackedCap(found->second->m_Annotations)
                             : 0;
        if (cap != 0) {
            std::vector<IrTypeNode::PackedMember> members;
            for (const auto& member : found->second->m_Fields) {
                const auto shape = ir(member.m_Type);
                const auto natural = types.alignment(shape);
                const auto align =
                    Layout::FieldAlignment(natural, *found->second, member, *program.m_Target);
                members.push_back({shape, align < natural ? align : 0});
            }
            types.set_packed(named, std::move(members));
        }
        // H3.3a slice 2: a bitfield record's fields at the engine's byte / bit places.
        if (found != program.m_Structures->end() && !found->second->m_CUnion &&
            Layout::HasBitfields(*found->second)) {
            const auto& record = *found->second;
            std::vector<StorageLayout> own;
            std::vector<IrType> shapes;
            own.reserve(record.m_Fields.size());
            shapes.reserve(record.m_Fields.size());
            for (const auto& member : record.m_Fields) {
                shapes.push_back(ir(member.m_Type));
                own.push_back(Layout::FieldLayout(
                    {types.alloc_size(shapes.back()), types.alignment(shapes.back())}, record,
                    member, *program.m_Target));
            }
            const auto places = Layout::CStructPlaces(record, own, *program.m_Target);
            std::vector<IrTypeNode::BitMember> members;
            members.reserve(record.m_Fields.size());
            for (size_t i = 0; i < record.m_Fields.size(); ++i) {
                const auto& at = places.fields[i];
                members.push_back({shapes[i], at.byte_offset, static_cast<unsigned>(at.bit_offset),
                                   static_cast<unsigned>(at.bit_width),
                                   record.m_Fields[i].m_Type.SignedInt()});
            }
            types.set_bits(named, std::move(members));
        }
    }
}
namespace {
Init constant_value(const Constant& c) {
    return c.m_Expr->m_FloatingConstant ? Init::floating(FloatingBits(*c.m_Expr->m_FloatingConstant))
                                     : Init::integer(WideDecimal(*c.m_Expr->m_Constant));
}
} // namespace
void Backend::declare_constants(const Unit& unit) {
    for (const auto& c : unit.m_Module.m_Constants) {
        if (StaticViewLiteral(c) || CompositeConstant(c)) {
            continue; // RF1.c (D1029), PF1.c: uses lower as the literal
        }
        constants[c.m_LinkName] =
            module.global('@' + c.m_LinkName, "internal constant", ir(c.m_Type), constant_value(c));
    }
}
Addr Backend::static_storage(const GlobalDeclaration& g, bool define) {
    ThreadLocal tls = ThreadLocal::none;
    if (g.m_PerThread) {
        // R8.5: an ELF / Mach-O executable (entry `main`, `agni test`, a fuzz target) takes
        // local-exec. Windows keeps the default: its access reads `_tls_index`, the reference
        // that links the CRT's TLS directory (`_tls_used`, libcmt tlssup); local-exec skips it
        // and the image gets no TLS directory at all (garbage per-thread data).
        const auto& root = program.m_Units[0]->m_Module.m_Functions;
        const bool executable =
            options.test || options.bench || !options.fuzz_target.empty() ||
            std::ranges::any_of(root, [](const auto& f) { return f.m_Name == "main"; });
        const bool windows = std::string_view{program.m_Target->os} == "windows";
        tls = executable && !windows ? ThreadLocal::local_exec : ThreadLocal::general_dynamic;
    }
    return module.static_storage('@' + g.m_LinkName, ir(g.m_Type), g.m_Size, &g.m_Image, define,
                                 g.m_Writable, g.m_Align, tls);
}
void Backend::define_statics() {
    if (!cgu.statics) {
        return;
    }
    for (size_t index = 0; index < program.m_Units.size(); ++index) {
        if (!cgu.whole_program && index != cgu.unit) {
            continue;
        }
        for (const auto& g : program.m_Units[index]->m_Module.m_Globals) {
            if (g.m_IsStatic) {
                constants[g.m_LinkName] = static_storage(g, true);
            }
        }
    }
}
const Addr& Backend::constant(const std::string& link_name) {
    auto found = constants.find(link_name);
    if (found != constants.end()) {
        return found->second;
    }
    const auto imported = partition.constants.find(link_name);
    if (imported == partition.constants.end()) {
        // R6a.7 slice 4: an `extern C let / var` is an external global, never folded (spec 14);
        // `@link::dllimport` on Windows reads it through the import table (`__imp_name`).
        if (const auto foreign = partition.foreign_globals.find(link_name);
            foreign != partition.foreign_globals.end()) {
            const auto& g = *foreign->second;
            const bool dllimport = g.m_Dllimport && std::string_view{program.m_Target->os} == "windows";
            return constants[link_name] =
                       module.external_global('@' + link_name, ir(g.m_Type), dllimport);
        }
        // H4.3: a static another CGU defines.
        if (const auto other = partition.statics.find(link_name);
            other != partition.statics.end()) {
            return constants[link_name] = static_storage(*other->second, false);
        }
        fail_internal("internal error: IR type mismatch: unknown constant @" + link_name);
        static const Addr k_Empty{};
        return k_Empty;
    }
    const auto& c = *imported->second;
    return constants[link_name] =
               module.global('@' + link_name, "private constant", ir(c.m_Type), constant_value(c));
}
} // namespace Agni::Lowering
