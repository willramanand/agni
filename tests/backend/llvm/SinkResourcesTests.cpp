#include <llvm-c/Types.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/SinkCheck.hpp"
#include "backend/llvm/SinkDiff.hpp"
#include "Target.hpp"

namespace
{
struct EventLog
{
    std::array<char, 64> m_Data{};
    std::size_t m_Size = 0;

    void Clear() noexcept
    {
        m_Size = 0;
        m_Data[0] = '\0';
    }
    void Push(char ch) noexcept
    {
        if (m_Size + 1 < m_Data.size())
        {
            m_Data[m_Size++] = ch;
            m_Data[m_Size] = '\0';
        }
    }
    [[nodiscard]]
    auto View() const noexcept -> std::string_view
    {
        return {m_Data.data(), m_Size};
    }
    [[nodiscard]]
    auto CStr() const noexcept -> const char*
    {
        return m_Data.data();
    }
};
static_assert(std::is_trivially_destructible_v<EventLog>);

auto Events() -> EventLog&
{
    static EventLog events;
    return events;
}

auto ObserveDisposal() -> Agni::LlvmApi
{
    auto api = Agni::GetLlvmApi();
    api.m_LlvmDisposeBuilder = [](LLVMBuilderRef builder)
    {
        Events().Push('b');
        Agni::GetLlvmApi().m_LlvmDisposeBuilder(builder);
    };
    api.m_LlvmDisposeModule = [](LLVMModuleRef module)
    {
        Events().Push('m');
        Agni::GetLlvmApi().m_LlvmDisposeModule(module);
    };
    return api;
}

auto InterruptedConstruction() -> bool
{
    Events().Clear();
    auto api = ObserveDisposal();
    // A missing runtime attribute fails after both instruction builders exist.
    api.m_LlvmGetEnumAttributeKindForName = [](const char*, std::size_t)
    {
        return 0U;
    };
    std::string err;
    {
        const Agni::LlvmModule k_Owner(api);
        const Agni::LlvmSink k_Failed(api, k_Owner.m_Context, "interrupted", Agni::HostTarget(), true);
        err = k_Failed.Error();
    }
    return err.find("LLVM has no attribute") != std::string_view::npos && Events().View() == "bbm";
}

auto Transfer() -> bool
{
    Events().Clear();
    const auto k_Api = ObserveDisposal();
    {
        Agni::LlvmModule owner(k_Api);
        {
            Agni::LlvmSink sink(k_Api, owner.m_Context, "transfer", Agni::HostTarget(), true);
            owner.m_Module = sink.TakeModule();
        }
        if (!owner.m_Module || Events().View() != "bb")
        {
            return false;
        }
    }
    return Events().View() == "bbm";
}

auto CheckSinkDiffRegressions() -> bool
{
    using Agni::KnownSinkDifference;
    using Agni::LlvmInternal::CompareSinkIr;

    // CR-276: hyphen in unquoted global name and quoted global names.
    const std::string k_HyphenMismatch =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr @g, i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr @g-bar, i64 4), align 4'";
    if (!KnownSinkDifference(k_HyphenMismatch).empty())
    {
        std::fprintf(stderr, "CR-276: @g matched @g-bar\n");
        return false;
    }
    const std::string k_HyphenSame =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr @g-bar, i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 }, ptr @g-bar, i32 0, i32 1), align 4'";
    if (KnownSinkDifference(k_HyphenSame) != "W1b (constant GEP on a global)")
    {
        std::fprintf(stderr, "CR-276: @g-bar equivalent GEP not classified\n");
        return false;
    }
    const std::string k_QuotedSame =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr (i8, ptr @\"a, b\", i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 }, ptr @\"a, b\", i32 0, i32 1), align 4'";
    if (KnownSinkDifference(k_QuotedSame) != "W1b (constant GEP on a global)")
    {
        std::fprintf(stderr, "CR-276: quoted global equivalent GEP not classified\n");
        return false;
    }
    const std::string k_QuotedDiff =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr (i8, ptr @\"a, b\", i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 }, ptr @\"a, c\", i32 0, i32 1), align 4'";
    if (!KnownSinkDifference(k_QuotedDiff).empty())
    {
        std::fprintf(stderr, "CR-276: distinct quoted globals matched\n");
        return false;
    }

    // CR-277: predecessor stripping restricted to recognized label comments.
    if (CompareSinkIr("@s = private constant [15 x i8] c\"x; preds = %a\\00\"\n",
                      "@s = private constant [15 x i8] c\"x; preds = %b\\00\"\n")
            .empty())
    {
        std::fprintf(stderr, "CR-277: global bytes containing '; preds = ' were stripped\n");
        return false;
    }
    if (!CompareSinkIr("define void @f() {\nentry: ; preds = %a\n  ret void\n}\n",
                       "define void @f() {\nentry: ; preds = %b\n  ret void\n}\n")
             .empty() ||
        !CompareSinkIr("define void @f() {\n0: ; preds = %a\n  ret void\n}\n",
                       "define void @f() {\n0: ; preds = %b\n  ret void\n}\n")
             .empty() ||
        !CompareSinkIr("define void @f() {\n\"bb\": ; preds = %a\n  ret void\n}\n",
                       "define void @f() {\n\"bb\": ; preds = %b\n  ret void\n}\n")
             .empty())
    {
        std::fprintf(stderr, "CR-277: valid label predecessor comments not stripped\n");
        return false;
    }
    if (CompareSinkIr("define void @f() {\nbb: ret void ; preds = %a\n}\n",
                      "define void @f() {\nbb: ret void ; preds = %b\n}\n")
            .empty())
    {
        std::fprintf(stderr, "CR-277: non-label instruction line was stripped\n");
        return false;
    }

    // CR-278: no GEP folding inside quoted strings or after escaped quotes.
    if (CompareSinkIr("@s = constant [36 x i8] c\"getelementptr (i8, ptr null, i64 4)\\00\"\n",
                      "@s = constant [24 x i8] c\"inttoptr (i64 4 to ptr)\\00\"\n")
            .empty())
    {
        std::fprintf(stderr, "CR-278: GEP inside quoted string was folded\n");
        return false;
    }
    if (CompareSinkIr("@s = constant [39 x i8] c\"a\\\"getelementptr (i8, ptr null, i64 4)\\00\"\n",
                      "@s = constant [27 x i8] c\"a\\\"inttoptr (i64 4 to ptr)\\00\"\n")
            .empty())
    {
        std::fprintf(stderr, "CR-278: GEP after escaped quote was folded\n");
        return false;
    }
    if (!CompareSinkIr(
             "define ptr @f() {\nentry:\n  %p = call ptr @g(ptr c\"getelementptr (i8, ptr null, i64 4)\", ptr "
             "getelementptr (i8, ptr null, i64 4))\n  ret ptr %p\n}\n",
             "define ptr @f() {\nentry:\n  %p = call ptr @g(ptr c\"getelementptr (i8, ptr null, i64 4)\", ptr "
             "inttoptr (i64 4 to ptr))\n  ret ptr %p\n}\n")
             .empty())
    {
        std::fprintf(stderr, "CR-278: real GEP outside quoted string was not folded\n");
        return false;
    }

    // CR-279: distinct offsets must not be classified as W1b.
    const std::string k_SameOffset =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr @g, i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 }, ptr @g, i32 0, i32 1), align 4'";
    const std::string k_DiffStructField =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr @g, i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 }, ptr @g, i32 0, i32 0), align 4'";
    const std::string k_DiffByteOffset =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr (i8, ptr @g, i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr (i8, ptr @g, i64 8), align 4'";
    const std::string k_AlignedSame =
        "mismatch in @f: text '  %v1 = load i64, ptr getelementptr (i8, ptr @g, i64 8), align 8' vs "
        "llvm '  %v1 = load i64, ptr getelementptr ({ i8, i64 }, ptr @g, i32 0, i32 1), align 8'";
    const std::string k_AlignedMismatch =
        "mismatch in @f: text '  %v1 = load i64, ptr getelementptr (i8, ptr @g, i64 1), align 1' vs "
        "llvm '  %v1 = load i64, ptr getelementptr ({ i8, i64 }, ptr @g, i32 0, i32 1), align 1'";
    const std::string k_PackedSame =
        "mismatch in @f: text '  %v1 = load i64, ptr getelementptr (i8, ptr @g, i64 1), align 1' vs "
        "llvm '  %v1 = load i64, ptr getelementptr (<{ i8, i64 }>, ptr @g, i32 0, i32 1), align 1'";
    const std::string k_UnknownStruct =
        "mismatch in @f: text '  %v1 = load i32, ptr getelementptr (i8, ptr @g, i64 4), align 4' vs "
        "llvm '  %v1 = load i32, ptr getelementptr (%Opaque, ptr @g, i32 0, i32 1), align 4'";
    if (KnownSinkDifference(k_SameOffset) != "W1b (constant GEP on a global)" ||
        !KnownSinkDifference(k_DiffStructField).empty() || !KnownSinkDifference(k_DiffByteOffset).empty() ||
        KnownSinkDifference(k_AlignedSame) != "W1b (constant GEP on a global)" ||
        !KnownSinkDifference(k_AlignedMismatch).empty() ||
        KnownSinkDifference(k_PackedSame) != "W1b (constant GEP on a global)" ||
        !KnownSinkDifference(k_UnknownStruct).empty())
    {
        std::fprintf(stderr, "CR-279: offset equality classification mismatch\n");
        return false;
    }
    return true;
}

auto AlignCalls() -> unsigned&
{
    static unsigned calls = 0;
    return calls;
}

auto LastAlign() -> unsigned&
{
    static unsigned value = 0;
    return value;
}

auto CheckStaticStorageAlignment() -> bool
{
    auto api = Agni::GetLlvmApi();
    api.m_LlvmSetAlignment = [](LLVMValueRef value, unsigned bytes)
    {
        ++AlignCalls();
        LastAlign() = bytes;
        Agni::GetLlvmApi().m_LlvmSetAlignment(value, bytes);
    };
    Agni::Lowering::IrTypes types;
    const auto k_BytesType = types.Array(8, types.I8());
    const Agni::Lowering::Init k_Zero = Agni::Lowering::Init::Zero();

    AlignCalls() = 0;
    LastAlign() = 0;
    {
        const Agni::LlvmModule k_Owner(api);
        Agni::LlvmSink sink(api, k_Owner.m_Context, "align_max", Agni::HostTarget(), true);
        constexpr uint64_t k_MaxAlign = uint64_t{1} << 31U;
        sink.StaticStorage("@max_ok", k_BytesType, &k_Zero, true, k_MaxAlign, Agni::Lowering::ThreadLocal::None);
        if (!sink.Error().empty() || AlignCalls() != 1 || LastAlign() != static_cast<unsigned>(k_MaxAlign))
        {
            std::fprintf(stderr, "CR-282: max representable alignment rejected (%s, calls=%u, last=%u)\n",
                         sink.Error().c_str(), AlignCalls(), LastAlign());
            return false;
        }
    }

    for (const uint64_t k_Bad :
         {uint64_t{1} << 32U, uint64_t{0}, uint64_t{6}, static_cast<uint64_t>(std::numeric_limits<unsigned>::max())})
    {
        AlignCalls() = 0;
        LastAlign() = 0;
        const Agni::LlvmModule k_Owner(api);
        Agni::LlvmSink sink(api, k_Owner.m_Context, "align_bad", Agni::HostTarget(), true);
        sink.StaticStorage("@bad_align", k_BytesType, &k_Zero, true, k_Bad, Agni::Lowering::ThreadLocal::None);
        if (sink.Error().empty() || AlignCalls() != 0)
        {
            std::fprintf(stderr, "CR-282: invalid alignment %llu not rejected (err='%s', calls=%u)\n",
                         static_cast<unsigned long long>(k_Bad), sink.Error().c_str(), AlignCalls());
            return false;
        }
    }
    return true;
}
} // namespace

auto main() -> int
{
    if (!InterruptedConstruction())
    {
        std::fprintf(stderr, "interrupted construction released '%s', expected 'bbm'\n", Events().CStr());
        return 1;
    }
    if (!Transfer())
    {
        std::fprintf(stderr, "transferred module disposal order '%s'\n", Events().CStr());
        return 1;
    }
    if (!CheckSinkDiffRegressions())
    {
        return 1;
    }
    if (!CheckStaticStorageAlignment())
    {
        return 1;
    }
    return 0;
}
