// LlvmSink (fast-builds P1b 10a-2): every op group goes through the typed builder twice, once
// into a TextSink and once into an LlvmSink; the built module must verify and say what the text
// says (SinkMismatch, D22). Unit tests pin the D22 normalisation itself.
#include "backend/llvm/LlvmSink.hpp"

#include "backend/llvm/SinkCheck.hpp"
#include "ir/TextSink.hpp"
#include "ir/Builder.hpp"
#include "Target.hpp"

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using namespace Agni;
using namespace Agni::Lowering;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

using Emit = std::function<void(IrTypes&, ModuleBuilder&, FunctionBuilder&)>;

// The runtime signatures lowering registers (ModuleEmission.cpp), so guard() finds crux_panic.
void declare_runtime(IrTypes& t, ModuleBuilder& m) {
    auto ptr = t.Ptr(), i32 = t.I32(), none = t.VoidType();
    m.Declare({"crux_panic", none, {ptr, ptr, i32, i32}, {}, {}});
    m.Declare({"crux_allocate", ptr, {t.I64(), t.I64(), ptr, ptr, i32, i32}, {}, {}});
    m.Declare({"crux_deallocate", none, {ptr, t.I64(), t.I64(), ptr}, {}, {}});
    m.Declare({"crux_note_drop", none, {ptr}, {}, {}});
}

LLVMModuleRef parse(const LlvmApi& api, LLVMContextRef context, const std::string& text) {
    auto* buffer = api.m_LlvmCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "t");
    LLVMModuleRef module = nullptr;
    char* message = nullptr;
    if (api.m_LlvmParseIrInContext(context, buffer, &module, &message)) {
        const std::string error = message ? message : "?";
        api.m_LlvmDisposeMessage(message);
        throw std::runtime_error("parse: " + error);
    }
    return module;
}

// Runs `emit` into both sinks (same datalayout and triple, W4; one context, W5); returns
// sink_mismatch, after requiring that the built module verifies.
// `instructions`, when given, receives the builder's instruction count on each side.
std::string both(const std::string& what, const Emit& emit,
                 std::pair<uint64_t, uint64_t>* instructions = nullptr) {
    const auto& api = GetLlvmApi();
    const auto& target = host_target();
    IrTypes text_types;
    TextSink text(text_types, target.llvm_datalayout, target.llvm_triple);
    {
        ModuleBuilder module{text_types, text};
        FunctionBuilder fn{text_types, module};
        declare_runtime(text_types, module);
        emit(text_types, module, fn);
        if (instructions) {
            instructions->first = module.Counts().m_Instructions;
        }
    }
    auto* context = api.m_LlvmContextCreate();
    LLVMModuleRef built = nullptr;
    {
        IrTypes llvm_types;
        LlvmSink sink(api, context, what, target, true);
        ModuleBuilder module{llvm_types, sink};
        FunctionBuilder fn{llvm_types, module};
        declare_runtime(llvm_types, module);
        emit(llvm_types, module, fn);
        if (instructions) {
            instructions->second = module.Counts().m_Instructions;
        }
        built = sink.TakeModule();
    }
    char* error = nullptr;
    const bool broken = api.m_LlvmVerifyModule(built, LLVMReturnStatusAction, &error) != 0;
    const std::string verify = error ? error : "";
    api.m_LlvmDisposeMessage(error);
    auto mismatch = broken ? "verify: " + verify : SinkMismatch(api, text.Finish(), built);
    api.m_LlvmDisposeModule(built);
    api.m_LlvmContextDispose(context);
    return mismatch;
}
void equivalent(const std::string& what, const Emit& emit) {
    const auto mismatch = both(what, emit);
    require(mismatch.empty(), what + ": " + mismatch);
}

// Allocas, frame stores, loads, stores, every GEP form, leaf moves, memcpy / memset.
void emit_memory(IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
    auto named = t.Named("crux_user_S");
    m.DefineType(named, t.Literal({t.I32(), t.Array(4, t.I32())}, true));
    auto nested = t.Literal({t.I32(), t.Literal({t.I32(), t.I64()}, true)}, true);
    m.Declare({"memory", t.I64(), {t.Ptr()}, {}, {}});
    fn.Define("internal", m.LookupCallee("memory"), {{{}, "%arg0"}}, {});
    auto pointer = fn.StackSlot("%p", t.Ptr());
    fn.FrameStore(fn.Argument("%arg0"), pointer);
    auto s = fn.StackSlot("%s0", named), copy = fn.StackSlot("%s1", named);
    auto live = fn.Flag("%live0");
    fn.Store(fn.Boolean(true), live);
    auto x = fn.Field(s, 0);
    fn.Store(fn.Integer(t.I32(), "7"), x);
    auto array = fn.Field(s, 1);
    fn.Store(fn.Load(x), fn.Element(array, fn.Integer(t.I64(), "2"), true));
    auto index = fn.Cast(CastOp::Sext, fn.Load(x), t.I64());
    fn.Store(fn.Integer(t.I32(), "-1"), fn.Element(array, index, false));
    auto heap = Addr::Assume(t, fn.Load(pointer), t.I32());
    fn.Store(fn.Integer(t.I32(), "3"), fn.Offset(heap, index));
    fn.Memcpy(copy, s);
    fn.Memset0(s);
    auto n = fn.StackSlot("%n", nested);
    auto flat = t.Flat(nested);
    auto packed = fn.Insert(fn.Poison(flat), fn.Integer(t.I32(), "1"), 0);
    packed = fn.Insert(packed, fn.Load(x), 1);
    packed = fn.Insert(packed, index, 2);
    fn.StoreLeaves(packed, n);
    auto leaves = fn.LoadLeaves(n);
    fn.Store(leaves[1], fn.Field(n, 1, 0));
    fn.Ret(fn.Binary(BinOp::Add, leaves[2], fn.Load(fn.At(n, {1, 1}))));
    fn.Close();
}
void memory() {
    equivalent("memory", emit_memory);
}

// keep_names == false: the context discards local names, the module still verifies.
void discarded_names() {
    const auto& api = GetLlvmApi();
    auto* context = api.m_LlvmContextCreate();
    LLVMModuleRef built = nullptr;
    {
        IrTypes types;
        LlvmSink sink(api, context, "names", host_target(), false);
        ModuleBuilder module{types, sink};
        FunctionBuilder fn{types, module};
        declare_runtime(types, module);
        emit_memory(types, module, fn);
        built = sink.TakeModule();
    }
    char* error = nullptr;
    const bool broken = api.m_LlvmVerifyModule(built, LLVMReturnStatusAction, &error) != 0;
    const std::string verify = error ? error : "";
    api.m_LlvmDisposeMessage(error);
    char* printed = api.m_LlvmPrintModuleToString(built);
    const std::string text = printed;
    api.m_LlvmDisposeMessage(printed);
    api.m_LlvmDisposeModule(built);
    api.m_LlvmContextDispose(context);
    require(!broken, "discarded names: verify: " + verify);
    require(text.find("%v") == std::string::npos && text.find("%arg") == std::string::npos &&
                text.find("%s0") == std::string::npos,
            "discarded names still printed:\n" + text);
}

// The ICE path: a label branched to but never begun makes close() throw; the sink, its module
// and context then go away cleanly (the block is adopted by the function, not leaked), also when
// the sink dies mid-function without close().
void unbegun_label() {
    const auto& api = GetLlvmApi();
    const auto run = [&](bool closes) {
        auto* context = api.m_LlvmContextCreate();
        std::string thrown;
        LLVMModuleRef built = nullptr;
        {
            IrTypes types;
            LlvmSink sink(api, context, "unbegun", host_target(), true);
            ModuleBuilder module{types, sink};
            declare_runtime(types, module);
            module.Declare({"f", types.VoidType(), {}, {}, {}});
            sink.Define("internal", module.LookupCallee("f"), {}, {});
            sink.Open("@f", types.VoidType());
            sink.Br("never");
            if (closes) {
                sink.Close();
                thrown = sink.Error();
            }
            // Taken before the sink dies: on the mid-function path its destructor adopts.
            built = sink.TakeModule();
        }
        // The never-begun block now belongs to @f (entry + `never`), so disposing the module
        // frees it; a detached block would leak and its branch would dangle.
        auto* f = api.m_LlvmGetNamedFunction(built, "f");
        const unsigned blocks = f ? api.m_LlvmCountBasicBlocks(f) : 0;
        api.m_LlvmDisposeModule(built);
        api.m_LlvmContextDispose(context);
        require(blocks == 2, std::string("unbegun label not adopted (closes=") +
                                 (closes ? "true" : "false") + ", blocks " +
                                 std::to_string(blocks) + ")");
        return thrown;
    };
    const auto thrown = run(true);
    require(thrown == "internal error: LlvmSink: branch to %never, which never begins",
            "unbegun label: " + thrown);
    require(run(false).empty(), "sink destroyed mid-function");
}

// The f64 constant keeps its exact bits (LLVMConstFPFromBits), a signalling NaN included;
// anything but `0x` + 16 hex digits is an internal error.
void float_bits() {
    equivalent("float_bits", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.Declare({"bits", t.F64(), {}, {}, {}});
        fn.Define("internal", m.LookupCallee("bits"), {}, {});
        auto slot = fn.StackSlot("%d", t.F64());
        fn.Store(fn.FloatingConstant(t.F64(), "0x7FF0000000000001"), slot);
        fn.Ret(fn.Load(slot));
        fn.Close();
    });
    const auto& api = GetLlvmApi();
    for (const std::string bad :
         {"0x+FF0000000000001", "0x 7F0000000000001", "0x0x00000000000000"}) {
        auto* context = api.m_LlvmContextCreate();
        std::string thrown;
        {
            IrTypes types;
            LlvmSink sink(api, context, "bad", host_target(), true);
            sink.Floating(types.F64(), bad);
            thrown = sink.Error();
        }
        api.m_LlvmContextDispose(context);
        std::string expected = "internal error: LlvmSink: floating constant ";
        expected += bad;
        require(thrown == expected, "bad float bits: " + thrown);
    }
}

// Compares, arithmetic, casts, constants; a folded compare still widens through zext (W1a).
void scalars() {
    equivalent("scalars", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.Declare({"scalars", t.I64(), {t.I64(), t.F64(), t.F32()}, {}, {}});
        fn.Define("internal", m.LookupCallee("scalars"), {{{}, "%arg0"}, {{}, "%arg1"}, {{}, "%arg2"}},
                  {});
        auto a = fn.Argument("%arg0"), d = fn.Argument("%arg1"), f = fn.Argument("%arg2");
        auto three = fn.Integer(t.I64(), "3");
        auto acc = a;
        for (auto pred : {Pred::Eq, Pred::Ne, Pred::Slt, Pred::Sle, Pred::Sgt, Pred::Sge, Pred::Ult,
                          Pred::Ule, Pred::Ugt, Pred::Uge}) {
            acc = fn.Binary(BinOp::Add, acc,
                            fn.Cast(CastOp::Zext, fn.Icmp(pred, acc, three), t.I64()));
        }
        for (auto pred :
             {FPred::Oeq, FPred::Une, FPred::Olt, FPred::Ole, FPred::Ogt, FPred::Oge, FPred::Uno}) {
            acc = fn.Binary(BinOp::Xor, acc, fn.Cast(CastOp::Zext, fn.Fcmp(pred, d, d), t.I64()));
        }
        for (auto op : {BinOp::Add, BinOp::Sub, BinOp::Mul, BinOp::SDiv, BinOp::UDiv, BinOp::SRem,
                        BinOp::URem, BinOp::Shl, BinOp::AShr, BinOp::LShr, BinOp::And, BinOp::Or,
                        BinOp::Xor}) {
            acc = fn.Binary(op, acc, three);
        }
        auto x = fn.FloatingConstant(t.F64(), "0x3FF8000000000000");
        for (auto op : {BinOp::FAdd, BinOp::FSub, BinOp::FMul, BinOp::FDiv}) {
            d = fn.Binary(op, d, x);
        }
        d = fn.Fneg(d);
        auto half = fn.FloatingConstant(t.F32(), "0x3FE0000000000000");
        f = fn.Binary(BinOp::FAdd, f, half);
        d = fn.Binary(BinOp::FAdd, d, fn.Cast(CastOp::FPExt, f, t.F64()));
        auto narrow = fn.Cast(CastOp::FPTrunc, d, t.F32());
        acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::FPToSI, narrow, t.I64()));
        acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::FPToUI, d, t.I64()));
        d = fn.Binary(BinOp::FAdd, fn.Cast(CastOp::SIToFP, acc, t.F64()),
                      fn.Cast(CastOp::UIToFP, acc, t.F64()));
        acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::FPToSI, d, t.I64()));
        auto small = fn.Cast(CastOp::Trunc, acc, t.I8());
        acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::Sext, small, t.I64()));
        // A compare of two constants: the IRBuilder folds it, TextSink prints `%vN`; both
        // still widen it with zext (known_bool answers for literals only).
        auto folded = fn.Icmp(Pred::Uge, fn.Integer(t.I64(), "5"), three);
        require(!fn.KnownBool(folded), "a folded compare is not a literal");
        require(fn.KnownBool(fn.Boolean(true)) == std::optional<bool>(true), "literal true");
        require(fn.KnownBool(fn.Integer(t.I1(), "0")) == std::optional<bool>(false), "literal 0");
        acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::Zext, folded, t.I64()));
        acc = fn.Binary(BinOp::Add, acc, fn.Cast(CastOp::Zext, fn.Poison(t.I8()), t.I64()));
        fn.Ret(acc);
        fn.Close();
    });
}

// Overflow intrinsics, extract / insert.
void aggregates() {
    equivalent("aggregates", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.Declare({"aggregates", t.I32(), {t.I32()}, {}, {}});
        fn.Define("internal", m.LookupCallee("aggregates"), {{{}, "%arg0"}}, {});
        auto a = fn.Argument("%arg0");
        auto acc = a;
        for (auto op : {Overflow::SAdd, Overflow::UAdd, Overflow::SSub, Overflow::USub,
                        Overflow::SMul, Overflow::UMul}) {
            auto pair = fn.Overflow(op, acc, a);
            auto flag = fn.Cast(CastOp::Zext, fn.Extract(pair, 1), t.I32());
            acc = fn.Binary(BinOp::Add, fn.Extract(pair, 0), flag);
        }
        auto pair = fn.Insert(fn.Poison(t.Literal({t.I32(), t.I1()}, true)), acc, 0);
        fn.Ret(fn.Extract(pair, 0));
        fn.Close();
    });
}

// Branches, a real switch and a compare chain, phi, guard (crux_panic), a counter loop.
void control() {
    equivalent("control", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        auto message = m.Global("@.panic.P0001", "private unnamed_addr constant",
                                t.Array(5, t.I8()), Init::Bytes("boom"));
        auto source = m.Global("@.source.0", "private unnamed_addr constant", t.Array(9, t.I8()),
                               Init::Bytes("a.agni\\n"));
        m.Declare({"control", t.I32(), {t.I32()}, {}, {}});
        fn.Define("internal", m.LookupCallee("control"), {{{}, "%arg0"}}, {});
        auto a = fn.Argument("%arg0");
        fn.Guard(fn.Icmp(Pred::Slt, a, fn.Integer(t.I32(), "0")), message, source, 3, 7);
        std::vector<std::pair<Value, std::string>> many;
        many.reserve(6);
        for (int i = 0; i < 6; ++i) {
            many.emplace_back(fn.Integer(t.I32(), std::to_string(i)), fn.Label());
        }
        auto otherwise = fn.Label(), join = fn.Label();
        fn.Switch(a, otherwise, many);
        std::vector<std::pair<Value, std::string>> incoming;
        for (size_t i = 0; i < many.size(); ++i) {
            fn.begin(many[i].second);
            incoming.emplace_back(fn.Integer(t.I32(), std::to_string(i * 10)), many[i].second);
            fn.Jump(join);
        }
        fn.begin(otherwise);
        auto few_a = fn.Label(), few_b = fn.Label(), dead = fn.Label();
        fn.Switch(a, dead, {{fn.Integer(t.I32(), "7"), few_a}, {fn.Integer(t.I32(), "8"), few_b}});
        fn.begin(dead);
        fn.Unreachable();
        fn.begin(few_a);
        incoming.emplace_back(a, few_a);
        fn.Jump(join);
        fn.begin(few_b);
        incoming.emplace_back(fn.Integer(t.I32(), "1"), few_b);
        fn.Jump(join);
        fn.begin(join);
        auto merged = fn.Phi(t.I32(), incoming);
        auto total = fn.StackSlot("%total", t.I64());
        fn.Store(fn.Integer(t.I64(), "0"), total);
        fn.CounterLoop(fn.Cast(CastOp::Zext, merged, t.I64()), [&](const Value& i) {
            fn.Store(fn.Binary(BinOp::Add, fn.Load(total), i), total);
        });
        auto yes = fn.Label(), no = fn.Label();
        fn.Br(fn.Boolean(true), yes, no);
        fn.begin(no);
        fn.Ret(fn.Integer(t.I32(), "0"));
        fn.begin(yes);
        fn.Ret(fn.Cast(CastOp::Trunc, fn.Load(total), t.I32()));
        fn.Close();
    });
}

// A phi naming the first block: `entry` is a label like any other (walls run: 41 corpus builds
// threw "branch to %entry, which never begins" before LlvmSink::open registered it).
void entry_label() {
    equivalent("entry_label", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.Declare({"pick", t.I32(), {t.I32()}, {}, {}});
        fn.Define("internal", m.LookupCallee("pick"), {{{}, "%arg0"}}, {});
        auto a = fn.Argument("%arg0");
        auto other = fn.Label(), join = fn.Label();
        fn.Br(fn.Icmp(Pred::Eq, a, fn.Integer(t.I32(), "0")), join, other);
        fn.begin(other);
        fn.Jump(join);
        fn.begin(join);
        fn.Ret(fn.Phi(t.I32(), {{fn.Integer(t.I32(), "5"), "entry"}, {a, other}}));
        fn.Close();
    });
}

// Signature attributes (D28): sret, zeroext param and result, Indirect parameter attributes,
// function attributes; calls carry the callee's; a void main entry point.
void calls() {
    equivalent("calls", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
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
        fn.Define("internal", m.LookupCallee("make"),
                  {{{}, "%arg0"},
                   {{{Attribute::NoAlias, Attribute::ReadOnly, Attribute::CapturesNone}}, "%s0"}},
                  {{Attribute::InlineHint}, {{"probe-stack", "inline-asm"}}});
        auto out = fn.ParamAddr("%ret", pair);
        auto in = fn.ParamAddr("%s0", pair);
        fn.Memcpy(out, in);
        auto flag = fn.Cast(CastOp::Trunc, fn.Argument("%arg0"), t.I1());
        auto field = fn.Field(out, 0);
        fn.Store(fn.Cast(CastOp::Zext, flag, t.I64()), field);
        fn.Ret();
        fn.Close();
        fn.Define("internal", m.LookupCallee("test"), {{{}, "%arg0"}}, {{Attribute::NoInline}});
        fn.Ret(fn.Icmp(Pred::Ne, fn.Argument("%arg0"), fn.Integer(t.I64(), "0")));
        fn.Close();
        fn.Define("internal", m.LookupCallee("user_main"), {}, {});
        auto result = fn.StackSlot("%r", pair), copy = fn.StackSlot("%c", pair);
        fn.Memset0(copy);
        auto ok = *fn.Call(m.LookupCallee("test"), {fn.Integer(t.I64(), "4")});
        Addr sret = result;
        fn.Call(m.LookupCallee("make"), {fn.Cast(CastOp::Zext, ok, t.I8()), Arg(copy, t)}, &sret);
        fn.Ret();
        fn.Close();
        m.EntryPoint(m.LookupCallee("user_main"));
    });
}

// Every initializer kind and linkage spelling; an i32 main entry point.
void globals() {
    equivalent("globals", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.Global("@crux_user_k", "internal constant", t.I32(), Init::Integer("-42"));
        m.Global("@crux_user_big", "internal constant", t.Integer(128),
                 Init::Integer("170141183460469231731687303715884105727"));
        m.Global("@crux_user_d", "internal constant", t.F64(),
                 Init::Floating("0x400921FB54442D18"));
        m.Global("@crux_user_f", "internal constant", t.F32(),
                 Init::Floating("0x3FB99999A0000000"));
        auto s = t.Literal({t.I32(), t.F64()}, true);
        m.Global("@crux_user_z", "internal global", s, Init::Zero());
        m.Global("@.str0", "private unnamed_addr constant", t.Array(4, t.I8()),
                 Init::Bytes(std::string("a\0\"", 3)));
        auto row = t.Array(2, t.F64());
        m.Global("@crux_user_grid", "internal constant", t.Array(2, row),
                 Init::Array(row, {Init::Array(t.F64(), {Init::Floating("0x0000000000000000"),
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
void constant_gep_on_global() {
    std::pair<uint64_t, uint64_t> instructions;
    const auto folded = both(
        "w1b",
        [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
            auto s = t.Literal({t.I32(), t.I32(), t.Array(4, t.I32()), t.I64()}, true);
            auto g = m.Global("@crux_user_g", "internal global", s, Init::Zero());
            m.Declare({"user_main", t.I32(), {}, {}, {}});
            fn.Define("internal", m.LookupCallee("user_main"), {}, {});
            fn.Store(fn.Load(fn.Field(g, 1)), fn.Field(g, 0));
            fn.Store(fn.Load(fn.Element(fn.Field(g, 2), fn.Integer(t.I64(), "3"), true)),
                     fn.Field(g, 1));
            auto at = fn.Load(fn.Field(g, 3));
            fn.Ret(fn.Load(fn.Element(fn.Field(g, 2), at, true)));
            fn.Close();
            m.EntryPoint(m.LookupCallee("user_main"));
        },
        &instructions);
    require(folded.empty(), "w1b: " + folded);
    require(instructions.first == instructions.second,
            "w1b counts: text " + std::to_string(instructions.first) + " vs llvm " +
                std::to_string(instructions.second));
    // The driver hook still names the class if a new fold ever splits the sinks again.
    const std::string mismatch =
        "mismatch in @user_main: text '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr "
        "@crux_user_g, i64 4), align 4' vs llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 "
        "}, ptr @crux_user_g, i32 0, i32 1), align 4'";
    require(KnownSinkDifference(mismatch) == "W1b (constant GEP on a global)",
            "w1b not classified: " + mismatch);
    // Only the same global on both sides: a GEP on another global is a new class.
    std::string other = mismatch;
    other.replace(other.find("@crux_user_g", other.find("' vs llvm '")), 12, "@crux_user_h");
    require(KnownSinkDifference(other).empty(), "w1b classified across globals: " + other);
    // A name that only starts with the text side's global is another global (`@g` is not `@g2`).
    std::string prefixed = mismatch;
    prefixed.replace(prefixed.find("@crux_user_g", prefixed.find("' vs llvm '")), 12,
                     "@crux_user_g2");
    require(KnownSinkDifference(prefixed).empty(), "w1b classified on a prefix: " + prefixed);
}

// D22 normalisation on hand-written modules.
void normalisation() {
    const auto& api = GetLlvmApi();
    const auto check = [&](const std::string& text, const std::string& other) {
        auto* context = api.m_LlvmContextCreate();
        auto* module = parse(api, context, other);
        auto result = SinkMismatch(api, text, module);
        api.m_LlvmDisposeModule(module);
        api.m_LlvmContextDispose(context);
        return result;
    };
    const std::string g = "@a = internal global i32 1\n@b = internal global i32 2\n";
    const std::string f_add = "define internal i32 @f(i32 %x) {\nentry:\n  %v0 = add i32 %x, 1\n"
                              "  ret i32 %v0\n}\n";
    const std::string f_sub = "define internal i32 @f(i32 %x) {\nentry:\n  %v0 = sub i32 %x, 1\n"
                              "  ret i32 %v0\n}\n";
    const std::string h = "define internal void @h() {\nentry:\n  ret void\n}\n";
    require(check(g + f_add + h,
                  h + "@b = internal global i32 2\n" + f_add + "@a = internal global i32 1\n")
                .empty(),
            "entity order swapped");
    require(check("define internal void @p() #0 {\nentry:\n  ret void\n}\n"
                  "define internal void @q() #1 {\nentry:\n  ret void\n}\n"
                  "attributes #0 = { noinline }\nattributes #1 = { inlinehint }\n",
                  "define internal void @p() #1 {\nentry:\n  ret void\n}\n"
                  "define internal void @q() #0 {\nentry:\n  ret void\n}\n"
                  "attributes #0 = { inlinehint }\nattributes #1 = { noinline }\n")
                .empty(),
            "#0 / #1 swapped");
    require(check("define internal i1 @k() {\nentry:\n  %v0 = icmp uge i64 5, 3\n  ret i1 %v0\n}\n",
                  "define internal i1 @k() {\nentry:\n  ret i1 true\n}\n")
                .empty(),
            "icmp folded");
    const auto differs = check(g + f_add, g + f_sub);
    require(differs.find("@f") != std::string::npos && differs.find("add") != std::string::npos &&
                differs.find("sub") != std::string::npos,
            "add vs sub: " + differs);
    require(KnownSinkDifference(differs).empty(), "add vs sub classified: " + differs);
    require(check(g, "@a = internal global i32 1\n").find("@b") != std::string::npos,
            "missing global is reported");
    // Metadata numbering differences (e.g. from debug module flags) match when bodies match,
    // and differing branch_weights are caught.
    const std::string br_a =
        "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !0\n"
        "a:\n  ret void\nb:\n  ret void\n}\n!0 = !{!\"branch_weights\", i32 1, i32 2000}\n";
    const std::string br_b =
        "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !3\n"
        "a:\n  ret void\nb:\n  ret void\n}\n!3 = !{!\"branch_weights\", i32 1, i32 2000}\n";
    const std::string br_c =
        "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !0\n"
        "a:\n  ret void\nb:\n  ret void\n}\n!0 = !{!\"branch_weights\", i32 5, i32 10}\n";
    require(check(br_a, br_b).empty(), "metadata node ids renumbered");
    require(!check(br_a, br_c).empty(), "branch_weights mismatch caught");
}
} // namespace

// h2-6d debt: a constant GEP from null (memory::without_provenance, pointer offsets of it) stays
// a constant expression on the built side while the text side's instruction folds with the
// datalayout to `inttoptr`. Byte, wider-element and inbounds forms must all compare equal.
void null_pointer_offsets() {
    struct Case {
        const char* name;
        bool wide;
        bool inbounds;
        const char* index;
    };
    const Case cases[] = {{"byte", false, false, "4096"},
                          {"byte_neg", false, false, "-8"},
                          {"wide", true, false, "3"},
                          {"wide_inbounds", true, true, "5"},
                          {"byte_inbounds", false, true, "16"}};
    for (const auto& c : cases) {
        equivalent(std::string("null gep ") + c.name,
                   [&c](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
                       m.Declare({"nullgep", t.Ptr(), {}, {}, {}});
                       fn.Define("internal", m.LookupCallee("nullgep"), {}, {});
                       fn.Ret(fn.PointerOffset(fn.NullPointer(), c.wide ? t.I32() : t.I8(),
                                                fn.Integer(t.I64(), c.index), c.inbounds));
                       fn.Close();
                   });
    }
}

// R6a.3 (D982 / D844): startup hooks make the built `main` take (i32, ptr) and call the runtime
// shims first. abi.cpp turns hooks off on Windows, so this is the only host-independent check of
// the real-codegen hook path; the text side is pinned exactly by ir_builder.cpp.
void startup_hooks() {
    for (const bool args : {true, false}) {
        for (const bool status : {false, true}) {
            equivalent(std::string("startup_hooks") + (args ? " args" : "") +
                           (status ? " i32" : ""),
                       [&](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
                           m.Declare({"user_main", status ? t.I32() : t.VoidType(), {}, {}, {}});
                           fn.Define("internal", m.LookupCallee("user_main"), {}, {});
                           if (status) {
                               fn.Ret(fn.Integer(t.I32(), "0"));
                           } else {
                               fn.Ret();
                           }
                           fn.Close();
                           m.EntryPoint(m.LookupCallee("user_main"), {args, true});
                       });
        }
    }
}

// R10.1 / R10.2: TextSink and LlvmSink parity for new parameter/sret attributes, cold
// crux_panic preamble, and weighted branches.
void r10_attributes_and_weights() {
    equivalent("r10_attrs_weights", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        auto pair = t.Named("crux_user_Pair");
        m.DefineType(pair, t.Literal({t.I64(), t.I64()}, true));
        auto msg = m.Global("@.panic.P0001", "private unnamed_addr constant", t.Array(5, t.I8()),
                            Init::Bytes("boom"));
        auto source = m.Global("@.source.0", "private unnamed_addr constant", t.Array(7, t.I8()),
                               Init::Bytes("a.agni"));

        Attributes ref_mut{{Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef}};
        ref_mut.m_Align = 8;
        ref_mut.m_Dereferenceable = 16;

        Attributes ref_shared{
            {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NonNull, Attribute::NoUndef}};
        ref_shared.m_Align = 4;
        ref_shared.m_Dereferenceable = 4;

        Attributes sret_attrs{{Attribute::NonNull, Attribute::NoUndef}};
        sret_attrs.m_Align = 8;
        sret_attrs.m_Dereferenceable = 16;

        Callee helper{"helper", t.VoidType(), {t.Ptr(), t.Ptr()},
                      {{}, {}}, pair,          {ref_mut, ref_shared},
                      {},       sret_attrs};
        m.Declare(helper);
        m.Declare({"caller", t.I64(), {t.Ptr(), t.Ptr()}, {{}, {}}, {}});

        fn.Define("internal", m.LookupCallee("helper"), {{{}, "%arg0"}, {{}, "%arg1"}},
                  {{Attribute::Cold, Attribute::NoUnwind}});
        auto cond =
            fn.Icmp(Pred::Eq, fn.Load(fn.ParamAddr("%arg1", t.I32())), fn.Integer(t.I32(), "0"));
        fn.Guard(cond, msg, source, 1, 2);
        auto out = fn.ParamAddr("%ret", pair);
        auto in = fn.ParamAddr("%arg0", pair);
        fn.Memcpy(out, in);
        fn.Ret();
        fn.Close();

        fn.Define("internal", m.LookupCallee("caller"), {{{}, "%arg0"}, {{}, "%arg1"}}, {});
        auto slot = fn.StackSlot("%out", pair);
        Addr sret = slot;
        fn.Call(m.LookupCallee("helper"),
                {Arg{fn.ParamAddr("%arg0", pair).Value(t)},
                 Arg{fn.ParamAddr("%arg1", t.I32()).Value(t)}},
                &sret);
        fn.Ret(fn.Load(fn.Field(slot, 0)));
        fn.Close();
    });
}

int main() {
    try {
        normalisation();
        memory();
        discarded_names();
        unbegun_label();
        float_bits();
        scalars();
        aggregates();
        control();
        entry_label();
        calls();
        globals();
        constant_gep_on_global();
        startup_hooks();
        null_pointer_offsets();
        r10_attributes_and_weights();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "llvm-sink: %s\n", error.what());
        return 1;
    }
    std::puts("llvm-sink: ok");
    return 0;
}
