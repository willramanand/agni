#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/FileMetadata.hpp"
#include "source/Span.hpp"

namespace Agni
{

// A lookup can return fresh bytes even on a miss. Treat the shared payload
// as opaque and immutable, and decode into a new module for each request.
struct ModuleAstLookup
{
    bool m_SourceHit = false;
    bool m_AstHit = false;
    std::optional<FileStatMeta> m_Stat;
    std::string m_SourceText;
    std::vector<uint32_t> m_LineStarts;
    std::vector<Span> m_SkipSpans;
    std::shared_ptr<const std::string> m_AstBytes;
};

} // namespace Agni
