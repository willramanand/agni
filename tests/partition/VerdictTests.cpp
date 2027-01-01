#include <array>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "base/Hash.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/VerdictContract.hpp"
#include "partition/VerdictDependencies.hpp"
#include "partition/VerdictInputs.hpp"

namespace
{
auto Fixture() -> std::vector<Agni::InstanceVerdictKeyInputs>
{
    std::vector<Agni::InstanceVerdictKeyInputs> inputs(5);
    size_t i = 0;
    for (const char* name : {"a", "b", "c", "d", "e"})
    {
        auto& input = inputs[i++];
        input.m_InstanceId = name;
        input.m_SlotDigest = Agni::HashBytes("slot");
        input.m_TemplateDigest = Agni::HashBytes(name);
        input.m_SubstitutionDigest = Agni::HashBytes("substitution");
        input.m_LayoutDigest = Agni::HashBytes("layout");
        input.m_ImplDigest = Agni::HashBytes("impl");
        input.m_ConstDigest = Agni::HashBytes("const");
        input.m_ReceiverResultDigest = Agni::HashBytes("receiver");
    }
    return inputs;
}

auto Fail(const char* message) -> bool
{
    std::fprintf(stderr, "%s\n", message);
    return false;
}

auto CheckDependencies() -> bool
{
    const std::vector<std::vector<size_t>> k_Edges{{1, 2, 1}, {2}, {1, 3}, {3}, {}};

    // Captured from the original key computation before moving it. The graph
    // covers a duplicate edge, mutual recursion, a self-call and a disconnected
    // node. Each input field has a distinct value to catch encoding changes.
    constexpr std::array<std::string_view, 5> k_Expected{
        "7f7b15ec566ba7fcb7f4e99078140bb7c2c289b88464e5f713a61118bd0731fd",
        "e173f587ca1b9ce3eb2335b7d2306989b07c4600076bce6dc2f4f3ef43799956",
        "b63611874ee81a653272a104c4b1cc596dcaa4fccab80f25d131d165faf3f7c3",
        "c0d84905cbe4f3727ece752a58c558221a8d576a1f6d88ce1e6eaf2be4d3e4ab",
        "b77ad8f706541edd87d6551cef9d1c86e35541ac07259d0be4d56c505659af71",
    };
    const auto k_Secret = Agni::HashBytes("fixture");
    auto inputs = Fixture();
    const auto k_Keys = Agni::ComputeVerdictKeys(k_Secret, inputs, k_Edges);
    if (k_Keys.size() != k_Expected.size())
    {
        return Fail("verdict count");
    }
    for (size_t i = 0; i < k_Keys.size(); ++i)
    {
        if (Agni::ToHex(k_Keys[i]) != k_Expected[i])
        {
            return Fail("pre-split key bytes");
        }
    }
    if (inputs[0].m_DepKeys.size() != 2 || inputs[1].m_DepKeys.size() != 1 || inputs[2].m_DepKeys.size() != 2 ||
        !inputs[3].m_DepKeys.empty() || !inputs[4].m_DepKeys.empty())
    {
        return Fail("component dependency count");
    }

    auto reordered = k_Edges;
    reordered[0] = {2, 1};
    auto same = Fixture();
    if (Agni::ComputeVerdictKeys(k_Secret, same, reordered) != k_Keys)
    {
        return Fail("duplicate and reordered calls");
    }

    auto edited = Fixture();
    edited[3].m_LayoutDigest = Agni::HashBytes("changed");
    const auto k_Changed = Agni::ComputeVerdictKeys(k_Secret, edited, k_Edges);
    // Leaf, cycle and root change together. The disconnected node stays fixed.
    for (size_t i = 0; i < 4; ++i)
    {
        if (k_Keys[i] == k_Changed[i])
        {
            return Fail("leaf invalidation");
        }
    }
    if (k_Keys[4] != k_Changed[4])
    {
        return Fail("unrelated instance invalidated");
    }
    return true;
}

auto CheckLayoutDepthCutoffDoesNotMarkComplete() -> bool
{
    // CR-316: visiting a nominal at depth 32 whose child hits the depth > 32 cutoff
    // must not leave the nominal marked complete when later visited at depth 0.
    constexpr size_t k_Depth = 33;
    const auto k_HashOrder = [&](std::string_view innerFieldType, bool deepFirst) -> Agni::Digest
    {
        Agni::Program program;
        program.m_Structures = std::make_unique<Agni::StringUnorderedMap<Agni::Structure*>>();
        std::vector<std::unique_ptr<Agni::Structure>> storage;
        storage.reserve(k_Depth + 2);

        auto inner = std::make_unique<Agni::Structure>();
        inner->m_Name = "Inner";
        Agni::Field innerField;
        innerField.m_Name = "v";
        innerField.m_Type.m_Form = Agni::Type::Form::Named;
        innerField.m_Type.m_Name = innerFieldType;
        inner->m_Fields.push_back(innerField);
        program.m_Structures->emplace("Inner", inner.get());
        storage.push_back(std::move(inner));

        auto target = std::make_unique<Agni::Structure>();
        target->m_Name = "Target";
        Agni::Field targetField;
        targetField.m_Name = "inner";
        targetField.m_Type.m_Form = Agni::Type::Form::Named;
        targetField.m_Type.m_Name = "Inner";
        target->m_Fields.push_back(targetField);
        program.m_Structures->emplace("Target", target.get());
        storage.push_back(std::move(target));

        std::string prevName = "Target";
        for (size_t i = 0; i < k_Depth; ++i)
        {
            const std::string k_Name = "Wrap" + std::to_string(i);
            auto wrap = std::make_unique<Agni::Structure>();
            wrap->m_Name = k_Name;
            Agni::Field wf;
            wf.m_Name = "next";
            wf.m_Type.m_Form = Agni::Type::Form::Named;
            wf.m_Type.m_Name = prevName;
            wrap->m_Fields.push_back(wf);
            program.m_Structures->emplace(k_Name, wrap.get());
            storage.push_back(std::move(wrap));
            prevName = k_Name;
        }

        Agni::Type deepType;
        deepType.m_Form = Agni::Type::Form::Named;
        deepType.m_Name = prevName;
        Agni::Type directType;
        directType.m_Form = Agni::Type::Form::Named;
        directType.m_Name = "Target";

        Agni::Hasher h;
        std::unordered_set<std::string> seen;
        if (deepFirst)
        {
            Agni::VerdictInternal::HashLayoutAndCaps(program, h, deepType, seen);
            Agni::VerdictInternal::HashLayoutAndCaps(program, h, directType, seen);
        }
        else
        {
            Agni::VerdictInternal::HashLayoutAndCaps(program, h, directType, seen);
            Agni::VerdictInternal::HashLayoutAndCaps(program, h, deepType, seen);
        }
        return h.GetDigest();
    };

    if (k_HashOrder("i32", true) == k_HashOrder("i64", true))
    {
        return Fail("CR-316: deep-first visit hid Inner field change");
    }
    if (k_HashOrder("i32", false) == k_HashOrder("i64", false))
    {
        return Fail("CR-316: direct-first visit hid Inner field change");
    }
    return true;
}

auto CheckConstantDigestNonLiteral() -> bool
{
    // CR-317: evaluated named constants (Expr::Kind::Name with m_Constant set)
    // must change m_ConstDigest even when expression kind is not Integer/Boolean.
    const auto k_DigestFor = [](int64_t val) -> Agni::Digest
    {
        Agni::Program program;
        auto unit = std::make_unique<Agni::Unit>();
        Agni::Function tmpl;
        tmpl.m_LinkName = "tmpl_const";
        program.m_Units.push_back(std::move(unit));

        Agni::Partition partition;
        auto instFn = std::make_unique<Agni::Function>();
        instFn->m_LinkName = "tmpl_const$i32";
        auto expr = Agni::MakeExpr();
        expr->m_Kind = Agni::Expr::Kind::Name;
        expr->m_Text = "NAMED_CONST";
        expr->m_Constant = Agni::WideConstant(Agni::Wide(val));
        auto ret = Agni::MakeStmt();
        ret->m_Kind = Agni::Stmt::Kind::Return;
        ret->m_Expr = std::move(expr);
        auto block = Agni::MakeStmt();
        block->m_Kind = Agni::Stmt::Kind::Block;
        block->m_Statements.push_back(std::move(ret));
        instFn->m_Body = std::move(block);
        partition.m_Instances.push_back(std::move(instFn));
        partition.m_InstanceUnits.push_back(0);

        Agni::Instantiator inst(program, partition, {});
        inst.m_Templates.push_back(&tmpl);
        inst.m_Owners.push_back(0);
        inst.m_ArgsOf.emplace_back();
        const auto k_Inputs = Agni::BuildVerdictInputs(program, inst, partition, Agni::HashBytes("slot"));
        return k_Inputs.at(0).m_ConstDigest;
    };

    if (k_DigestFor(1) == k_DigestFor(2))
    {
        return Fail("CR-317: named constant change did not alter m_ConstDigest");
    }
    const auto k_FloatDigestFor = [](double val) -> Agni::Digest
    {
        Agni::Program program;
        program.m_Units.push_back(std::make_unique<Agni::Unit>());
        Agni::Function tmpl;
        tmpl.m_LinkName = "tmpl_fconst";
        Agni::Partition partition;
        auto instFn = std::make_unique<Agni::Function>();
        instFn->m_LinkName = "tmpl_fconst$f64";
        auto expr = Agni::MakeExpr();
        expr->m_Kind = Agni::Expr::Kind::Name;
        expr->m_Text = "FLOAT_CONST";
        expr->m_FloatingConstant = val;
        auto ret = Agni::MakeStmt();
        ret->m_Kind = Agni::Stmt::Kind::Return;
        ret->m_Expr = std::move(expr);
        auto block = Agni::MakeStmt();
        block->m_Kind = Agni::Stmt::Kind::Block;
        block->m_Statements.push_back(std::move(ret));
        instFn->m_Body = std::move(block);
        partition.m_Instances.push_back(std::move(instFn));
        partition.m_InstanceUnits.push_back(0);
        Agni::Instantiator inst(program, partition, {});
        inst.m_Templates.push_back(&tmpl);
        inst.m_Owners.push_back(0);
        inst.m_ArgsOf.emplace_back();
        const auto k_Inputs = Agni::BuildVerdictInputs(program, inst, partition, Agni::HashBytes("slot"));
        return k_Inputs.at(0).m_ConstDigest;
    };
    if (k_FloatDigestFor(0.0) == k_FloatDigestFor(-0.0) || k_FloatDigestFor(1.5) == k_FloatDigestFor(2.5))
    {
        return Fail("CR-317: evaluated float constant change did not alter m_ConstDigest");
    }
    return true;
}

auto CheckInferredReceiverViewAndLoanContract() -> bool
{
    // CR-318 + CR-319: HashFnContract and ReceiverDigest must include
    // m_InferredReceiverView, m_BorrowCarried, m_BorrowFromFields, m_BorrowField,
    // m_BorrowFromMore, and m_BorrowSourcesMore.
    const auto k_MakeBase = []() -> Agni::Function
    {
        Agni::Function f;
        f.m_LinkName = "fn_contract";
        f.m_BorrowFrom = "a";
        f.m_BorrowSource = 0;
        f.m_InferredReceiverView.m_Active = true;
        Agni::ReceiverViewEntry entry;
        entry.m_FieldNames = {"a"};
        entry.m_FieldIndices = {0};
        f.m_InferredReceiverView.m_Entries.push_back(entry);
        return f;
    };
    const auto k_ContractHash = [&](const auto& mutate) -> Agni::Digest
    {
        auto f = k_MakeBase();
        mutate(f);
        Agni::Hasher h;
        Agni::VerdictInternal::HashFnContract(h, f);
        return h.GetDigest();
    };
    const auto k_RecvDigest = [&](const auto& mutate) -> Agni::Digest
    {
        Agni::Program program;
        program.m_Units.push_back(std::make_unique<Agni::Unit>());
        Agni::Partition partition;
        auto instFn = std::make_unique<Agni::Function>(k_MakeBase());
        mutate(*instFn);
        const Agni::Function* tmpl = instFn.get();
        partition.m_Instances.push_back(std::move(instFn));
        partition.m_InstanceUnits.push_back(0);
        Agni::Instantiator inst(program, partition, {});
        inst.m_Templates.push_back(tmpl);
        inst.m_Owners.push_back(0);
        inst.m_ArgsOf.emplace_back();
        const auto k_Inputs = Agni::BuildVerdictInputs(program, inst, partition, Agni::HashBytes("slot"));
        return k_Inputs.at(0).m_ReceiverResultDigest;
    };
    const auto k_Noop = [](Agni::Function&)
    {
    };

    const auto k_BaseContract = k_ContractHash(k_Noop);
    const auto k_BaseRecv = k_RecvDigest(k_Noop);

    // CR-318: move inferred receiver view access from field a to field b.
    const auto k_MoveRv = [](Agni::Function& f)
    {
        f.m_InferredReceiverView.m_Entries[0].m_FieldNames = {"b"};
        f.m_InferredReceiverView.m_Entries[0].m_FieldIndices = {1};
    };
    if (k_ContractHash(k_MoveRv) == k_BaseContract || k_RecvDigest(k_MoveRv) == k_BaseRecv)
    {
        return Fail("CR-318: inferred receiver view change did not alter verdict digests");
    }
    // CR-319: m_BorrowCarried
    const auto k_ToggleCarried = [](Agni::Function& f)
    {
        f.m_BorrowCarried = true;
    };
    if (k_ContractHash(k_ToggleCarried) == k_BaseContract || k_RecvDigest(k_ToggleCarried) == k_BaseRecv)
    {
        return Fail("CR-319: m_BorrowCarried change did not alter verdict digests");
    }
    // CR-319: m_BorrowFromFields
    const auto k_FieldX = [](Agni::Function& f)
    {
        f.m_BorrowFromFields = {"x"};
    };
    const auto k_FieldY = [](Agni::Function& f)
    {
        f.m_BorrowFromFields = {"y"};
    };
    if (k_ContractHash(k_FieldX) == k_ContractHash(k_FieldY) || k_RecvDigest(k_FieldX) == k_RecvDigest(k_FieldY))
    {
        return Fail("CR-319: m_BorrowFromFields change did not alter verdict digests");
    }
    // CR-319: m_BorrowField
    const auto k_Idx0 = [](Agni::Function& f)
    {
        f.m_BorrowField = {0};
    };
    const auto k_Idx1 = [](Agni::Function& f)
    {
        f.m_BorrowField = {1};
    };
    if (k_ContractHash(k_Idx0) == k_ContractHash(k_Idx1) || k_RecvDigest(k_Idx0) == k_RecvDigest(k_Idx1))
    {
        return Fail("CR-319: m_BorrowField change did not alter verdict digests");
    }
    // CR-319: m_BorrowFromMore
    const auto k_MoreB = [](Agni::Function& f)
    {
        f.m_BorrowFromMore = {"b"};
    };
    const auto k_MoreC = [](Agni::Function& f)
    {
        f.m_BorrowFromMore = {"c"};
    };
    if (k_ContractHash(k_MoreB) == k_ContractHash(k_MoreC) || k_RecvDigest(k_MoreB) == k_RecvDigest(k_MoreC))
    {
        return Fail("CR-319: m_BorrowFromMore change did not alter verdict digests");
    }
    // CR-319: m_BorrowSourcesMore
    const auto k_Src1 = [](Agni::Function& f)
    {
        f.m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::vector<size_t>{1});
    };
    const auto k_Src2 = [](Agni::Function& f)
    {
        f.m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::vector<size_t>{2});
    };
    if (k_ContractHash(k_Src1) == k_ContractHash(k_Src2) || k_RecvDigest(k_Src1) == k_RecvDigest(k_Src2))
    {
        return Fail("CR-319: m_BorrowSourcesMore change did not alter verdict digests");
    }
    return true;
}

} // namespace

auto main() -> int
{
    if (!CheckDependencies() || !CheckLayoutDepthCutoffDoesNotMarkComplete() || !CheckConstantDigestNonLiteral() ||
        !CheckInferredReceiverViewAndLoanContract())
    {
        return 1;
    }
    return 0;
}
