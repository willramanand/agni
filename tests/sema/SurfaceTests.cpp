#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/Recheck.hpp"
#include "base/Hash.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni
{
namespace
{

constexpr std::string_view k_Source = R"(module surface;
pub struct Cell<T> { pub item: T; }
pub struct World { pub events: i32; pub(pkg) velocities: i32; hidden: u32; }
pub fn World.step(self: &mut World.{events, &velocities}): i32 {
    self.events += 1;
    return self.velocities;
}
pub fn World.noop(self: &World.{}): i32 { return 7; }
pub fn identity<T>(item: T): T { return item; }
pub const offset: i32 = 2 + 3;
pub const fn bump(n: i32): i32 { return n + offset; }
pub(pkg) fn helper(): i32 { return 17; }
fn private_fn(): i32 { return 3; }
)";

// Exact persisted spelling and digests from the checker before extraction.
// Include the trailing newline and preserve the empty receiver view, the
// package-only marker, the folded constant and the private field's layout.
constexpr std::string_view k_Interface = R"(surface
struct Cell<T> public=1 copyable=0 cleanup=0 results=0 released_linear=0 interior=0 borrows=0 mutable_borrows=0 loan_drop=0 share=0 transfer=0 reload_safe=0 plain=0 zero_valid=0 strict_promises=1 formulas=formulas[F,p0.1,p0.2,p0.3,p0.4,p0.5,F,p0.7,p0.8,p0.9,p0.10,p0.11,F,p0.13,F,F] destructor=0 c=0 u=0 linear=0 {item:T public=1;}
struct World public=1 copyable=0 cleanup=0 results=0 released_linear=0 interior=0 borrows=0 mutable_borrows=0 loan_drop=0 share=1 transfer=1 reload_safe=1 plain=0 zero_valid=1 strict_promises=1 destructor=0 c=0 u=0 linear=0 {events:i32 public=1;velocities:i32 public=1 pkg;hidden:u32 public=0;}
const offset:i32=5
pkg_only helper
fn World.step(&mut (surface.World),):i32 receiver=1 rmode=4 abi=0C references=non_escaping rview=mut:events,&:velocities replace=0 unsafe=0 never=0 async=0 const=0 features=
fn World.noop(&(surface.World),):i32 receiver=1 rmode=4 abi=0C references=non_escaping rview= replace=0 unsafe=0 never=0 async=0 const=0 features=
fn identity<T>(T,):T receiver=0 abi=0C references=non_escaping replace=0 unsafe=0 never=0 async=0 const=0 features=
const fn agni_fn_surface$bump  $0{0  - - -{8 (6 + i32(3 n i32 $0)(3 offset i32 5 0 0 0)) - - - - - -} - - - -}
fn bump(i32,):i32 receiver=0 abi=0C references=non_escaping replace=0 unsafe=0 never=0 async=0 const=1 features=
fn helper():i32 receiver=0 abi=0C references=non_escaping replace= unsafe=0 never=0 async=0 const=0 features=
)";

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fputs(message, stderr);
        std::fputc('\n', stderr);
        std::exit(1);
    }
}

auto ParseUnit(std::string_view text) -> std::unique_ptr<Unit>
{
    auto unit = std::make_unique<Unit>();
    unit->m_Storage = std::make_unique<Source>();
    unit->m_Source = unit->m_Storage.get();
    unit->m_Source->m_Path = "surface.agni";
    unit->m_Source->m_Text = text;
    const auto k_Tokens = Lex(*unit->m_Source);
    unit->m_Module = Parse(*unit->m_Source, k_Tokens);
    return unit;
}

auto Checked(std::string_view text) -> Program
{
    Program program;
    program.m_Units.push_back(ParseUnit(text));
    program.m_Order.push_back(0);
    Check(program, false);
    return program;
}

struct Surface
{
    std::string m_Text;
    SplitSurfaceHash m_Split;
    std::string m_Deep;
    std::string m_Visible;
    auto operator==(const Surface&) const -> bool = default;
};

auto ReadSurface(const Program& program) -> Surface
{
    const auto k_Split = UnitSplitSurfaceHash(program, 0);
    const auto k_Deep = DeepInterfaceHash(program, 0);
    const auto k_Visible = InterfaceSurfaceHash(program, 0);
    Require(k_Split.has_value() && k_Deep.has_value() && k_Visible.has_value(), "surface hash computation failed");
    return {InterfaceText(program.m_Units[0]->m_Module), *k_Split, k_Deep->get(), k_Visible->get()};
}

void TestSurface()
{
    Program program = Checked(k_Source);
    const auto k_Baseline = ReadSurface(program);
    Require(k_Baseline.m_Text == k_Interface, "interface spelling changed");
    Require(ToHex(k_Baseline.m_Split.m_Decl) == "fe9091ef81106b447957aafb455623d6197e018f011effa87351de36bfe656dd",
            "decl hash changed");
    Require(ToHex(k_Baseline.m_Split.m_Layout) == "385783b26610f326107a47890a8ac68311d24392335726887c1cf4a5922de6a6",
            "layout hash changed");
    Require(ToHex(k_Baseline.m_Split.m_BorrowExport) ==
                "6cece39b9eccd7224017d8a3fd2a53271c06599daa123208e000c0b4487c2aa5",
            "borrow_export hash changed");
    Require(ToHex(k_Baseline.m_Split.m_InlineBody) ==
                "25a8fcaeda1507a212ea652d52b661d98ac9145ed2df2c796763d53598352013",
            "inline_body hash changed");
    Require(k_Baseline.m_Deep == "6541b9faeb4661f9361d754d68a236210965ab71f6214af8346abb7d4aaec689",
            "deep hash changed");
    Require(k_Baseline.m_Visible == "d6c6d5a332bd80ac9f601ced42c9a40153d91789d2f45e1c3ede49cd066c662f",
            "visible hash changed");
    Require(k_Baseline == ReadSurface(program), "memoized surface differs");

    // Exercise the same reset, parse and recheck sequence as an editor edit.
    std::string edited(k_Source);
    edited.replace(edited.find("2 + 3"), 5, "2 + 4");
    ForgetRootChecking(program);
    program.m_Units[0] = ParseUnit(edited);
    bool needsFull = false;
    RecheckRoot(program, false, needsFull);
    Require(!needsFull, "unexpected fallback to full check");
    const auto k_Incremental = ReadSurface(program);
    Require(k_Incremental.m_Text != k_Baseline.m_Text, "edit left stale interface text");
    Require(k_Incremental.m_Deep != k_Baseline.m_Deep && k_Incremental.m_Visible != k_Baseline.m_Visible,
            "edit left stale hash");
    Require(k_Incremental == ReadSurface(Checked(edited)), "incremental and clean surfaces differ");
}

void TestDependencies()
{
    Program program;
    for (const auto k_Text : {"module root;", "module zulu;", "module alpha;", "module echo;", "module beta;"})
    {
        program.m_Units.push_back(ParseUnit(k_Text));
    }
    auto& root = *program.m_Units.front();
    root.m_Imports = {{"z", 1}, {"also_z", 1}, {"e", 3}, {"b", 4}};
    program.m_Units[2]->m_PackageId = "pkg";
    using Symbol = Unit::ImportedSymbol;
    root.m_ImportedSymbols = {{"pub_name", {Symbol::Kind::Structure, 2, "Thing", {}, {}, true}},
                              {"local", {Symbol::Kind::Function, 4, "call", {}, {}, false}}};
    const auto k_Order = DeepImportOrder(program, 0);
    Require(k_Order.has_value() && *k_Order == std::vector<size_t>{2, 4, 3, 1},
            "imports must be distinct and ordered by module");
    const auto k_Reexports = ImportedSymbolIdentities(program, 0, true);
    Require(k_Reexports.has_value() && *k_Reexports == "pub_name=0:pkg:alpha:Thing\n", "re-export identity changed");
    const auto k_AllIds = ImportedSymbolIdentities(program, 0, false);
    Require(k_AllIds.has_value() && *k_AllIds == "local=2::beta:call\npub_name=0:pkg:alpha:Thing\n",
            "symbol identity order changed");

    Require(CollectConsumedSurfaces(program).has_value(), "collect_consumed_surfaces failed");
    const auto& consumed = program.m_ConsumedSurfaces.front();
    Require(consumed.size() == 4, "duplicate or missing dependency");
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        Require(consumed.at(i) == 1, "unused imports consume only declarations");
    }

    const auto k_Serial = ReadSurface(program);
    const auto k_Hashes = program.m_InterfaceSurfaces->m_Hashes;
    const auto k_Split = program.m_InterfaceSurfaces->m_SplitHashes;
    program.m_InterfaceSurfaces.reset();
    // Four distinct imports force the worker path.
    Require(PrecomputeInterfaceSurfaces(program, 2).has_value(), "precompute_interface_surfaces failed");
    Require(!program.m_InterfaceSurfaces->m_Hashes[1].empty(), "imports not precomputed");
    Require(ReadSurface(program) == k_Serial && program.m_InterfaceSurfaces->m_Hashes == k_Hashes &&
                program.m_InterfaceSurfaces->m_SplitHashes == k_Split,
            "serial and parallel hashes differ");
}

} // namespace
} // namespace Agni

auto main() -> int
{
    Agni::TestSurface();
    Agni::TestDependencies();
    return 0;
}
