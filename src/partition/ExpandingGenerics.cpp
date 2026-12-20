#include "partition/ExpandingGenerics.hpp"

#include <cstddef>
#include <map>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceWalk.hpp"

namespace Agni
{

namespace
{
void CollectParameters(const Function& f, const Type& t, std::set<size_t>& out)
{
    if (t.m_Form == Type::Form::Parameter)
    {
        for (size_t i = 0; i < f.m_Generics.size(); ++i)
        {
            if (f.m_Generics[i].m_Name == t.m_Name)
            {
                out.insert(i);
            }
        }
    }
    if (t.m_Element)
    {
        CollectParameters(f, *t.m_Element, out);
    }
    if (t.m_Error)
    {
        CollectParameters(f, *t.m_Error, out);
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            CollectParameters(f, p, out);
        }
    }
}
} // namespace
// D117 fast path: the generic fns on an expanding cycle (ECMA-335 II.9.2):
// nodes are (fn, type parameter); a call `g<.., A_j, ..>` in f's body links (f,
// i) -> (g, j) for each parameter i that A_j mentions, expanding when A_j is
// not the bare parameter. A cycle through an expanding edge instantiates
// forever (every call in a body is instantiated), so its fns fail at once
// (E0002) instead of after type_nesting_limit clones.
auto ExpandingGenerics(const Program& program) -> std::unordered_set<const Function*>
{
    using Node = std::pair<const Function*, size_t>;
    std::map<Node, std::vector<std::pair<Node, bool>>> edges;
    for (const auto& unit : program.m_Units)
    {
        const auto k_AddEdges = [&](const Function& f)
        {
            if (f.m_Generics.empty() || !f.m_Body)
            {
                return;
            }
            auto visit = [&](const Expr& e)
            {
                if (!e.m_InstanceCall)
                {
                    return;
                }
                const auto& call = *e.m_InstanceCall;
                for (size_t j = 0; j < call.m_Args.size(); ++j)
                {
                    std::set<size_t> mentioned;
                    CollectParameters(f, call.m_Args[j], mentioned);
                    for (const size_t k_I : mentioned)
                    {
                        edges[{&f, k_I}].push_back(
                            {{call.m_Generic, j}, call.m_Args[j].m_Form != Type::Form::Parameter});
                    }
                }
            };
            WalkStmt(*f.m_Body, visit);
        };
        for (const auto& f : unit->m_Module.m_Functions)
        {
            k_AddEdges(f);
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            k_AddEdges(*fp);
        }
    }
    std::unordered_set<const Function*> expanding;
    for (const auto& [k_From, k_Out] : edges)
    {
        for (const auto& [k_To, k_Grows] : k_Out)
        {
            if (!k_Grows)
            {
                continue;
            }
            // Does `to` reach `from`?
            std::set<Node> seen{k_To};
            std::vector<Node> stack{k_To};
            bool cycle = false;
            while (!stack.empty() && !cycle)
            {
                const Node k_At = stack.back();
                stack.pop_back();
                cycle = k_At == k_From;
                if (const auto k_Next = edges.find(k_At); !cycle && k_Next != edges.end())
                {
                    for (const auto& edge : k_Next->second)
                    {
                        if (seen.insert(edge.first).second)
                        {
                            stack.push_back(edge.first);
                        }
                    }
                }
            }
            if (cycle)
            {
                expanding.insert(k_From.first);
            }
        }
    }
    return expanding;
}

} // namespace Agni
