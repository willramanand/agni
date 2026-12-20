#include <cstddef>
#include <exception>
#include <iostream>
#include <optional>
#include <string_view>

#include "CheckedModule.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::CheckModule;
using testing::Require;
using testing::Returned;
void CheckCall(std::string_view body, std::string_view method,
               std::string_view receiver, std::string_view result,
               std::optional<Wide> value = std::nullopt, size_t tuples = 0) {
  const auto program = CheckModule(body);
  const auto& call = Returned(program);
  Require(call.m_Kind == Expr::Kind::PointerMethod && call.m_Text == method &&
              !call.m_IsPlace && DisplayType(call.m_CastType) == receiver &&
              DisplayType(call.m_Type) == result,
          "intrinsic receiver or result changed");
  Require((value && call.m_Constant && *call.m_Constant == *value) ||
              (!value && !call.m_Constant),
          "intrinsic constant changed");
  Require(program.m_TupleStructures.size() == tuples,
          "intrinsic tuple registration changed");
}

void Reject(std::string_view body, std::string_view code,
            std::string_view message, size_t start, size_t end) {
  const auto program = CheckModule(body, true);
  const auto& error = program.m_Units[0]->m_Source->m_Diagnostics.at(0);
  Require(error.m_Code == code && error.m_Message == message &&
              error.m_Span.m_Start == start && error.m_Span.m_End == end,
          "intrinsic diagnostic changed");
}

void TestRejectedArrayBudget() {
  const auto valid = CheckModule("fn f(x:u8){let y=x.to_le_bytes();}");
  const auto rejected =
      CheckModule("fn f(x:u8){let y=x.to_le_bytes(7);}", true);
  Require(rejected.m_Units[0]->m_Source->m_Diagnostics.at(0).m_Code == "E0127" &&
              valid.m_TypeNameBytesSpent != 0 &&
              rejected.m_TypeNameBytesSpent == valid.m_TypeNameBytesSpent &&
              rejected.m_TypeNameBytesFull == valid.m_TypeNameBytesFull,
          "invalid arity bypassed byte array interning");
}

void TestIntegerMethods() {
  CheckCall("fn f():u8{return (0x81 as u8).rotate_left(9);}", "int.rotate_left",
            "u8", "u8", 3);
  CheckCall("fn f():u32{return (0x81 as u8).count_ones();}", "int.count_ones",
            "u8", "u32", 2);
  CheckCall("fn f():i16{return i16.from_be_bytes([0xff,0xfe]);}",
            "int.from_be_bytes", "i16", "i16", -2);
  CheckCall("fn f(x:&i32):u32{return x.count_ones();}", "int.count_ones", "i32",
            "u32");
  CheckCall("fn f(x:u16):u8[2]{return x.to_le_bytes();}", "int.to_le_bytes",
            "u16", "u8[2]");
  CheckCall("fn f():bool{return (8 as u32).is_power_of_two();}",
            "int.is_power_of_two", "u32", "bool", 1);
  Reject("fn f():u8{return (200 as u8).next_power_of_two();}", "E0501",
         "invalid constant arithmetic: next_power_of_two overflows u8", 30, 61);
  Reject("fn f(x:i8):i8{return x.next_power_of_two();}", "E0102",
         "next_power_of_two needs an unsigned integer; `i8` is signed (cast to "
         "the unsigned type of the same width)",
         34, 55);
  Reject("fn f(x:u8):u8{return x.rotate_left();}", "E0127",
         "rotate_left takes one u32 argument", 34, 49);
}
void TestFloatMethods() {
  CheckCall("fn f(x:f32):f32{return x.sqrt();}", "float.sqrt", "f32", "f32");
  CheckCall("fn f(x:f32):f32{return x.powi(2);}", "float.powi", "f32", "f32");
  CheckCall("fn f(x:f32):(f32,f32){return x.sin_cos();}", "float.sin_cos",
            "f32", "(f32, f32)", std::nullopt, 1);
  Reject("fn f(x:f64):f64{return x.clamp(1.0,0.0);}", "E0501",
         "clamp bounds are constant and always panic P0011: needs lo <= hi, "
         "neither NaN",
         36, 52);
  Reject("fn f(x:f32):f32{return x.hypot(1.0,1.0);}", "E0127",
         "hypot takes one f32 argument", 36, 52);
}
void TestSimdMethods() {
  constexpr std::string_view kFloats = "Simd<f32, 4>";
  constexpr std::string_view kMask = "Simd<i32, 4>";
  CheckCall("fn f(x:f32x4):i32x4{return x.lanes_eq(x);}", "simd.lanes_eq",
            kFloats, kMask);
  CheckCall("fn f(x:f32x4):f32{return x.reduce_add();}", "simd.reduce_add",
            kFloats, "f32");
  CheckCall("fn f(x:f32x4):f32x4{return x.hypot(x);}", "simd.hypot", kFloats,
            kFloats);
  CheckCall("fn f(x:f32x4):f32x2{return x.shuffle([2,0]);}", "simd.shuffle",
            kFloats, "Simd<f32, 2>");
  CheckCall("fn f(x:i32x4):bool{return x.all();}", "simd.all", kMask, "bool");
  CheckCall("fn f(x:i32x4,y:f32x4):f32x4{return x.select(y,y);}", "simd.select",
            kMask, kFloats);
  CheckCall("fn f(x:i32x4):i32[4]{return x.to_array();}", "simd.to_array",
            kMask, "i32[4]");
  Reject("fn f(x:f32x4):f32x2{return x.shuffle([4,0]);}", "E0852",
         "shuffle index 4 is outside lanes 0..3", 51, 52);
  Reject("fn f(x:i32x4):i32x4{return x.sin();}", "E0102",
         "sin needs f32 or f64 lanes; `Simd<i32, 4>` has i32 lanes", 40, 47);
}
}  // namespace
}  // namespace Agni

int main() {
  try {
    Agni::TestRejectedArrayBudget();
    Agni::TestIntegerMethods();
    Agni::TestFloatMethods();
    Agni::TestSimdMethods();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
