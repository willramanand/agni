#ifndef AGNI_SRC_DRIVER_IDENTITY_RECORD_H_
#define AGNI_SRC_DRIVER_IDENTITY_RECORD_H_

namespace crux {
// One immutable identity across the file driver, project builds and daemon
// protocol. Only the defining translation unit needs the generated header.
extern const char kCompilerBuildId[];
}  // namespace crux

#endif  // AGNI_SRC_DRIVER_IDENTITY_RECORD_H_
