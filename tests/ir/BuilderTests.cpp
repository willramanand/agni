// Unit tests for the typed IR builder (src/ir/builder.cc): every operation
// prints the text lowering printed by hand (goldens taken from IR snapshots),
// and every mismatch class records the type-mismatch internal error.
#include "ir/Builder.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#include "ir/TextSink.hpp"

namespace Agni::Lowering
{
namespace
{
void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        std::fprintf(stderr, "ir-builder: %s\n", message.c_str());
        std::exit(1);
    }
}

// A module with one open function `@f` returning `result`, and the agni_panic
// signature.
struct Fixture
{
    IrTypes m_Types;
    TextSink m_Sink{m_Types};
    ModuleBuilder m_Module{m_Types, m_Sink};
    FunctionBuilder m_Fn{m_Types, m_Module};
    explicit Fixture(bool voidResult = false)
    {
        const auto k_Ptr = m_Types.Ptr();
        const auto k_I32 = m_Types.I32();
        m_Module.Declare({"agni_panic", m_Types.VoidType(), {k_Ptr, k_Ptr, k_I32, k_I32}, {{}, {}, {}, {}}, {}});
        m_Fn.Open("f", voidResult ? m_Types.VoidType() : k_I32);
    }
    // The body text emitted so far (the function is closed).
    auto Body() -> std::string
    {
        m_Fn.Close();
        auto text = m_Sink.TakeCode();
        return text;
    }
};

void ExpectText(const std::function<void(Fixture&)>& emit, const std::string& golden, const std::string& what)
{
    Fixture f;
    emit(f);
    const auto k_Text = f.Body();
    Require(k_Text == golden, what + ": got\n" + k_Text + "expected\n" + golden);
}

void ExpectMismatch(const std::function<void(Fixture&)>& emit, const std::string& fragment, const std::string& what)
{
    Fixture f;
    emit(f);
    Require(f.m_Types.HasError(), what + ": no mismatch reported");
    const std::string k_Message(f.m_Types.Error());
    Require(k_Message.starts_with("internal error: IR type mismatch: "), what + ": wrong message " + k_Message);
    Require(k_Message.find(fragment) != std::string::npos, what + ": message lacks '" + fragment + "': " + k_Message);
}

void Types()
{
    IrTypes t;
    Require(t.Integer(32) == t.I32(), "integers interned");
    const auto k_P = t.Named("agni_user_P");
    Require(k_P.Text() == "%agni_user_P", "named spelling");
    Require(t.Fields(k_P) == nullptr, "no body before set_body");
    t.SetBody(k_P, {t.I32(), t.I64()});
    Require(t.Fields(k_P) && t.Fields(k_P)->size() == 2, "body registered");
    const auto k_Result = t.Literal({t.I32(), t.Literal({t.I32()}, false), t.Literal({k_P}, false)}, true);
    Require(k_Result.Text() == "{ i32, {i32}, {%agni_user_P} }", "Result spelling " + k_Result.Text());
    Require(t.Literal({}, false).Text() == "{}", "empty literal");
    Require(t.Literal({t.I1(), t.I32()}, true).Text() == "{ i1, i32 }", "optional spelling");
    Require(t.Literal({t.I1(), t.I32()}, false) != t.Literal({t.I1(), t.I32()}, true),
            "spaced and tight literals differ");
    Require(t.Array(4, t.I8()).Text() == "[4 x i8]", "array spelling");
    Require(t.Literal({t.Ptr(), t.I64()}, true).Text() == "{ ptr, i64 }", "slice spelling");
    // Layout (checked against llc on the suite corpus, history.md#fast-builds
    // step 6 notes).
    Require(t.AllocSize(k_P) == 16 && t.Alignment(k_P) == 8, "named struct layout");
    Require(t.AllocSize(t.Literal({t.I1(), k_P}, true)) == 24, "optional layout");
    Require(t.AllocSize(k_Result) == 24, "result layout");
    Require(t.AllocSize(t.Literal({}, false)) == 0, "empty struct layout");
    Require(t.AllocSize(t.Literal({t.I32(), t.I8()}, false)) == 8, "tail padding");
    Require(t.AllocSize(t.Array(3, t.Literal({t.I64(), t.I1()}, false))) == 48, "array stride");
    Require(t.AllocSize(t.Integer(128)) == 16 && t.Alignment(t.Integer(128)) == 16, "i128");
    Require(t.AllocSize(t.Literal({t.I8(), t.Integer(16), t.F32(), t.F64(), t.Ptr()}, false)) == 24, "mixed scalars");
    t.SetBody(k_P, {t.I32()});
    Require(t.HasError(), "a different second body records an error");
    IrTypes opaque;
    opaque.AllocSize(opaque.Named("agni_user_Opaque"));
    Require(opaque.HasError(), "no layout without a body");
}

void Goldens()
{
    const std::string k_Head = "entry:\n";
    ExpectText(
        [](Fixture& f)
        {
            const auto k_Slot = f.m_Fn.StackSlot("%s0", f.m_Types.I32());
            f.m_Fn.Store(f.m_Fn.Integer(f.m_Types.I32(), "42"), k_Slot);
            const auto k_V = f.m_Fn.Load(k_Slot);
            f.m_Fn.Ret(k_V);
        },
        k_Head + "  %s0 = alloca i32\n  store i32 42, ptr %s0\n  %v0 = load i32, ptr "
                 "%s0\n  ret i32 "
                 "%v0\n}\n\n",
        "alloca/store/load/ret");
    ExpectText(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            const auto k_P = t.Named("agni_user_P");
            t.SetBody(k_P, {t.I32(), t.Literal({t.I64(), t.I1()}, false)});
            const auto k_A = f.m_Fn.StackSlot("%agg0", k_P);
            const auto k_B = f.m_Fn.StackSlot("%agg1", k_P);
            f.m_Fn.Memcpy(k_A, k_B);
            f.m_Fn.Memset0(k_B);
            const auto k_Inner = f.m_Fn.Field(k_A, 1, 0);
            Require(k_Inner.m_Pointee == t.I64() && f.m_Sink.Text(k_Inner.m_Root) == "%agg0", "field type and root");
            f.m_Fn.Unreachable();
        },
        k_Head + "  %agg0 = alloca %agni_user_P\n  %agg1 = alloca %agni_user_P\n"
                 "  call void @llvm.memcpy.p0.p0.i64(ptr %agg0, ptr %agg1, i64 24, i1 "
                 "false)\n"
                 "  call void @llvm.memset.p0.i64(ptr %agg1, i8 0, i64 24, i1 false)\n"
                 "  %v0 = getelementptr inbounds %agni_user_P, ptr %agg0, i32 0, i32 "
                 "1, i32 0\n  "
                 "unreachable\n}\n\n",
        "memcpy/memset/field");
    ExpectText(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            const auto k_Arr = f.m_Fn.StackSlot("%s1", t.Array(3, t.I8()));
            const auto k_E = f.m_Fn.Element(k_Arr, f.m_Fn.Integer(t.I64(), "2"), true);
            const auto k_O = f.m_Fn.Offset(k_E, f.m_Fn.Integer(t.I64(), "1"));
            Require(k_O.m_Pointee == t.I8(), "offset keeps the element type");
            f.m_Fn.Unreachable();
        },
        k_Head + "  %s1 = alloca [3 x i8]\n  %v0 = getelementptr inbounds [3 x i8], "
                 "ptr %s1, i64 0, "
                 "i64 2\n"
                 "  %v1 = getelementptr inbounds i8, ptr %v0, i64 1\n  "
                 "unreachable\n}\n\n",
        "element/offset");
    ExpectText(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            const auto k_A = f.m_Fn.Integer(t.I32(), "1");
            const auto k_B = f.m_Fn.Integer(t.I32(), "2");
            const auto k_Pair = f.m_Fn.Overflow(Overflow::SAdd, k_A, k_B);
            const auto k_Value = f.m_Fn.Extract(k_Pair, 0);
            const auto k_Flag = f.m_Fn.Extract(k_Pair, 1);
            const auto k_Msg = f.m_Sink.Named("@.msg0");
            const auto k_Source = f.m_Sink.Named("@.source.0");
            f.m_Fn.Guard(k_Flag, Addr{k_Msg, t.Array(1, t.I8()), k_Msg}, Addr{k_Source, t.Array(1, t.I8()), k_Source},
                         3, 7);
            const auto k_Lt = f.m_Fn.Icmp(Pred::Slt, k_Value, k_B);
            const auto k_X = f.m_Fn.Binary(BinOp::Xor, k_Lt, f.m_Fn.Boolean(true));
            const auto k_W = f.m_Fn.Cast(CastOp::Zext, k_X, t.I32());
            f.m_Fn.Ret(k_W);
        },
        k_Head + "  %v0 = call { i32, i1 } @llvm.sadd.with.overflow.i32(i32 1, i32 "
                 "2)\n"
                 "  %v1 = extractvalue { i32, i1 } %v0, 0\n  %v2 = extractvalue { "
                 "i32, i1 } %v0, 1\n"
                 "  br i1 %v2, label %b0, label %b1, !prof !0\nb0:\n"
                 "  call void @agni_panic(ptr @.msg0, ptr @.source.0, i32 3, i32 7)\n "
                 " "
                 "unreachable\nb1:\n"
                 "  %v3 = icmp slt i32 %v1, 2\n  %v4 = xor i1 %v3, true\n  %v5 = zext "
                 "i1 %v4 to i32\n"
                 "  ret i32 %v5\n}\n\n",
        "overflow/extract/guard/icmp/xor/zext");
    ExpectText(
        [](Fixture& f)
        {
            const auto& t = f.m_Types;
            const auto k_D = f.m_Fn.FloatingConstant(t.F64(), "0x4045000000000000");
            const auto k_N = f.m_Fn.Fneg(k_D);
            const auto k_C = f.m_Fn.Fcmp(FPred::Uno, k_N, k_N);
            auto s = f.m_Fn.Cast(CastOp::FPToSI, k_N, t.I32());
            auto end = f.m_Fn.Label();
            auto other = f.m_Fn.Label();
            f.m_Fn.Br(k_C, end, other);
            f.m_Fn.begin(other);
            f.m_Fn.Jump(end);
            f.m_Fn.begin(end);
            const auto k_P = f.m_Fn.Phi(t.I32(), {{s, "entry"}, {f.m_Fn.Integer(t.I32(), "0"), other}});
            f.m_Fn.Switch(k_P, end, {{f.m_Fn.Integer(t.I32(), "0"), other}, {f.m_Fn.Integer(t.I32(), "1"), end}});
        },
        k_Head + "  %v0 = fneg double 0x4045000000000000\n  %v1 = fcmp uno double "
                 "%v0, %v0\n"
                 "  %v2 = fptosi double %v0 to i32\n  br i1 %v1, label %b0, label "
                 "%b1\nb1:\n  br "
                 "label %b0\nb0:\n"
                 "  %v3 = phi i32 [ %v2, %entry ], [ 0, %b1 ]\n"
                 "  %v4 = icmp eq i32 %v3, 0\n  br i1 %v4, label %b1, label %b2\nb2:\n"
                 "  %v5 = icmp eq i32 %v3, 1\n  br i1 %v5, label %b0, label "
                 "%b0\n}\n\n",
        "fneg/fcmp/cast/br/jump/phi/switch chain");
    ExpectText(
        [](Fixture& f)
        {
            const auto& t = f.m_Types;
            const auto k_V = f.m_Fn.Integer(t.I32(), "7");
            std::vector<std::pair<Value, std::string>> cases;
            cases.reserve(5);
            for (int i = 0; i < 5; ++i)
            {
                cases.emplace_back(f.m_Fn.Integer(t.I32(), std::to_string(i)), "entry");
            }
            f.m_Fn.Switch(k_V, "entry", cases);
        },
        k_Head + "  switch i32 7, label %entry [ i32 0, label %entry i32 1, label "
                 "%entry i32 2, "
                 "label %entry i32 3, label %entry i32 4, label %entry ]\n}\n\n",
        "switch above the chain limit");
    ExpectText(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            auto slice = t.Literal({t.Ptr(), t.I64()}, true);
            const auto k_V = f.m_Fn.Insert(f.m_Fn.Poison(slice), Value{t.Ptr(), f.m_Sink.Named("%p")}, 0);
            const auto k_W = f.m_Fn.Insert(k_V, f.m_Fn.Integer(t.I64(), "3"), 1);
            auto big = t.Named("agni_user_Big");
            t.SetBody(big, {t.Array(4096, t.I8())});
            f.m_Module.Declare({"g", t.VoidType(), {slice, t.Ptr()}, {{}, big}, big});
            const auto k_Ret = f.m_Fn.StackSlot("%agg0", big);
            const auto k_Copy = f.m_Fn.StackSlot("%agg1", big);
            f.m_Fn.Call(f.m_Module.LookupCallee("g"), {k_W, Arg(k_Copy, t)}, &k_Ret);
            f.m_Fn.Unreachable();
        },
        k_Head + "  %agg0 = alloca %agni_user_Big\n  %agg1 = alloca %agni_user_Big\n"
                 "  %v0 = insertvalue { ptr, i64 } poison, ptr %p, 0\n  %v1 = "
                 "insertvalue { ptr, i64 } "
                 "%v0, i64 3, 1\n"
                 "  call void @g(ptr noalias sret(%agni_user_Big) %agg0, { ptr, i64 } "
                 "%v1, ptr %agg1)\n"
                 "  unreachable\n}\n\n",
        "insert/call sret");
    ExpectText(
        [](Fixture& f)
        {
            const auto& t = f.m_Types;
            f.m_Fn.CounterLoop(f.m_Fn.Integer(t.I64(), "8"),
                               [&](const Value& i)
                               {
                                   f.m_Fn.Binary(BinOp::Mul, i, i);
                               });
            f.m_Fn.Unreachable();
        },
        k_Head + "  %counter0 = alloca i64\n  store i64 0, ptr %counter0\n  br label "
                 "%b0\nb0:\n"
                 "  %v0 = load i64, ptr %counter0\n  %v1 = icmp ult i64 %v0, 8\n  br "
                 "i1 %v1, label "
                 "%b1, label %b2\nb1:\n"
                 "  %v2 = mul i64 %v0, %v0\n  %v3 = add i64 %v0, 1\n  store i64 %v3, "
                 "ptr %counter0\n "
                 " br label %b0\nb2:\n"
                 "  unreachable\n}\n\n",
        "counter_loop");
    // Declarations: an intrinsic is declared once, at first use.
    Fixture f;
    const auto k_A = f.m_Fn.Integer(f.m_Types.I64(), "1");
    f.m_Fn.Overflow(Overflow::UAdd, k_A, k_A);
    f.m_Fn.Overflow(Overflow::UAdd, k_A, k_A);
    Require(f.m_Sink.DeclarationsText() == "declare { i64, i1 } @llvm.uadd.with.overflow.i64(i64, i64)\n",
            "intrinsic declared once: " + f.m_Sink.DeclarationsText());
    const auto k_G = f.m_Module.Global("@.msg0", "private unnamed_addr constant", f.m_Types.Array(2, f.m_Types.I8()),
                                       Init::Bytes("a"));
    Require(f.m_Sink.GlobalsText() == "@.msg0 = private unnamed_addr constant [2 x i8] c\"\\61\\00\"\n",
            "global text " + f.m_Sink.GlobalsText());
    Require(k_G.m_Pointee == f.m_Types.Array(2, f.m_Types.I8()) && f.m_Sink.Text(k_G.m_Root) == "@.msg0",
            "global address");
    // One global per initializer kind: the exact text, bytes escaped with the NUL
    // appended.
    Fixture k;
    auto& kt = k.m_Types;
    k.m_Module.Global("@c0", "internal constant", kt.I32(), Init::Integer("-5"));
    k.m_Module.Global("@c1", "internal constant", kt.F64(), Init::Floating("0x3FF0000000000000"));
    k.m_Module.Global("@c2", "private unnamed_addr constant", kt.Array(4, kt.I32()), Init::Zero());
    k.m_Module.Global("@c3", "private unnamed_addr constant", kt.Array(4, kt.I8()),
                      Init::Bytes(std::string("a\"\n", 3)));
    k.m_Module.Global("@c4", "private unnamed_addr constant", kt.Array(2, kt.I32()),
                      Init::Array(kt.I32(), {Init::Integer("1"), Init::Integer("2")}));
    k.m_Module.Global("@c5", "private unnamed_addr constant", kt.Array(2, kt.Array(1, kt.I8())),
                      Init::Array(kt.Array(1, kt.I8()), {Init::Zero(), Init::Array(kt.I8(), {Init::Integer("7")})}));
    Require(k.m_Sink.GlobalsText() == "@c0 = internal constant i32 -5\n"
                                      "@c1 = internal constant double 0x3FF0000000000000\n"
                                      "@c2 = private unnamed_addr constant [4 x i32] zeroinitializer\n"
                                      "@c3 = private unnamed_addr constant [4 x i8] c\"\\61\\22\\0a\\00\"\n"
                                      "@c4 = private unnamed_addr constant [2 x i32] [i32 1, i32 2]\n"
                                      "@c5 = private unnamed_addr constant [2 x [1 x i8]] [[1 x i8] "
                                      "zeroinitializer, "
                                      "[1 x i8] [i8 7]]\n",
            "initializer kinds: " + k.m_Sink.GlobalsText());
    // An initializer that does not fit its type is a mismatch.
    ExpectMismatch(
        [](Fixture& m)
        {
            m.m_Module.Global("@bad", "internal constant", m.m_Types.Array(3, m.m_Types.I8()), Init::Bytes("a"));
        },
        "initializer: expected [2 x i8], got [3 x i8]", "bytes length");
    ExpectMismatch(
        [](Fixture& m)
        {
            m.m_Module.Global("@bad", "internal constant", m.m_Types.Array(1, m.m_Types.I64()),
                              Init::Array(m.m_Types.I32(), {Init::Integer("1")}));
        },
        "initializer: expected [1 x i32], got [1 x i64]", "array element type");
    ExpectMismatch(
        [](Fixture& m)
        {
            m.m_Module.Global("@bad", "internal constant", m.m_Types.Array(3, m.m_Types.I32()),
                              Init::Array(m.m_Types.I32(), {Init::Integer("1"), Init::Integer("2")}));
        },
        "initializer: expected [2 x i32], got [3 x i32]", "array length");
    ExpectMismatch(
        [](Fixture& m)
        {
            m.m_Module.Global("@bad", "internal constant", m.m_Types.I32(), Init::Bytes("a"));
        },
        "initializer: expected [2 x i8], got i32", "bytes on a scalar");
    ExpectMismatch(
        [](Fixture& m)
        {
            m.m_Module.Global("@bad", "internal constant", m.m_Types.F64(), Init::Integer("1"));
        },
        "initializer: expected an integer type, got double", "integer on a float");
    ExpectMismatch(
        [](Fixture& m)
        {
            m.m_Module.Global("@bad", "internal constant", m.m_Types.I32(), Init::Floating("0x3FF0000000000000"));
        },
        "initializer: expected float or double, got i32", "floating on an integer");
    ExpectMismatch(
        [](Fixture& m)
        {
            m.m_Module.Global("@bad", "internal constant", m.m_Types.VoidType(), Init::Zero());
        },
        "initializer: expected a sized type, got void", "zero on void");
    // Type definitions: an enum body is spaced, a struct body tight.
    Fixture d;
    auto& t = d.m_Types;
    const auto k_E = t.Named("agni_user_E");
    auto s = t.Named("agni_user_S");
    d.m_Module.DefineType(k_E, t.Literal({t.I32(), t.Literal({t.I64(), t.I1()}, false), t.Literal({}, false)}, true));
    d.m_Module.DefineType(s, t.Literal({}, false));
    Require(d.m_Sink.DeclarationsText() == "%agni_user_E = type { i32, {i64, i1}, {} }\n%agni_user_S = type "
                                           "{}\n",
            "type definitions: " + d.m_Sink.DeclarationsText());
    Require(t.Fields(k_E) && t.Fields(k_E)->size() == 3 && t.Fields(s) && t.Fields(s)->empty(),
            "definitions register the bodies");
    // Definitions: the header comes from the registered signature; sret first.
    Fixture h;
    const auto& ht = h.m_Types;
    h.m_Sink.TakeCode();
    const Callee k_Big{"big", ht.VoidType(), {ht.Ptr(), ht.I64()}, {s, {}}, s};
    h.m_Module.Declare(k_Big);
    h.m_Fn.Define("internal", h.m_Module.LookupCallee("big"),
                  {{{{Attribute::NoAlias, Attribute::ReadOnly, Attribute::CapturesNone}}, "%s0"}, {{}, "%arg1"}},
                  {{Attribute::InlineHint}, {{"probe-stack", "inline-asm"}}});
    h.m_Fn.Ret();
    h.m_Fn.Close();
    const Callee k_Entry{"user_main", ht.I32(), {}, {}, {}};
    h.m_Module.Declare(k_Entry);
    h.m_Module.EntryPoint(h.m_Module.LookupCallee("user_main"));
    const auto k_Code = h.m_Sink.TakeCode();
    Require(k_Code == "define internal void @big(ptr noalias sret(%agni_user_S) %ret, ptr "
                      "noalias "
                      "readonly captures(none) %s0, i64 %arg1) inlinehint "
                      "\"probe-stack\"=\"inline-asm\" {\nentry:\n  ret void\n}\n\n"
                      "define i32 @main() {\nentry:\n  %status = call i32 @user_main()\n"
                      "  ret i32 %status\n}\n",
            "definition header + entry point: " + k_Code);
    // R6a.3 (D982 / D844): startup hooks make the shim take (argc, argv) and call
    // the runtime first; none keeps `main()` (above).
    for (const bool k_Args : {true, false})
    {
        Fixture hooked;
        const Callee k_User{"user_main", hooked.m_Types.VoidType(), {}, {}, {}};
        hooked.m_Module.Declare(k_User);
        hooked.m_Sink.TakeCode();
        hooked.m_Module.EntryPoint(hooked.m_Module.LookupCallee("user_main"), {k_Args, true});
        const auto k_Shim = hooked.m_Sink.TakeCode();
        const std::string k_SetArgs = k_Args ? "  call void @agni_rt_set_args(i32 %argc, ptr %argv)\n" : "";
        Require(k_Shim == "define i32 @main(i32 %argc, ptr %argv) {\nentry:\n" + k_SetArgs +
                              "  call void @agni_rt_ignore_sigpipe()\n"
                              "  call void @user_main()\n  ret i32 0\n}\n",
                "entry point with hooks: " + k_Shim);
        const auto k_Declared = hooked.m_Sink.DeclarationsText();
        Require((k_Declared.find("declare void @agni_rt_set_args(i32, ptr)") != std::string::npos) == k_Args &&
                    k_Declared.find("declare void @agni_rt_ignore_sigpipe()") != std::string::npos,
                "hook declarations: " + k_Declared);
    }
}

void Mismatches()
{
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Module.DefineType(f.m_Types.Named("agni_user_X"), f.m_Types.I32());
        },
        "body of %agni_user_X: expected a literal struct, got i32", "type body not a struct");
    ExpectMismatch(
        [](Fixture& f)
        {
            const auto k_Slot = f.m_Fn.StackSlot("%s0", f.m_Types.I64());
            f.m_Fn.Store(f.m_Fn.Integer(f.m_Types.I32(), "1"), k_Slot);
        },
        "store: expected i64, got i32 in @f", "store width");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Icmp(Pred::Eq, f.m_Fn.Integer(f.m_Types.I32(), "1"), f.m_Fn.Integer(f.m_Types.I64(), "1"));
        },
        "icmp: expected i32, got i64", "icmp mixed");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Icmp(Pred::Eq, f.m_Fn.FloatingConstant(f.m_Types.F64(), "0.0"),
                        f.m_Fn.FloatingConstant(f.m_Types.F64(), "0.0"));
        },
        "icmp: expected an integer or ptr, got double", "icmp on floats");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Phi(f.m_Types.I32(), {{f.m_Fn.Integer(f.m_Types.I32(), "1"), "a"}, {f.m_Fn.Boolean(true), "b"}});
        },
        "phi: expected i32, got i1", "phi incoming");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Call(f.m_Module.LookupCallee("agni_panic"), {f.m_Fn.Integer(f.m_Types.I32(), "1")});
        },
        "call @agni_panic: expected 4 arguments, got 1", "call arity");
    ExpectMismatch(
        [](Fixture& f)
        {
            const auto& t = f.m_Types;
            f.m_Fn.Call(f.m_Module.LookupCallee("agni_panic"),
                        {Value{t.Ptr(), f.m_Sink.Named("@a")}, Value{t.Ptr(), f.m_Sink.Named("@b")},
                         f.m_Fn.Integer(t.I64(), "1"), f.m_Fn.Integer(t.I32(), "1")});
        },
        "call @agni_panic argument 2: expected i32, got i64", "call argument");
    ExpectMismatch(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            const auto k_Big = t.Named("agni_user_Big");
            t.SetBody(k_Big, {t.Array(4096, t.I8())});
            f.m_Module.Declare({"g", t.VoidType(), {}, {}, k_Big});
            const auto k_Wrong = f.m_Fn.StackSlot("%agg0", t.Array(4096, t.I8()));
            f.m_Fn.Call(f.m_Module.LookupCallee("g"), {}, &k_Wrong);
        },
        "call @g sret: expected %agni_user_Big, got [4096 x i8]", "call sret");
    ExpectMismatch(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            auto big = t.Named("agni_user_Big");
            t.SetBody(big, {t.I64()});
            f.m_Module.Declare({"h", t.VoidType(), {t.Ptr()}, {big}, {}});
            const auto k_Wrong = f.m_Fn.StackSlot("%agg0", t.I64());
            f.m_Fn.Call(f.m_Module.LookupCallee("h"), {Arg(k_Wrong, t)});
        },
        "call @h argument 0: expected %agni_user_Big, got i64", "call argument pointee");
    ExpectMismatch(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            const auto k_P = t.Named("agni_user_P");
            t.SetBody(k_P, {t.I32()});
            f.m_Fn.Field(f.m_Fn.StackSlot("%s0", k_P), 1);
        },
        "field 1: expected a struct with at least 2 fields, got %agni_user_P", "gep range");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Element(f.m_Fn.StackSlot("%s0", f.m_Types.I32()), f.m_Fn.Integer(f.m_Types.I64(), "0"), true);
        },
        "element: expected an array, got i32", "element on a non-array");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Element(f.m_Fn.StackSlot("%s0", f.m_Types.Array(4, f.m_Types.I8())),
                           f.m_Fn.Integer(f.m_Types.I32(), "0"), true);
        },
        "element index: expected i64, got i32", "element index width");
    ExpectMismatch(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            const auto k_Slice = t.Literal({t.Ptr(), t.I64()}, true);
            f.m_Fn.Insert(f.m_Fn.Poison(k_Slice), f.m_Fn.Integer(t.I32(), "4"), 1);
        },
        "insertvalue: expected i64, got i32", "insert value type");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Switch(f.m_Fn.Integer(f.m_Types.I32(), "0"), "other",
                          {{f.m_Fn.Integer(f.m_Types.I64(), "1"), "one"}});
        },
        "switch case: expected i32, got i64", "switch case type");
    // A chained case past the first is entered from a chain block, not the switch
    // block.
    ExpectMismatch(
        [](Fixture& f)
        {
            const auto& t = f.m_Types;
            f.m_Fn.Switch(f.m_Fn.Integer(t.I32(), "0"), "other",
                          {{f.m_Fn.Integer(t.I32(), "1"), "one"}, {f.m_Fn.Integer(t.I32(), "2"), "two"}});
            f.m_Fn.begin("two");
            f.m_Fn.Phi(t.I32(), {{f.m_Fn.Integer(t.I32(), "5"), "entry"}});
        },
        "phi in %two names %entry, whose switch was lowered as a compare chain", "phi after a compare chain");
    ExpectText(
        [](Fixture& f)
        {
            const auto& t = f.m_Types;
            f.m_Fn.Switch(f.m_Fn.Integer(t.I32(), "0"), "other", {{f.m_Fn.Integer(t.I32(), "1"), "one"}});
            f.m_Fn.begin("other");
            f.m_Fn.Phi(t.I32(), {{f.m_Fn.Integer(t.I32(), "5"), "entry"}});
            f.m_Fn.Unreachable();
        },
        std::string("entry:\n") + "  %v0 = icmp eq i32 0, 1\n  br i1 %v0, label %one, label "
                                  "%other\nother:\n"
                                  "  %v1 = phi i32 [ 5, %entry ]\n  unreachable\n}\n\n",
        "phi naming a one-case chain's block");
    ExpectMismatch(
        [](Fixture& f)
        {
            auto& t = f.m_Types;
            const auto k_Big = t.Named("agni_user_Big");
            t.SetBody(k_Big, {t.I64()});
            f.m_Module.Declare({"k", t.VoidType(), {}, {}, k_Big});
            f.m_Fn.Call(f.m_Module.LookupCallee("k"), {});
        },
        "call @k sret: expected %agni_user_Big, got nothing", "missing sret");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Field(f.m_Fn.StackSlot("%s0", f.m_Types.Named("agni_user_Opaque")), 0);
        },
        "field: expected a struct with a body, got %agni_user_Opaque", "field on bodyless struct");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Ret(f.m_Fn.Integer(f.m_Types.I64(), "0"));
        },
        "ret: expected i32, got i64", "ret type");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Ret();
        },
        "ret: expected i32, got void", "ret void in i32 function");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Br(f.m_Fn.Integer(f.m_Types.I32(), "1"), "a", "b");
        },
        "br: expected i1, got i32", "br non-i1");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Cast(CastOp::Sext, f.m_Fn.Integer(f.m_Types.I64(), "1"), f.m_Types.I32());
        },
        "sext to i32: expected a convertible type, got i64", "cast direction");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Memcpy(f.m_Fn.StackSlot("%a", f.m_Types.I32()), f.m_Fn.StackSlot("%b", f.m_Types.I64()));
        },
        "memcpy: expected i32, got i64", "memcpy pointees");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Extract(f.m_Fn.Integer(f.m_Types.I32(), "1"), 0);
        },
        "extractvalue 0: expected a struct with that field, got i32", "extract from scalar");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Binary(BinOp::Add, f.m_Fn.Integer(f.m_Types.I32(), "1"), f.m_Fn.Integer(f.m_Types.I8(), "1"));
        },
        "add: expected i32, got i8", "binary mixed");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Module.Declare({"agni_panic", f.m_Types.VoidType(), {}, {}, {}});
        },
        "two signatures for @agni_panic", "conflicting signature");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Module.Declare({"two", f.m_Types.VoidType(), {f.m_Types.I64(), f.m_Types.I64()}, {}, {}});
            f.m_Fn.Define("internal", f.m_Module.LookupCallee("two"), {{{}, "%arg0"}}, {});
        },
        "define @two: expected 2 parameters, got 1", "define arity");
    ExpectMismatch(
        [](Fixture& f)
        {
            const Callee k_Other{"one", f.m_Types.VoidType(), {f.m_Types.I64()}, {}, {}};
            f.m_Module.Declare({"one", f.m_Types.VoidType(), {f.m_Types.I32()}, {}, {}});
            f.m_Fn.Define("internal", k_Other, {{{}, "%arg0"}}, {});
        },
        "define @one: expected its registered signature", "define signature");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Module.Declare({"wide", f.m_Types.F64(), {}, {}, {}});
            f.m_Module.EntryPoint(f.m_Module.LookupCallee("wide"));
        },
        "entry point @wide: expected () -> void or an integer, got double", "entry point result");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Module.LookupCallee("missing");
        },
        "undeclared @missing", "undeclared callee");
    // A default Addr/Value carries a null type: an internal error, not a crash.
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Element(Addr{}, f.m_Fn.Integer(f.m_Types.I64(), "0"), true);
        },
        "use of a null IR type", "element on a default Addr");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Fn.Icmp(Pred::Eq, Value{}, Value{});
        },
        "use of a null IR type", "icmp on a default Value");
    ExpectMismatch(
        [](Fixture& f)
        {
            f.m_Module.Declare({"one", f.m_Types.VoidType(), {f.m_Types.I64()}, {}, {}});
            f.m_Fn.Define("internal", f.m_Module.LookupCallee("one"), {{{}, "%arg0"}}, {});
            f.m_Fn.Argument("%arg1");
        },
        "argument: expected a parameter of @one, got %arg1", "argument not in the signature");
}

// argument() is typed by the signature; known_bool() reads constant i1 values
// only; a default Addr / Value is false.
void Arguments()
{
    Fixture f;
    const auto& t = f.m_Types;
    f.m_Module.Declare({"two", t.VoidType(), {t.I8(), t.I64()}, {}, {}});
    f.m_Fn.Define("internal", f.m_Module.LookupCallee("two"), {{{{Attribute::ZeroExt}}, "%arg0"}, {{}, "%arg1"}}, {});
    const auto k_Narrow = f.m_Fn.Argument("%arg0");
    const auto k_Wide = f.m_Fn.Argument("%arg1");
    Require(k_Narrow.m_Type == t.I8() && f.m_Sink.Text(k_Narrow.m_Ref) == "%arg0", "argument i8");
    Require(k_Wide.m_Type == t.I64() && f.m_Sink.Text(k_Wide.m_Ref) == "%arg1", "argument i64");
    Require(f.m_Fn.KnownBool(f.m_Fn.Boolean(true)) == std::optional<bool>(true), "known true");
    Require(f.m_Fn.KnownBool(f.m_Fn.Boolean(false)) == std::optional<bool>(false), "known false");
    Require(f.m_Fn.KnownBool(f.m_Fn.Integer(t.I1(), "1")) == std::optional<bool>(true), "known 1");
    Require(f.m_Fn.KnownBool(f.m_Fn.Integer(t.I1(), "0")) == std::optional<bool>(false), "known 0");
    Require(!f.m_Fn.KnownBool(f.m_Fn.Integer(t.I8(), "1")), "an i8 constant is not a bool");
    Require(!f.m_Fn.KnownBool(f.m_Fn.Poison(t.I1())), "poison is not known");
    Require(!f.m_Fn.KnownBool(Value{}), "no value is not known");
    Require(!Addr{} && !Value{}, "default Addr / Value are false");
    Require(static_cast<bool>(f.m_Fn.StackSlot("%s0", t.I32())) && static_cast<bool>(k_Wide),
            "a slot and a typed value are true");
}
// P1c 12a (D34): linkage spellings, comdat for linkonce_odr, cross-CGU `declare
// hidden` on a callee miss through ModuleBuilder::resolve, quoted names, and
// per-function label ids.
void CguLinkage()
{
    IrTypes t;
    TextSink sink{t};
    ModuleBuilder module{t, sink};
    FunctionBuilder fn{t, module};
    const Callee k_Other{"agni_fn_a$b", t.I32(), {t.I8()}, {{}}, {}, {{{Attribute::ZeroExt}}}};
    int resolved = 0;
    module.m_Resolve = [&](const std::string& name) -> std::optional<Callee>
    {
        ++resolved;
        return name == k_Other.m_Name ? std::optional<Callee>(k_Other) : std::nullopt;
    };
    Require(module.LookupCallee(k_Other.m_Name) == k_Other && module.LookupCallee(k_Other.m_Name) == k_Other &&
                resolved == 1,
            "a miss resolves once");
    IrTypes missingTypes;
    TextSink missingSink{missingTypes};
    ModuleBuilder missingModule{missingTypes, missingSink};
    (void)missingModule.LookupCallee("missing");
    Require(missingModule.HasError(), "an unresolved callee is an internal error");
    const Callee k_Helper{"agni_drop$a.T", t.VoidType(), {t.Ptr()}, {IrType{}}, {}};
    const Callee k_Spaced{"odd \"name\"", t.VoidType(), {}, {}, {}};
    module.Declare(k_Helper);
    module.Declare(k_Spaced);
    for (const auto* callee : {&k_Helper, &k_Spaced})
    {
        fn.Define(callee == &k_Helper ? "linkonce_odr hidden" : "hidden", *callee,
                  callee == &k_Helper ? std::vector<Parameter>{{{}, "%object"}} : std::vector<Parameter>{}, {});
        const auto k_Next = fn.Label();
        fn.Jump(k_Next);
        fn.begin(k_Next);
        fn.Ret();
        fn.Close();
    }
    Require(sink.DeclarationsText() == "declare hidden i32 @agni_fn_a$b(i8 zeroext)\n"
                                       "$agni_drop$a.T = comdat any\n",
            "declarations: " + sink.DeclarationsText());
    const auto k_Code = sink.TakeCode();
    Require(k_Code == "define linkonce_odr hidden void @agni_drop$a.T(ptr %object) "
                      "comdat {\nentry:\n"
                      "  br label %b0\nb0:\n  ret void\n}\n\n"
                      "define hidden void @\"odd \\22name\\22\"() {\nentry:\n  br "
                      "label %b0\nb0:\n"
                      "  ret void\n}\n\n",
            "definitions: " + k_Code);
    // HX1.5 nit (5d14cea9): Mach-O has no COMDATs, so the same linkonce_odr
    // definition carries none there and no `$name = comdat any` line is declared.
    IrTypes machTypes;
    TextSink mach{machTypes, {}, "arm64-apple-darwin"};
    ModuleBuilder machModule{machTypes, mach};
    FunctionBuilder machFn{machTypes, machModule};
    const Callee k_MachHelper{"agni_drop$a.T", machTypes.VoidType(), {machTypes.Ptr()}, {IrType{}}, {}};
    machModule.Declare(k_MachHelper);
    machFn.Define("linkonce_odr hidden", k_MachHelper, {{{}, "%object"}}, {});
    machFn.Ret();
    machFn.Close();
    Require(mach.DeclarationsText().empty(), "Mach-O declarations: " + mach.DeclarationsText());
    const auto k_MachCode = mach.TakeCode();
    Require(k_MachCode == "define linkonce_odr hidden void @agni_drop$a.T(ptr %object) "
                          "{\nentry:\n"
                          "  ret void\n}\n\n",
            "Mach-O definition: " + k_MachCode);
}

// R10.1 / R10.2: parameter/sret attributes, cold agni_panic preamble, and
// branch_weights metadata.
void AttributesAndBranchWeights()
{
    IrTypes t;
    TextSink sink{t};
    ModuleBuilder module{t, sink};
    FunctionBuilder fn{t, module};
    auto ptr = t.Ptr();
    auto i32 = t.I32();
    const auto k_S = t.Named("agni_user_Big");
    module.DefineType(k_S, t.Literal({t.I64(), t.I64()}, true));
    module.Declare({"agni_panic", t.VoidType(), {ptr, ptr, i32, i32}, {{}, {}, {}, {}}, {}});

    Attributes refMut;
    refMut.m_Kinds = {Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef};
    refMut.m_Align = 8;
    refMut.m_Dereferenceable = 16;

    Attributes refShared;
    refShared.m_Kinds = {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NonNull, Attribute::NoUndef};
    refShared.m_Align = 4;
    refShared.m_Dereferenceable = 4;

    Attributes sretAttrs;
    sretAttrs.m_Kinds = {Attribute::NonNull, Attribute::NoUndef};
    sretAttrs.m_Align = 8;
    sretAttrs.m_Dereferenceable = 16;

    const Callee k_Callee{"work", t.VoidType(), {ptr, ptr}, {{}, {}}, k_S, {refMut, refShared}, {}, sretAttrs};
    module.Declare(k_Callee);
    fn.Define("internal", module.LookupCallee("work"), {{{}, "%arg0"}, {{}, "%arg1"}},
              {{Attribute::Cold, Attribute::NoUnwind}});
    const auto k_Msg = sink.Named("@.msg0");
    const auto k_Source = sink.Named("@.source.0");
    const auto k_Cond = fn.Icmp(Pred::Eq, fn.Load(fn.ParamAddr("%arg1", i32)), fn.Integer(i32, "0"));
    fn.Guard(k_Cond, Addr{k_Msg, t.Array(1, t.I8()), k_Msg}, Addr{k_Source, t.Array(1, t.I8()), k_Source}, 1, 2);
    const auto k_Alt = fn.Label();
    const auto k_Done = fn.Label();
    fn.BrWeighted(k_Cond, k_Alt, k_Done, 7, 13);
    fn.begin(k_Alt);
    fn.Ret();
    fn.begin(k_Done);
    fn.Ret();
    fn.Close();

    const auto k_Full = sink.Finish();
    Require(k_Full.find("declare void @agni_panic(ptr, ptr, i32, i32) cold "
                        "nounwind noreturn\n") != std::string::npos,
            "cold agni_panic preamble:\n" + k_Full);
    Require(k_Full.find("define internal void @work("
                        "ptr noalias sret(%agni_user_Big) nonnull noundef align 8 "
                        "dereferenceable(16) %ret, "
                        "ptr noalias nonnull noundef align 8 dereferenceable(16) %arg0, "
                        "ptr noalias readonly nonnull noundef align 4 dereferenceable(4) "
                        "%arg1) "
                        "cold nounwind {\n") != std::string::npos,
            "work header:\n" + k_Full);
    Require(k_Full.find("!prof !0") != std::string::npos && k_Full.find("!prof !1") != std::string::npos,
            "weighted branches:\n" + k_Full);
    Require(k_Full.find("!0 = !{!\"branch_weights\", i32 1, i32 2000}\n"
                        "!1 = !{!\"branch_weights\", i32 7, i32 13}\n") != std::string::npos,
            "branch_weights metadata:\n" + k_Full);
}

// CR-249: StaticStorage expands image bytes only when define is true.
void StaticStorageDeclarationSkipsImage()
{
    IrTypes defTypes;
    TextSink defSink{defTypes};
    ModuleBuilder defModule{defTypes, defSink};
    const std::string k_Image{'\x01', '\x02', '\x03', '\x04'};
    const auto k_DefAddr =
        defModule.StaticStorage("@shared_data", defTypes.I32(), 4, &k_Image, true, false, 4, ThreadLocal::None);
    Require(!defTypes.HasError() && static_cast<bool>(k_DefAddr), "defining static storage failed");
    const auto k_DefGlobals = defSink.GlobalsText();
    Require(k_DefGlobals == "@shared_data = hidden constant [4 x i8] [i8 1, i8 2, i8 3, i8 4], align 4\n",
            "defining static storage text: " + k_DefGlobals);

    IrTypes useTypes;
    TextSink useSink{useTypes};
    ModuleBuilder useModule{useTypes, useSink};
    // Mismatched image length would fail CheckInit if expanded while define=false.
    const std::string k_WrongLengthImage(16, '\x5a');
    const auto k_UseAddr = useModule.StaticStorage("@shared_data", useTypes.I32(), 4, &k_WrongLengthImage, false, false,
                                                   4, ThreadLocal::None);
    Require(!useTypes.HasError() && static_cast<bool>(k_UseAddr), "consuming static storage should skip image");
    const auto k_UseGlobals = useSink.GlobalsText();
    Require(k_UseGlobals == "@shared_data = external hidden global [4 x i8], align 4\n",
            "consuming static storage text: " + k_UseGlobals);
}

// CR-250: TextSink::EntryPoint preserves non-default calling conventions and result attributes.
void EntryPointCallingConvention()
{
    IrTypes t;
    TextSink sink{t};
    ModuleBuilder module{t, sink};
    Callee winI32{"entry_win64", t.I32(), {}, {}, {}};
    winI32.m_CallConv = 79;
    module.Declare(winI32);
    module.EntryPoint(module.LookupCallee("entry_win64"));
    const auto k_WinI32Code = sink.TakeCode();
    Require(k_WinI32Code == "define i32 @main() {\nentry:\n  %status = call win64cc i32 @entry_win64()\n"
                            "  ret i32 %status\n}\n",
            "win64cc i32 entry: " + k_WinI32Code);

    Callee sysvI8{"entry_sysv", t.Integer(8), {}, {}, {}, {}, {{Attribute::SignExt}}};
    sysvI8.m_CallConv = 78;
    module.Declare(sysvI8);
    module.EntryPoint(module.LookupCallee("entry_sysv"), {false, false, false, false, false, "", true});
    const auto k_SysvI8Code = sink.TakeCode();
    Require(k_SysvI8Code == "define i32 @main() {\nentry:\n  %result = call x86_64_sysvcc signext i8 @entry_sysv()\n"
                            "  %status = sext i8 %result to i32\n  ret i32 %status\n}\n",
            "x86_64_sysvcc i8 entry: " + k_SysvI8Code);

    Callee vecVoid{"entry_vec", t.VoidType(), {}, {}, {}};
    vecVoid.m_CallConv = 80;
    module.Declare(vecVoid);
    module.EntryPoint(module.LookupCallee("entry_vec"));
    const auto k_VecVoidCode = sink.TakeCode();
    Require(k_VecVoidCode == "define i32 @main() {\nentry:\n  call x86_vectorcallcc void @entry_vec()\n"
                             "  ret i32 0\n}\n",
            "x86_vectorcallcc void entry: " + k_VecVoidCode);
}

// CR-251: User zero-length SIMD array fields must not be mistaken for AlignMarker padding.
void AlignMarkerDistinction()
{
    IrTypes t;
    const auto k_RealField = t.Array(0, t.Vector(16, t.I8()));
    const auto k_Marker = t.AlignMarker(16);
    Require(k_RealField.Text() == k_Marker.Text(), "marker and zero-length vector array share IR spelling");
    Require(k_RealField != k_Marker, "marker must be distinct from real zero-length SIMD array");
    Require(!IrTypes::IsAlignMarker(k_RealField), "real zero-length SIMD field flagged as align marker");
    Require(IrTypes::IsAlignMarker(k_Marker), "generated align marker not recognized");
    Require(!IrTypes::IsAlignMarker(IrType{}), "null type flagged as align marker");
    Require(t.AlignMarker(16) == k_Marker, "align marker must be interned");

    const auto k_WithReal = t.Literal({k_RealField, t.I32()}, false);
    const auto k_WithMarker = t.Literal({k_Marker, t.I32()}, false);
    Require(k_WithReal != k_WithMarker, "structs with real field and align marker must stay distinct");
    Require(t.Physical(k_WithReal, 0) == 0 && t.Physical(k_WithReal, 1) == 1,
            "logical/physical mismatch with zero-length SIMD field");
    Require(t.Physical(k_WithMarker, 0) == 1 && t.Physical(k_WithMarker, 1) == 2,
            "logical/physical mismatch with generated align marker");

    const auto k_Mixed = t.Literal({t.I8(), k_RealField, t.AlignMarker(32), t.I32()}, false);
    Require(t.Physical(k_Mixed, 0) == 0 && t.Physical(k_Mixed, 1) == 1 && t.Physical(k_Mixed, 2) == 3,
            "logical/physical mismatch with both zero-length SIMD field and align marker");
}
} // namespace
} // namespace Agni::Lowering

auto main() -> int
{
    Agni::Lowering::Types();
    Agni::Lowering::Goldens();
    Agni::Lowering::Mismatches();
    Agni::Lowering::Arguments();
    Agni::Lowering::CguLinkage();
    Agni::Lowering::AttributesAndBranchWeights();
    Agni::Lowering::StaticStorageDeclarationSkipsImage();
    Agni::Lowering::EntryPointCallingConvention();
    Agni::Lowering::AlignMarkerDistinction();
    std::puts("ir-builder: ok");
    return 0;
}
