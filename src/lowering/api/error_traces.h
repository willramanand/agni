#ifndef AGNI_SRC_LOWERING_API_ERROR_TRACES_H_
#define AGNI_SRC_LOWERING_API_ERROR_TRACES_H_

namespace Agni::Lowering {

// Workers in one emission batch read the same setting. The caller keeps
// this scope active until the batch has joined.
bool ErrorTracesEnabled();

class ErrorTraceScope {
 public:
  explicit ErrorTraceScope(bool enabled);
  ~ErrorTraceScope();
  ErrorTraceScope(const ErrorTraceScope&) = delete;
  ErrorTraceScope& operator=(const ErrorTraceScope&) = delete;

 private:
  bool previous_;
};

}  // namespace Agni::Lowering

#endif  // AGNI_SRC_LOWERING_API_ERROR_TRACES_H_
