#pragma once

#include <map>
#include <string>

namespace Agni::Doc
{
// Keys match the file names emitted in doc JSON, including the module prefix
// for shipped sources outside a standalone file's root.
using SourceTexts = std::map<std::string, std::string, std::less<>>;
} // namespace Agni::Doc
