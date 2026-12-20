#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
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

namespace Agni {
namespace {

constexpr std::string_view kSource = R"(module surface;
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
constexpr std::string_view kInterface = R"(surface
struct Cell<T> public=1 copyable=0 cleanup=0 results=0 released_linear=0 interior=0 borrows=0 mutable_borrows=0 loan_drop=0 share=0 transfer=0 reload_safe=0 plain=0 zero_valid=0 strict_promises=1 formulas=formulas[F,p0.1,p0.2,p0.3,p0.4,p0.5,F,p0.7,p0.8,p0.9,p0.10,p0.11,F,p0.13,F,F] destructor=0 c=0 u=0 linear=0 {item:T public=1;}
struct World public=1 copyable=0 cleanup=0 results=0 released_linear=0 interior=0 borrows=0 mutable_borrows=0 loan_drop=0 share=1 transfer=1 reload_safe=1 plain=0 zero_valid=1 strict_promises=1 destructor=0 c=0 u=0 linear=0 {events:i32 public=1;velocities:i32 public=1 pkg;hidden:u32 public=0;}
const offset:i32=5
pkg_only helper
fn World.step(&mut (surface.World),):i32 receiver=1 abi=0C references=non_escaping rview=mut:events,&:velocities replace=0 unsafe=0 never=0 async=0 const=0 features=
fn World.noop(&(surface.World),):i32 receiver=1 abi=0C references=non_escaping rview= replace=0 unsafe=0 never=0 async=0 const=0 features=
fn identity<T>(T,):T receiver=0 abi=0C references=non_escaping replace=0 unsafe=0 never=0 async=0 const=0 features=
const fn crux_fn_surface$bump  $0{0  - - -{8 (6 + i32(3 n i32 $0)(3 offset i32 5 0 0 0)) - - - - - -} - - - -}
fn bump(i32,):i32 receiver=0 abi=0C references=non_escaping replace=0 unsafe=0 never=0 async=0 const=1 features=
fn helper():i32 receiver=0 abi=0C references=non_escaping replace= unsafe=0 never=0 async=0 const=0 features=
)";

void Require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::unique_ptr<Unit> ParseUnit(std::string_view text) {
  auto unit = std::make_unique<Unit>();
  unit->m_Storage = std::make_unique<Source>();
  unit->m_Source = unit->m_Storage.get();
  unit->m_Source->m_Path = "surface.agni";
  unit->m_Source->m_Text = text;
  const auto tokens = Lex(*unit->m_Source);
  unit->m_Module = Parse(*unit->m_Source, tokens);
  return unit;
}

Program Checked(std::string_view text) {
  Program program;
  program.m_Units.push_back(ParseUnit(text));
  program.m_Order.push_back(0);
  check(program, false);
  return program;
}

struct Surface {
  std::string text;
  SplitSurfaceHash split;
  std::string deep;
  std::string visible;
  bool operator==(const Surface&) const = default;
};

Surface ReadSurface(const Program& program) {
  const auto split = UnitSplitSurfaceHash(program, 0);
  const auto deep = DeepInterfaceHash(program, 0);
  const auto visible = InterfaceSurfaceHash(program, 0);
  Require(split.has_value() && deep.has_value() && visible.has_value(),
          "surface hash computation failed");
  return {InterfaceText(program.m_Units[0]->m_Module), *split, deep->get(),
          visible->get()};
}

void TestSurface() {
  Program program = Checked(kSource);
  const auto baseline = ReadSurface(program);
  Require(baseline.text == kInterface, "interface spelling changed");
  Require(
      ToHex(baseline.split.m_Decl) ==
          "8ff5daf6074bd935fa32b25f9c760ef70b0db51cecb6705fe249191edc9be394",
      "decl hash changed");
  Require(
      ToHex(baseline.split.m_Layout) ==
          "7d682543b9b456a6f54e04bb5777ec10f6251d5f7bef1dbfa236f267c5de61a7",
      "layout hash changed");
  Require(
      ToHex(baseline.split.m_BorrowExport) ==
          "231284ea1ee40999439e4f46dd216ce0bd651e5a6d238f923a0ab97a98c5d27f",
      "borrow_export hash changed");
  Require(
      ToHex(baseline.split.m_InlineBody) ==
          "57f5067d0e0d312cadbb2adcf5c3c3ec23143a3a20888b1de3c562258a7e0a5f",
      "inline_body hash changed");
  Require(
      baseline.deep ==
          "7ff0deefb02213a0f80f02613c5492c455216bd767d33c3c6fe23359cf57fe68",
      "deep hash changed");
  Require(
      baseline.visible ==
          "549adcfb12cb1434e159406f3168d1a4a7e2e4f289c12863125e9403a21149eb",
      "visible hash changed");
  Require(baseline == ReadSurface(program), "memoized surface differs");

  // Exercise the same reset, parse and recheck sequence as an editor edit.
  std::string edited(kSource);
  edited.replace(edited.find("2 + 3"), 5, "2 + 4");
  ForgetRootChecking(program);
  program.m_Units[0] = ParseUnit(edited);
  bool needs_full = false;
  RecheckRoot(program, false, needs_full);
  Require(!needs_full, "unexpected fallback to full check");
  const auto incremental = ReadSurface(program);
  Require(incremental.text != baseline.text, "edit left stale interface text");
  Require(incremental.deep != baseline.deep &&
              incremental.visible != baseline.visible,
          "edit left stale hash");
  Require(incremental == ReadSurface(Checked(edited)),
          "incremental and clean surfaces differ");
}

void TestDependencies() {
  Program program;
  for (const auto text : {"module root;", "module zulu;", "module alpha;",
                          "module echo;", "module beta;"}) {
    program.m_Units.push_back(ParseUnit(text));
  }
  auto& root = *program.m_Units.front();
  root.m_Imports = {{"z", 1}, {"also_z", 1}, {"e", 3}, {"b", 4}};
  program.m_Units[2]->m_PackageId = "pkg";
  using Symbol = Unit::ImportedSymbol;
  root.m_ImportedSymbols = {
      {"pub_name", {Symbol::Kind::Structure, 2, "Thing", {}, {}, true}},
      {"local", {Symbol::Kind::Function, 4, "call", {}, {}, false}}};
  const auto order = DeepImportOrder(program, 0);
  Require(order.has_value() && *order == std::vector<size_t>{2, 4, 3, 1},
          "imports must be distinct and ordered by module");
  const auto reexports = ImportedSymbolIdentities(program, 0, true);
  Require(reexports.has_value() && *reexports == "pub_name=0:pkg:alpha:Thing\n",
          "re-export identity changed");
  const auto all_ids = ImportedSymbolIdentities(program, 0, false);
  Require(all_ids.has_value() &&
              *all_ids == "local=2::beta:call\npub_name=0:pkg:alpha:Thing\n",
          "symbol identity order changed");

  Require(CollectConsumedSurfaces(program).has_value(),
          "collect_consumed_surfaces failed");
  const auto& consumed = program.m_ConsumedSurfaces.front();
  Require(consumed.size() == 4, "duplicate or missing dependency");
  for (size_t i = 1; i < program.m_Units.size(); ++i) {
    Require(consumed.at(i) == 1, "unused imports consume only declarations");
  }

  const auto serial = ReadSurface(program);
  const auto hashes = program.m_InterfaceSurfaces->m_Hashes;
  const auto split = program.m_InterfaceSurfaces->m_SplitHashes;
  program.m_InterfaceSurfaces.reset();
  // Four distinct imports force the worker path.
  Require(PrecomputeInterfaceSurfaces(program, 2).has_value(),
          "precompute_interface_surfaces failed");
  Require(!program.m_InterfaceSurfaces->m_Hashes[1].empty(),
          "imports not precomputed");
  Require(ReadSurface(program) == serial &&
              program.m_InterfaceSurfaces->m_Hashes == hashes &&
              program.m_InterfaceSurfaces->m_SplitHashes == split,
          "serial and parallel hashes differ");
}

}  // namespace
}  // namespace Agni

int main() {
  try {
    Agni::TestSurface();
    Agni::TestDependencies();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
