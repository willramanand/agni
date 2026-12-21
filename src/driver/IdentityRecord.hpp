#pragma once

namespace Agni {
// One immutable identity across the file driver, project builds and daemon
// protocol. Only the defining translation unit needs the generated header.
extern const char kCompilerBuildId[];
}  // namespace Agni
