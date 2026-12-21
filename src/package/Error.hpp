#pragma once

#include <stdexcept>
#include <string>
#include <utility>

namespace Agni::Project
{

struct Error : std::runtime_error
{
    std::string m_Code;
    Error(std::string code, const std::string& message) : std::runtime_error(message), m_Code(std::move(code))
    {
    }
};

} // namespace Agni::Project
