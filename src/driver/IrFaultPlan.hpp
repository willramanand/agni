#pragma once
#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>

#include "backend/IrFailure.hpp"

namespace Agni
{
struct Program;
struct Partition;
struct LoweringOptions;
struct LlvmModule;

struct IrFaultError
{
    bool m_SummaryStale = false;
    std::string m_Message;
};

// Read the internal setting once per request. Workers share the same value
// used to bypass cache hits before parsing and checking.
class IrFaultPlan final
{
public:
    IrFaultPlan();
    [[nodiscard]]
    auto Mode() const -> IrFault
    {
        return k_Fault;
    }
    [[nodiscard]]
    auto ParseText(std::size_t cgu, const Program& program, const Partition& cgus, const LoweringOptions& options,
                   const std::filesystem::path& stagedIr, LlvmModule& built, std::string& faultedText,
                   std::string& parseError) const -> std::expected<void, IrFaultError>;

private:
    const IrFault k_Fault;
};
} // namespace Agni
