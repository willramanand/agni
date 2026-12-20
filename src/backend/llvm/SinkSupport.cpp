#include "backend/llvm/SinkSupport.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace Agni
{

namespace LlvmInternal
{
[[noreturn]]
void SinkError(const std::string& message)
{
    std::fprintf(stderr, "internal error: LlvmSink: %s\n", message.c_str());
    std::abort();
}
// `%name` / `@name` / `%"name"` -> `name`.
auto Unsigiled(const std::string& spelled) -> std::string
{
    std::string out = spelled.empty() ? spelled : spelled.substr(1);
    if (out.size() >= 2 && out.front() == '"' && out.back() == '"')
    {
        out = out.substr(1, out.size() - 2);
    }
    return out;
}
} // namespace LlvmInternal

} // namespace Agni
