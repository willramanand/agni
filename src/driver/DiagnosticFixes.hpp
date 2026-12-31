#pragma once

namespace Agni
{
struct Source;
struct FileRequest;

// Installs the driver's diagnostic-fix synthesis callback into diagnostics/Report.
void InitDiagnosticFixesHook();

// Populates `m_MachineEdits` on diagnostics and warnings in `source` using
// byte-accurate, verified edits.
void PopulateDiagnosticFixes(Source& source);
void PopulateDiagnosticFixes(Source& source, const FileRequest& request);

} // namespace Agni
