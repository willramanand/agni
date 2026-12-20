#ifndef AGNI_SRC_LSP_REVIEWED_EDIT_H_
#define AGNI_SRC_LSP_REVIEWED_EDIT_H_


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

    bool matches(const ReviewedFix& fix) {
        if (fix.file != file || fix.original_sha256.empty() || fix.edits.empty()) {
            return false;
        }
        // Producers supply ranges in source order. Never publish a partial
        // edit if the other parts conflict or lie outside this snapshot.
        std::optional<Span> previous;
        for (const auto& [bytes, replacement] : fix.edits) {
            if (bytes.end < bytes.start || !boundary(bytes.start) || !boundary(bytes.end) ||
                (previous && (bytes.start < previous->end || bytes.start == previous->start))) {
                return false;
            }
            previous = bytes;
        }
        if (!hash) {
            hash = sha256_hex(text);
        }
        return *hash == fix.original_sha256;
    }
};
} // namespace crux::lsp

#endif  // AGNI_SRC_LSP_REVIEWED_EDIT_H_
