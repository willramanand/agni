#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace Agni
{

struct Expr;
struct Stmt;
struct MatchArm;
class AstArena;

// 8-byte tagged AST pointer:
// - bit 0 == 1 => slab-allocated inside an AstArena (destructor is a no-op;
// ~AstArena destroys)
// - bit 0 == 0 => heap-owned (destructor calls delete)
template <typename T>
class AstPtr
{
    uintptr_t m_Ptr = 0;

    static constexpr uintptr_t k_ArenaBit = uintptr_t{1};

    explicit constexpr AstPtr(uintptr_t raw) noexcept : m_Ptr(raw)
    {
    }

    [[nodiscard]]
    auto RawPtr() const noexcept -> T*
    {
        // Mask off the arena ownership bit before restoring the pointer.
        // NOLINTNEXTLINE(performance-no-int-to-ptr,cppcoreguidelines-pro-type-reinterpret-cast) -- Tagged ptr.
        return reinterpret_cast<T*>(m_Ptr & ~k_ArenaBit);
    }

public:
    using ElementType = T;

    constexpr AstPtr() noexcept = default;
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit null pointer conversion.
    constexpr AstPtr(std::nullptr_t) noexcept : m_Ptr(0)
    {
    }
    AstPtr(const AstPtr&) = delete;
    auto operator=(const AstPtr&) -> AstPtr& = delete;

    AstPtr(AstPtr&& other) noexcept : m_Ptr(other.m_Ptr)
    {
        other.m_Ptr = 0;
    }

    auto operator=(AstPtr&& other) noexcept -> AstPtr&
    {
        if (this != &other)
        {
            // Take ownership before deleting the old heap pointer: if `other` lives
            // inside
            // `*this` (e.g. `p = std::move(p->args[0])`), calling reset() first would
            // UAF `other`.
            const T* old = RawPtr();
            const bool k_OldArena = IsArena();
            m_Ptr = other.m_Ptr;
            other.m_Ptr = 0;
            if (old && !k_OldArena)
            {
                // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- Tagged ptr owns heap when !k_OldArena.
                delete old;
            }
        }
        return *this;
    }

    auto operator=(std::nullptr_t) noexcept -> AstPtr&
    {
        Reset();
        return *this;
    }

    ~AstPtr()
    {
        Reset();
    }

    static auto FromArena(T* p) noexcept -> AstPtr
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Arena tag bit check.
        assert((reinterpret_cast<uintptr_t>(p) & k_ArenaBit) == 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Arena tag bit encoding.
        return p ? AstPtr(reinterpret_cast<uintptr_t>(p) | k_ArenaBit) : AstPtr();
    }

    static auto FromHeap(T* p) noexcept -> AstPtr
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Heap tag bit check.
        assert((reinterpret_cast<uintptr_t>(p) & k_ArenaBit) == 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Heap tag bit encoding.
        return AstPtr(reinterpret_cast<uintptr_t>(p));
    }

    static auto FromHeap(std::unique_ptr<T> p) noexcept -> AstPtr
    {
        return FromHeap(p.release());
    }

    [[nodiscard]]
    auto IsArena() const noexcept -> bool
    {
        return (m_Ptr & k_ArenaBit) != 0;
    }

    [[nodiscard]]
    auto Get() const noexcept -> T*
    {
        return RawPtr();
    }

    auto operator->() const noexcept -> T*
    {
        return Get();
    }

    auto operator*() const noexcept -> T&
    {
        return *Get();
    }

    explicit operator bool() const noexcept
    {
        return Get() != nullptr;
    }

    // Note: ~AstPtr() / reset() never dereference arena-tagged pointers (`arena
    // == true`), so freeing `Module::arena` before destroying `Module`'s AST
    // vectors on move-assignment is safe (members declared before `arena` still
    // destroy after `arena` only if misused, which is prevented by declaring
    // `arena` and `retained_arenas` first in owning structs).
    void Reset() noexcept
    {
        const T* p = RawPtr();
        const bool k_Arena = IsArena();
        m_Ptr = 0;
        if (p && !k_Arena)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- Tagged raw pointer owns heap allocation when !k_Arena.
            delete p;
        }
    }

    // Transfers ownership of a heap-owned pointer out of AstPtr.
    // Callers MUST ensure !IsArena().
    auto ReleaseHeapRaw() noexcept -> T*
    {
        assert(!IsArena());
        T* p = RawPtr();
        m_Ptr = 0;
        return p;
    }

    void Swap(AstPtr& other) noexcept
    {
        std::swap(m_Ptr, other.m_Ptr);
    }

    auto operator==(const AstPtr& other) const noexcept -> bool
    {
        return Get() == other.Get();
    }

    auto operator==(std::nullptr_t) const noexcept -> bool
    {
        return Get() == nullptr;
    }
};

template <typename T, size_t SlabCount = 128>
class TypedSlabPool
{
    struct Slab
    {
        std::byte* m_Storage = nullptr;
        uint32_t m_Used = 0;
    };
    std::vector<Slab> m_Slabs;

public:
    TypedSlabPool() = default;
    ~TypedSlabPool()
    {
        DestroyAll();
    }
    TypedSlabPool(const TypedSlabPool&) = delete;
    auto operator=(const TypedSlabPool&) -> TypedSlabPool& = delete;
    TypedSlabPool(TypedSlabPool&&) = delete;
    auto operator=(TypedSlabPool&&) -> TypedSlabPool& = delete;

    // Ensures backing slab capacity and returns the next unconstructed slot
    // without advancing `used`. Callers must only advance `used` after placement
    // construction succeeds.
    auto ReserveSlot() -> T*
    {
        static_assert(alignof(T) >= 8, "AST node alignment must keep pointer tag bit 0 clear");
        static_assert(SlabCount > 0 && sizeof(T) <= std::numeric_limits<size_t>::max() / SlabCount,
                      "AST arena slab size overflow");
        if (m_Slabs.empty() || m_Slabs.back().m_Used == SlabCount)
        {
            if (m_Slabs.size() == m_Slabs.capacity())
            {
                const size_t k_Current = m_Slabs.capacity();
                const size_t k_MaxSlabs = m_Slabs.max_size();
                const size_t k_NextCap =
                    k_Current == 0 ? size_t{1} : (k_Current > k_MaxSlabs / 2 ? k_MaxSlabs : k_Current * 2);
                m_Slabs.reserve(k_NextCap);
            }
            auto* storage = static_cast<std::byte*>(
                ::operator new(sizeof(T) * SlabCount, std::align_val_t{alignof(T)}, std::nothrow));
            if (!storage)
            {
                std::fputs("fatal error: AST arena slab allocation failed\n", stderr);
                std::fflush(stderr);
                std::abort();
            }
            m_Slabs.push_back(Slab{storage, 0});
        }
        const Slab& slab = m_Slabs.back();
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Byte-offset slot in aligned slab storage.
        return reinterpret_cast<T*>(slab.m_Storage + (static_cast<size_t>(slab.m_Used) * sizeof(T)));
    }

    template <typename... Args>
    auto Create(Args&&... args) -> T*
    {
        T* slot = ReserveSlot();
        // AST node constructors never re-enter this pool, so committing `used`
        // post-construction preserves exception safety without leaving an
        // unconstructed slot visible to destroy_all().
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) -- Placement new constructs inside slab-owned storage.
        T* constructed = ::new (static_cast<void*>(slot)) T(std::forward<Args>(args)...);
        ++m_Slabs.back().m_Used;
        return constructed;
    }

    void DestroyAll() noexcept
    {
        for (size_t s = m_Slabs.size(); s > 0; --s)
        {
            const Slab& slab = m_Slabs[s - 1];
            if (slab.m_Storage)
            {
                for (uint32_t i = slab.m_Used; i > 0; --i)
                {
                    std::byte* slot = slab.m_Storage + (static_cast<size_t>(i - 1) * sizeof(T));
                    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- Destroy live object in slab.
                    std::launder(reinterpret_cast<T*>(slot))->~T();
                }
                ::operator delete(slab.m_Storage, std::align_val_t{alignof(T)});
            }
        }
        m_Slabs.clear();
    }

    [[nodiscard]]
    auto AllocatedCount() const noexcept -> size_t
    {
        size_t total = 0;
        for (const auto& slab : m_Slabs)
        {
            total += slab.m_Used;
        }
        return total;
    }

    [[nodiscard]]
    auto AllocatedBytes() const noexcept -> size_t
    {
        return m_Slabs.size() * SlabCount * sizeof(T);
    }
};

class AstArena
{
public:
    TypedSlabPool<Expr, 128> m_Exprs;
    TypedSlabPool<Stmt, 128> m_Stmts;
    TypedSlabPool<MatchArm, 128> m_Arms;

    AstArena();
    ~AstArena();

    [[nodiscard]]
    auto AllocatedBytes() const noexcept -> size_t;

    AstArena(const AstArena&) = delete;
    auto operator=(const AstArena&) -> AstArena& = delete;
    AstArena(AstArena&&) = delete;
    auto operator=(AstArena&&) -> AstArena& = delete;
};

// Thread-local active AST arena; nullptr => heap allocation.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- Public thread-local arena scope hook.
inline thread_local AstArena* g_CurrentAstArena = nullptr;

class AstArenaScope
{
    AstArena* m_Prev = nullptr;

public:
    explicit AstArenaScope(AstArena* arena) noexcept : m_Prev(g_CurrentAstArena)
    {
        g_CurrentAstArena = arena;
    }
    ~AstArenaScope()
    {
        g_CurrentAstArena = m_Prev;
    }
    AstArenaScope(const AstArenaScope&) = delete;
    auto operator=(const AstArenaScope&) -> AstArenaScope& = delete;
};

// Temporarily pauses arena allocation so shared_ptr<const Expr> subtrees are
// always heap-owned and cannot dangle when a Module arena is released.
class AstArenaPauseGuard
{
    AstArena* m_Prev = nullptr;

public:
    AstArenaPauseGuard() noexcept : m_Prev(g_CurrentAstArena)
    {
        g_CurrentAstArena = nullptr;
    }
    ~AstArenaPauseGuard()
    {
        g_CurrentAstArena = m_Prev;
    }
    AstArenaPauseGuard(const AstArenaPauseGuard&) = delete;
    auto operator=(const AstArenaPauseGuard&) -> AstArenaPauseGuard& = delete;
};

template <typename Holder>
inline auto EnsureArena(Holder& holder) -> std::shared_ptr<AstArena>&
{
    if constexpr (requires { holder.m_Arena; })
    {
        if (!holder.m_Arena)
        {
            holder.m_Arena = std::make_shared<AstArena>();
        }
        return holder.m_Arena;
    }
    else
    {
        if (!holder.m_Arena)
        {
            holder.m_Arena = std::make_shared<AstArena>();
        }
        return holder.m_Arena;
    }
}

template <typename Node = Expr, typename... Args>
inline auto MakeExpr(Args&&... args) -> AstPtr<Node>
{
    if (g_CurrentAstArena)
    {
        return AstPtr<Node>::FromArena(g_CurrentAstArena->m_Exprs.Create(std::forward<Args>(args)...));
    }
    return AstPtr<Node>::FromHeap(new Node(std::forward<Args>(args)...));
}

template <typename Node = Stmt, typename... Args>
inline auto MakeStmt(Args&&... args) -> AstPtr<Node>
{
    if (g_CurrentAstArena)
    {
        return AstPtr<Node>::FromArena(g_CurrentAstArena->m_Stmts.Create(std::forward<Args>(args)...));
    }
    return AstPtr<Node>::FromHeap(new Node(std::forward<Args>(args)...));
}

template <typename Node = MatchArm, typename... Args>
inline auto MakeMatchArm(Args&&... args) -> AstPtr<Node>
{
    if (g_CurrentAstArena)
    {
        return AstPtr<Node>::FromArena(g_CurrentAstArena->m_Arms.Create(std::forward<Args>(args)...));
    }
    return AstPtr<Node>::FromHeap(new Node(std::forward<Args>(args)...));
}

// Ensures root and its entire AST subtree are heap-owned before wrapping in
// shared_ptr. If any node in root is arena-owned, clones the subtree onto the
// heap under AstArenaPauseGuard.
auto ToSharedExpr(AstPtr<Expr>&& root) -> std::shared_ptr<Expr>;

} // namespace Agni
