#pragma once

#include "diagnostic_render.hpp"

namespace crux::lsp {
// Construct once per code-action request from the current document. Never
// accept the client's diagnostic message or its copy of an edit as evidence.
class ReviewedEdits {
    std::string_view file, text;
    std::optional<std::string> hash;

    bool boundary(size_t at) const {
        return at <= text.size() &&
               (at == text.size() || ((static_cast<unsigned char>(text[at]) & 0xc0U) != 0x80U &&
                                      !(at && text[at - 1] == '\r' && text[at] == '\n')));
    }

  public:
    ReviewedEdits(std::string_view path, std::string_view snapshot) : file(path), text(snapshot) {}

    const ReviewedEdit* matching(const Diagnostic& diagnostic) {
        if (!diagnostic.facts || !diagnostic.facts->review) {
            return nullptr;
        }
        const auto& edit = *diagnostic.facts->review;
        if (edit.file != file || edit.original_sha256.empty() ||
            edit.bytes.end < edit.bytes.start || !boundary(edit.bytes.start) ||
            !boundary(edit.bytes.end)) {
            return nullptr;
        }
        if (!hash) {
            hash = sha256_hex(text);
        }
        return *hash == edit.original_sha256 ? &edit : nullptr;
    }
};
} // namespace crux::lsp
