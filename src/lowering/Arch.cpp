// H7.5 vendor intrinsics (spec 15 SIMD rule 9, D-H7.7): `x86_64::_mm_add_ps(a, b)` calls
// an internal `alwaysinline` thunk `@crux.arch._mm_add_ps` carrying the row's target features,
// whose body replays the clang -O1 IR the generator recorded (arch_intrinsics.inc). The thunk
// is clang's own shape: a caller with the features inlines it (LLVM rule), one without them
// keeps a real call (correct under `unsafe` / a has_feature guard). Vectors over 16 bytes cross
// by pointer (pointee + sret) so a caller without AVX never passes YMM / ZMM registers.
#include "arch_intrinsics.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "target.hpp"

#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{

void RecipeError(const IrTypes& types, std::string_view row, std::string_view what)
{
    types.Fail("internal error: vendor intrinsic " + std::string(row) + ": " + std::string(what));
}

auto Trim(std::string_view s) -> std::string_view
{
    while (!s.empty() && s.front() == ' ')
    {
        s.remove_prefix(1);
    }
    while (!s.empty() && s.back() == ' ')
    {
        s.remove_suffix(1);
    }
    return s;
}

auto Number(const IrTypes& types, std::string_view text, std::string_view row) -> uint64_t
{
    uint64_t value = 0;
    const auto [k_End, k_Ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (k_Ec != std::errc{} || k_End != text.data() + text.size())
    {
        RecipeError(types, row, "number '" + std::string(text) + "'");
        return 0;
    }
    return value;
}

// Wider than an XMM register: crosses the thunk boundary by pointer.
auto Wide(class IrType t) -> bool
{
    if (t->m_Kind != IrTypeNode::Kind::Vector)
    {
        return false;
    }
    const auto k_Lane = t->m_Element;
    const uint64_t k_Bits = k_Lane->m_Kind == IrTypeNode::Kind::Int      ? k_Lane->m_Bits
                            : k_Lane->m_Kind == IrTypeNode::Kind::Double ? 64
                            : k_Lane->m_Kind == IrTypeNode::Kind::Float  ? 32
                                                                         : 16;
    return k_Bits * t->m_Length > 128;
}

struct Replay
{
    IrTypes& m_Types;
    FunctionBuilder& m_Fn;
    std::string_view m_Row;
    std::unordered_map<std::string, Value> m_Values;

    auto Type(std::string_view text) -> class IrType
    {
        text = Trim(text);
        if (text == "void")
        {
            return m_Types.VoidType();
        }
        if (text == "ptr")
        {
            return m_Types.Ptr();
        }
        if (text == "float")
        {
            return m_Types.F32();
        }
        if (text == "double")
        {
            return m_Types.F64();
        }
        if (text.size() > 1 && text[0] == 'i')
        {
            return m_Types.Integer(static_cast<unsigned>(Number(m_Types, text.substr(1), m_Row)));
        }
        if (text.size() > 2 && text.front() == '<' && text.back() == '>')
        {
            const auto k_X = text.find(" x ");
            if (k_X == std::string_view::npos)
            {
                RecipeError(m_Types, m_Row, "vector type '" + std::string(text) + "'");
                return {};
            }
            const auto k_Lanes = Number(m_Types, text.substr(1, k_X - 1), m_Row);
            const auto k_Elem = Type(text.substr(k_X + 3, text.size() - k_X - 4));
            if (m_Types.HasError())
            {
                return {};
            }
            return m_Types.Vector(k_Lanes, k_Elem);
        }
        RecipeError(m_Types, m_Row, "type '" + std::string(text) + "'");
        return {};
    }
    // `T operand` -> its type and operand text (the type is one token or one `<..>` group).
    auto Typed(std::string_view text) -> std::pair<IrType, std::string_view>
    {
        text = Trim(text);
        size_t end = 0;
        if (!text.empty() && text[0] == '<')
        {
            end = text.find('>') + 1;
        }
        else
        {
            end = text.find(' ');
        }
        if (end == 0 || end == std::string_view::npos || end >= text.size())
        {
            RecipeError(m_Types, m_Row, "operand '" + std::string(text) + "'");
            return {{}, {}};
        }
        return {Type(text.substr(0, end)), Trim(text.substr(end))};
    }
    auto Zero(IrType t) -> Value
    {
        if (!t || m_Types.HasError())
        {
            return {};
        }
        if (t->m_Kind == IrTypeNode::Kind::Vector)
        {
            return m_Fn.Splat(Zero(t->m_Element), t->m_Length);
        }
        if (t->m_Kind == IrTypeNode::Kind::Int)
        {
            return m_Fn.Integer(t, "0");
        }
        return m_Fn.FloatingConstant(t, "0x0000000000000000");
    }
    auto Operand(IrType t, std::string_view text) -> Value
    {
        if (!t || m_Types.HasError())
        {
            return {};
        }
        text = Trim(text);
        if (text.starts_with('%'))
        {
            const auto k_Found = m_Values.find(std::string(text));
            if (k_Found == m_Values.end())
            {
                RecipeError(m_Types, m_Row, "unknown value " + std::string(text));
                return {};
            }
            return k_Found->second;
        }
        if (text == "poison")
        {
            return m_Fn.Poison(t);
        }
        if (text == "zeroinitializer")
        {
            return Zero(t);
        }
        if (text == "true" || text == "false")
        {
            return m_Fn.Boolean(text == "true");
        }
        if (text.starts_with("0x"))
        {
            return m_Fn.FloatingConstant(t, std::string(text));
        }
        if (text.starts_with("splat ("))
        {
            const auto [k_Lane, k_Value] = Typed(text.substr(7, text.size() - 8));
            return m_Fn.Splat(Operand(k_Lane, k_Value), t->m_Length);
        }
        if (text.starts_with('<'))
        {
            Value built = m_Fn.Poison(t);
            uint64_t index = 0;
            for (const auto k_Element : split_arch_list(text.substr(1, text.size() - 2)))
            {
                const auto [k_Lane, k_Value] = Typed(k_Element);
                built = m_Fn.InsertElement(built, Operand(k_Lane, k_Value),
                                           m_Fn.Integer(m_Types.I64(), std::to_string(index++)));
            }
            return built;
        }
        return m_Fn.Integer(t, std::string(text));
    }
    auto TypedOperand(std::string_view text) -> Value
    {
        const auto [k_T, k_Value] = Typed(text);
        return Operand(k_T, k_Value);
    }
    auto Mask(std::string_view text) -> std::vector<uint32_t>
    {
        const auto [k_T, k_Value] = Typed(text);
        if (!k_T || m_Types.HasError())
        {
            return {};
        }
        if (k_Value == "zeroinitializer")
        {
            return std::vector<uint32_t>(k_T->m_Length, 0);
        }
        if (k_Value.starts_with("splat ("))
        {
            const auto [k_Lane, k_LaneValue] = Typed(k_Value.substr(7, k_Value.size() - 8));
            return std::vector<uint32_t>(k_T->m_Length, static_cast<uint32_t>(Number(m_Types, k_LaneValue, m_Row)));
        }
        std::vector<uint32_t> lanes;
        for (const auto k_Element : split_arch_list(k_Value.substr(1, k_Value.size() - 2)))
        {
            const auto k_Lane = Typed(k_Element).second;
            // A poison lane picks lane 0: defined where clang's is undefined, never less correct.
            // The mask text then differs from clang's (`i32 0` for `i32 poison`), so an IR diff
            // vs clang (H7.5 check, debt `## H7.5 slice 1`) must normalize poison mask lanes.
            lanes.push_back(k_Lane == "poison" ? 0 : static_cast<uint32_t>(Number(m_Types, k_Lane, m_Row)));
        }
        return lanes;
    }
    // `binop T a, b` / `icmp pred T a, b`: the two operands of type T.
    auto Pair(std::string_view rest) -> std::pair<Value, Value>
    {
        const auto [k_T, k_Ops] = Typed(rest);
        if (!k_T || m_Types.HasError())
        {
            return {{}, {}};
        }
        const auto k_Parts = split_arch_list(k_Ops);
        if (k_Parts.size() != 2)
        {
            RecipeError(m_Types, m_Row, "operands '" + std::string(rest) + "'");
            return {{}, {}};
        }
        return {Operand(k_T, k_Parts[0]), Operand(k_T, k_Parts[1])};
    }
    static auto Binop(std::string_view op) -> std::optional<BinOp>
    {
        static const std::unordered_map<std::string_view, BinOp> k_Ops{
            {"add", BinOp::Add},   {"sub", BinOp::Sub},   {"mul", BinOp::Mul},   {"and", BinOp::And},
            {"or", BinOp::Or},     {"xor", BinOp::Xor},   {"shl", BinOp::Shl},   {"lshr", BinOp::LShr},
            {"ashr", BinOp::AShr}, {"fadd", BinOp::FAdd}, {"fsub", BinOp::FSub}, {"fmul", BinOp::FMul},
            {"fdiv", BinOp::FDiv}, {"udiv", BinOp::UDiv}, {"sdiv", BinOp::SDiv}, {"urem", BinOp::URem},
            {"srem", BinOp::SRem}};
        const auto k_Found = k_Ops.find(op);
        return k_Found == k_Ops.end() ? std::nullopt : std::optional<BinOp>{k_Found->second};
    }
    static auto Castop(std::string_view op) -> std::optional<CastOp>
    {
        static const std::unordered_map<std::string_view, CastOp> k_Ops{
            {"bitcast", CastOp::Bitcast}, {"sext", CastOp::Sext},     {"zext", CastOp::Zext},
            {"trunc", CastOp::Trunc},     {"sitofp", CastOp::SIToFP}, {"uitofp", CastOp::UIToFP},
            {"fptosi", CastOp::FPToSI},   {"fptoui", CastOp::FPToUI}, {"fptrunc", CastOp::FPTrunc},
            {"fpext", CastOp::FPExt}};
        const auto k_Found = k_Ops.find(op);
        return k_Found == k_Ops.end() ? std::nullopt : std::optional<CastOp>{k_Found->second};
    }
    auto Ipred(std::string_view p) -> Pred
    {
        static const std::unordered_map<std::string_view, Pred> k_Preds{
            {"eq", Pred::Eq},   {"ne", Pred::Ne},   {"slt", Pred::Slt}, {"sle", Pred::Sle}, {"sgt", Pred::Sgt},
            {"sge", Pred::Sge}, {"ult", Pred::Ult}, {"ule", Pred::Ule}, {"ugt", Pred::Ugt}, {"uge", Pred::Uge}};
        const auto k_Found = k_Preds.find(p);
        if (k_Found == k_Preds.end())
        {
            RecipeError(m_Types, m_Row, "icmp " + std::string(p));
            return Pred::Eq;
        }
        return k_Found->second;
    }
    auto Fpred(std::string_view p) -> FPred
    {
        static const std::unordered_map<std::string_view, FPred> k_Preds{
            {"oeq", FPred::Oeq}, {"une", FPred::Une}, {"olt", FPred::Olt}, {"ole", FPred::Ole},
            {"ogt", FPred::Ogt}, {"oge", FPred::Oge}, {"uno", FPred::Uno}};
        const auto k_Found = k_Preds.find(p);
        if (k_Found == k_Preds.end())
        {
            RecipeError(m_Types, m_Row, "fcmp " + std::string(p));
            return FPred::Oeq;
        }
        return k_Found->second;
    }
    // `ptr %p, align A` -> the pointer and A.
    auto Place(std::string_view text) -> std::pair<Value, unsigned>
    {
        const auto k_Parts = split_arch_list(text);
        if (k_Parts.size() != 2 || !k_Parts[1].starts_with("align "))
        {
            RecipeError(m_Types, m_Row, "place '" + std::string(text) + "'");
            return {{}, 0};
        }
        return {TypedOperand(k_Parts[0]), static_cast<unsigned>(Number(m_Types, Trim(k_Parts[1].substr(6)), m_Row))};
    }
    // One body line; returns the `ret` value line's value (nullopt otherwise / `ret void`).
    auto ReplayLine(std::string_view text, std::optional<Value>& returned) -> bool
    {
        if (m_Types.HasError())
        {
            return true;
        }
        if (text == "ret void")
        {
            return true;
        }
        if (text.starts_with("ret "))
        {
            returned = TypedOperand(text.substr(4));
            return true;
        }
        if (text.starts_with("store "))
        {
            const auto k_Comma = split_arch_list(text.substr(6));
            if (k_Comma.size() != 3)
            {
                RecipeError(m_Types, m_Row, "store");
                return true;
            }
            const auto k_Value = TypedOperand(k_Comma[0]);
            const auto [k_Pointer, k_Align] = Place(std::string(k_Comma[1]) + ", " + std::string(k_Comma[2]));
            if (m_Types.HasError())
            {
                return true;
            }
            m_Fn.RawStore(k_Value, k_Pointer, k_Align, false);
            return false;
        }
        const auto k_Eq = text.find(" = ");
        if (k_Eq == std::string_view::npos)
        {
            RecipeError(m_Types, m_Row, "line '" + std::string(text) + "'");
            return true;
        }
        const std::string k_Dest(text.substr(0, k_Eq));
        auto rest = text.substr(k_Eq + 3);
        const auto k_Space = rest.find(' ');
        const auto k_Op = rest.substr(0, k_Space);
        rest = rest.substr(k_Space + 1);
        Value result;
        if (const auto k_B = Binop(k_Op))
        {
            const auto [k_A, k_C] = Pair(rest);
            result = m_Fn.Binary(*k_B, k_A, k_C);
        }
        else if (k_Op == "fneg")
        {
            result = m_Fn.Fneg(TypedOperand(rest));
        }
        else if (const auto k_Cast = Castop(k_Op))
        {
            const auto k_To = rest.rfind(" to ");
            result = m_Fn.Cast(*k_Cast, TypedOperand(rest.substr(0, k_To)), Type(rest.substr(k_To + 4)));
        }
        else if (k_Op == "icmp" || k_Op == "fcmp")
        {
            const auto k_PredEnd = rest.find(' ');
            const auto k_Pred = rest.substr(0, k_PredEnd);
            const auto [k_A, k_C] = Pair(rest.substr(k_PredEnd + 1));
            result = k_Op == "icmp" ? m_Fn.Icmp(Ipred(k_Pred), k_A, k_C) : m_Fn.Fcmp(Fpred(k_Pred), k_A, k_C);
        }
        else if (k_Op == "select")
        {
            const auto k_Parts = split_arch_list(rest);
            result = m_Fn.Select(TypedOperand(k_Parts.at(0)), TypedOperand(k_Parts.at(1)), TypedOperand(k_Parts.at(2)));
        }
        else if (k_Op == "insertelement")
        {
            const auto k_Parts = split_arch_list(rest);
            result = m_Fn.InsertElement(TypedOperand(k_Parts.at(0)), TypedOperand(k_Parts.at(1)),
                                        TypedOperand(k_Parts.at(2)));
        }
        else if (k_Op == "extractelement")
        {
            const auto k_Parts = split_arch_list(rest);
            result = m_Fn.ExtractElement(TypedOperand(k_Parts.at(0)), TypedOperand(k_Parts.at(1)));
        }
        else if (k_Op == "shufflevector")
        {
            const auto k_Parts = split_arch_list(rest);
            result = m_Fn.Shuffle(TypedOperand(k_Parts.at(0)), TypedOperand(k_Parts.at(1)), Mask(k_Parts.at(2)));
        }
        else if (k_Op == "load")
        {
            const auto k_Comma = rest.find(", ");
            const auto [k_Pointer, k_Align] = Place(rest.substr(k_Comma + 2));
            result = m_Fn.RawLoad(Type(rest.substr(0, k_Comma)), k_Pointer, k_Align, false);
        }
        else if (k_Op == "call")
        {
            const auto k_At = rest.find(" @");
            const auto k_Open = rest.find('(', k_At);
            const auto k_Returns = Type(rest.substr(0, k_At));
            const std::string k_Callee(rest.substr(k_At + 2, k_Open - k_At - 2));
            std::vector<Value> arguments;
            for (const auto k_Arg : split_arch_list(rest.substr(k_Open + 1, rest.size() - k_Open - 2)))
            {
                arguments.push_back(TypedOperand(k_Arg));
            }
            result = m_Fn.IntrinsicCall(k_Callee, k_Returns, arguments);
        }
        else
        {
            RecipeError(m_Types, m_Row, "opcode '" + std::string(k_Op) + "'");
            return true;
        }
        if (m_Types.HasError())
        {
            return true;
        }
        m_Values[k_Dest] = result;
        return false;
    }
};

// `crux.arch._mm_add_ps`; an immediate row gets one thunk per value (`.._mm_shuffle_ps.27`,
// negative `.m3`), since the value changes the IR (D-C395).
auto ThunkName(const ArchIntrinsic& row, long long immediate) -> std::string
{
    std::string name = "crux.arch." + std::string(row.name);
    if (row.imm >= 0)
    {
        name += immediate < 0 ? ".m" + std::to_string(-immediate) : "." + std::to_string(immediate);
    }
    return name;
}

} // namespace

auto Backend::VendorThunk(const ArchIntrinsic& row, long long immediate) -> const Callee&
{
    const std::string k_Name = ThunkName(row, immediate);
    if (m_VendorThunks.insert(k_Name).second)
    {
        Replay parse{m_Types, m_Fn, row.name, {}};
        Callee thunk{k_Name, parse.Type(row.ir_result), {}, {}, {}};
        if (HasFailure())
        {
            return m_Module.LookupCallee(k_Name);
        }
        if (Wide(thunk.m_Result))
        {
            thunk.m_Sret = thunk.m_Result;
            thunk.m_Result = m_Types.VoidType();
        }
        for (const auto k_Param : split_arch_list(row.ir_params))
        {
            const auto k_T = parse.Type(k_Param);
            if (HasFailure())
            {
                return m_Module.LookupCallee(k_Name);
            }
            thunk.m_Params.push_back(Wide(k_T) ? m_Types.Ptr() : k_T);
            thunk.m_Pointees.push_back(Wide(k_T) ? k_T : IrType());
        }
        m_Module.Declare(thunk);
        m_VendorQueue.emplace_back(&row, immediate);
    }
    return m_Module.LookupCallee(k_Name);
}

void Backend::EmitVendorThunk(const ArchIntrinsic& row, long long immediate)
{
    const auto& callee = m_Module.LookupCallee(ThunkName(row, immediate));
    std::vector<Parameter> parameters;
    parameters.reserve(callee.m_Params.size());
    for (size_t i = 0; i < callee.m_Params.size(); ++i)
    {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    Attributes attributes;
    attributes.m_Kinds.push_back(Attribute::AlwaysInline);
    std::vector<std::string> features;
    for (const auto k_Feature : split_arch_list(row.features))
    {
        features.emplace_back(k_Feature);
    }
    attributes.m_Strings.emplace_back("target-features", llvm_function_features(m_Program.m_Build, features));
    m_Fn.Define("internal", callee, parameters, attributes);
    if (Debug())
    {
        m_Sink.DebugArtificial(callee.m_Name);
    }
    Replay replay{m_Types, m_Fn, row.name, {}};
    for (size_t i = 0; i < callee.m_Params.size(); ++i)
    {
        const auto k_Arg = "%a" + std::to_string(i);
        replay.m_Values["%" + std::to_string(i)] =
            callee.m_Pointees[i] ? m_Fn.Load(m_Fn.ParamAddr(k_Arg, callee.m_Pointees[i])) : m_Fn.Argument(k_Arg);
    }
    std::optional<Value> returned;
    const auto k_TextBody = arch_immediate_body(row, immediate);
    if (!k_TextBody)
    {
        RecipeError(m_Types, row.name, "immediate " + std::to_string(immediate) + " refused"); // E0852
        CloseFunction();
        return;
    }
    std::string_view body = *k_TextBody;
    while (!body.empty() && !HasFailure())
    {
        const auto k_End = body.find('\n');
        const auto k_Text = body.substr(0, k_End);
        body = k_End == std::string_view::npos ? std::string_view{} : body.substr(k_End + 1);
        if (replay.ReplayLine(k_Text, returned))
        {
            break;
        }
    }
    if (HasFailure())
    {
        CloseFunction();
        return;
    }
    if (callee.m_Sret && returned)
    {
        m_Fn.Store(*returned, m_Fn.ParamAddr("%ret", callee.m_Sret));
        m_Fn.Ret();
    }
    else if (returned)
    {
        m_Fn.Ret(*returned);
    }
    else
    {
        m_Fn.Ret();
    }
    CloseFunction();
}

auto Backend::VendorCall(const Expr& e) -> Value
{
    // The checker refused (E0802) a row of another arch's module, so the target's table has it.
    const auto* row = find_arch_intrinsic(m_Program.m_Target->arch, std::string_view(e.m_Text).substr(12));
    if (!row)
    {
        RecipeError(m_Types, e.m_Text, "no table row");
        return {};
    }
    long long immediate = 0;
    if (row->imm >= 0)
    { // checked constant (E0852); the thunk bakes it in, no argument
        immediate = static_cast<long long>(*e.m_Args.at(static_cast<size_t>(row->imm))->m_Constant);
    }
    const auto& callee = VendorThunk(*row, immediate);
    if (HasFailure())
    {
        return {};
    }
    std::vector<Arg> arguments;
    for (size_t i = 0, slotIndex = 0; i < e.m_Args.size(); ++i)
    {
        if (static_cast<int>(i) == row->imm)
        {
            continue;
        }
        const auto k_Value = Expression(*e.m_Args[i]);
        const size_t k_Param = slotIndex++;
        if (callee.m_Pointees[k_Param])
        {
            const auto k_Slot = Scratch(e.m_Args[i]->m_Type);
            m_Fn.Store(k_Value, k_Slot);
            arguments.emplace_back(k_Slot, m_Types);
        }
        else
        {
            arguments.emplace_back(k_Value);
        }
    }
    if (callee.m_Sret)
    {
        const auto k_Dest = Scratch(e.m_Type);
        m_Fn.Call(callee, arguments, &k_Dest);
        return m_Fn.Load(k_Dest);
    }
    if (const auto k_Result = m_Fn.Call(callee, arguments))
    {
        return *k_Result;
    }
    return {};
}

} // namespace Agni::Lowering
