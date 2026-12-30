#include "base/StringHash.hpp"
#include "ir/DataLayout.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "sema/types/FrameLayout.hpp"
#include <cstddef>
#include <cstdio>
#include <memory>

namespace
{
using Agni::StringUnorderedMap;
using Agni::Structure;
using Agni::Type;

auto CheckDependentFrames() -> bool
{
    Agni::Source source;
    Structure frame;
    frame.m_Type = Type("ZFrame");
    frame.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    frame.m_Fields.push_back({"state", Type("u8"), {}});
    Structure parent;
    parent.m_Type = Type("AParent");
    parent.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    parent.m_Fields.push_back({"tag", Type("u8"), {}});
    parent.m_Fields.push_back({"frames", Type::Array(frame.m_Type, 2), {}});
    Agni::Program program;
    program.m_Units.emplace_back(std::make_unique<Agni::Unit>())->m_Source = &source;
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.m_Structures->emplace("ZFrame", &frame);
    program.m_Structures->emplace("AParent", &parent);
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Agni::Enumeration*>>();
    program.m_NominalLayouts = std::make_unique<StringUnorderedMap<Agni::StorageLayout>>();
    program.m_NominalDepths = std::make_unique<StringUnorderedMap<std::size_t>>();
    Agni::MeasureAsyncFrame(program, parent, source);
    if (Agni::ComputeStorageLayout(program, parent.m_Type).m_Size != 3)
    {
        return false;
    }

    // Finalizing a frame changes the outer record even through an array.
    // The parent sorts first. Its first read must already see the new child.
    frame.m_Fields.push_back({"live", Type("u64"), {}});
    Agni::RemeasureAsyncFrames(program, {&frame, &frame});
    const auto k_Final = Agni::RecordLayout(program, parent);
    return k_Final.m_Whole.m_Size == 40 && k_Final.m_Whole.m_Align == 8 && k_Final.m_Fields.size() == 2 &&
           k_Final.m_Fields[1].m_Offset == 8 && k_Final.m_Fields[1].m_Storage.m_Size == 32 &&
           program.m_NominalDepths->at("AParent") == 3 &&
           Agni::ComputeStorageLayout(program, frame.m_Type).m_Size == 16;
}
} // namespace

auto main() -> int
{
    if (!CheckDependentFrames())
    {
        std::fputs("dependent frame retained a provisional layout\n", stderr);
        return 1;
    }
    return 0;
}
