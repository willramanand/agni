#include "borrow/Places.hpp"

#include <algorithm>
#include <cstddef>

namespace Agni::BorrowInternal
{

auto Overlaps(const Path& a, const Path& b) -> bool
{
    if (a.m_Root != b.m_Root)
    {
        return false;
    }
    const size_t k_Common = std::min(a.m_Fields.size(), b.m_Fields.size());
    // A fresh place lies outside the place it was created from (and every place
    // there), as does an anchor's pointee (CX-688).
    if (a.m_Fields.size() != b.m_Fields.size() &&
        DetachedField((a.m_Fields.size() > b.m_Fields.size() ? a.m_Fields : b.m_Fields)[k_Common]))
    {
        return false;
    }
    for (size_t i = 0; i < k_Common; ++i)
    {
        // R4-5 slice 3 (D1033): a fresh place is new memory, outside what any
        // returned origin of the same input designates (`g.pass(arena.create(..))`
        // with `g` holding a `from arena` loan). Reset / move of the input still
        // overlaps both (a prefix).
        if (a.m_Fields[i] != b.m_Fields[i] && (DetachedField(a.m_Fields[i]) || DetachedField(b.m_Fields[i])))
        {
            return false;
        }
        if (ReturnedOrigin(a.m_Fields[i]) || ReturnedOrigin(b.m_Fields[i]))
        {
            if (a.m_Fields[i] != b.m_Fields[i])
            {
                return !SplitOrigin(a.m_Fields[i]) || !SplitOrigin(b.m_Fields[i]);
            }
            continue;
        }
        if (a.m_Fields[i] != b.m_Fields[i])
        {
            return false;
        }
    }
    return true;
}

} // namespace Agni::BorrowInternal
