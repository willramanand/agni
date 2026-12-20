#include "base/StringHash.hpp"
#include "ir/data_layout.h"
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

bool CheckDependentFrames()
{
    Agni::Source source;
    Structure frame;
    frame.type = Type("ZFrame");
    frame.type.traits = std::make_shared<Agni::TypeTraits>();
    frame.fields.push_back({"state", Type("u8"), {}});
    Structure parent;
    parent.type = Type("AParent");
    parent.type.traits = std::make_shared<Agni::TypeTraits>();
    parent.fields.push_back({"tag", Type("u8"), {}});
    parent.fields.push_back({"frames", Type::array(frame.type, 2), {}});
    Agni::Program program;
    program.units.emplace_back(std::make_unique<Agni::Unit>())->source = &source;
    program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.structures->emplace("ZFrame", &frame);
    program.structures->emplace("AParent", &parent);
    program.enumerations = std::make_unique<StringUnorderedMap<Agni::Enumeration*>>();
    program.nominal_layouts = std::make_unique<StringUnorderedMap<Agni::StorageLayout>>();
    program.nominal_depths = std::make_unique<StringUnorderedMap<std::size_t>>();
    Agni::MeasureAsyncFrame(program, parent, source);
    if (Agni::storage_layout(program, parent.type).size != 3)
    {
        return false;
    }

    // Finalizing a frame changes the outer record even through an array.
    // The parent sorts first. Its first read must already see the new child.
    frame.fields.push_back({"live", Type("u64"), {}});
    Agni::RemeasureAsyncFrames(program, {&frame, &frame});
    const auto k_Final = Agni::record_layout(program, parent);
    return k_Final.whole.size == 40 && k_Final.whole.align == 8 && k_Final.fields.size() == 2 &&
           k_Final.fields[1].offset == 8 && k_Final.fields[1].storage.size == 32 &&
           program.nominal_depths->at("AParent") == 3 && Agni::storage_layout(program, frame.type).size == 16;
}
} // namespace

int main()
{
    if (!CheckDependentFrames())
    {
        std::fputs("dependent frame retained a provisional layout\n", stderr);
        return 1;
    }
    return 0;
}
