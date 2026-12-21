#pragma once

namespace Agni {
struct FileRequest;
struct Source;

// Handle informational commands before configuring compilation or loading
// user input. Return false only when a source command still needs dispatch.
bool HandleInformationRequest(const FileRequest& request, Source& source);
}  // namespace Agni
