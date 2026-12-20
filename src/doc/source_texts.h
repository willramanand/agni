#ifndef AGNI_SRC_DOC_SOURCE_TEXTS_H_
#define AGNI_SRC_DOC_SOURCE_TEXTS_H_

#include <map>
#include <string>

namespace Agni::doc {
// Keys match the file names emitted in doc JSON, including the module prefix
// for shipped sources outside a standalone file's root.
using SourceTexts = std::map<std::string, std::string, std::less<>>;
}  // namespace Agni::doc

#endif  // AGNI_SRC_DOC_SOURCE_TEXTS_H_
