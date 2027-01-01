#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "base/StringHash.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/Manifest.hpp"
#include "cache/snapshot/ModelReader.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/PackageSurface.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/References.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SnapshotWriterInternal.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "platform/FileStat.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace
{
static_assert(Agni::k_StdSnapshotVersion == 28);
static_assert(Agni::k_PkgSnapshotVersion == 17);

auto Require(bool ok, const char* message) -> bool
{
    if (!ok)
    {
        std::fprintf(stderr, "%s\n", message);
        return false;
    }
    return true;
}

auto CheckSnapshot(bool package) -> bool
{
    const std::filesystem::path k_Root = "fixture";
    const auto k_File = k_Root / "std" / "sample.agni";
    Agni::Program program;
    program.m_PhasesComplete = true;
    program.m_BorrowsChecked = true;
    program.m_Units.push_back(std::make_unique<Agni::Unit>());
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Storage = std::make_unique<Agni::Source>();
    unit->m_Source = unit->m_Storage.get();
    unit->m_Source->m_Text = "module std::sample;\npub fn answer(): i32;\n";
    unit->m_Source->m_Path = k_File.string();
    unit->m_Origin.m_ReadStat = Agni::FileStatMeta{};
    unit->m_Origin.m_ReadStat->m_Size = unit->m_Source->m_Text.size();
    unit->m_Module.m_Name = "std.sample";
    unit->m_ShippedStd = !package;
    if (package)
    {
        unit->m_PackageId = "demo";
    }
    auto& fn = unit->m_Module.m_Functions.emplace_back();
    fn.m_Name = "answer";
    fn.m_LinkName = "sample.answer";
    fn.m_PublicSymbol = true;
    fn.m_Result = Agni::Type{"i32"};
    fn.m_Span = {20, 41};
    unit->m_InactiveSpans.push_back({1, 4});
    program.m_Units.push_back(std::move(unit));

    const auto k_Secret = Agni::HashBytes("snapshot fixture");
    const auto k_Context = Agni::HashBytes("snapshot context");
    const auto k_Bytes = package ? Agni::SerializePackageSnapshot(k_Secret, k_Context, "demo", k_Root, {}, {}, program)
                                 : Agni::SerializeStdSnapshot(k_Secret, k_Context, program, k_Root);
    if (!k_Bytes)
    {
        std::fprintf(stderr, "serializing fixture\n");
        return false;
    }
    const auto k_Parse = [&](std::string data)
    {
        if (!package)
        {
            return Agni::ParseStdSnapshot(k_Secret, k_Context, std::move(data));
        }
        auto outer = Agni::ParsePackageSnapshot(k_Secret, "demo", k_Context, std::move(data));
        return outer ? std::optional<Agni::StdSnapshot>(std::move(outer->m_Bundle)) : std::nullopt;
    };
    const auto k_RecomputeMac = [&](std::string& data)
    {
        const std::string_view k_Header16(data.data(), 16);
        const std::string_view k_Payload(data.data() + Agni::k_StdSnapshotHeaderBytes,
                                         data.size() - Agni::k_StdSnapshotHeaderBytes);
        Agni::Digest mac{};
        if (!package)
        {
            mac = Agni::SnapshotInternal::ComputeSnapshotMac(k_Secret, k_Header16, k_Payload);
        }
        else
        {
            Agni::Hasher h(k_Secret);
            h.Update(std::string_view("agni-pkg-agnipkgmod-mac-1\n")).Update(k_Header16).Update(k_Payload);
            mac = h.GetDigest();
        }
        std::memcpy(data.data() + 16, mac.data(), mac.size());
    };
    const std::string_view k_Magic(package ? "AGPK01\0\0" : "AGMD01\0\0", 8);
    const char k_Version = static_cast<char>(package ? Agni::k_PkgSnapshotVersion : Agni::k_StdSnapshotVersion);
    if (!Require(k_Bytes->size() >= 48 && k_Bytes->starts_with(k_Magic) && (*k_Bytes)[8] == k_Version &&
                     k_Bytes->substr(9, 7) == std::string(7, '\0'),
                 "wire magic, little-endian version and flags"))
    {
        return false;
    }
    // Header validation checks recompute a valid MAC so failures isolate header
    // checks rather than accidental authentication rejection.
    {
        auto badMagic = *k_Bytes;
        badMagic[0] = 'X';
        k_RecomputeMac(badMagic);
        if (!Require(!k_Parse(std::move(badMagic)), "bad snapshot magic with valid mac"))
        {
            return false;
        }
    }
    for (const int k_Delta : {-1, 1})
    {
        auto changed = *k_Bytes;
        changed[8] = static_cast<char>(k_Version + k_Delta);
        k_RecomputeMac(changed);
        if (!Require(!k_Parse(std::move(changed)), "unsupported snapshot version with valid mac"))
        {
            return false;
        }
    }
    {
        auto flagged = *k_Bytes;
        flagged[12] = static_cast<char>(package ? (1u << 2u) : 1u);
        k_RecomputeMac(flagged);
        if (!Require(!k_Parse(std::move(flagged)), "unknown snapshot flags with valid mac"))
        {
            return false;
        }
    }
    if (package)
    {
        auto orphan = *k_Bytes;
        orphan[12] = static_cast<char>(Agni::k_PkgSnapshotFlagHasReplaceBit);
        k_RecomputeMac(orphan);
        if (!Require(!k_Parse(std::move(orphan)), "orphan replace-bit flag with valid mac"))
        {
            return false;
        }
        auto knownFlag = *k_Bytes;
        knownFlag[12] = static_cast<char>(Agni::k_PkgSnapshotFlagReplaceBitKnown);
        k_RecomputeMac(knownFlag);
        auto parsedFlagged = Agni::ParsePackageSnapshot(k_Secret, "demo", k_Context, std::move(knownFlag));
        if (!Require(parsedFlagged.has_value() && parsedFlagged->m_HasReplaceBit == std::optional<bool>(false),
                     "known replace-bit flag with valid mac accepted"))
        {
            return false;
        }
    }
    // Separate MAC-integrity rejection checks (header otherwise valid).
    {
        auto badMac = *k_Bytes;
        badMac[16] = static_cast<char>(static_cast<unsigned char>(badMac[16]) ^ 0xFFu);
        if (!Require(!k_Parse(std::move(badMac)), "corrupted snapshot mac"))
        {
            return false;
        }
        auto badPayload = *k_Bytes;
        badPayload.back() = static_cast<char>(static_cast<unsigned char>(badPayload.back()) ^ 0xFFu);
        if (!Require(!k_Parse(std::move(badPayload)), "corrupted snapshot payload mac"))
        {
            return false;
        }
    }
    for (size_t end = 0; end < k_Bytes->size(); ++end)
    {
        if (!Require(!k_Parse(k_Bytes->substr(0, end)), "truncated container"))
        {
            return false;
        }
    }
    auto snapshot = k_Parse(*k_Bytes);
    if (!snapshot || snapshot->m_Units.size() != 1)
    {
        std::fprintf(stderr, "reading fixture\n");
        return false;
    }
    auto& index = snapshot->m_Units.front();
    const auto k_Blob = snapshot->RawView().substr(index.m_BlobOffset, index.m_BlobSize);
    const auto k_Tables = snapshot->RawView().substr(snapshot->m_ProgOffset, snapshot->m_ProgSize);
    // Recorded before splitting std_snapshot.cpp at 127d6316c. The enclosing
    // manifest includes a wall-clock timestamp. These payloads are deterministic.
    if (!Require(k_Blob.size() == 126 && Agni::HashHex(k_Blob) == "6bb59470ddbddff3b0bddadf3e8ed81b3b396"
                                                                  "7105a4aabf0a562d1a459b08b93",
                 "unit wire bytes"))
    {
        return false;
    }
    if (!Require(k_Tables.size() == 19 && Agni::HashHex(k_Tables) == "8889cccff881662bea300cf9973c7790ccb9"
                                                                     "0002d4fb29ff0860680e6db2582e",
                 "program tables wire bytes"))
    {
        return false;
    }
    Agni::Source source;
    Agni::Module module;
    std::vector<Agni::Span> inactive;
    Agni::StdSnapshotUnitFixups fixups;
    const auto k_Decode = [&]
    {
        return snapshot->DecodeUnit(0, k_File, source, module, inactive, fixups);
    };
    for (index.m_BlobSize = 0; index.m_BlobSize < k_Blob.size(); ++index.m_BlobSize)
    {
        if (!Require(!k_Decode(), "truncated unit payload"))
        {
            return false;
        }
    }
    if (!Require(k_Decode(), "decoding unit"))
    {
        return false;
    }
    return Require(module.m_Name == "std.sample" && module.m_Functions.size() == 1 &&
                       module.m_Functions.front().m_Name == "answer" &&
                       module.m_Functions.front().m_Span.m_Start == 20 &&
                       module.m_Functions.front().m_Result.m_Name == "i32" && inactive.size() == 1 &&
                       inactive.front().m_Start == 1 && inactive.front().m_End == 4,
                   "decoded unit fields");
}

auto CheckRefIndexBounds() -> bool
{
    constexpr uint64_t k_MaxU32 = std::numeric_limits<uint32_t>::max();
    constexpr uint64_t k_OverU32 = k_MaxU32 + 1ULL;
    const auto k_RoundTrip = [](uint8_t tag, uint64_t idx, bool expectOk, int kind) -> bool
    {
        Agni::SnapshotInternal::BinWriter bw;
        bw.WriteU8(tag);
        bw.WriteString("m");
        bw.WriteVarUint(idx);
        bw.WriteString("decl");
        const std::string k_Bytes = bw.FinishWithStrings();
        Agni::SnapshotInternal::BinReader br(k_Bytes.data(), k_Bytes.size());
        if (!br.ReadStringTable())
        {
            return false;
        }
        Agni::SnapshotInternal::AstReader ar{br};
        uint32_t got = 0;
        switch (kind)
        {
        case 0:
            got = ar.ReadIfaceRef().m_IfaceIdx;
            break;
        case 1:
            got = ar.ReadFnRef().m_FnIdx;
            break;
        case 2:
            got = ar.ReadStructRef().m_StructIdx;
            break;
        case 3:
            got = ar.ReadEnumRef().m_EnumIdx;
            break;
        default:
            got = ar.ReadConstRef().m_ConstIdx;
            break;
        }
        if (expectOk)
        {
            return !br.m_Failed && got == static_cast<uint32_t>(idx);
        }
        return br.m_Failed;
    };
    for (int kind = 0; kind < 5; ++kind)
    {
        if (!Require(k_RoundTrip(1, 0, true, kind) && k_RoundTrip(1, k_MaxU32, true, kind) &&
                         k_RoundTrip(1, k_OverU32, false, kind),
                     "ref index uint32 bounds check"))
        {
            return false;
        }
    }
    return true;
}

auto CheckCanonicalLocalSym() -> bool
{
    const auto k_Encode = [](int s0, int s1, int parentSym) -> std::string
    {
        const Agni::SnapshotInternal::PtrLookup k_Ptrs;
        Agni::SnapshotInternal::BinWriter bw;
        bw.m_NormalizeLocals = true;
        Agni::SnapshotInternal::AstWriter aw{bw, k_Ptrs, true};
        Agni::MatchArm arm;
        arm.m_Symbols = {s0, s1};
        aw.WriteMatchArm(arm);
        Agni::Stmt st;
        st.m_Kind = Agni::Stmt::Kind::ConstFor;
        st.m_ConstFor = std::make_shared<Agni::Stmt::ConstForInfo>();
        st.m_ConstFor->m_ParentVariantSymbol = parentSym;
        aw.WriteStmt(st);
        return bw.FinishWithStrings();
    };
    const std::string k_A = k_Encode(42, 99, 77);
    const std::string k_B = k_Encode(1004, 2008, 3005);
    const std::string k_C = k_Encode(1004, 1004, 3005);
    return Require(k_A == k_B && k_A != k_C, "canonical local symbol normalization");
}

auto CheckRelPathValidation() -> bool
{
    const std::filesystem::path k_Root = "fixture";
    const auto k_TryWrite = [&](const std::filesystem::path& filePath) -> bool
    {
        Agni::Program program;
        program.m_PhasesComplete = true;
        program.m_BorrowsChecked = true;
        program.m_Units.push_back(std::make_unique<Agni::Unit>());
        auto unit = std::make_unique<Agni::Unit>();
        unit->m_Storage = std::make_unique<Agni::Source>();
        unit->m_Source = unit->m_Storage.get();
        unit->m_Source->m_Text = "module std::sample;\n";
        unit->m_Source->m_Path = filePath.string();
        unit->m_Origin.m_ReadStat = Agni::FileStatMeta{};
        unit->m_Origin.m_ReadStat->m_Size = unit->m_Source->m_Text.size();
        unit->m_Module.m_Name = "std.sample";
        unit->m_ShippedStd = true;
        program.m_Units.push_back(std::move(unit));
        const auto k_Secret = Agni::HashBytes("rel-secret");
        const auto k_Context = Agni::HashBytes("rel-context");
        return Agni::SerializeStdSnapshot(k_Secret, k_Context, program, k_Root).has_value();
    };
    if (!Require(!k_TryWrite(k_Root / "sub" / ".." / "sample.agni"), "non-canonical inner dotdot rejected"))
    {
        return false;
    }
    if (!Require(!k_TryWrite(k_Root / "." / "sample.agni"), "non-canonical dot rejected"))
    {
        return false;
    }
    return Require(k_TryWrite(k_Root / "sample.agni"), "canonical relative path accepted");
}

auto CheckHydrateRejectsDuplicatePackage() -> bool
{
    Agni::PackageSnapshot snap;
    snap.m_PackageId = "dup_pkg";
    snap.m_Bundle.m_Units.emplace_back();
    Agni::Program program;
    auto& existing = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    existing.m_PackageId = "dup_pkg";
    existing.m_ShippedStd = false;
    existing.m_SnapshotHydrated = true;
    const bool k_Ok = Agni::HydratePackageSnapshotUnits(snap, "pkg_root", program);
    return Require(!k_Ok && program.m_Units.size() == 1 && existing.m_SnapshotHydrated,
                   "double package hydration rejected without clobbering prior unit");
}

// CR-211: HydratePackageSnapshotUnits must forward pkgRoots to PackageInputsFresh.
auto CheckHydrateForwardsPkgRoots() -> bool
{
    namespace Fs = std::filesystem;
    std::error_code ec;
    const Fs::path k_TempDir =
        Fs::temp_directory_path(ec) / ("agni_snap_cr211_" + std::to_string(Agni::StdSnapshotNowNs()));
    if (ec)
    {
        return Require(false, "CR-211: temp_directory_path failed");
    }
    struct TempGuard
    {
        Fs::path m_Dir;
        ~TempGuard()
        {
            std::error_code rmEc;
            Fs::remove_all(m_Dir, rmEc);
        }
    };
    const TempGuard k_Guard{k_TempDir};
    const Fs::path k_PkgRoot = k_TempDir / "demo_pkg";
    const Fs::path k_UpRoot = k_TempDir / "up_pkg";
    Fs::create_directories(k_PkgRoot, ec);
    Fs::create_directories(k_UpRoot, ec);
    if (ec)
    {
        return Require(false, "CR-211: create_directories failed");
    }

    const Fs::path k_MainFile = k_PkgRoot / "main.agni";
    const std::string k_MainText = "module demo::mod;\npub fn answer(): i32;\n";
    {
        std::ofstream out(k_MainFile, std::ios::binary);
        out << k_MainText;
    }
    const Fs::path k_FacadeFile = k_UpRoot / "facade.agni";
    const std::string k_FacadeText = "pub import up::inner;\n";
    {
        std::ofstream out(k_FacadeFile, std::ios::binary);
        out << k_FacadeText;
    }
    const auto k_MainStat = Agni::QueryFileStat(k_MainFile);
    const auto k_FacadeStat = Agni::QueryFileStat(k_FacadeFile);
    if (!k_MainStat || !k_FacadeStat)
    {
        return Require(false, "CR-211: stat fixture files failed");
    }

    Agni::Program buildProg;
    buildProg.m_PhasesComplete = true;
    buildProg.m_BorrowsChecked = true;
    buildProg.m_Units.push_back(std::make_unique<Agni::Unit>());
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Storage = std::make_unique<Agni::Source>();
    unit->m_Source = unit->m_Storage.get();
    unit->m_Source->m_Text = k_MainText;
    unit->m_Source->m_Path = k_MainFile.string();
    unit->m_Origin.m_ReadStat = *k_MainStat;
    unit->m_Module.m_Name = "demo.mod";
    unit->m_PackageId = "demo";
    unit->m_ShippedStd = false;
    auto& fn = unit->m_Module.m_Functions.emplace_back();
    fn.m_Name = "answer";
    fn.m_LinkName = "demo.mod.answer";
    fn.m_PublicSymbol = true;
    fn.m_Result = Agni::Type{"i32"};
    buildProg.m_Units.push_back(std::move(unit));

    const auto k_Secret = Agni::HashBytes("cr211-secret");
    const auto k_Context = Agni::HashBytes("cr211-context");
    const auto k_Bytes = Agni::SerializePackageSnapshot(k_Secret, k_Context, "demo", k_PkgRoot, {}, {}, buildProg);
    if (!k_Bytes)
    {
        return Require(false, "CR-211: SerializePackageSnapshot failed");
    }
    auto snap = Agni::ParsePackageSnapshot(k_Secret, "demo", k_Context, *k_Bytes);
    if (!snap)
    {
        return Require(false, "CR-211: ParsePackageSnapshot failed");
    }
    snap->m_UpstreamFacadeInputs.emplace_back(
        "up_pkg", Agni::PackageSourceInput{"facade.agni", Agni::HashBytes(k_FacadeText), *k_FacadeStat, 0});

    const int64_t k_Now = Agni::StdSnapshotNowNs();
    Agni::Program progMissing;
    progMissing.m_Units.push_back(std::make_unique<Agni::Unit>());
    if (!Require(!Agni::HydratePackageSnapshotUnits(*snap, k_PkgRoot, progMissing, {}, false, k_Now, nullptr),
                 "CR-211: hydration must fail when pkgRoots omits upstream facade root"))
    {
        return false;
    }

    const std::unordered_map<std::string, Fs::path> k_PkgRoots{{"up_pkg", k_UpRoot}};
    Agni::Program progOk;
    progOk.m_Units.push_back(std::make_unique<Agni::Unit>());
    return Require(Agni::HydratePackageSnapshotUnits(*snap, k_PkgRoot, progOk, {}, false, k_Now, &k_PkgRoots) &&
                       progOk.m_Units.size() == 2 && progOk.m_Units[1]->m_SnapshotHydrated,
                   "CR-211: hydration must succeed when pkgRoots provides upstream facade root");
}

// CR-212: Upstream cross-package refs must resolve by stable declaration identity,
// not raw vector position, even after private declarations shift indices.
auto CheckStableIdentityRefResolution() -> bool
{
    Agni::Program orig;
    orig.m_Units.push_back(std::make_unique<Agni::Unit>());
    auto up = std::make_unique<Agni::Unit>();
    up->m_Module.m_Name = "up.mod";
    up->m_PackageId = "up_pkg";
    {
        auto& iface = up->m_Module.m_Interfaces.emplace_back();
        iface.m_Name = "PubIface";
        iface.m_PublicSymbol = true;

        auto& fn = up->m_Module.m_Functions.emplace_back();
        fn.m_Name = "pub_fn";
        fn.m_LinkName = "up.pub_fn";
        fn.m_PublicSymbol = true;

        auto synth = std::make_unique<Agni::Function>();
        synth->m_Name = "pub_synth";
        synth->m_LinkName = "up.pub_synth";
        synth->m_PublicSymbol = true;
        up->m_Module.m_SynthesizedMethods.push_back(std::move(synth));

        auto& st = up->m_Module.m_Structures.emplace_back();
        st.m_Name = "PubStruct";
        st.m_Type.m_Name = "up.PubStruct";
        st.m_PublicSymbol = true;

        auto& en = up->m_Module.m_Enumerations.emplace_back();
        en.m_Name = "PubEnum";
        en.m_Type.m_Name = "up.PubEnum";
        en.m_PublicSymbol = true;

        auto& cst = up->m_Module.m_Constants.emplace_back();
        cst.m_Name = "PUB_CONST";
        cst.m_LinkName = "up.PUB_CONST";
        cst.m_PublicSymbol = true;
    }
    orig.m_Units.push_back(std::move(up));

    const std::unordered_set<size_t> k_Owned{1};
    const auto k_Ptrs = Agni::SnapshotInternal::PtrLookup::BuildFiltered(orig, k_Owned, false);
    const auto& origMod = orig.m_Units[1]->m_Module;

    Agni::SnapshotInternal::BinWriter bw;
    Agni::SnapshotInternal::AstWriter aw{bw, k_Ptrs, true};
    aw.WriteIfaceRef(&origMod.m_Interfaces[0]);
    aw.WriteFnRef(&origMod.m_Functions[0]);
    aw.WriteFnRef(origMod.m_SynthesizedMethods[0].get());
    aw.WriteStructRef(&origMod.m_Structures[0]);
    aw.WriteEnumRef(&origMod.m_Enumerations[0]);
    aw.WriteConstRef(&origMod.m_Constants[0]);
    if (!aw.m_Ok)
    {
        return Require(false, "CR-212: AstWriter failed");
    }
    const std::string k_Bytes = bw.FinishWithStrings();

    // Rebuild upstream with a private declaration inserted BEFORE each exported one (shifts index 0 -> 1).
    Agni::Program shifted;
    shifted.m_Units.push_back(std::make_unique<Agni::Unit>());
    auto upShifted = std::make_unique<Agni::Unit>();
    upShifted->m_Module.m_Name = "up.mod";
    upShifted->m_PackageId = "up_pkg";
    {
        auto& privIface = upShifted->m_Module.m_Interfaces.emplace_back();
        privIface.m_Name = "PrivIface";
        auto& pubIface = upShifted->m_Module.m_Interfaces.emplace_back();
        pubIface.m_Name = "PubIface";
        pubIface.m_PublicSymbol = true;

        auto& privFn = upShifted->m_Module.m_Functions.emplace_back();
        privFn.m_Name = "priv_fn";
        privFn.m_LinkName = "up.priv_fn";
        auto& pubFn = upShifted->m_Module.m_Functions.emplace_back();
        pubFn.m_Name = "pub_fn";
        pubFn.m_LinkName = "up.pub_fn";
        pubFn.m_PublicSymbol = true;

        auto privSynth = std::make_unique<Agni::Function>();
        privSynth->m_Name = "priv_synth";
        privSynth->m_LinkName = "up.priv_synth";
        upShifted->m_Module.m_SynthesizedMethods.push_back(std::move(privSynth));
        auto pubSynth = std::make_unique<Agni::Function>();
        pubSynth->m_Name = "pub_synth";
        pubSynth->m_LinkName = "up.pub_synth";
        pubSynth->m_PublicSymbol = true;
        upShifted->m_Module.m_SynthesizedMethods.push_back(std::move(pubSynth));

        auto& privSt = upShifted->m_Module.m_Structures.emplace_back();
        privSt.m_Name = "PrivStruct";
        privSt.m_Type.m_Name = "up.PrivStruct";
        auto& pubSt = upShifted->m_Module.m_Structures.emplace_back();
        pubSt.m_Name = "PubStruct";
        pubSt.m_Type.m_Name = "up.PubStruct";
        pubSt.m_PublicSymbol = true;

        auto& privEn = upShifted->m_Module.m_Enumerations.emplace_back();
        privEn.m_Name = "PrivEnum";
        privEn.m_Type.m_Name = "up.PrivEnum";
        auto& pubEn = upShifted->m_Module.m_Enumerations.emplace_back();
        pubEn.m_Name = "PubEnum";
        pubEn.m_Type.m_Name = "up.PubEnum";
        pubEn.m_PublicSymbol = true;

        auto& privC = upShifted->m_Module.m_Constants.emplace_back();
        privC.m_Name = "PRIV_CONST";
        privC.m_LinkName = "up.PRIV_CONST";
        auto& pubC = upShifted->m_Module.m_Constants.emplace_back();
        pubC.m_Name = "PUB_CONST";
        pubC.m_LinkName = "up.PUB_CONST";
        pubC.m_PublicSymbol = true;
    }
    shifted.m_Units.push_back(std::move(upShifted));

    Agni::StringUnorderedMap<size_t> liveByMod;
    liveByMod.emplace("up.mod", 1);

    Agni::SnapshotInternal::BinReader br(k_Bytes.data(), k_Bytes.size());
    if (!br.ReadStringTable())
    {
        return Require(false, "CR-212: ReadStringTable failed");
    }
    Agni::SnapshotInternal::AstReader ar{br, nullptr, &liveByMod, &shifted};
    const auto k_IfaceRef = ar.ReadIfaceRef();
    const auto k_FnRef = ar.ReadFnRef();
    const auto k_SynthRef = ar.ReadFnRef();
    const auto k_StructRef = ar.ReadStructRef();
    const auto k_EnumRef = ar.ReadEnumRef();
    const auto k_ConstRef = ar.ReadConstRef();
    if (br.m_Failed)
    {
        return Require(false, "CR-212: Read*Ref failed");
    }

    const auto& shiftedMod = shifted.m_Units[1]->m_Module;
    if (!Require(ar.ResolveIface(k_IfaceRef).second == &shiftedMod.m_Interfaces[1] &&
                     ar.ResolveFn(k_FnRef) == &shiftedMod.m_Functions[1] &&
                     ar.ResolveFn(k_SynthRef) == shiftedMod.m_SynthesizedMethods[1].get() &&
                     ar.ResolveStruct(k_StructRef) == &shiftedMod.m_Structures[1] &&
                     ar.ResolveEnum(k_EnumRef) == &shiftedMod.m_Enumerations[1] &&
                     ar.ResolveConst(k_ConstRef) == &shiftedMod.m_Constants[1],
                 "CR-212: shifted upstream declarations must resolve to exported identity"))
    {
        return false;
    }

    // Empty identity must never fall back to raw index.
    Agni::SnapIfaceRef noIdIface = k_IfaceRef;
    noIdIface.m_Name.clear();
    if (!Require(ar.ResolveIface(noIdIface).second == nullptr, "CR-212: empty identity must miss"))
    {
        return false;
    }

    // Missing exported symbol must return nullptr (miss).
    Agni::SnapIfaceRef missingIface = k_IfaceRef;
    missingIface.m_Name = "RemovedIface";
    if (!Require(ar.ResolveIface(missingIface).second == nullptr, "CR-212: removed identity must miss"))
    {
        return false;
    }

    // Ambiguous duplicate identity after shift must return nullptr (never misbind).
    Agni::Program dup;
    dup.m_Units.push_back(std::make_unique<Agni::Unit>());
    auto upDup = std::make_unique<Agni::Unit>();
    upDup->m_Module.m_Name = "up.mod";
    upDup->m_Module.m_Interfaces.emplace_back().m_Name = "PrivIface";
    upDup->m_Module.m_Interfaces.emplace_back().m_Name = "PubIface";
    upDup->m_Module.m_Interfaces.emplace_back().m_Name = "PubIface";
    dup.m_Units.push_back(std::move(upDup));
    const Agni::SnapshotInternal::AstReader k_ArDup{br, nullptr, &liveByMod, &dup};
    return Require(k_ArDup.ResolveIface(k_IfaceRef).second == nullptr, "CR-212: ambiguous identity must miss");
}

// CR-213 (Stmt::m_AsyncLet) and CR-219 / U-024 (Stmt::m_ConsumeSelf) round-trip.
auto CheckStmtAsyncLetAndConsumeSelfRoundTrip() -> bool
{
    Agni::Module m;
    Agni::EnsureArena(m);
    const Agni::AstArenaScope k_Scope(m.m_Arena.get());
    const Agni::SnapshotInternal::PtrLookup k_Ptrs;

    for (const bool k_AsyncLet : {false, true})
    {
        for (const bool k_ConsumeSelf : {false, true})
        {
            Agni::Stmt in;
            in.m_Kind = Agni::Stmt::Kind::Binding;
            in.m_MutableBinding = true;
            in.m_AsyncLet = k_AsyncLet;
            in.m_ConsumeSelf = k_ConsumeSelf;
            in.m_Name = "x";
            in.m_Op = "move";
            in.m_Label = "lbl";
            in.m_Span = {10, 20};
            in.m_Symbol = 7;

            Agni::SnapshotInternal::BinWriter bw;
            Agni::SnapshotInternal::AstWriter aw{bw, k_Ptrs, true};
            aw.WriteStmt(in);
            if (!aw.m_Ok)
            {
                return Require(false, "CR-213/CR-219: WriteStmt failed");
            }
            const std::string k_Bytes = bw.FinishWithStrings();
            Agni::SnapshotInternal::BinReader br(k_Bytes.data(), k_Bytes.size());
            if (!br.ReadStringTable())
            {
                return Require(false, "CR-213/CR-219: ReadStringTable failed");
            }
            Agni::SnapshotInternal::AstReader ar{br};
            Agni::Stmt out;
            ar.ReadStmt(out);
            if (!Require(!br.m_Failed && out.m_AsyncLet == k_AsyncLet && out.m_ConsumeSelf == k_ConsumeSelf &&
                             out.m_MutableBinding && out.m_Op == "move" && out.m_Label == "lbl" && out.m_Name == "x" &&
                             out.m_Symbol == 7,
                         "CR-213/CR-219/U-024: Stmt m_AsyncLet/m_ConsumeSelf round-trip mismatch"))
            {
                return false;
            }
        }
    }
    return true;
}
// CR-215: nominal type scans and nominal symbol imports must record BorrowExport
// because capability markers, destructors, and cap formulas live there.
auto CheckNominalCapabilityFacetDep() -> bool
{
    const uint8_t k_Decl = Agni::SurfaceFacetMask(Agni::SurfaceFacet::Decl);
    const uint8_t k_Borrow = Agni::SurfaceFacetMask(Agni::SurfaceFacet::BorrowExport);
    const uint8_t k_Layout = Agni::SurfaceFacetMask(Agni::SurfaceFacet::Layout);

    const auto k_MakeProgram = [](bool byRef) -> Agni::Program
    {
        Agni::Program p;
        auto up = std::make_unique<Agni::Unit>();
        up->m_Module.m_Name = "up.mod";
        up->m_PackageId = "up_pkg";
        auto& st = up->m_Module.m_Structures.emplace_back();
        st.m_Name = "Token";
        st.m_ModuleName = "up.mod";
        st.m_Type.m_Form = Agni::Type::Form::Named;
        st.m_Type.m_Name = "up.mod::Token";
        st.m_PublicSymbol = true;
        p.m_Units.push_back(std::move(up));

        auto down = std::make_unique<Agni::Unit>();
        down->m_Module.m_Name = "down.mod";
        down->m_PackageId = "down_pkg";
        auto& fn = down->m_Module.m_Functions.emplace_back();
        fn.m_Name = "use_token";
        fn.m_LinkName = "down.use_token";
        fn.m_PublicSymbol = true;
        Agni::Type tokType;
        tokType.m_Form = Agni::Type::Form::Named;
        tokType.m_Name = "up.mod::Token";
        Agni::Parameter param;
        param.m_Name = "tok";
        if (byRef)
        {
            param.m_Type.m_Form = Agni::Type::Form::SharedReference;
            param.m_Type.m_Element = std::make_shared<Agni::Type>(std::move(tokType));
        }
        else
        {
            param.m_Type = std::move(tokType);
        }
        fn.m_Parameters.push_back(std::move(param));
        fn.m_Result = Agni::Type{"void"};
        p.m_Units.push_back(std::move(down));
        return p;
    };

    const Agni::Program k_RefProg = k_MakeProgram(true);
    const Agni::SplitSurfaceHash k_UpBase = Agni::ComputePackageSplitSurface(k_RefProg, "up_pkg");
    Agni::Program toggledProg = k_MakeProgram(true);
    toggledProg.m_Units[0]->m_Module.m_Structures[0].m_NotShare = true;
    const Agni::SplitSurfaceHash k_UpToggled = Agni::ComputePackageSplitSurface(toggledProg, "up_pkg");

    if (!Require(Agni::DigestEqual(k_UpBase.m_Decl, k_UpToggled.m_Decl) &&
                     Agni::DigestEqual(k_UpBase.m_Layout, k_UpToggled.m_Layout) &&
                     !Agni::DigestEqual(k_UpBase.m_BorrowExport, k_UpToggled.m_BorrowExport),
                 "CR-215: toggling m_NotShare must change BorrowExport without changing Decl/Layout"))
    {
        return false;
    }

    const std::unordered_map<std::string, std::pair<Agni::SplitSurfaceHash, bool>> k_UpStates{
        {"up_pkg", {k_UpBase, false}}};
    const std::unordered_map<std::string, Agni::Digest> k_UpKeys{{"up_pkg", Agni::HashBytes("up-key")}};

    const auto k_RefDeps = Agni::ComputePackageSnapshotDeps(k_RefProg, "down_pkg", k_UpStates, k_UpKeys);
    if (!Require(k_RefDeps.has_value() && k_RefDeps->size() == 1 && ((*k_RefDeps)[0].m_ConsumedMask & k_Decl) != 0 &&
                     ((*k_RefDeps)[0].m_ConsumedMask & k_Borrow) != 0,
                 "CR-215: reference nominal use must consume Decl and BorrowExport"))
    {
        return false;
    }

    const Agni::Program k_ValProg = k_MakeProgram(false);
    const auto k_ValDeps = Agni::ComputePackageSnapshotDeps(k_ValProg, "down_pkg", k_UpStates, k_UpKeys);
    if (!Require(k_ValDeps.has_value() && k_ValDeps->size() == 1 && ((*k_ValDeps)[0].m_ConsumedMask & k_Decl) != 0 &&
                     ((*k_ValDeps)[0].m_ConsumedMask & k_Layout) != 0 &&
                     ((*k_ValDeps)[0].m_ConsumedMask & k_Borrow) != 0,
                 "CR-215: by-value nominal use must consume Decl, Layout, and BorrowExport"))
    {
        return false;
    }

    // ImportedSymbol::Kind::Structure must also record BorrowExport.
    Agni::Program impProg;
    auto impUp = std::make_unique<Agni::Unit>();
    impUp->m_Module.m_Name = "up.mod";
    impUp->m_PackageId = "up_pkg";
    impUp->m_Module.m_Structures.emplace_back().m_Name = "Token";
    impProg.m_Units.push_back(std::move(impUp));
    auto impDown = std::make_unique<Agni::Unit>();
    impDown->m_Module.m_Name = "down.mod";
    impDown->m_PackageId = "down_pkg";
    Agni::Unit::ImportedSymbol sym{};
    sym.m_Kind = Agni::Unit::ImportedSymbol::Kind::Structure;
    sym.m_Unit = 0;
    sym.m_Name = "Token";
    impDown->m_ImportedSymbols.emplace("Token", std::move(sym));
    impProg.m_Units.push_back(std::move(impDown));
    const auto k_ImpDeps = Agni::ComputePackageSnapshotDeps(impProg, "down_pkg", k_UpStates, k_UpKeys);
    return Require(k_ImpDeps.has_value() && k_ImpDeps->size() == 1 && ((*k_ImpDeps)[0].m_ConsumedMask & k_Borrow) != 0,
                   "CR-215: imported nominal symbol must consume BorrowExport");
}

// CR-217: module-qualified constant reads (non-Call exprs with m_LinkName) must
// track Decl | Inline on the defining package and leave unrelated packages out.
auto CheckQualifiedConstReadDep() -> bool
{
    const uint8_t k_Decl = Agni::SurfaceFacetMask(Agni::SurfaceFacet::Decl);
    const uint8_t k_Inline = Agni::SurfaceFacetMask(Agni::SurfaceFacet::Inline);

    Agni::Program p;
    auto up = std::make_unique<Agni::Unit>();
    up->m_Module.m_Name = "up.mod";
    up->m_PackageId = "up_pkg";
    {
        auto& cst = up->m_Module.m_Constants.emplace_back();
        cst.m_Name = "LIMIT";
        cst.m_LinkName = "agni_const_up.mod$LIMIT";
        cst.m_PublicSymbol = true;
        cst.m_Type = Agni::Type{"i32"};
        cst.m_Expr = Agni::MakeExpr();
        cst.m_Expr->m_Kind = Agni::Expr::Kind::Integer;
        cst.m_Expr->m_Text = "42";
    }
    p.m_Units.push_back(std::move(up));

    auto other = std::make_unique<Agni::Unit>();
    other->m_Module.m_Name = "other.mod";
    other->m_PackageId = "other_pkg";
    p.m_Units.push_back(std::move(other));

    auto down = std::make_unique<Agni::Unit>();
    down->m_Module.m_Name = "down.mod";
    down->m_PackageId = "down_pkg";
    down->m_Imports.emplace("up", size_t{0});
    {
        auto& fn = down->m_Module.m_Functions.emplace_back();
        fn.m_Name = "read_limit";
        fn.m_LinkName = "down.read_limit";
        fn.m_PublicSymbol = true;
        fn.m_Result = Agni::Type{"i32"};
        auto body = Agni::MakeStmt();
        body->m_Kind = Agni::Stmt::Kind::Block;
        auto ret = Agni::MakeStmt();
        ret->m_Kind = Agni::Stmt::Kind::Return;
        auto read = Agni::MakeExpr();
        read->m_Kind = Agni::Expr::Kind::Name;
        read->m_Text = "up::LIMIT";
        read->m_LinkName = "agni_const_up.mod$LIMIT";
        read->m_Type = Agni::Type{"i32"};
        ret->m_Expr = std::move(read);
        body->m_Statements.push_back(std::move(ret));
        fn.m_Body = std::move(body);
    }
    p.m_Units.push_back(std::move(down));

    const Agni::SplitSurfaceHash k_UpSurf = Agni::ComputePackageSplitSurface(p, "up_pkg");
    const std::unordered_map<std::string, std::pair<Agni::SplitSurfaceHash, bool>> k_UpStates{
        {"up_pkg", {k_UpSurf, false}}, {"other_pkg", {Agni::SplitSurfaceHash{}, false}}};
    const std::unordered_map<std::string, Agni::Digest> k_UpKeys{{"up_pkg", Agni::HashBytes("up-k")},
                                                                 {"other_pkg", Agni::HashBytes("other-k")}};

    const auto k_Deps = Agni::ComputePackageSnapshotDeps(p, "down_pkg", k_UpStates, k_UpKeys);
    if (!k_Deps)
    {
        return Require(false, "CR-217: qualified const read returned no deps");
    }
    if (!Require(k_Deps->size() == 1 && (*k_Deps)[0].m_PackageId == "up_pkg",
                 "CR-217: qualified const read must record only owning package"))
    {
        return false;
    }
    const uint8_t k_Mask = (*k_Deps)[0].m_ConsumedMask;
    if (!Require((k_Mask & k_Decl) != 0 && (k_Mask & k_Inline) != 0,
                 "CR-217: qualified const read must consume Decl and Inline facets"))
    {
        return false;
    }

    // Folded view/composite constants lose m_LinkName and rely on m_ConsumedConstModules.
    Agni::Program foldedProg;
    auto foldedUp = std::make_unique<Agni::Unit>();
    foldedUp->m_Module.m_Name = "up.mod";
    foldedUp->m_PackageId = "up_pkg";
    const Agni::Module* foldedUpMod = &foldedUp->m_Module;
    foldedProg.m_Units.push_back(std::move(foldedUp));
    auto foldedDown = std::make_unique<Agni::Unit>();
    foldedDown->m_Module.m_Name = "down.mod";
    foldedDown->m_PackageId = "down_pkg";
    foldedDown->m_ConsumedConstModules.push_back(foldedUpMod);
    foldedProg.m_Units.push_back(std::move(foldedDown));
    const auto k_FoldedDeps = Agni::ComputePackageSnapshotDeps(foldedProg, "down_pkg", k_UpStates, k_UpKeys);
    if (!k_FoldedDeps)
    {
        return Require(false, "CR-217: m_ConsumedConstModules returned no deps");
    }
    return Require(k_FoldedDeps->size() == 1 && (*k_FoldedDeps)[0].m_PackageId == "up_pkg" &&
                       ((*k_FoldedDeps)[0].m_ConsumedMask & k_Decl) != 0 &&
                       ((*k_FoldedDeps)[0].m_ConsumedMask & k_Inline) != 0,
                   "CR-217: m_ConsumedConstModules must consume Decl and Inline facets");
}

// CR-218: private helpers used only in exported parameter default expressions must
// contribute to ComputePackageSplitSurface, and callers/importers of functions with
// parameter defaults must consume Inline.
auto CheckParamDefaultPrivateHelperSurface() -> bool
{
    const auto k_MakeProg = [](std::string_view helperBodyText) -> Agni::Program
    {
        Agni::Program p;
        auto up = std::make_unique<Agni::Unit>();
        up->m_Module.m_Name = "up.mod";
        up->m_PackageId = "up_pkg";
        {
            auto& priv = up->m_Module.m_Functions.emplace_back();
            priv.m_Name = "priv_default";
            priv.m_LinkName = "up.priv_default";
            priv.m_PublicSymbol = false;
            priv.m_Result = Agni::Type{"i32"};
            auto body = Agni::MakeStmt();
            body->m_Kind = Agni::Stmt::Kind::Return;
            auto lit = Agni::MakeExpr();
            lit->m_Kind = Agni::Expr::Kind::Integer;
            lit->m_Text = std::string(helperBodyText);
            lit->m_Type = Agni::Type{"i32"};
            body->m_Expr = std::move(lit);
            priv.m_Body = std::move(body);

            auto& pub = up->m_Module.m_Functions.emplace_back();
            pub.m_Name = "entry";
            pub.m_LinkName = "up.entry";
            pub.m_PublicSymbol = true;
            pub.m_Result = Agni::Type{"i32"};
            Agni::Parameter param;
            param.m_Name = "x";
            param.m_Type = Agni::Type{"i32"};
            param.m_HasDefault = true;
            auto def = std::make_shared<Agni::Expr>();
            def->m_Kind = Agni::Expr::Kind::Call;
            def->m_LinkName = "up.priv_default";
            def->m_Type = Agni::Type{"i32"};
            param.m_DefaultExpr = std::move(def);
            pub.m_Parameters.push_back(std::move(param));
        }
        p.m_Units.push_back(std::move(up));

        auto down = std::make_unique<Agni::Unit>();
        down->m_Module.m_Name = "down.mod";
        down->m_PackageId = "down_pkg";
        Agni::Unit::ImportedSymbol sym{};
        sym.m_Kind = Agni::Unit::ImportedSymbol::Kind::Function;
        sym.m_Unit = 0;
        sym.m_Name = "entry";
        down->m_ImportedSymbols.emplace("entry", std::move(sym));
        p.m_Units.push_back(std::move(down));
        return p;
    };

    const Agni::Program k_ProgA = k_MakeProg("1");
    const Agni::Program k_ProgB = k_MakeProg("2");
    const Agni::SplitSurfaceHash k_SurfA = Agni::ComputePackageSplitSurface(k_ProgA, "up_pkg");
    const Agni::SplitSurfaceHash k_SurfB = Agni::ComputePackageSplitSurface(k_ProgB, "up_pkg");
    if (!Require(!Agni::DigestEqual(k_SurfA.m_InlineBody, k_SurfB.m_InlineBody),
                 "CR-218: changing private helper used only in exported default must change InlineBody hash"))
    {
        return false;
    }

    const std::unordered_map<std::string, std::pair<Agni::SplitSurfaceHash, bool>> k_UpStates{
        {"up_pkg", {k_SurfA, false}}};
    const std::unordered_map<std::string, Agni::Digest> k_UpKeys{{"up_pkg", Agni::HashBytes("up-k")}};
    const auto k_Deps = Agni::ComputePackageSnapshotDeps(k_ProgA, "down_pkg", k_UpStates, k_UpKeys);
    const uint8_t k_Inline = Agni::SurfaceFacetMask(Agni::SurfaceFacet::Inline);
    return Require(k_Deps.has_value() && k_Deps->size() == 1 && ((*k_Deps)[0].m_ConsumedMask & k_Inline) != 0,
                   "CR-218: consumer of non-inline fn with default param must consume Inline");
}

// U-025: Structure::m_CEnumMembers names and values must be hashed into the package
// split surface (Decl and Layout for exported C enums; Layout and Inline for private).
auto CheckCEnumMembersSurfaceHash() -> bool
{
    const auto k_MakeProg = [](std::string_view memberName, std::string_view memberValue,
                               bool isPublic) -> Agni::Program
    {
        Agni::Program p;
        auto up = std::make_unique<Agni::Unit>();
        up->m_Module.m_Name = "up.mod";
        up->m_PackageId = "up_pkg";
        auto& st = up->m_Module.m_Structures.emplace_back();
        st.m_Name = "Mode";
        st.m_ModuleName = "up.mod";
        st.m_Type.m_Form = Agni::Type::Form::Named;
        st.m_Type.m_Name = "up.mod::Mode";
        st.m_PublicSymbol = isPublic;
        st.m_Distinct = true;
        st.m_CEnum = true;
        st.m_CEnumMembers.push_back({std::string(memberName), std::string(memberValue), {0, 1}});
        if (!isPublic)
        {
            auto& pub = up->m_Module.m_Functions.emplace_back();
            pub.m_Name = "get";
            pub.m_LinkName = "up.get";
            pub.m_PublicSymbol = true;
            pub.m_InlineHint = "inline";
            pub.m_Result = st.m_Type;
        }
        p.m_Units.push_back(std::move(up));
        return p;
    };

    const auto k_Base = Agni::ComputePackageSplitSurface(k_MakeProg("A", "1", true), "up_pkg");
    const auto k_ValChg = Agni::ComputePackageSplitSurface(k_MakeProg("A", "2", true), "up_pkg");
    const auto k_NameChg = Agni::ComputePackageSplitSurface(k_MakeProg("B", "1", true), "up_pkg");
    if (!Require(!Agni::DigestEqual(k_Base.m_Decl, k_ValChg.m_Decl) &&
                     !Agni::DigestEqual(k_Base.m_Layout, k_ValChg.m_Layout) &&
                     !Agni::DigestEqual(k_Base.m_Decl, k_NameChg.m_Decl) &&
                     !Agni::DigestEqual(k_Base.m_Layout, k_NameChg.m_Layout),
                 "U-025: exported C enum member value/name edits must change Decl and Layout"))
    {
        return false;
    }

    const auto k_PrivBase = Agni::ComputePackageSplitSurface(k_MakeProg("A", "1", false), "up_pkg");
    const auto k_PrivValChg = Agni::ComputePackageSplitSurface(k_MakeProg("A", "9", false), "up_pkg");
    return Require(!Agni::DigestEqual(k_PrivBase.m_Layout, k_PrivValChg.m_Layout) &&
                       !Agni::DigestEqual(k_PrivBase.m_InlineBody, k_PrivValChg.m_InlineBody),
                   "U-025: reachable private C enum member edits must change Layout and InlineBody");
}

// CR-222, CR-223, CR-224: MergeExistingSnapshot must drop stale conformances owned by
// refreshed modules, drop stale nominal layouts/depths for dropped/changed/unknown owners,
// and prune direct + transitive retained consumers when a dependency changes.
auto CheckMergeExistingSnapshotCorrectness() -> bool
{
    namespace Fs = std::filesystem;
    std::error_code ec;
    const Fs::path k_TempDir =
        Fs::temp_directory_path(ec) / ("agni_snap_c4_merge_" + std::to_string(Agni::StdSnapshotNowNs()));
    if (ec || !Fs::create_directories(k_TempDir, ec) || ec)
    {
        return Require(false, "C4 merge: failed creating temp dir");
    }
    struct TempGuard
    {
        Fs::path m_Dir;
        ~TempGuard()
        {
            std::error_code rmEc;
            Fs::remove_all(m_Dir, rmEc);
        }
    };
    const TempGuard k_Guard{k_TempDir};

    const auto k_WriteUnitFile =
        [&](const std::string& rel,
            const std::string& text) -> std::optional<Agni::SnapshotInternal::SnapshotUnitRecord>
    {
        const Fs::path k_Full = k_TempDir / rel;
        std::ofstream out(k_Full, std::ios::binary);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        const auto k_Stat = Agni::QueryFileStat(k_Full);
        if (!k_Stat)
        {
            return std::nullopt;
        }
        Agni::SnapshotInternal::SnapshotUnitRecord rec;
        rec.m_Index.m_RelPath = rel;
        rec.m_Index.m_SourceBlake3 = Agni::HashBytes(text);
        rec.m_Index.m_Stat = *k_Stat;
        rec.m_Index.m_StoredAtNs = 0;
        rec.m_SourceBytes = text;
        return rec;
    };

    const auto k_EncodeUnitBlob = [](const std::string& modName, const std::string& structName) -> std::string
    {
        Agni::Unit u;
        u.m_Module.m_Name = modName;
        auto& st = u.m_Module.m_Structures.emplace_back();
        st.m_Name = structName;
        st.m_ModuleName = modName;
        st.m_Type.m_Form = Agni::Type::Form::Named;
        st.m_Type.m_Name = modName + "::" + structName;
        st.m_PublicSymbol = true;
        const Agni::SnapshotInternal::PtrLookup k_Ptrs;
        Agni::SnapshotInternal::BinWriter bw;
        Agni::SnapshotInternal::AstWriter aw{bw, k_Ptrs, true};
        aw.WriteUnitBlob(u, false);
        return bw.FinishWithStrings();
    };

    const auto k_Secret = Agni::HashBytes("c4-merge-secret");
    const auto k_Ctx = Agni::HashBytes("c4-merge-ctx");
    const Agni::Program k_EmptyProg;

    const auto k_MkRec =
        [&](const std::string& mod, const std::string& file, const std::string& text, const std::string& structName,
            const std::vector<std::string>& deps) -> std::optional<Agni::SnapshotInternal::SnapshotUnitRecord>
    {
        auto rec = k_WriteUnitFile(file, text);
        if (!rec)
        {
            return std::nullopt;
        }
        rec->m_Index.m_ModuleName = mod;
        rec->m_Index.m_DepModules = deps;
        rec->m_BlobBytes = k_EncodeUnitBlob(mod, structName);
        return rec;
    };

    // Build existing snapshot with: base (leaf), mid -> base, top -> mid,
    // keep -> unchanged, and dropped (not kept in new build).
    auto baseOld = k_MkRec("std.base", "base.agni", "module std::base; // v1\n", "BaseType", {});
    auto midOld = k_MkRec("std.mid", "mid.agni", "module std::mid; // v1\n", "MidType", {"std.base"});
    auto topOld = k_MkRec("std.top", "top.agni", "module std::top; // v1\n", "TopType", {"std.mid"});
    auto sameOld = k_MkRec("std.same", "same.agni", "module std::same;\n", "SameType", {});
    auto keepOld = k_MkRec("std.keep", "keep.agni", "module std::keep;\n", "KeepType", {"std.same"});
    auto droppedOld = k_MkRec("std.dropped", "dropped.agni", "module std::dropped;\n", "DropType", {});
    if (!baseOld || !midOld || !topOld || !sameOld || !keepOld || !droppedOld)
    {
        return Require(false, "C4 merge: creating fixture unit records failed");
    }
    Fs::remove(k_TempDir / "dropped.agni", ec);

    std::map<std::string, Agni::SnapshotInternal::SnapshotUnitRecord> existingUnits;
    existingUnits.emplace("std.base", *baseOld);
    existingUnits.emplace("std.mid", *midOld);
    existingUnits.emplace("std.top", *topOld);
    existingUnits.emplace("std.same", *sameOld);
    existingUnits.emplace("std.keep", *keepOld);
    existingUnits.emplace("std.dropped", *droppedOld);

    Agni::SnapshotInternal::ProgramTablesBlob oldPt;
    oldPt.m_Conformances.push_back({"removed_on_same", {"std.same"}, "old-same"});
    oldPt.m_Conformances.push_back({"cross_keep_same", {"std.keep", "std.same"}, "keep-same"});
    oldPt.m_Conformances.push_back({"on_mid", {"std.mid"}, "old-mid"});
    oldPt.m_Conformances.push_back({"on_dropped", {"std.dropped"}, "old-drop"});
    oldPt.m_TupleStructures.push_back({"Tuple_i32_i32", {}, "prim-tuple"});
    oldPt.m_NominalLayouts.emplace("Tuple_i32_i32", Agni::StorageLayout{8, 4});
    oldPt.m_NominalDepths.emplace("Tuple_i32_i32", 1);
    oldPt.m_NominalLayouts.emplace("std.keep::KeepType", Agni::StorageLayout{8, 8});
    oldPt.m_NominalDepths.emplace("std.keep::KeepType", 2);
    oldPt.m_NominalLayouts.emplace("std.dropped::DropType", Agni::StorageLayout{16, 8});
    oldPt.m_NominalDepths.emplace("std.dropped::DropType", 4);
    oldPt.m_NominalLayouts.emplace("std.mid::MidType", Agni::StorageLayout{24, 8});
    oldPt.m_NominalDepths.emplace("std.mid::MidType", 3);
    oldPt.m_NominalLayouts.emplace("std.same::SameType", Agni::StorageLayout{4, 4});
    oldPt.m_NominalDepths.emplace("std.same::SameType", 1);
    oldPt.m_NominalLayouts.emplace("orphan::Unknown", Agni::StorageLayout{32, 8});
    oldPt.m_NominalDepths.emplace("orphan::Unknown", 5);

    const auto k_OldBytes = Agni::SnapshotInternal::AssembleSnapshotBytes(k_Secret, k_Ctx, k_EmptyProg, nullptr,
                                                                          existingUnits, oldPt, false);
    if (!k_OldBytes)
    {
        return Require(false, "C4 merge: AssembleSnapshotBytes failed");
    }
    const auto k_OldSnap = Agni::ParseStdSnapshot(k_Secret, k_Ctx, *k_OldBytes);
    if (!k_OldSnap)
    {
        return Require(false, "C4 merge: ParseStdSnapshot failed");
    }

    // New build refreshes std.base (changed text!) and std.same (same text, removed conformance!).
    auto baseNew = k_MkRec("std.base", "base.agni", "module std::base; // v2 changed\n", "BaseType", {});
    auto sameNew = k_MkRec("std.same", "same.agni", "module std::same;\n", "SameType", {});
    if (!baseNew || !sameNew)
    {
        return Require(false, "C4 merge: creating refreshed unit records failed");
    }
    std::map<std::string, Agni::SnapshotInternal::SnapshotUnitRecord> mergedUnits;
    mergedUnits.emplace("std.base", *baseNew);
    mergedUnits.emplace("std.same", *sameNew);
    Agni::SnapshotInternal::ProgramTablesBlob newPt;
    newPt.m_NominalLayouts.emplace("std.same::SameType", Agni::StorageLayout{12, 4});
    newPt.m_NominalDepths.emplace("std.same::SameType", 7);

    const int64_t k_Now = Agni::StdSnapshotNowNs();
    Agni::SnapshotInternal::MergeExistingSnapshot(k_Ctx, k_TempDir, &*k_OldSnap, k_Now, mergedUnits, newPt);

    // CR-224: std.mid and std.top must be pruned because std.base changed without renaming.
    if (!Require(mergedUnits.contains("std.base") && mergedUnits.contains("std.same") &&
                     mergedUnits.contains("std.keep") && !mergedUnits.contains("std.mid") &&
                     !mergedUnits.contains("std.top") && !mergedUnits.contains("std.dropped"),
                 "CR-224: direct and transitive consumers of changed dependency must be pruned"))
    {
        return false;
    }

    // CR-222: removed_on_same (owned solely by refreshed std.same) must NOT survive,
    // while cross_keep_same (involving retained-only std.keep and unchanged std.same) MUST survive.
    const auto k_HasConf = [&](std::string_view key) -> bool
    {
        for (const auto& e : newPt.m_Conformances)
        {
            if (e.m_Key == key)
            {
                return true;
            }
        }
        return false;
    };
    if (!Require(!k_HasConf("removed_on_same") && !k_HasConf("on_mid") && !k_HasConf("on_dropped") &&
                     k_HasConf("cross_keep_same"),
                 "CR-222: stale conformances dropped while live retained conformance kept"))
    {
        return false;
    }

    // CR-223: layouts/depths for dropped, pruned, and unknown owners must NOT survive,
    // refreshed std.same keeps its NEW layout/depth, and retained std.keep keeps its layout/depth.
    const auto k_SameLay = newPt.m_NominalLayouts.find("std.same::SameType");
    const auto k_SameDepth = newPt.m_NominalDepths.find("std.same::SameType");
    const bool k_HasPrimTuple = !newPt.m_TupleStructures.empty() && newPt.m_TupleStructures[0].m_Key == "Tuple_i32_i32";
    return Require(
        k_SameLay != newPt.m_NominalLayouts.end() && k_SameLay->second.m_Size == 12 &&
            k_SameDepth != newPt.m_NominalDepths.end() && k_SameDepth->second == 7 &&
            newPt.m_NominalLayouts.contains("std.keep::KeepType") &&
            newPt.m_NominalDepths.contains("std.keep::KeepType") && k_HasPrimTuple &&
            newPt.m_NominalLayouts.contains("Tuple_i32_i32") && newPt.m_NominalDepths.contains("Tuple_i32_i32") &&
            !newPt.m_NominalLayouts.contains("std.dropped::DropType") &&
            !newPt.m_NominalDepths.contains("std.dropped::DropType") &&
            !newPt.m_NominalLayouts.contains("std.mid::MidType") &&
            !newPt.m_NominalDepths.contains("std.mid::MidType") &&
            !newPt.m_NominalLayouts.contains("orphan::Unknown") && !newPt.m_NominalDepths.contains("orphan::Unknown"),
        "CR-223: nominal layouts and depths filtered strictly by live retained owner");
}

} // namespace
auto main() -> int
{
    return (CheckSnapshot(false) && CheckSnapshot(true) && CheckRefIndexBounds() && CheckCanonicalLocalSym() &&
            CheckRelPathValidation() && CheckHydrateRejectsDuplicatePackage() && CheckHydrateForwardsPkgRoots() &&
            CheckStableIdentityRefResolution() && CheckStmtAsyncLetAndConsumeSelfRoundTrip() &&
            CheckNominalCapabilityFacetDep() && CheckQualifiedConstReadDep() &&
            CheckParamDefaultPrivateHelperSurface() && CheckCEnumMembersSurfaceHash() &&
            CheckMergeExistingSnapshotCorrectness())
               ? 0
               : 1;
}
