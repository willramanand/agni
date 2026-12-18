#pragma once

#include <string_view>

namespace crux {
// The project and compiler option parsers retain responsibility for validation.
// Consume option values before looking for a source, even if a value looks like
// a path or starts with '-'. Only four commands accept both forms.
inline bool use_file_driver(int argc, char** argv) {
    if (argc < 2) {
        return false;
    }
    const std::string_view command = argv[1];
    if (command == "capabilities") {
        return true;
    }
    if (command == "--daemon-serve" || command == "--daemon-status" || command == "--daemon-stop") {
        return true;
    }
    if (command != "check" && command != "build" && command != "run" && command != "doc") {
        return false;
    }
    // --lib is a switch on new, a valued argument on a file build.
    constexpr std::string_view with_value[] = {
        "--ab",
        "--add",
        "--api-url",
        "--borrow-work-scale",
        "--branch",
        "--build-dir",
        "--cache-dir",
        "--cache-root",
        "--code",
        "--copy-to",
        "--diagnostics-json",
        "--diagnostics-version",
        "--emit-deps",
        "--emit-header",
        "--emit-layout",
        "--error-limit",
        "--exclude",
        "--exclude-tag",
        "--features",
        "--format",
        "--git",
        "--lib",
        "--manifest-path",
        "--max-ratio",
        "--migrate",
        "--module-root",
        "--out",
        "--output",
        "--package",
        "--path",
        "--profile",
        "--reason",
        "--registry",
        "--remove",
        "--repo",
        "--rev",
        "--save",
        "--source-plan",
        "--std-root",
        "--subdir",
        "--tag",
        "--target",
        "--test-jobs",
        "--test-modules",
        "--timings",
        "--version",
        "-j",
        "-o",
    };
    for (int i = 2; i < argc; ++i) {
        const std::string_view token = argv[i];
        if (!token.starts_with('-')) {
            return true;
        }
        if (token == "--") {
            return false;
        }
        for (const auto option : with_value) {
            if (token == option) {
                ++i;
                break;
            }
        }
    }
    return false;
}
} // namespace crux
