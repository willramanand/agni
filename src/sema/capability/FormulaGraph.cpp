#include "sema/capability/FormulaGraph.hpp"

#include "language/Capabilities.hpp"
#include "model/Type.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni
{

CapFormulaGraph::CapFormulaGraph()
{
    m_Nodes.push_back({CapFormulaNode::Op::ConstFalse, 0, 0, 0, 0});
    m_Nodes.push_back({CapFormulaNode::Op::ConstTrue, 0, 0, 0, 0});
}

auto CapFormulaGraph::InternNode(const CapFormulaNode& node) -> uint32_t
{
    if (node.m_Op == CapFormulaNode::Op::ConstFalse)
    {
        return k_False;
    }
    if (node.m_Op == CapFormulaNode::Op::ConstTrue)
    {
        return k_True;
    }
    const NodeKey k_Key{static_cast<uint8_t>(node.m_Op), node.m_Prop, node.m_ParamIndex, node.m_Lhs, node.m_Rhs};
    const auto [k_It, k_Fresh] = m_InternMap.emplace(k_Key, static_cast<uint32_t>(m_Nodes.size()));
    if (k_Fresh)
    {
        m_Nodes.push_back(node);
    }
    return k_It->second;
}

auto CapFormulaGraph::MakeParam(uint16_t paramIndex, CapProp prop) -> uint32_t
{
    return InternNode({CapFormulaNode::Op::Param, static_cast<uint8_t>(prop), paramIndex, 0, 0});
}

auto CapFormulaGraph::MakeParamOpt(uint16_t paramIndex, bool isOpt) -> uint32_t
{
    return InternNode(
        {isOpt ? CapFormulaNode::Op::ParamIsOptional : CapFormulaNode::Op::ParamNotOptional, 0, paramIndex, 0, 0});
}

auto CapFormulaGraph::MakeParamNotLinear(uint16_t paramIndex) -> uint32_t
{
    return InternNode({CapFormulaNode::Op::ParamNotLinear, 0, paramIndex, 0, 0});
}

auto CapFormulaGraph::MakeAnd(uint32_t a, uint32_t b) -> uint32_t
{
    if (a == k_False || b == k_False)
    {
        return k_False;
    }
    if (a == k_True)
    {
        return b;
    }
    if (b == k_True || a == b)
    {
        return a;
    }
    if (a > b)
    {
        std::swap(a, b);
    }
    return InternNode({CapFormulaNode::Op::And, 0, 0, a, b});
}

auto CapFormulaGraph::MakeOr(uint32_t a, uint32_t b) -> uint32_t
{
    if (a == k_True || b == k_True)
    {
        return k_True;
    }
    if (a == k_False)
    {
        return b;
    }
    if (b == k_False || a == b)
    {
        return a;
    }
    if (a > b)
    {
        std::swap(a, b);
    }
    return InternNode({CapFormulaNode::Op::Or, 0, 0, a, b});
}

auto InvertFormula(CapFormulaGraph& graph, uint32_t rootId, std::unordered_map<uint32_t, uint32_t>& memo) -> uint32_t
{
    if (rootId == CapFormulaGraph::k_False)
    {
        return CapFormulaGraph::k_True;
    }
    if (rootId == CapFormulaGraph::k_True)
    {
        return CapFormulaGraph::k_False;
    }
    if (rootId >= graph.m_Nodes.size())
    {
        return CapFormulaGraph::k_True;
    }
    if (const auto k_Hit = memo.find(rootId); k_Hit != memo.end())
    {
        return k_Hit->second;
    }
    struct Frame
    {
        uint32_t m_Id;
        bool m_Post;
    };
    std::vector<Frame> stack;
    stack.push_back({rootId, false});
    while (!stack.empty())
    {
        const auto [k_Id, k_Post] = stack.back();
        stack.pop_back();
        if (k_Id == CapFormulaGraph::k_False)
        {
            memo.emplace(k_Id, CapFormulaGraph::k_True);
            continue;
        }
        if (k_Id == CapFormulaGraph::k_True)
        {
            memo.emplace(k_Id, CapFormulaGraph::k_False);
            continue;
        }
        if (memo.contains(k_Id) || k_Id >= graph.m_Nodes.size())
        {
            continue;
        }
        const CapFormulaNode k_Node = graph.m_Nodes[k_Id];
        if (!k_Post && (k_Node.m_Op == CapFormulaNode::Op::And || k_Node.m_Op == CapFormulaNode::Op::Or))
        {
            stack.push_back({k_Id, true});
            if (!memo.contains(k_Node.m_Rhs))
            {
                stack.push_back({k_Node.m_Rhs, false});
            }
            if (!memo.contains(k_Node.m_Lhs))
            {
                stack.push_back({k_Node.m_Lhs, false});
            }
            continue;
        }
        uint32_t result = CapFormulaGraph::k_True;
        switch (k_Node.m_Op)
        {
        case CapFormulaNode::Op::ConstFalse:
            result = CapFormulaGraph::k_True;
            break;
        case CapFormulaNode::Op::ConstTrue:
            result = CapFormulaGraph::k_False;
            break;
        case CapFormulaNode::Op::Param:
            if (k_Node.m_Prop == static_cast<uint8_t>(CapProp::Linear))
            {
                result = graph.MakeParamNotLinear(k_Node.m_ParamIndex);
            }
            break;
        case CapFormulaNode::Op::ParamIsOptional:
            result = graph.MakeParamOpt(k_Node.m_ParamIndex, false);
            break;
        case CapFormulaNode::Op::ParamNotOptional:
            result = graph.MakeParamOpt(k_Node.m_ParamIndex, true);
            break;
        case CapFormulaNode::Op::ParamNotLinear:
            result = graph.MakeParam(k_Node.m_ParamIndex, CapProp::Linear);
            break;
        case CapFormulaNode::Op::And:
        {
            const auto k_Lit = memo.find(k_Node.m_Lhs);
            const auto k_Rit = memo.find(k_Node.m_Rhs);
            const uint32_t k_L = k_Lit != memo.end() ? k_Lit->second : CapFormulaGraph::k_True;
            const uint32_t k_R = k_Rit != memo.end() ? k_Rit->second : CapFormulaGraph::k_True;
            result = graph.MakeOr(k_L, k_R);
            break;
        }
        case CapFormulaNode::Op::Or:
        {
            const auto k_Lit = memo.find(k_Node.m_Lhs);
            const auto k_Rit = memo.find(k_Node.m_Rhs);
            const uint32_t k_L = k_Lit != memo.end() ? k_Lit->second : CapFormulaGraph::k_True;
            const uint32_t k_R = k_Rit != memo.end() ? k_Rit->second : CapFormulaGraph::k_True;
            result = graph.MakeAnd(k_L, k_R);
            break;
        }
        }
        memo.emplace(k_Id, result);
    }
    const auto k_Out = memo.find(rootId);
    return k_Out != memo.end() ? k_Out->second : CapFormulaGraph::k_True;
}

auto CapFormulaGraph::Substitute(const CapFormulaGraph& src, uint32_t id,
                                 const std::vector<std::array<uint32_t, k_CapPropCount>>& argFormulas,
                                 const std::vector<uint32_t>& argIsOpt, const std::vector<uint32_t>& argNotOpt,
                                 std::unordered_map<uint32_t, uint32_t>& memo) -> uint32_t
{
    if (id == k_False || id == k_True)
    {
        return id;
    }
    if (id >= src.m_Nodes.size())
    {
        return k_False;
    }
    if (const auto k_Hit = memo.find(id); k_Hit != memo.end())
    {
        return k_Hit->second;
    }
    struct Frame
    {
        uint32_t m_Id;
        bool m_Post;
    };
    std::vector<Frame> stack;
    stack.push_back({id, false});
    std::unordered_map<uint32_t, uint32_t> invMemo;
    while (!stack.empty())
    {
        const auto [k_Id, k_Post] = stack.back();
        stack.pop_back();
        if (k_Id == k_False || k_Id == k_True)
        {
            memo.emplace(k_Id, k_Id);
            continue;
        }
        if (memo.contains(k_Id) || k_Id >= src.m_Nodes.size())
        {
            continue;
        }
        const CapFormulaNode k_Node = src.m_Nodes[k_Id];
        if (!k_Post && (k_Node.m_Op == CapFormulaNode::Op::And || k_Node.m_Op == CapFormulaNode::Op::Or))
        {
            stack.push_back({k_Id, true});
            if (!memo.contains(k_Node.m_Rhs))
            {
                stack.push_back({k_Node.m_Rhs, false});
            }
            if (!memo.contains(k_Node.m_Lhs))
            {
                stack.push_back({k_Node.m_Lhs, false});
            }
            continue;
        }
        uint32_t result = k_False;
        switch (k_Node.m_Op)
        {
        case CapFormulaNode::Op::ConstFalse:
            result = k_False;
            break;
        case CapFormulaNode::Op::ConstTrue:
            result = k_True;
            break;
        case CapFormulaNode::Op::Param:
            result =
                k_Node.m_ParamIndex < argFormulas.size() ? argFormulas[k_Node.m_ParamIndex][k_Node.m_Prop] : k_False;
            break;
        case CapFormulaNode::Op::ParamIsOptional:
            result = k_Node.m_ParamIndex < argIsOpt.size() ? argIsOpt[k_Node.m_ParamIndex] : k_False;
            break;
        case CapFormulaNode::Op::ParamNotOptional:
            result = k_Node.m_ParamIndex < argNotOpt.size() ? argNotOpt[k_Node.m_ParamIndex] : k_True;
            break;
        case CapFormulaNode::Op::ParamNotLinear:
        {
            if (k_Node.m_ParamIndex < argFormulas.size())
            {
                result = InvertFormula(*this, argFormulas[k_Node.m_ParamIndex][static_cast<size_t>(CapProp::Linear)],
                                       invMemo);
            }
            else
            {
                result = k_True;
            }
            break;
        }
        case CapFormulaNode::Op::And:
        {
            const auto k_Lit = memo.find(k_Node.m_Lhs);
            const auto k_Rit = memo.find(k_Node.m_Rhs);
            const uint32_t k_L = k_Lit != memo.end() ? k_Lit->second : k_False;
            const uint32_t k_R = k_Rit != memo.end() ? k_Rit->second : k_False;
            result = MakeAnd(k_L, k_R);
            break;
        }
        case CapFormulaNode::Op::Or:
        {
            const auto k_Lit = memo.find(k_Node.m_Lhs);
            const auto k_Rit = memo.find(k_Node.m_Rhs);
            const uint32_t k_L = k_Lit != memo.end() ? k_Lit->second : k_False;
            const uint32_t k_R = k_Rit != memo.end() ? k_Rit->second : k_False;
            result = MakeOr(k_L, k_R);
            break;
        }
        }
        memo.emplace(k_Id, result);
    }
    const auto k_Out = memo.find(id);
    return k_Out != memo.end() ? k_Out->second : k_False;
}

auto CapFormulaGraph::Eval(uint32_t id, const std::vector<Caps>& argCaps, const std::vector<uint8_t>& argIsOpt,
                           std::vector<uint8_t>& memo, size_t* evalCount) const -> bool
{
    if (id == k_False)
    {
        return false;
    }
    if (id == k_True)
    {
        return true;
    }
    if (memo.size() <= id)
    {
        memo.resize(m_Nodes.size(), 0);
    }
    if (memo[id] != 0)
    {
        return memo[id] == 2;
    }
    struct Frame
    {
        uint32_t m_NodeId;
        bool m_Post;
    };
    std::vector<Frame> stack;
    stack.push_back({id, false});
    while (!stack.empty())
    {
        const auto [k_Cur, k_Post] = stack.back();
        stack.pop_back();
        if (k_Cur == k_False || k_Cur == k_True || memo[k_Cur] != 0)
        {
            continue;
        }
        const auto& n = m_Nodes[k_Cur];
        if (!k_Post && (n.m_Op == CapFormulaNode::Op::And || n.m_Op == CapFormulaNode::Op::Or))
        {
            stack.push_back({k_Cur, true});
            if (n.m_Rhs >= 2 && memo[n.m_Rhs] == 0)
            {
                stack.push_back({n.m_Rhs, false});
            }
            if (n.m_Lhs >= 2 && memo[n.m_Lhs] == 0)
            {
                stack.push_back({n.m_Lhs, false});
            }
            continue;
        }
        bool val = false;
        switch (n.m_Op)
        {
        case CapFormulaNode::Op::ConstFalse:
            val = false;
            break;
        case CapFormulaNode::Op::ConstTrue:
            val = true;
            break;
        case CapFormulaNode::Op::Param:
            val = n.m_ParamIndex < argCaps.size() && argCaps[n.m_ParamIndex].Get(static_cast<CapProp>(n.m_Prop));
            break;
        case CapFormulaNode::Op::ParamIsOptional:
            val = n.m_ParamIndex < argIsOpt.size() && argIsOpt[n.m_ParamIndex] != 0;
            break;
        case CapFormulaNode::Op::ParamNotOptional:
            val = n.m_ParamIndex >= argIsOpt.size() || argIsOpt[n.m_ParamIndex] == 0;
            break;
        case CapFormulaNode::Op::ParamNotLinear:
            val = n.m_ParamIndex >= argCaps.size() || !argCaps[n.m_ParamIndex].m_Linear;
            break;
        case CapFormulaNode::Op::And:
        {
            const bool k_Lv = n.m_Lhs == k_True || (n.m_Lhs >= 2 && memo[n.m_Lhs] == 2);
            const bool k_Rv = n.m_Rhs == k_True || (n.m_Rhs >= 2 && memo[n.m_Rhs] == 2);
            val = k_Lv && k_Rv;
            break;
        }
        case CapFormulaNode::Op::Or:
        {
            const bool k_Lv = n.m_Lhs == k_True || (n.m_Lhs >= 2 && memo[n.m_Lhs] == 2);
            const bool k_Rv = n.m_Rhs == k_True || (n.m_Rhs >= 2 && memo[n.m_Rhs] == 2);
            val = k_Lv || k_Rv;
            break;
        }
        }
        memo[k_Cur] = val ? 2 : 1;
        if (evalCount)
        {
            ++(*evalCount);
        }
    }
    return memo[id] == 2;
}

auto CapFormulaGraph::UniqueEdges() const noexcept -> size_t
{
    size_t count = 0;
    for (const auto& n : m_Nodes)
    {
        if (n.m_Op == CapFormulaNode::Op::And || n.m_Op == CapFormulaNode::Op::Or)
        {
            count += 2;
        }
    }
    return count;
}

auto CapFormulas::EvalAll(const std::vector<Type>& args, size_t* evalCount) const -> std::array<bool, k_CapPropCount>
{
    std::array<bool, k_CapPropCount> out{};
    if (!m_Valid || !m_Graph)
    {
        return out;
    }
    std::vector<Caps> argCaps(args.size());
    std::vector<uint8_t> argIsOpt(args.size(), 0);
    for (size_t i = 0; i < args.size(); ++i)
    {
        argCaps[i] = args[i].Caps();
        argIsOpt[i] = args[i].m_Form == Type::Form::Optional ? 1 : 0;
    }
    std::vector<uint8_t> memo(m_Graph->m_Nodes.size(), 0);
    for (size_t p = 0; p < k_CapPropCount; ++p)
    {
        out[p] = m_Graph->Eval(m_Props[p], argCaps, argIsOpt, memo, evalCount);
    }
    return out;
}

auto CapFormulas::CanonicalText() const -> std::string
{
    if (!m_Valid || !m_Graph)
    {
        return {};
    }
    const auto& nodes = m_Graph->m_Nodes;
    std::vector<uint8_t> visited(nodes.size(), 0);
    std::vector<uint32_t> refCounts(nodes.size(), 0);
    std::vector<uint32_t> order;
    struct Frame
    {
        uint32_t m_Id;
        bool m_Post;
    };
    std::vector<Frame> stack;
    for (size_t p = 0; p < k_CapPropCount; ++p)
    {
        const uint32_t k_Root = m_Props[p];
        if (k_Root < 2 || k_Root >= nodes.size())
        {
            continue;
        }
        ++refCounts[k_Root];
        if (visited[k_Root])
        {
            continue;
        }
        stack.push_back({k_Root, false});
        while (!stack.empty())
        {
            const auto [k_Id, k_Post] = stack.back();
            stack.pop_back();
            if (k_Post)
            {
                order.push_back(k_Id);
                continue;
            }
            if (visited[k_Id])
            {
                continue;
            }
            visited[k_Id] = 1;
            stack.push_back({k_Id, true});
            const auto& n = nodes[k_Id];
            if (n.m_Op == CapFormulaNode::Op::And || n.m_Op == CapFormulaNode::Op::Or)
            {
                if (n.m_Lhs < nodes.size())
                {
                    ++refCounts[n.m_Lhs];
                }
                if (n.m_Rhs < nodes.size())
                {
                    ++refCounts[n.m_Rhs];
                }
                if (n.m_Rhs >= 2 && n.m_Rhs < nodes.size() && !visited[n.m_Rhs])
                {
                    stack.push_back({n.m_Rhs, false});
                }
                if (n.m_Lhs >= 2 && n.m_Lhs < nodes.size() && !visited[n.m_Lhs])
                {
                    stack.push_back({n.m_Lhs, false});
                }
            }
        }
    }
    std::unordered_map<uint32_t, std::string> exprs;
    std::string out = "formulas[";
    uint32_t nextLocal = 0;
    const auto k_LeafStr = [](const CapFormulaNode& n) -> std::string
    {
        switch (n.m_Op)
        {
        case CapFormulaNode::Op::ConstFalse:
            return "F";
        case CapFormulaNode::Op::ConstTrue:
            return "T";
        case CapFormulaNode::Op::Param:
            return "p" + std::to_string(n.m_ParamIndex) + "." + std::to_string(n.m_Prop);
        case CapFormulaNode::Op::ParamIsOptional:
            return "p" + std::to_string(n.m_ParamIndex) + "?";
        case CapFormulaNode::Op::ParamNotOptional:
            return "!p" + std::to_string(n.m_ParamIndex) + "?";
        case CapFormulaNode::Op::ParamNotLinear:
            return "!p" + std::to_string(n.m_ParamIndex) + ".L";
        case CapFormulaNode::Op::And:
        case CapFormulaNode::Op::Or:
            return "?";
        }
    };
    const auto k_RefStr = [&](uint32_t id) -> std::string
    {
        if (id == CapFormulaGraph::k_False)
        {
            return "F";
        }
        if (id == CapFormulaGraph::k_True)
        {
            return "T";
        }
        if (const auto k_It = exprs.find(id); k_It != exprs.end())
        {
            return k_It->second;
        }
        return k_LeafStr(nodes[id]);
    };
    for (const uint32_t k_Id : order)
    {
        const auto& n = nodes[k_Id];
        if (n.m_Op != CapFormulaNode::Op::And && n.m_Op != CapFormulaNode::Op::Or)
        {
            exprs.emplace(k_Id, k_LeafStr(n));
            continue;
        }
        std::string rhs = std::string(n.m_Op == CapFormulaNode::Op::And ? "&(" : "|(") + k_RefStr(n.m_Lhs) + "," +
                          k_RefStr(n.m_Rhs) + ")";
        if (refCounts[k_Id] > 1)
        {
            std::string label = "n" + std::to_string(nextLocal++);
            out += label;
            out += '=';
            out += rhs;
            out += ';';
            exprs.emplace(k_Id, std::move(label));
        }
        else
        {
            exprs.emplace(k_Id, std::move(rhs));
        }
    }
    for (size_t p = 0; p < k_CapPropCount; ++p)
    {
        if (p != 0)
        {
            out.push_back(',');
        }
        out += k_RefStr(m_Props[p]);
    }
    out.push_back(']');
    return out;
}

} // namespace Agni
