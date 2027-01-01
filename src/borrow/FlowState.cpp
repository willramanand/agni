#include "borrow/FlowState.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "borrow/LoanSet.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "model/Type.hpp"

namespace Agni::BorrowInternal
{

void Replace(Facts<Projection>& paths, const Projection& prefix, const Facts<Projection>& replacement)
{
    Facts<Projection> result;
    for (const auto& path : paths)
    {
        if (!Within(path, prefix))
        {
            result.Insert(path);
        }
    }
    for (const auto& path : replacement)
    {
        auto combined = prefix;
        combined.insert(combined.end(), path.begin(), path.end());
        result.Insert(combined);
    }
    paths = std::move(result);
}

void SetTags(Value& value, const Projection& prefix, Facts<size_t> tags)
{
    for (auto& [path, current] : value.m_Tags)
    {
        if (path == prefix)
        {
            current = std::move(tags);
            return;
        }
    }
    value.m_Tags.emplace_back(prefix, std::move(tags));
    std::sort(value.m_Tags.begin(), value.m_Tags.end(),
              [](const auto& a, const auto& b)
              {
                  return a.first < b.first;
              });
}

void RefreshPresence(Value& value, const Type& type)
{
    value.m_Absences.Clear();
    value.m_Terminal = true;
    const Type* current = &type;
    Projection prefix;
    for (int depth = 0; current->m_Form == Type::Form::Optional; ++depth)
    {
        if (MayTag(value, prefix, 0))
        {
            value.m_Absences.Insert(depth);
        }
        if (!MayTag(value, prefix, 1))
        {
            value.m_Terminal = false;
            break;
        }
        prefix.push_back(k_OptionalPayload);
        current = current->m_Element.get();
    }
}

auto CertainReference(const Value& value, const Reference& reference) -> bool
{
    if (!value.m_Terminal || !value.m_Absences.Empty() || value.m_References.Message().Size() != 1)
    {
        return false;
    }
    Projection prefix;
    for (size_t i = 0; i < reference.m_At.size();)
    {
        auto tags = TagsAt(value, prefix);
        const size_t k_Tag = reference.m_At[i] == k_OptionalPayload ? 1 : reference.m_At[i];
        if (!tags || tags->Size() != 1 || !tags->Contains(k_Tag))
        {
            return false;
        }
        prefix.push_back(reference.m_At[i++]);
        if (prefix.back() != k_OptionalPayload)
        {
            if (i == reference.m_At.size())
            {
                FatalBorrowError("internal error: incomplete carried-reference projection");
            }
            prefix.push_back(reference.m_At[i++]);
        }
    }
    return true;
}

auto BasicValue(const Type& type) -> Value
{
    Value value;
    const Type* current = &type;
    int depth = 0;
    while (current->m_Form == Type::Form::Optional)
    {
        value.m_Absences.Insert(depth++);
        current = current->m_Element.get();
    }
    return value;
}

auto Unite(Value a, const Value& b) -> Value
{
    Charge(FactCount(b));
    a.m_References.Join(b.m_References);
    a.m_Absences.Insert(b.m_Absences.begin(), b.m_Absences.end());
    a.m_Moves.Insert(b.m_Moves.begin(), b.m_Moves.end());
    a.m_Results.Insert(b.m_Results.begin(), b.m_Results.end());
    a.m_Terminal = a.m_Terminal || b.m_Terminal;
    std::vector<std::pair<Projection, Facts<size_t>>> common;
    for (auto& [path, tags] : a.m_Tags)
    {
        if (auto other = TagsAt(b, path))
        {
            tags.Insert(other->begin(), other->end());
            common.emplace_back(std::move(path), std::move(tags));
        }
    }
    a.m_Tags = std::move(common);
    return a;
}

void Unite(std::vector<MovedField>& a, const std::vector<MovedField>& b)
{
    if (std::ranges::equal(a, b, {}, &MovedField::m_Path, &MovedField::m_Path))
    {
        for (size_t i = 0; i < a.size(); ++i)
        {
            a[i].m_Certain = a[i].m_Certain && b[i].m_Certain;
        }
        return;
    }
    std::vector<MovedField> out;
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() || j < b.size())
    {
        if (j == b.size() || (i < a.size() && a[i].m_Path < b[j].m_Path))
        {
            out.push_back(a[i++]);
            out.back().m_Certain = false;
        }
        else if (i == a.size() || b[j].m_Path < a[i].m_Path)
        {
            out.push_back(b[j++]);
            out.back().m_Certain = false;
        }
        else
        {
            out.push_back(a[i]);
            out.back().m_Certain = a[i].m_Certain && b[j].m_Certain;
            ++i;
            ++j;
        }
    }
    a = std::move(out);
}

auto Unite(State a, const State& b) -> State
{
    const SiteScope k_SiteScope(Site::Edge);
    return State::Unite(std::move(a), b);
}

} // namespace Agni::BorrowInternal
