#include "backend/x64/sink.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "backend/x64/object.h"
#include "backend/x64/unsupported.h"
#include "lowering/builder.hpp"
#include "backend/x64/bytes.h"
#include <algorithm>
#include <string_view>
#include <unordered_map>
#include "support/tool_name.h"

namespace crux::x64 {

void FastX64Sink::EmitCodeviewDebug() {
        // 1. Emit minimal `.debug$T` type stream:
        //    0x1000 = LF_ARGLIST (empty)
        //    0x1001 = LF_PROCEDURE (void ())
        //    0x1002 + i = LF_FUNC_ID for dbg_funcs_[i]
        const uint32_t tsec = obj_.AddSection(".debug$T", ObjSectionKind::kDebug, 4);
        auto& tdata = obj_.sections[tsec].data;
        AppendLe32(tdata, 4U); // CV_SIGNATURE_C13

        auto push_cv_type = [&](uint16_t leaf, const std::vector<uint8_t>& body) {
            const size_t raw_total = 4 + body.size();
            const size_t pad = (4 - (raw_total & 3U)) & 3U;
            const auto rec_len = static_cast<uint16_t>(2 + body.size() + pad);
            AppendLe16(tdata, rec_len);
            AppendLe16(tdata, leaf);
            tdata.insert(tdata.end(), body.begin(), body.end());
            for (size_t p = pad; p > 0; --p) {
                tdata.push_back(static_cast<uint8_t>(0xF0U + p)); // LF_PAD3..LF_PAD1
            }
        };

        // 0x1000: LF_ARGLIST (0x1201), count = 0
        {
            std::vector<uint8_t> b;
            AppendLe32(b, 0U);
            push_cv_type(0x1201U, b);
        }
        // 0x1001: LF_PROCEDURE (0x1008), void ()
        {
            std::vector<uint8_t> b;
            AppendLe32(b, 0x0003U); // T_VOID
            b.push_back(0U);         // NearC
            b.push_back(0U);         // FunctionOptions
            AppendLe16(b, 0U);      // NumParameters
            AppendLe32(b, 0x1000U); // ArgListType
            push_cv_type(0x1008U, b);
        }
        for (const auto& df : dbg_funcs_) {
            std::vector<uint8_t> b;
            AppendLe32(b, 0U);      // ParentScope
            AppendLe32(b, 0x1001U); // FunctionType
            b.insert(b.end(), df.dbg_name.begin(), df.dbg_name.end());
            b.push_back(0U);
            push_cv_type(0x1601U, b); // LF_FUNC_ID
        }

        // Helper to append a CodeView symbol record (4-byte padded with zeros) into a subsection.
        auto append_cv_sym_record = [](std::vector<uint8_t>& sub, uint16_t kind,
                                       const std::vector<uint8_t>& body) -> uint32_t {
            const uint32_t start = static_cast<uint32_t>(sub.size());
            const size_t raw_total = 4 + body.size();
            const size_t pad = (4 - (raw_total & 3U)) & 3U;
            AppendLe16(sub, static_cast<uint16_t>(2 + body.size() + pad));
            AppendLe16(sub, kind);
            sub.insert(sub.end(), body.begin(), body.end());
            sub.insert(sub.end(), pad, 0U);
            return start;
        };

        auto append_subsection = [&](uint32_t sec_idx, uint32_t sub_type,
                                     const std::vector<uint8_t>& payload,
                                     const std::vector<ObjReloc>& sub_relocs) {
            auto& sec = obj_.sections[sec_idx];
            AppendLe32(sec.data, sub_type);
            AppendLe32(sec.data, static_cast<uint32_t>(payload.size()));
            const uint32_t base = static_cast<uint32_t>(sec.data.size());
            sec.data.insert(sec.data.end(), payload.begin(), payload.end());
            while ((sec.data.size() & 3U) != 0) {
                sec.data.push_back(0U);
            }
            for (auto rel : sub_relocs) {
                rel.offset += base;
                sec.relocs.push_back(std::move(rel));
            }
        };

        // Helper to append a function's DEBUG_S_SYMBOLS + DEBUG_S_LINES to `sec_idx`.
        auto emit_func_cv = [&](uint32_t sec_idx, const DbgFuncRecord& df, uint32_t func_id_ti) {
            // DEBUG_S_SYMBOLS (0xF1): S_GPROC32_ID / S_LPROC32_ID + S_PROC_ID_END
            {
                std::vector<uint8_t> sub;
                std::vector<ObjReloc> rels;
                std::vector<uint8_t> body;
                AppendLe32(body, 0U);           // PtrParent
                AppendLe32(body, 0U);           // PtrEnd
                AppendLe32(body, 0U);           // PtrNext
                AppendLe32(body, df.code_size); // CodeSize
                AppendLe32(body, 0U);           // DbgStart
                AppendLe32(body, 0U);           // DbgEnd
                AppendLe32(body, func_id_ti);   // FunctionType (LF_FUNC_ID)
                const uint32_t code_off_in_body = static_cast<uint32_t>(body.size());
                AppendLe32(body, 0U); // CodeOffset (SECREL)
                const uint32_t seg_off_in_body = static_cast<uint32_t>(body.size());
                AppendLe16(body, 0U); // Segment (SECTION)
                body.push_back(0U);    // Flags
                body.insert(body.end(), df.dbg_name.begin(), df.dbg_name.end());
                body.push_back(0U);

                const uint16_t proc_kind = df.linkage == ObjLinkage::kLocal
                                               ? 0x1146U /* S_LPROC32_ID */
                                               : 0x1147U /* S_GPROC32_ID */;
                const uint32_t rec_start = append_cv_sym_record(sub, proc_kind, body);
                rels.push_back(ObjReloc{rec_start + 4U + code_off_in_body, df.link_name, 0,
                                        ObjRelocKind::kCoffSecRel});
                rels.push_back(ObjReloc{rec_start + 4U + seg_off_in_body, df.link_name, 0,
                                        ObjRelocKind::kCoffSection});

                // S_PROC_ID_END (0x114F)
                append_cv_sym_record(sub, 0x114FU, {});
                append_subsection(sec_idx, 0xF1U, sub, rels);
            }

            // DEBUG_S_LINES (0xF2)
            if (!df.lines.empty() && df.code_size > 0) {
                std::vector<uint8_t> sub;
                std::vector<ObjReloc> rels;
                // Header (12 bytes)
                AppendLe32(sub, 0U); // CodeOffset (SECREL)
                AppendLe16(sub, 0U); // Segment (SECTION)
                AppendLe16(sub, 1U); // Flags: CV_LINES_HAVE_COLUMNS (0x0001)
                AppendLe32(sub, df.code_size);
                rels.push_back(ObjReloc{0U, df.link_name, 0, ObjRelocKind::kCoffSecRel});
                rels.push_back(ObjReloc{4U, df.link_name, 0, ObjRelocKind::kCoffSection});

                // File block header (12 bytes)
                const uint32_t nlines = static_cast<uint32_t>(df.lines.size());
                AppendLe32(sub, df.file_idx * 8U);                // FileChecksumOffset
                AppendLe32(sub, nlines);                          // NumLines
                AppendLe32(sub, 12U + nlines * 8U + nlines * 4U); // BlockSize (lines + cols)

                for (const auto& le : df.lines) {
                    AppendLe32(sub, le.offset);
                    const uint32_t line_bits = (le.line & 0x00FFFFFFU) | 0x80000000U;
                    AppendLe32(sub, line_bits);
                }
                for (const auto& le : df.lines) {
                    const uint16_t col = static_cast<uint16_t>(std::min<uint32_t>(le.col, 0xFFFFU));
                    AppendLe16(sub, col);
                    AppendLe16(sub, 0U);
                }
                append_subsection(sec_idx, 0xF2U, sub, rels);
            }
        };

        // 2. Primary `.debug$S` section (module symbols + string table + file checksums +
        //    all non-COMDAT functions).
        const uint32_t ssec = obj_.AddSection(".debug$S", ObjSectionKind::kDebug, 4);
        AppendLe32(obj_.sections[ssec].data, 4U); // CV_SIGNATURE_C13

        // Module-level DEBUG_S_SYMBOLS: S_OBJNAME + S_COMPILE3
        {
            std::vector<uint8_t> sub;
            // S_OBJNAME (0x1101)
            {
                std::vector<uint8_t> b;
                AppendLe32(b, 0U); // signature
                b.push_back(0U);    // empty object name (deterministic)
                append_cv_sym_record(sub, 0x1101U, b);
            }
            // S_COMPILE3 (0x113C)
            {
                std::vector<uint8_t> b;
                AppendLe32(b, 0U);      // flags (Language = C)
                AppendLe16(b, 0x00D0U); // Machine = X64
                AppendLe16(b, 0U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U); // Frontend version
                AppendLe16(b, 1U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U);
                AppendLe16(b, 0U); // Backend version
                static constexpr std::string_view kProd = tool_name;
                b.insert(b.end(), kProd.begin(), kProd.end());
                b.push_back(0U);
                append_cv_sym_record(sub, 0x113CU, b);
            }
            append_subsection(ssec, 0xF1U, sub, {});
        }

        // Build DEBUG_S_STRINGTABLE (0xF3) and DEBUG_S_FILECHKSMS (0xF4)
        {
            std::vector<uint8_t> strtab(1, 0U);
            std::vector<uint8_t> chksms;
            for (const auto& f : dbg_files_) {
                const uint32_t off = static_cast<uint32_t>(strtab.size());
                const std::string p = DbgFileFullPath(f);
                strtab.insert(strtab.end(), p.begin(), p.end());
                strtab.push_back(0U);
                AppendLe32(chksms, off);
                chksms.push_back(0U); // checksum size = 0
                chksms.push_back(0U); // CHKSUM_TYPE_NONE = 0
                chksms.push_back(0U);
                chksms.push_back(0U); // 4-byte align
            }
            append_subsection(ssec, 0xF4U, chksms, {});
            append_subsection(ssec, 0xF3U, strtab, {});
        }

        // Emit non-COMDAT functions in primary `.debug$S`, and COMDAT functions in associative
        // `.debug$S` sections so COMDAT discarding drops their debug info cleanly.
        for (size_t i = 0; i < dbg_funcs_.size(); ++i) {
            const auto& df = dbg_funcs_[i];
            const uint32_t func_id_ti = 0x1002U + static_cast<uint32_t>(i);
            if (df.is_comdat) {
                const uint32_t csec = obj_.AddSection(".debug$S", ObjSectionKind::kDebug, 4, false,
                                                       {}, df.text_sec + 1U);
                AppendLe32(obj_.sections[csec].data, 4U); // CV_SIGNATURE_C13
                emit_func_cv(csec, df, func_id_ti);
            } else {
                emit_func_cv(ssec, df, func_id_ti);
            }
        }
    }

}  // namespace crux::x64
