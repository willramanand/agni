#include "lowering/Backend.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <utility>

namespace Agni::Lowering
{
// The pooled slots are allocas of the function that closes: none may reach the next function (a
// Sink that builds LLVM values would hand it another function's alloca).
void Backend::CloseFunction()
{
    m_Fn.Close();
    m_DebugPosition = {0, 0};
    m_SpareScratch.clear();
    m_TakenScratch.clear();
    m_StatementSlots.clear();
}
auto Backend::Label() -> std::string
{
    return m_Fn.Label();
}
void Backend::Begin(const std::string& name)
{
    m_Fn.begin(name);
}
void Backend::Jump(const std::string& target)
{
    m_Fn.Jump(target);
}
// The fixed text of each runtime check category (P0005 lives in the runtime allocator).
static auto PanicText(const std::string& category) -> const char*
{
    static const std::map<std::string, const char*> k_Texts{
        {"P0001", "integer overflow"},
        {"P0002", "division by zero"},
        {"P0003", "shift count out of range"},
        {"P0004", "conversion out of range"},
        {"P0006", "index out of bounds"},
        {"P0008.alignment", "unsafe precondition violated: alignment"},
        {"P0008.zero", "unsafe precondition violated: zero address"},
        {"P0008.overflow", "unsafe precondition violated: address overflow"},
        {"P0008.overlap", "unsafe precondition violated: overlap"},
        {"P0008.slice", "unsafe precondition violated: slice length"},
        {"P0010", "allocation alignment is not a power of two"},
        {"P0011.clamp", "invalid argument: clamp needs lo <= hi, neither NaN"},
        {"P0012", "async operation polled after it completed"},
    };
    const auto k_Found = k_Texts.find(category);
    if (k_Found == k_Texts.end())
    {
        return nullptr;
    }
    return k_Found->second;
}
auto Backend::LocateAt(size_t at) -> std::pair<size_t, size_t>
{
    const auto k_Saved = m_DebugPosition;
    if (Debug() && m_Inlining == 0)
    {
        Locate(m_Source->Position(at));
    }
    return k_Saved;
}
void Backend::Locate(std::pair<size_t, size_t> position)
{
    if (!Debug() || position == m_DebugPosition || position.first == 0)
    {
        return;
    }
    m_DebugPosition = position;
    m_Sink.Location(position.first, position.second);
}
void Backend::Guard(const Value& failure, const std::string& category, Span span)
{
    auto [ln, col] = m_Source->Position(span.m_Start);
    // The check and its agni_panic call carry the failing site (H1.1).
    const DebugRestore k_At(*this, span.m_Start);
    auto found = m_PanicMessages.find(category);
    if (found == m_PanicMessages.end())
    {
        // `P0008.alignment` -> "P0008: unsafe precondition violated: alignment".
        const char* text = PanicText(category);
        if (!text)
        {
            FailInternal("internal error: unknown panic category " + category);
            return;
        }
        const std::string k_Message = category.substr(0, 5) + ": " + text;
        const auto k_Global =
            m_Module.Global("@.panic." + category, "private unnamed_addr constant",
                            m_Types.Array(k_Message.size() + 1, m_Types.I8()), Init::Bytes(k_Message));
        found = m_PanicMessages.emplace(category, k_Global).first;
    }
    m_Fn.Guard(failure, found->second, m_SourceGlobal, ln, col);
}
void Backend::BitRange(const Value& value, const Addr& dest, Span span)
{
    if (dest.m_BitWidth == 0 || dest.m_BitWidth >= value.m_Type->m_Bits)
    {
        return;
    }
    // Fits iff narrowing to the width and widening back (sign by field) is the identity.
    const auto k_Narrow = m_Fn.Cast(CastOp::Trunc, value, m_Types.Integer(dest.m_BitWidth));
    const auto k_Back = m_Fn.Cast(dest.m_BitSigned ? CastOp::Sext : CastOp::Zext, k_Narrow, value.m_Type);
    Guard(m_Fn.Icmp(Pred::Ne, k_Back, value), "P0004", span);
}
void Backend::Aligned(const Value& pointer, const Type& pointee, Span span)
{
    if (!m_Options.m_UnsafeChecks || pointee.m_Name == "void")
    {
        return;
    }
    const auto k_Align = m_Types.Alignment(Ir(pointee));
    if (k_Align <= 1)
    {
        return; // always aligned (u8, ZST, packed): no IR
    }
    // `ptrtoaddr & (align - 1) != 0` (history.md#raw-memory Unsafe checks).
    const auto k_I64 = m_Types.I64();
    const auto k_Address = m_Fn.Cast(CastOp::PtrToAddr, pointer, k_I64);
    const auto k_Low = m_Fn.Binary(BinOp::And, k_Address, m_Fn.Integer(k_I64, std::to_string(k_Align - 1)));
    Guard(m_Fn.Icmp(Pred::Ne, k_Low, m_Fn.Integer(k_I64, "0")), "P0008.alignment", span);
}
void Backend::Nonzero(const Value& pointer, Span span)
{
    if (!m_Options.m_UnsafeChecks)
    {
        return;
    }
    const auto k_I64 = m_Types.I64();
    const auto k_Address = m_Fn.Cast(CastOp::PtrToAddr, pointer, k_I64);
    Guard(m_Fn.Icmp(Pred::Eq, k_Address, m_Fn.Integer(k_I64, "0")), "P0008.zero", span);
}
// H2.4b (D686): `add` / `sub` (unsigned count) and `offset` (signed count) of `size`-byte
// elements. Unsigned: `n > isize::MAX / size` (byte count beyond isize::MAX, which also
// covers the multiply) or `uadd/usub.with.overflow(addr, n * size)`. Signed:
// `smul.with.overflow(n, size)` or the address wraps (`addr + bytes < addr` xor bytes < 0).
// A ZST pointee never moves: no IR.
void Backend::OffsetChecked(const Value& base, class IrType element, const Value& count, const std::string& op,
                            Span span)
{
    const auto k_Size = m_Types.AllocSize(element);
    if (!m_Options.m_UnsafeChecks || k_Size == 0)
    {
        return;
    }
    const auto k_I64 = m_Types.I64();
    const auto k_Address = m_Fn.Cast(CastOp::PtrToAddr, base, k_I64);
    const auto k_Width = m_Fn.Integer(k_I64, std::to_string(k_Size));
    if (op == "offset")
    {
        const auto k_Product = m_Fn.Overflow(Overflow::SMul, count, k_Width);
        const auto k_Bytes = m_Fn.Extract(k_Product, 0);
        const auto k_Wrapped = m_Fn.Binary(BinOp::Add, k_Address, k_Bytes);
        const auto k_Below = m_Fn.Icmp(Pred::Ult, k_Wrapped, k_Address);
        const auto k_Negative = m_Fn.Icmp(Pred::Slt, k_Bytes, m_Fn.Integer(k_I64, "0"));
        const auto k_Wraps = m_Fn.Binary(BinOp::Xor, k_Below, k_Negative);
        Guard(m_Fn.Binary(BinOp::Or, m_Fn.Extract(k_Product, 1), k_Wraps), "P0008.overflow", span);
        return;
    }
    const auto k_Limit = std::numeric_limits<int64_t>::max() / static_cast<int64_t>(k_Size);
    const auto k_Huge = m_Fn.Icmp(Pred::Ugt, count, m_Fn.Integer(k_I64, std::to_string(k_Limit)));
    const auto k_Bytes = m_Fn.Binary(BinOp::Mul, count, k_Width);
    const auto k_Moved = m_Fn.Overflow(op == "sub" ? Overflow::USub : Overflow::UAdd, k_Address, k_Bytes);
    Guard(m_Fn.Binary(BinOp::Or, k_Huge, m_Fn.Extract(k_Moved, 1)), "P0008.overflow", span);
}
// H2.4b (A13): `copy_nonoverlapping` regions `[src, src + bytes)` and `[dst, dst + bytes)`
// overlap when `|dst - src| < bytes` (both wrapped differences tested, no select).
void Backend::Disjoint(const Value& origin, const Value& dest, const Value& bytes, Span span)
{
    if (!m_Options.m_UnsafeChecks)
    {
        return;
    }
    const auto k_I64 = m_Types.I64();
    const auto k_From = m_Fn.Cast(CastOp::PtrToAddr, origin, k_I64);
    const auto k_To = m_Fn.Cast(CastOp::PtrToAddr, dest, k_I64);
    const auto k_Ahead = m_Fn.Icmp(Pred::Ult, m_Fn.Binary(BinOp::Sub, k_To, k_From), bytes);
    const auto k_Behind = m_Fn.Icmp(Pred::Ult, m_Fn.Binary(BinOp::Sub, k_From, k_To), bytes);
    Guard(m_Fn.Binary(BinOp::Or, k_Ahead, k_Behind), "P0008.overlap", span);
}
// H2.4b (A24, D587): a view of `len` elements spans at most isize::MAX bytes. H2.6 (D688): so do
// `count` elements of a copy / fill; a larger count would wrap `count * size` to a small byte
// count (and defeat the overlap check).
void Backend::ByteSpanChecked(const Value& count, class IrType element, const std::string& category, Span span)
{
    const auto k_Size = m_Types.AllocSize(element);
    if (!m_Options.m_UnsafeChecks || k_Size == 0)
    {
        return;
    }
    const auto k_I64 = m_Types.I64();
    const auto k_Limit = std::numeric_limits<int64_t>::max() / static_cast<int64_t>(k_Size);
    Guard(m_Fn.Icmp(Pred::Ugt, count, m_Fn.Integer(k_I64, std::to_string(k_Limit))), category, span);
}
void Backend::Copy(const Addr& dest, const Addr& from)
{
    m_Fn.Memcpy(dest, from);
}
// Copies one value of `type` between two slots, whichever representation it has.
void Backend::Transfer(const Addr& dest, const Addr& from, const Type& type)
{
    if (Memory(type))
    {
        Copy(dest, from);
    }
    else
    {
        const auto k_Value = m_Fn.Load(from);
        m_Fn.Store(k_Value, dest);
    }
}
void Backend::Zero(const Addr& dest)
{
    m_Fn.Memset0(dest);
}
// An entry-block slot for an rvalue that has no owned temporary: a spare slot of the same type
// when one is free, so -O0 frames do not grow with every call site.
auto Backend::SpareSlot(class IrType type) -> Addr
{
    auto& spare = m_SpareScratch[type];
    if (spare.empty())
    {
        return m_Fn.StackSlot("%agg" + std::to_string(m_ScratchId++), type);
    }
    auto slot = spare.back();
    spare.pop_back();
    return slot;
}
auto Backend::Scratch(const Type& type) -> Addr
{
    auto slot = SpareSlot(Ir(type));
    m_TakenScratch.push_back(slot);
    return slot;
}
void Backend::ReleaseScratch(size_t mark)
{
    for (size_t i = mark; i < m_TakenScratch.size(); ++i)
    {
        m_SpareScratch[m_TakenScratch[i].m_Pointee].push_back(m_TakenScratch[i]);
    }
    m_TakenScratch.resize(mark);
}
auto Backend::StatementSlot(const Type& type) -> Addr
{
    auto slot = SpareSlot(Ir(type));
    m_StatementSlots.push_back(slot);
    return slot;
}
void Backend::ReleaseStatementSlots(size_t mark)
{
    for (size_t i = mark; i < m_StatementSlots.size(); ++i)
    {
        const auto& slot = m_StatementSlots[i];
        // Every drop that reads the slot, or a pointer into it, must already be emitted on every
        // path out.
        const auto k_Holds = [&](const ResourceSlot& resource)
        {
            return resource.m_Pointer.m_Root == slot.m_Root;
        };
        bool held = std::any_of(m_PendingTemporaries.begin(), m_PendingTemporaries.end(), k_Holds);
        for (const auto& scope : m_Scopes)
        {
            for (const auto& action : scope)
            {
                held = held || (!action.m_Deferred && k_Holds(action.m_Resource));
            }
        }
        if (held)
        {
            FailInternal("internal error: statement slot released with a pending drop");
            return;
        }
        m_SpareScratch[slot.m_Pointee].push_back(slot);
    }
    m_StatementSlots.resize(mark);
}
auto Backend::Place(int symbol) const -> const Addr&
{
    const auto k_Found = m_Locals.find(symbol);
    if (k_Found == m_Locals.end() || !k_Found->second.m_Slot)
    {
        FailInternal("internal error: local " + std::to_string(symbol) + " has no slot");
        static const Addr k_Empty{};
        return k_Empty;
    }
    return k_Found->second.m_Slot;
}
} // namespace Agni::Lowering
