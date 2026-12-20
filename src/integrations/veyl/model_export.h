#ifndef AGNI_SRC_INTEGRATIONS_VEYL_MODEL_EXPORT_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_MODEL_EXPORT_H_

#include "driver/file_export.h"

namespace Agni::veyl {
// The SDK-free file adapter is shared by the installed and bootstrap tools.
extern const FileExporter kModelExporter;
}  // namespace Agni::veyl

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_MODEL_EXPORT_H_
