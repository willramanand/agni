#pragma once

#include "const_eval.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::const_eval::internal {

inline Wide low_of(const Type& t) {
    if (t.m_Name == "bool" || !t.SignedInt()) {
        return 0;
    }
    return -(Wide{1} << (t.Bits() - 1));
}

inline Wide high_of(const Type& t) {
    if (t.m_Name == "bool") {
        return 1;
    }
    return t.SignedInt() ? (Wide{1} << (t.Bits() - 1)) - 1 : (Wide{1} << t.Bits()) - 1;
}

// Two's complement truncation to t's width (wrapping operators, `<<`, `~`).
inline Wide wrap(Wide v, const Type& t) {
    using Bits = unsigned _BitInt(256);
    const Bits r = static_cast<Bits>(v) & ((Bits{1} << t.Bits()) - 1);
    return t.SignedInt() && r > static_cast<Bits>(high_of(t))
               ? static_cast<Wide>(r) - (Wide{1} << t.Bits())
               : static_cast<Wide>(r);
}

inline bool scalar(const Type& t) {
    return t.m_Form == Type::Form::Named &&
           (t.Integer() || t.Floating() || t.m_Name == "bool" || t.Character());
}

inline bool floating(const Type& t) {
    return t.m_Form == Type::Form::Named && t.Floating();
}

// L-7 slice 4b: what a Machine value may hold: scalars, `StringView` literals, sized arrays of them
// and named (struct) types. A struct's fields are not checked here: any value built in a body comes
// from the constructs the Subset admits, so a field the Machine cannot fill fails evaluation
// (E0835 at the constant), not the run-time fn.
inline bool runnable(const Type& t, bool allow_type_param = false) {
    if (allow_type_param && t.m_Form == Type::Form::Parameter) {
        return true;
    }
    if (t.m_Form == Type::Form::Array) {
        return t.m_Length != Type::k_Unsized && t.m_Element && runnable(*t.m_Element, allow_type_param);
    }
    if (t.m_Form == Type::Form::Optional) {
        return t.m_Element && runnable(*t.m_Element, allow_type_param);
    }
    return t.m_Form == Type::Form::Named && t.m_Name != "void" &&
           (scalar(t) || t.StringView() || (!t.Integer() && !t.Floating()));
}

inline bool is_std_meta_builtin(const Expr& e, const Program* program = nullptr) {
    if (e.m_Kind != Expr::Kind::Call || !e.m_InstanceCall || !e.m_InstanceCall->m_Generic ||
        !e.m_InstanceCall->m_Generic->m_Builtin) {
        return false;
    }
    const Function* g = e.m_InstanceCall->m_Generic;
    return (program ? program->BuiltinFamily(*g) : g->BoundBuiltin()) == BuiltinFamily::Meta;
}

inline std::string short_type_name(const Program& program, const Type& t) {
    if (t.m_Form == Type::Form::Named) {
        if (const auto st = program.m_Structures->find(t.m_Name); st != program.m_Structures->end()) {
            return st->second->m_Name;
        }
        if (const auto en = program.m_Enumerations->find(t.m_Name); en != program.m_Enumerations->end()) {
            return en->second->m_Name;
        }
    }
    return DisplayType(t);
}

// L-7 slice 4: a float travels as its f64 bit pattern; f32 results round through float
// after each operation (exact for + - * / from double, so it matches f32 hardware).
inline Wide encode(double v, const Type& t) {
    if (t.Bits() == 32) {
        v = static_cast<double>(static_cast<float>(v));
    }
    return Wide(std::bit_cast<uint64_t>(v));
}

struct Failure {
    std::string why;
    Span at;
    Failure(std::string reason, Span where) : why(std::move(reason)), at(where) {}
};

enum class Flow { Normal, Break, Continue, Return };

struct Machine {
    const Resolve& resolve;
    uint64_t steps = 0;
    int depth = 0;
    std::unordered_map<int, Value>* locals = nullptr;
    const Value* place_value = nullptr; // `x op= v`: x, read in place while v runs
    Value returned{};
    // L-7 slice 6: the generic const fn running now (nullptr = none) and its type arguments.
    const Generics* generics = nullptr;
    const Function* instance_of = nullptr;
    std::vector<Type> instance_args{};
    struct MetaScope {
        enum class Kind { StructField, Variant, VariantField, Method };
        Kind kind = Kind::StructField;
        int symbol = 0;
        std::string param_name;
        Type target_type;
        Type field_type;
        size_t index = 0;
        const Structure* structure = nullptr;
        const Enumeration* enumeration = nullptr;
        size_t variant_index = 0;
        const Function* method = nullptr;
        std::string method_short_name;
    };
    std::vector<MetaScope> meta_scopes{};
    std::optional<Failure> failure{};

    const MetaScope* find_meta_scope(int sym) const;
    Type substitute_meta(const Type& t) const;
    Type concrete(const Type& t) const;

    bool failed() const noexcept {
        return failure.has_value();
    }
    void fail(std::string why, Span at);
    bool charge(uint64_t n, Span at);
    bool tick(Span at);
    static uint64_t cells(const Value& v);
    Value copied(const Value& v, Span at);
    Value zero_value(const Type& t, Span at);
    Wide checked(Wide v, const Type& t, const std::string& op, Span at);
    Wide binary(const Expr& e);
    Wide float_binary(const Expr& e, double a, double b);
    Wide value(const Expr& e);
    Value* place(const Expr& e);
    Value* part(Value& base, const Expr& e);
    Value aggregate(const Expr& e);
    Value eval(const Expr& e);
    Value annotation_lookup(const std::vector<UserAnnotation>* list, const Type& ann,
                            bool has_only);
    Value meta_call(const Expr& e);
    const MatchArm* select(const Expr& e);
    Value invoke(const Function& f, std::vector<Value> args, Span at,
                 std::vector<Type> type_args = {});
    Flow statements(const std::vector<S>& list);
    Flow const_for_statement(const Stmt& st);
    Flow statement(const Stmt& st);
};

} // namespace Agni::const_eval::internal
