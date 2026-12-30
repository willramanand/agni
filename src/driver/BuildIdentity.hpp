#pragma once

#include <string>

#include "Noop.hpp"

namespace Agni
{
struct FileRequest;
struct FilePlan;
struct Source;

// Build inputs known before source loading. The request borrows its graph
// from the enclosing FilePlan. Discovered native dependencies extend the
// link identity only after the frontend has resolved the program.
struct BuildIdentity
{
    BuildIdentity(const FileRequest& fileRequest, const FilePlan& filePlan, Source& source, std::string buildId);

    NoopRequest m_Request;
    std::string m_CompilerIdentity;
    std::string m_LlvmIdentity;
    std::string m_RuntimeFp;
    std::string m_Int128Fp;
    std::string m_LinkIdentity;
    bool m_LlvmMissing = false;
    bool m_LinkerMissing = false;
    bool m_Ok = true;

private:
    auto ResolveLinkInputs(const FileRequest& fileRequest, const FilePlan& filePlan, Source& source) -> bool;
};

} // namespace Agni
