#ifndef AGNI_SRC_PACKAGE_ERROR_H_
#define AGNI_SRC_PACKAGE_ERROR_H_

#include <string>
#include <stdexcept>
#include <utility>


namespace crux::project {

struct Error : std::runtime_error {
    std::string code;
    Error(std::string code, const std::string& message)
        : std::runtime_error(message), code(std::move(code)) {}
};

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_ERROR_H_
