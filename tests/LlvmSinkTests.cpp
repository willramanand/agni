// LlvmSink (fast-builds P1b 10a-2): every op group goes through the typed builder twice, once
// into a TextSink and once into an LlvmSink; the built module must verify and say what the text
// says (SinkMismatch, D22). Unit tests pin the D22 normalisation itself.
#include "backend/llvm/LlvmSink.hpp"

#include "backend/llvm/SinkCheck.hpp"
#include "ir/TextSink.hpp"
#include "ir/Builder.hpp"
#include "Target.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

using namespace Agni;
using namespace Agni::Lowering;

namespace
{
void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        std::fprintf(stderr, "llvm-sink: %s\n", message.c_str());
        std::fflush(stderr);
        std::exit(1);
    }
}

using Emit = std::function<void(IrTypes&, ModuleBuilder&, FunctionBuilder&)>;

// The runtime signatures lowering registers (ModuleEmission.cpp), so guard() finds crux_panic.
void DeclareRuntime(const IrTypes& t, ModuleBuilder& m)
{
    const auto k_Ptr = t.Ptr();
    const auto k_I32 = t.I32();
    const auto k_None = t.VoidType();
    m.Declare({"crux_panic", k_None, {k_Ptr, k_Ptr, k_I32, k_I32}, {}, {}});
    m.Declare({"crux_allocate", k_Ptr, {t.I64(), t.I64(), k_Ptr, k_Ptr, k_I32, k_I32}, {}, {}});
    m.Declare({"crux_deallocate", k_None, {k_Ptr, t.I64(), t.I64(), k_Ptr}, {}, {}});
    m.Declare({"crux_note_drop", k_None, {k_Ptr}, {}, {}});
}

auto Parse(const LlvmApi& api, LLVMContextRef context, const std::string& text) -> LLVMModuleRef
{
    auto* buffer = api.m_LlvmCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "t");
    LLVMModuleRef module = nullptr;
    char* message = nullptr;
    if (api.m_LlvmParseIrInContext(context, buffer, &module, &message))
    {
        const std::string k_Error = message ? message : "?";
        api.m_LlvmDisposeMessage(message);
        std::fprintf(stderr, "llvm-sink: parse: %s\n", k_Error.c_str());
        std::fflush(stderr);
        std::exit(1);
    }
    return module;
}

// Runs `emit` into both sinks (same datalayout and triple, W4; one context, W5); returns
// sink_mismatch, after requiring that the built module verifies.
// `instructions`, when given, receives the builder's instruction count on each side.
auto Both(const std::string& what, const Emit& emit, std::pair<uint64_t, uint64_t>* instructions = nullptr)
    -> std::string
{
    const auto& api = GetLlvmApi();
    const auto& target = HostTarget();
    IrTypes textTypes;
    TextSink text(textTypes, target.m_LlvmDatalayout, target.m_LlvmTriple);
    {
        ModuleBuilder module{textTypes, text};
        FunctionBuilder fn{textTypes, module};
        DeclareRuntime(textTypes, module);
        emit(textTypes, module, fn);
        if (instructions)
        {
            instructions->first = module.Counts().m_Instructions;
        }
    }
    auto* context = api.m_LlvmContextCreate();
    LLVMModuleRef built = nullptr;
    {
        IrTypes llvmTypes;
        LlvmSink sink(api, context, what, target, true);
        ModuleBuilder module{llvmTypes, sink};
        FunctionBuilder fn{llvmTypes, module};
        DeclareRuntime(llvmTypes, module);
        emit(llvmTypes, module, fn);
        if (instructions)
        {
            instructions->second = module.Counts().m_Instructions;
        }
        built = sink.TakeModule();
    }
    char* error = nullptr;
    const bool k_Broken = api.m_LlvmVerifyModule(built, LLVMReturnStatusAction, &error) != 0;
    const std::string k_Verify = error ? error : "";
    api.m_LlvmDisposeMessage(error);
    auto mismatch = k_Broken ? "verify: " + k_Verify : SinkMismatch(api, text.Finish(), built);
    api.m_LlvmDisposeModule(built);
    api.m_LlvmContextDispose(context);
    return mismatch;
}
void Equivalent(const std::string& what, const Emit& emit)
{
    const auto k_Mismatch = Both(what, emit);
    Require(k_Mismatch.empty(), what + ": " + k_Mismatch);
}

// Allocas, frame stores, loads, stores, every GEP form, leaf moves, memcpy / memset.
void EmitMemory(IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
{
    const auto k_Named = t.Named("crux_user_S");
    m.DefineType(k_Named, t.Literal({t.I32(), t.Array(4, t.I32())}, true));
    const auto k_Nested = t.Literal({t.I32(), t.Literal({t.I32(), t.I64()}, true)}, true);
    m.Declare({"memory", t.I64(), {t.Ptr()}, {}, {}});
    fn.Define("internal", m.LookupCallee("memory"), {{{}, "%arg0"}}, {});
    const auto k_Pointer = fn.StackSlot("%p", t.Ptr());
    fn.FrameStore(fn.Argument("%arg0"), k_Pointer);
    const auto k_S = fn.StackSlot("%s0", k_Named);
    const auto k_Copy = fn.StackSlot("%s1", k_Named);
    const auto k_Live = fn.Flag("%live0");
    fn.Store(fn.Boolean(true), k_Live);
    const auto k_X = fn.Field(k_S, 0);
    fn.Store(fn.Integer(t.I32(), "7"), k_X);
    const auto k_Array = fn.Field(k_S, 1);
    fn.Store(fn.Load(k_X), fn.Element(k_Array, fn.Integer(t.I64(), "2"), true));
    const auto k_Index = fn.Cast(CastOp::Sext, fn.Load(k_X), t.I64());
    fn.Store(fn.Integer(t.I32(), "-1"), fn.Element(k_Array, k_Index, false));
    const auto k_Heap = Addr::Assume(t, fn.Load(k_Pointer), t.I32());
    fn.Store(fn.Integer(t.I32(), "3"), fn.Offset(k_Heap, k_Index));
    fn.Memcpy(k_Copy, k_S);
    fn.Memset0(k_S);
    const auto k_N = fn.StackSlot("%n", k_Nested);
    const auto k_Flat = t.Flat(k_Nested);
    auto packed = fn.Insert(fn.Poison(k_Flat), fn.Integer(t.I32(), "1"), 0);
    packed = fn.Insert(packed, fn.Load(k_X), 1);
    packed = fn.Insert(packed, k_Index, 2);
    fn.StoreLeaves(packed, k_N);
    auto leaves = fn.LoadLeaves(k_N);
    fn.Store(leaves[1], fn.Field(k_N, 1, 0));
    fn.Ret(fn.Binary(BinOp::Add, leaves[2], fn.Load(fn.At(k_N, {1, 1}))));
    fn.Close();
}
void Memory()
{
    Equivalent("memory", EmitMemory);
}

// keep_names == false: the context discards local names, the module still verifies.
void DiscardedNames()
{
    const auto& api = GetLlvmApi();
    auto* context = api.m_LlvmContextCreate();
    LLVMModuleRef built = nullptr;
    {
        IrTypes types;
        LlvmSink sink(api, context, "names", HostTarget(), false);
        ModuleBuilder module{types, sink};
        FunctionBuilder fn{types, module};
        DeclareRuntime(types, module);
        EmitMemory(types, module, fn);
        built = sink.TakeModule();
    }
    char* error = nullptr;
    const bool k_Broken = api.m_LlvmVerifyModule(built, LLVMReturnStatusAction, &error) != 0;
    const std::string k_Verify = error ? error : "";
    api.m_LlvmDisposeMessage(error);
    char* printed = api.m_LlvmPrintModuleToString(built);
    const std::string k_Text = printed;
    api.m_LlvmDisposeMessage(printed);
    api.m_LlvmDisposeModule(built);
    api.m_LlvmContextDispose(context);
    Require(!k_Broken, "discarded names: verify: " + k_Verify);
    Require(k_Text.find("%v") == std::string::npos && k_Text.find("%arg") == std::string::npos &&
                k_Text.find("%s0") == std::string::npos,
            "discarded names still printed:\n" + k_Text);
}

// The ICE path: a label branched to but never begun makes close() throw; the sink, its module
// and context then go away cleanly (the block is adopted by the function, not leaked), also when
// the sink dies mid-function without close().
void UnbegunLabel()
{
    const auto& api = GetLlvmApi();
    const auto k_Run = [&](bool closes)
    {
        auto* context = api.m_LlvmContextCreate();
        std::string thrown;
        LLVMModuleRef built = nullptr;
        {
            IrTypes types;
            LlvmSink sink(api, context, "unbegun", HostTarget(), true);
            ModuleBuilder module{types, sink};
            DeclareRuntime(types, module);
            module.Declare({"f", types.VoidType(), {}, {}, {}});
            sink.Define("internal", module.LookupCallee("f"), {}, {});
            sink.Open("@f", types.VoidType());
            sink.Br("never");
            if (closes)
            {
                sink.Close();
                thrown = sink.Error();
            }
            // Taken before the sink dies: on the mid-function path its destructor adopts.
            built = sink.TakeModule();
        }
        // The never-begun block now belongs to @f (entry + `never`), so disposing the module
        // frees it; a detached block would leak and its branch would dangle.
        auto* f = api.m_LlvmGetNamedFunction(built, "f");
        const unsigned k_Blocks = f ? api.m_LlvmCountBasicBlocks(f) : 0;
        api.m_LlvmDisposeModule(built);
        api.m_LlvmContextDispose(context);
        Require(k_Blocks == 2, std::string("unbegun label not adopted (closes=") + (closes ? "true" : "false") +
                                   ", blocks " + std::to_string(k_Blocks) + ")");
        return thrown;
    };
    const auto k_Thrown = k_Run(true);
    Require(k_Thrown == "internal error: LlvmSink: branch to %never, which never begins", "unbegun label: " + k_Thrown);
    Require(k_Run(false).empty(), "sink destroyed mid-function");
}

// The f64 constant keeps its exact bits (LLVMConstFPFromBits), a signalling NaN included;
// anything but `0x` + 16 hex digits is an internal error.
void FloatBits()
{
    Equivalent("float_bits",
               [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
               {
                   m.Declare({"bits", t.F64(), {}, {}, {}});
                   fn.Define("internal", m.LookupCallee("bits"), {}, {});
                   const auto k_Slot = fn.StackSlot("%d", t.F64());
                   fn.Store(fn.FloatingConstant(t.F64(), "0x7FF0000000000001"), k_Slot);
                   fn.Ret(fn.Load(k_Slot));
                   fn.Close();
               });
    const auto& api = GetLlvmApi();
    for (const std::string k_Bad : {"0x+FF0000000000001", "0x 7F0000000000001", "0x0x00000000000000"})
    {
        auto* context = api.m_LlvmContextCreate();
        std::string thrown;
        {
            const IrTypes k_Types;
            LlvmSink sink(api, context, "bad", HostTarget(), true);
            sink.Floating(k_Types.F64(), k_Bad);
            thrown = sink.Error();
        }
        api.m_LlvmContextDispose(context);
        std::string expected = "internal error: LlvmSink: floating constant ";
        expected += k_Bad;
        Require(thrown == expected, "bad float bits: " + thrown);
    }
}

// Compares, arithmetic, casts, constants; a folded compare still widens through zext (W1a).
void Scalars()
{
    Equivalent("scalars",
               [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
               {
                   m.Declare({"scalars", t.I64(), {t.I64(), t.F64(), t.F32()}, {}, {}});
                   fn.Define("internal", m.LookupCallee("scalars"), {{{}, "%arg0"}, {{}, "%arg1"}, {{}, "%arg2"}}, {});
                   const auto k_A = fn.Argument("%arg0");
                   auto d = fn.Argument("%arg1");
                   auto f = fn.Argument("%arg2");
                   const auto k_Three = fn.Integer(t.I64(), "3");
                   auto acc = k_A;
                   for (const auto k_Pred : {Pred::Eq, Pred::Ne, Pred::Slt, Pred::Sle, Pred::Sgt, Pred::Sge, Pred::Ult,
                                             Pred::Ule, Pred::Ugt, Pred::Uge})
                   {
                       acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::Zext, fn.Icmp(k_Pred, acc, k_Three), t.I64()));
                   }
                   for (const auto k_Pred :
                        {FPred::Oeq, FPred::Une, FPred::Olt, FPred::Ole, FPred::Ogt, FPred::Oge, FPred::Uno})
                   {
                       acc = fn.Binary(BinOp::Xor, acc, fn.Cast(CastOp::Zext, fn.Fcmp(k_Pred, d, d), t.I64()));
                   }
                   for (const auto k_Op :
                        {BinOp::Add, BinOp::Sub, BinOp::Mul, BinOp::SDiv, BinOp::UDiv, BinOp::SRem, BinOp::URem,
                         BinOp::Shl, BinOp::AShr, BinOp::LShr, BinOp::And, BinOp::Or, BinOp::Xor})
                   {
                       acc = fn.Binary(k_Op, acc, k_Three);
                   }
                   const auto k_X = fn.FloatingConstant(t.F64(), "0x3FF8000000000000");
                   for (const auto k_Op : {BinOp::FAdd, BinOp::FSub, BinOp::FMul, BinOp::FDiv})
                   {
                       d = fn.Binary(k_Op, d, k_X);
                   }
                   d = fn.Fneg(d);
                   const auto k_Half = fn.FloatingConstant(t.F32(), "0x3FE0000000000000");
                   f = fn.Binary(BinOp::FAdd, f, k_Half);
                   d = fn.Binary(BinOp::FAdd, d, fn.Cast(CastOp::FPExt, f, t.F64()));
                   const auto k_Narrow = fn.Cast(CastOp::FPTrunc, d, t.F32());
                   acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::FPToSI, k_Narrow, t.I64()));
                   acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::FPToUI, d, t.I64()));
                   d = fn.Binary(BinOp::FAdd, fn.Cast(CastOp::SIToFP, acc, t.F64()),
                                 fn.Cast(CastOp::UIToFP, acc, t.F64()));
                   acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::FPToSI, d, t.I64()));
                   const auto k_Small = fn.Cast(CastOp::Trunc, acc, t.I8());
                   acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::Sext, k_Small, t.I64()));
                   // A compare of two constants: the IRBuilder folds it, TextSink prints `%vN`; both
                   // still widen it with zext (known_bool answers for literals only).
                   const auto k_Folded = fn.Icmp(Pred::Uge, fn.Integer(t.I64(), "5"), k_Three);
                   Require(!fn.KnownBool(k_Folded), "a folded compare is not a literal");
                   Require(fn.KnownBool(fn.Boolean(true)) == std::optional<bool>(true), "literal true");
                   Require(fn.KnownBool(fn.Integer(t.I1(), "0")) == std::optional<bool>(false), "literal 0");
                   acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::Zext, k_Folded, t.I64()));
                   acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::Zext, fn.Poison(t.I8()), t.I64()));
                   fn.Ret(acc);
                   fn.Close();
               });
}

// Overflow intrinsics, extract / insert.
void Aggregates()
{
    Equivalent("aggregates",
               [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
               {
                   m.Declare({"aggregates", t.I32(), {t.I32()}, {}, {}});
                   fn.Define("internal", m.LookupCallee("aggregates"), {{{}, "%arg0"}}, {});
                   const auto k_A = fn.Argument("%arg0");
                   auto acc = k_A;
                   for (const auto k_Op : {Overflow::SAdd, Overflow::UAdd, Overflow::SSub, Overflow::USub,
                                           Overflow::SMul, Overflow::UMul})
                   {
                       const auto k_Pair = fn.Overflow(k_Op, acc, k_A);
                       const auto k_Flag = fn.Cast(CastOp::Zext, fn.Extract(k_Pair, 1), t.I32());
                       acc = fn.Binary(BinOp::Add, fn.Extract(k_Pair, 0), k_Flag);
                   }
                   const auto k_Pair = fn.Insert(fn.Poison(t.Literal({t.I32(), t.I1()}, true)), acc, 0);
                   fn.Ret(fn.Extract(k_Pair, 0));
                   fn.Close();
               });
}

// Branches, a real switch and a compare chain, phi, guard (crux_panic), a counter loop.
void Control()
{
    Equivalent("control",
               [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
               {
                   const auto k_Message = m.Global("@.panic.P0001", "private unnamed_addr constant", t.Array(5, t.I8()),
                                                   Init::Bytes("boom"));
                   const auto k_Source = m.Global("@.source.0", "private unnamed_addr constant", t.Array(9, t.I8()),
                                                  Init::Bytes("a.agni\\n"));
                   m.Declare({"control", t.I32(), {t.I32()}, {}, {}});
                   fn.Define("internal", m.LookupCallee("control"), {{{}, "%arg0"}}, {});
                   const auto k_A = fn.Argument("%arg0");
                   fn.Guard(fn.Icmp(Pred::Slt, k_A, fn.Integer(t.I32(), "0")), k_Message, k_Source, 3, 7);
                   std::vector<std::pair<Value, std::string>> many;
                   many.reserve(6);
                   for (int i = 0; i < 6; ++i)
                   {
                       many.emplace_back(fn.Integer(t.I32(), std::to_string(i)), fn.Label());
                   }
                   const auto k_Otherwise = fn.Label();
                   const auto k_Join = fn.Label();
                   fn.Switch(k_A, k_Otherwise, many);
                   std::vector<std::pair<Value, std::string>> incoming;
                   for (size_t i = 0; i < many.size(); ++i)
                   {
                       fn.begin(many[i].second);
                       incoming.emplace_back(fn.Integer(t.I32(), std::to_string(i * 10)), many[i].second);
                       fn.Jump(k_Join);
                   }
                   fn.begin(k_Otherwise);
                   const auto k_FewA = fn.Label();
                   const auto k_FewB = fn.Label();
                   const auto k_Dead = fn.Label();
                   fn.Switch(k_A, k_Dead, {{fn.Integer(t.I32(), "7"), k_FewA}, {fn.Integer(t.I32(), "8"), k_FewB}});
                   fn.begin(k_Dead);
                   fn.Unreachable();
                   fn.begin(k_FewA);
                   incoming.emplace_back(k_A, k_FewA);
                   fn.Jump(k_Join);
                   fn.begin(k_FewB);
                   incoming.emplace_back(fn.Integer(t.I32(), "1"), k_FewB);
                   fn.Jump(k_Join);
                   fn.begin(k_Join);
                   const auto k_Merged = fn.Phi(t.I32(), incoming);
                   auto total = fn.StackSlot("%total", t.I64());
                   fn.Store(fn.Integer(t.I64(), "0"), total);
                   fn.CounterLoop(fn.Cast(CastOp::Zext, k_Merged, t.I64()),
                                  [&](const Value& i)
                                  {
                                      fn.Store(fn.Binary(BinOp::Add, fn.Load(total), i), total);
                                  });
                   const auto k_Yes = fn.Label();
                   const auto k_No = fn.Label();
                   fn.Br(fn.Boolean(true), k_Yes, k_No);
                   fn.begin(k_No);
                   fn.Ret(fn.Integer(t.I32(), "0"));
                   fn.begin(k_Yes);
                   fn.Ret(fn.Cast(CastOp::Trunc, fn.Load(total), t.I32()));
                   fn.Close();
               });
}

// A phi naming the first block: `entry` is a label like any other (walls run: 41 corpus builds
// threw "branch to %entry, which never begins" before LlvmSink::open registered it).
void EntryLabel()
{
    Equivalent("entry_label",
               [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
               {
                   m.Declare({"pick", t.I32(), {t.I32()}, {}, {}});
                   fn.Define("internal", m.LookupCallee("pick"), {{{}, "%arg0"}}, {});
                   auto a = fn.Argument("%arg0");
                   const auto k_Other = fn.Label();
                   const auto k_Join = fn.Label();
                   fn.Br(fn.Icmp(Pred::Eq, a, fn.Integer(t.I32(), "0")), k_Join, k_Other);
                   fn.begin(k_Other);
                   fn.Jump(k_Join);
                   fn.begin(k_Join);
                   fn.Ret(fn.Phi(t.I32(), {{fn.Integer(t.I32(), "5"), "entry"}, {a, k_Other}}));
                   fn.Close();
               });
}

// Signature attributes (D28): sret, zeroext param and result, Indirect parameter attributes,
// function attributes; calls carry the callee's; a void main entry point.
void Calls()
{
    Equivalent("calls",
               [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
               {
                   auto pair = t.Named("crux_user_P");
                   m.DefineType(pair, t.Literal({t.I64(), t.I64()}, true));
                   Callee make{"make", t.VoidType(), {t.I8(), t.Ptr()}, {{}, pair}, pair};
                   make.m_ParamAttributes = {{{Attribute::ZeroExt}}, {}};
                   m.Declare(make);
                   Callee test{"test", t.I1(), {t.I64()}, {}, {}};
                   test.m_ResultAttributes = {{Attribute::ZeroExt}};
                   test.m_ParamAttributes = {{}};
                   m.Declare(test);
                   m.Declare({"user_main", t.VoidType(), {}, {}, {}});
                   fn.Define(
                       "internal", m.LookupCallee("make"),
                       {{{}, "%arg0"}, {{{Attribute::NoAlias, Attribute::ReadOnly, Attribute::CapturesNone}}, "%s0"}},
                       {{Attribute::InlineHint}, {{"probe-stack", "inline-asm"}}});
                   const auto k_Out = fn.ParamAddr("%ret", pair);
                   const auto k_In = fn.ParamAddr("%s0", pair);
                   fn.Memcpy(k_Out, k_In);
                   const auto k_Flag = fn.Cast(CastOp::Trunc, fn.Argument("%arg0"), t.I1());
                   const auto k_Field = fn.Field(k_Out, 0);
                   fn.Store(fn.Cast(CastOp::Zext, k_Flag, t.I64()), k_Field);
                   fn.Ret();
                   fn.Close();
                   fn.Define("internal", m.LookupCallee("test"), {{{}, "%arg0"}}, {{Attribute::NoInline}});
                   fn.Ret(fn.Icmp(Pred::Ne, fn.Argument("%arg0"), fn.Integer(t.I64(), "0")));
                   fn.Close();
                   fn.Define("internal", m.LookupCallee("user_main"), {}, {});
                   const auto k_Result = fn.StackSlot("%r", pair);
                   const auto k_Copy = fn.StackSlot("%c", pair);
                   fn.Memset0(k_Copy);
                   const auto k_Ok = *fn.Call(m.LookupCallee("test"), {fn.Integer(t.I64(), "4")});
                   const Addr k_Sret = k_Result;
                   fn.Call(m.LookupCallee("make"), {fn.Cast(CastOp::Zext, k_Ok, t.I8()), Arg(k_Copy, t)}, &k_Sret);
                   fn.Ret();
                   fn.Close();
                   m.EntryPoint(m.LookupCallee("user_main"));
               });
}

// Every initializer kind and linkage spelling; an i32 main entry point.
void Globals()
{
    Equivalent("globals",
               [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
               {
                   m.Global("@crux_user_k", "internal constant", t.I32(), Init::Integer("-42"));
                   m.Global("@crux_user_big", "internal constant", t.Integer(128),
                            Init::Integer("170141183460469231731687303715884105727"));
                   m.Global("@crux_user_d", "internal constant", t.F64(), Init::Floating("0x400921FB54442D18"));
                   m.Global("@crux_user_f", "internal constant", t.F32(), Init::Floating("0x3FB99999A0000000"));
                   const auto k_S = t.Literal({t.I32(), t.F64()}, true);
                   m.Global("@crux_user_z", "internal global", k_S, Init::Zero());
                   m.Global("@.str0", "private unnamed_addr constant", t.Array(4, t.I8()),
                            Init::Bytes(std::string("a\0\"", 3)));
                   const auto k_Row = t.Array(2, t.F64());
                   m.Global("@crux_user_grid", "internal constant", t.Array(2, k_Row),
                            Init::Array(k_Row, {Init::Array(t.F64(), {Init::Floating("0x0000000000000000"),
                                                                      Init::Floating("0x3FF0000000000000")}),
                                                Init::Zero()}));
                   m.Declare({"user_main", t.I32(), {}, {}, {}});
                   fn.Define("internal", m.LookupCallee("user_main"), {}, {});
                   fn.Ret(fn.Integer(t.I32(), "0"));
                   fn.Close();
                   m.EntryPoint(m.LookupCallee("user_main"));
               });
}

// W1b (capi-audit): a GEP whose base is a global and whose indices are constants is folded by
// the IRBuilder into a DataLayout-free constant expression; an instruction on the text side
// would be folded by instsimplify further (to an `i8` offset under the datalayout). R6a.4f's
// global stdout (std::io out_flush) made lowering address a global's fields: the TextSink now
// spells the same constant expression and the builder counts no instruction for it. Fields,
// a constant element of a field (a GEP on the fold) and a runtime element (an instruction).
void ConstantGepOnGlobal()
{
    std::pair<uint64_t, uint64_t> instructions;
    const auto k_Folded = Both(
        "w1b",
        [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
        {
            const auto k_S = t.Literal({t.I32(), t.I32(), t.Array(4, t.I32()), t.I64()}, true);
            const auto k_G = m.Global("@crux_user_g", "internal global", k_S, Init::Zero());
            m.Declare({"user_main", t.I32(), {}, {}, {}});
            fn.Define("internal", m.LookupCallee("user_main"), {}, {});
            fn.Store(fn.Load(fn.Field(k_G, 1)), fn.Field(k_G, 0));
            fn.Store(fn.Load(fn.Element(fn.Field(k_G, 2), fn.Integer(t.I64(), "3"), true)), fn.Field(k_G, 1));
            const auto k_At = fn.Load(fn.Field(k_G, 3));
            fn.Ret(fn.Load(fn.Element(fn.Field(k_G, 2), k_At, true)));
            fn.Close();
            m.EntryPoint(m.LookupCallee("user_main"));
        },
        &instructions);
    Require(k_Folded.empty(), "w1b: " + k_Folded);
    Require(instructions.first == instructions.second, "w1b counts: text " + std::to_string(instructions.first) +
                                                           " vs llvm " + std::to_string(instructions.second));
    // The driver hook still names the class if a new fold ever splits the sinks again.
    const std::string k_Mismatch =
        "mismatch in @user_main: text '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr "
        "@crux_user_g, i64 4), align 4' vs llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 "
        "}, ptr @crux_user_g, i32 0, i32 1), align 4'";
    Require(KnownSinkDifference(k_Mismatch) == "W1b (constant GEP on a global)", "w1b not classified: " + k_Mismatch);
    // Only the same global on both sides: a GEP on another global is a new class.
    std::string other = k_Mismatch;
    other.replace(other.find("@crux_user_g", other.find("' vs llvm '")), 12, "@crux_user_h");
    Require(KnownSinkDifference(other).empty(), "w1b classified across globals: " + other);
    // A name that only starts with the text side's global is another global (`@g` is not `@g2`).
    std::string prefixed = k_Mismatch;
    prefixed.replace(prefixed.find("@crux_user_g", prefixed.find("' vs llvm '")), 12, "@crux_user_g2");
    Require(KnownSinkDifference(prefixed).empty(), "w1b classified on a prefix: " + prefixed);
}

// D22 normalisation on hand-written modules.
void Normalisation()
{
    const auto& api = GetLlvmApi();
    const auto k_Check = [&](const std::string& text, const std::string& other)
    {
        auto* context = api.m_LlvmContextCreate();
        auto* module = Parse(api, context, other);
        auto result = SinkMismatch(api, text, module);
        api.m_LlvmDisposeModule(module);
        api.m_LlvmContextDispose(context);
        return result;
    };
    const std::string k_G = "@a = internal global i32 1\n@b = internal global i32 2\n";
    const std::string k_FAdd = "define internal i32 @f(i32 %x) {\nentry:\n  %v0 = add i32 %x, 1\n"
                               "  ret i32 %v0\n}\n";
    const std::string k_FSub = "define internal i32 @f(i32 %x) {\nentry:\n  %v0 = sub i32 %x, 1\n"
                               "  ret i32 %v0\n}\n";
    const std::string k_H = "define internal void @h() {\nentry:\n  ret void\n}\n";
    Require(k_Check(k_G + k_FAdd + k_H, k_H + "@b = internal global i32 2\n" + k_FAdd + "@a = internal global i32 1\n")
                .empty(),
            "entity order swapped");
    Require(k_Check("define internal void @p() #0 {\nentry:\n  ret void\n}\n"
                    "define internal void @q() #1 {\nentry:\n  ret void\n}\n"
                    "attributes #0 = { noinline }\nattributes #1 = { inlinehint }\n",
                    "define internal void @p() #1 {\nentry:\n  ret void\n}\n"
                    "define internal void @q() #0 {\nentry:\n  ret void\n}\n"
                    "attributes #0 = { inlinehint }\nattributes #1 = { noinline }\n")
                .empty(),
            "#0 / #1 swapped");
    Require(k_Check("define internal i1 @k() {\nentry:\n  %v0 = icmp uge i64 5, 3\n  ret i1 %v0\n}\n",
                    "define internal i1 @k() {\nentry:\n  ret i1 true\n}\n")
                .empty(),
            "icmp folded");
    const auto k_Differs = k_Check(k_G + k_FAdd, k_G + k_FSub);
    Require(k_Differs.find("@f") != std::string::npos && k_Differs.find("add") != std::string::npos &&
                k_Differs.find("sub") != std::string::npos,
            "add vs sub: " + k_Differs);
    Require(KnownSinkDifference(k_Differs).empty(), "add vs sub classified: " + k_Differs);
    Require(k_Check(k_G, "@a = internal global i32 1\n").find("@b") != std::string::npos, "missing global is reported");
    // Metadata numbering differences (e.g. from debug module flags) match when bodies match,
    // and differing branch_weights are caught.
    const std::string k_BrA = "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !0\n"
                              "a:\n  ret void\nb:\n  ret void\n}\n!0 = !{!\"branch_weights\", i32 1, i32 2000}\n";
    const std::string k_BrB = "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !3\n"
                              "a:\n  ret void\nb:\n  ret void\n}\n!3 = !{!\"branch_weights\", i32 1, i32 2000}\n";
    const std::string k_BrC = "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !0\n"
                              "a:\n  ret void\nb:\n  ret void\n}\n!0 = !{!\"branch_weights\", i32 5, i32 10}\n";
    Require(k_Check(k_BrA, k_BrB).empty(), "metadata node ids renumbered");
    Require(!k_Check(k_BrA, k_BrC).empty(), "branch_weights mismatch caught");
}
} // namespace

// h2-6d debt: a constant GEP from null (memory::without_provenance, pointer offsets of it) stays
// a constant expression on the built side while the text side's instruction folds with the
// datalayout to `inttoptr`. Byte, wider-element and inbounds forms must all compare equal.
void NullPointerOffsets()
{
    struct Case
    {
        const char* m_Name;
        bool m_Wide;
        bool m_Inbounds;
        const char* m_Index;
    };
    const Case k_Cases[] = {{"byte", false, false, "4096"},
                            {"byte_neg", false, false, "-8"},
                            {"wide", true, false, "3"},
                            {"wide_inbounds", true, true, "5"},
                            {"byte_inbounds", false, true, "16"}};
    for (const auto& c : k_Cases)
    {
        Equivalent(std::string("null gep ") + c.m_Name,
                   [&c](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
                   {
                       m.Declare({"nullgep", t.Ptr(), {}, {}, {}});
                       fn.Define("internal", m.LookupCallee("nullgep"), {}, {});
                       fn.Ret(fn.PointerOffset(fn.NullPointer(), c.m_Wide ? t.I32() : t.I8(),
                                               fn.Integer(t.I64(), c.m_Index), c.m_Inbounds));
                       fn.Close();
                   });
    }
}

// R6a.3 (D982 / D844): startup hooks make the built `main` take (i32, ptr) and call the runtime
// shims first. abi.cpp turns hooks off on Windows, so this is the only host-independent check of
// the real-codegen hook path; the text side is pinned exactly by ir_builder.cpp.
void TestStartupHooks()
{
    for (const bool k_Args : {true, false})
    {
        for (const bool k_Status : {false, true})
        {
            Equivalent(std::string("startup_hooks") + (k_Args ? " args" : "") + (k_Status ? " i32" : ""),
                       [&](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
                       {
                           m.Declare({"user_main", k_Status ? t.I32() : t.VoidType(), {}, {}, {}});
                           fn.Define("internal", m.LookupCallee("user_main"), {}, {});
                           if (k_Status)
                           {
                               fn.Ret(fn.Integer(t.I32(), "0"));
                           }
                           else
                           {
                               fn.Ret();
                           }
                           fn.Close();
                           m.EntryPoint(m.LookupCallee("user_main"), {k_Args, true});
                       });
        }
    }
}

// R10.1 / R10.2: TextSink and LlvmSink parity for new parameter/sret attributes, cold
// crux_panic preamble, and weighted branches.
void R10AttributesAndWeights()
{
    Equivalent(
        "r10_attrs_weights",
        [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn)
        {
            const auto k_Pair = t.Named("crux_user_Pair");
            m.DefineType(k_Pair, t.Literal({t.I64(), t.I64()}, true));
            const auto k_Msg =
                m.Global("@.panic.P0001", "private unnamed_addr constant", t.Array(5, t.I8()), Init::Bytes("boom"));
            const auto k_Source =
                m.Global("@.source.0", "private unnamed_addr constant", t.Array(7, t.I8()), Init::Bytes("a.agni"));

            Attributes refMut{{Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef}};
            refMut.m_Align = 8;
            refMut.m_Dereferenceable = 16;

            Attributes refShared{{Attribute::NoAlias, Attribute::ReadOnly, Attribute::NonNull, Attribute::NoUndef}};
            refShared.m_Align = 4;
            refShared.m_Dereferenceable = 4;

            Attributes sretAttrs{{Attribute::NonNull, Attribute::NoUndef}};
            sretAttrs.m_Align = 8;
            sretAttrs.m_Dereferenceable = 16;

            const Callee k_Helper{"helper", t.VoidType(), {t.Ptr(), t.Ptr()}, {{}, {}}, k_Pair, {refMut, refShared},
                                  {},       sretAttrs};
            m.Declare(k_Helper);
            m.Declare({"caller", t.I64(), {t.Ptr(), t.Ptr()}, {{}, {}}, {}});

            fn.Define("internal", m.LookupCallee("helper"), {{{}, "%arg0"}, {{}, "%arg1"}},
                      {{Attribute::Cold, Attribute::NoUnwind}});
            const auto k_Cond = fn.Icmp(Pred::Eq, fn.Load(fn.ParamAddr("%arg1", t.I32())), fn.Integer(t.I32(), "0"));
            fn.Guard(k_Cond, k_Msg, k_Source, 1, 2);
            const auto k_Out = fn.ParamAddr("%ret", k_Pair);
            const auto k_In = fn.ParamAddr("%arg0", k_Pair);
            fn.Memcpy(k_Out, k_In);
            fn.Ret();
            fn.Close();

            fn.Define("internal", m.LookupCallee("caller"), {{{}, "%arg0"}, {{}, "%arg1"}}, {});
            const auto k_Slot = fn.StackSlot("%out", k_Pair);
            const Addr k_Sret = k_Slot;
            fn.Call(m.LookupCallee("helper"),
                    {Arg{fn.ParamAddr("%arg0", k_Pair).Value(t)}, Arg{fn.ParamAddr("%arg1", t.I32()).Value(t)}},
                    &k_Sret);
            fn.Ret(fn.Load(fn.Field(k_Slot, 0)));
            fn.Close();
        });
}

auto main() -> int
{
    Normalisation();
    Memory();
    DiscardedNames();
    UnbegunLabel();
    FloatBits();
    Scalars();
    Aggregates();
    Control();
    EntryLabel();
    Calls();
    Globals();
    ConstantGepOnGlobal();
    TestStartupHooks();
    NullPointerOffsets();
    R10AttributesAndWeights();
    std::puts("llvm-sink: ok");
    return 0;
}
