#ifndef AGNI_SRC_BACKEND_X64_UNSUPPORTED_H_
#define AGNI_SRC_BACKEND_X64_UNSUPPORTED_H_

#include <exception>
#include <string>
#include <utility>

namespace crux::x64 {

// Only a rejected unit is retried by the driver. No object bytes escape
// a failed lowering or encoding attempt.

struct FastX64Unsupported final : public std::exception {
    std::string reason;
    explicit FastX64Unsupported(std::string msg) : reason(std::move(msg)) {}
    const char* what() const noexcept override {
        return reason.c_str();
    }
};

[[noreturn]] inline void Unsupported(std::string msg) {
    throw FastX64Unsupported(std::move(msg));
}

}  // namespace crux::x64

#endif  // AGNI_SRC_BACKEND_X64_UNSUPPORTED_H_
