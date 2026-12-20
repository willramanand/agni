#ifndef AGNI_SRC_MODEL_QUALIFIED_MEMBER_H_
#define AGNI_SRC_MODEL_QUALIFIED_MEMBER_H_

#include <cstddef>
#include <string>

#include "model/display.h"
#include "model/function.h"
#include "model/type.h"

namespace Agni {

// IS1 A6: `fn Vec3.Mul<f32>.mul` keeps `Vec3.mul` as its name (receiver +
// method, so `Self` / method_type work) and declares / links as
// `Vec3.Mul<f32>.mul`. The written spelling of an interface qualifier with its
// args (`Mul<f32>`).
inline std::string qualifier_text(const Type& q) {
  std::string text = display_type(q);
  if (q.args && !q.args->empty() && text.find('<') == std::string::npos) {
    for (size_t i = 0; i < q.args->size(); ++i) {
      text += (i ? ", " : "<") + display_type((*q.args)[i].type);
    }
    text += '>';
  }
  return text;
}
inline std::string qualified_member_name(const Function& f) {
  const auto dot = f.name.rfind('.');
  return f.name.substr(0, dot) + '.' +
         qualifier_text(*f.conformance_qualifier) + f.name.substr(dot);
}

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_QUALIFIED_MEMBER_H_
