#pragma once

#include <cstddef>
#include <expected>
#include <string>

namespace Agni
{

struct Program;

struct SplitInterfaceText
{
    std::string m_Decl;
    std::string m_Layout;
    std::string m_BorrowExport;
    std::string m_InlineBody;
};

// Spell the four separately invalidated facets in their persisted byte order.
auto DescribeInterface(const Program& program, size_t unitIdx) -> std::expected<SplitInterfaceText, std::string>;

} // namespace Agni
