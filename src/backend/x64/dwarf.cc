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

void FastX64Sink::EmitDwarfDebug() {
        // Emit DWARF v4 `.debug_abbrev`, `.debug_ranges`, `.debug_line`, `.debug_info`
        // so `llvm-symbolizer` / `addr2line` resolve exact `<fn> at <file:line:col>` on Linux.
        const uint32_t abbrev_sec = obj_.AddSection(".debug_abbrev", ObjSectionKind::kDebug, 1);
        const uint32_t ranges_sec = obj_.AddSection(".debug_ranges", ObjSectionKind::kDebug, 1);
        const uint32_t line_sec = obj_.AddSection(".debug_line", ObjSectionKind::kDebug, 1);
        const uint32_t info_sec = obj_.AddSection(".debug_info", ObjSectionKind::kDebug, 1);

        // 1. `.debug_abbrev`
        {
            auto& ab = obj_.sections[abbrev_sec].data;
            // Abbrev 1: DW_TAG_compile_unit (0x11), DW_CHILDREN_yes (1)
            AppendUleb128(ab, 1);
            AppendUleb128(ab, 0x11);
            ab.push_back(1);
            const std::pair<uint64_t, uint64_t> cu_attrs[] = {
                {0x25, 0x08}, // DW_AT_producer, DW_FORM_string
                {0x13, 0x05}, // DW_AT_language, DW_FORM_data2
                {0x03, 0x08}, // DW_AT_name, DW_FORM_string
                {0x1B, 0x08}, // DW_AT_comp_dir, DW_FORM_string
                {0x10, 0x17}, // DW_AT_stmt_list, DW_FORM_sec_offset
                {0x11, 0x01}, // DW_AT_low_pc, DW_FORM_addr
                {0x55, 0x17}, // DW_AT_ranges, DW_FORM_sec_offset
            };
            for (const auto& [at, fm] : cu_attrs) {
                AppendUleb128(ab, at);
                AppendUleb128(ab, fm);
            }
            ab.push_back(0);
            ab.push_back(0);

            // Abbrev 2: DW_TAG_subprogram (0x2E), DW_CHILDREN_no (0)
            AppendUleb128(ab, 2);
            AppendUleb128(ab, 0x2E);
            ab.push_back(0);
            const std::pair<uint64_t, uint64_t> sp_attrs[] = {
                {0x03, 0x08}, // DW_AT_name, DW_FORM_string
                {0x11, 0x01}, // DW_AT_low_pc, DW_FORM_addr
                {0x12, 0x06}, // DW_AT_high_pc, DW_FORM_data4 (offset from low_pc)
            };
            for (const auto& [at, fm] : sp_attrs) {
                AppendUleb128(ab, at);
                AppendUleb128(ab, fm);
            }
            ab.push_back(0);
            ab.push_back(0);
            ab.push_back(0); // end of abbrev table
        }

        // 2. `.debug_ranges`
        {
            auto& rg = obj_.sections[ranges_sec];
            for (const auto& df : dbg_funcs_) {
                if (df.code_size == 0) {
                    continue;
                }
                const uint32_t off = static_cast<uint32_t>(rg.data.size());
                AppendLe64(rg.data, 0);
                AppendLe64(rg.data, 0);
                const auto sec_tgt = static_cast<int32_t>(df.text_sec);
                rg.relocs.push_back(ObjReloc{off, {}, 0, ObjRelocKind::kAddr64, sec_tgt});
                rg.relocs.push_back(ObjReloc{off + 8U,
                                             {},
                                             static_cast<int64_t>(df.code_size),
                                             ObjRelocKind::kAddr64,
                                             sec_tgt});
            }
            AppendLe64(rg.data, 0);
            AppendLe64(rg.data, 0);
        }

        // 3. `.debug_line` (DWARF v4)
        {
            auto& ln = obj_.sections[line_sec];
            auto& d = ln.data;
            AppendLe32(d, 0U); // unit_length placeholder
            AppendLe16(d, 4U); // version = 4
            const size_t hdr_len_off = d.size();
            AppendLe32(d, 0U); // header_length placeholder
            const size_t hdr_start = d.size();
            d.push_back(1U);                       // min_inst_len
            d.push_back(1U);                       // max_ops_per_inst
            d.push_back(1U);                       // default_is_stmt
            d.push_back(static_cast<uint8_t>(-5)); // line_base
            d.push_back(14U);                      // line_range
            d.push_back(13U);                      // opcode_base
            static constexpr uint8_t kStdOps[12] = {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1};
            d.insert(d.end(), std::begin(kStdOps), std::end(kStdOps));

            // Unique include directories (index 1..N; index 0 = comp_dir / ".")
            std::vector<std::string> dirs;
            std::unordered_map<std::string, uint32_t> dir_map;
            std::vector<uint32_t> file_dir_idx(dbg_files_.size(), 0);
            for (size_t i = 0; i < dbg_files_.size(); ++i) {
                const auto& dir = dbg_files_[i].dir;
                if (dir.empty() || dir == ".") {
                    file_dir_idx[i] = 0;
                    continue;
                }
                if (const auto it = dir_map.find(dir); it != dir_map.end()) {
                    file_dir_idx[i] = it->second;
                } else {
                    const uint32_t idx = static_cast<uint32_t>(dirs.size()) + 1U;
                    dirs.push_back(dir);
                    dir_map.emplace(dir, idx);
                    file_dir_idx[i] = idx;
                }
            }
            for (const auto& dir : dirs) {
                d.insert(d.end(), dir.begin(), dir.end());
                d.push_back(0U);
            }
            d.push_back(0U); // end of include_directories

            for (size_t i = 0; i < dbg_files_.size(); ++i) {
                const auto& fn = dbg_files_[i].file;
                d.insert(d.end(), fn.begin(), fn.end());
                d.push_back(0U);
                AppendUleb128(d, file_dir_idx[i]);
                AppendUleb128(d, 0); // mtime
                AppendUleb128(d, 0); // size
            }
            d.push_back(0U); // end of file_names
            PatchLe32(d, hdr_len_off, static_cast<uint32_t>(d.size() - hdr_start));

            for (const auto& df : dbg_funcs_) {
                if (df.code_size == 0 || df.lines.empty()) {
                    continue;
                }
                // DW_LNS_set_file (1-based)
                d.push_back(0x04U);
                AppendUleb128(d, static_cast<uint64_t>(df.file_idx) + 1ULL);
                // DW_LNE_set_address (extended opcode 2, length 9)
                d.push_back(0x00U);
                d.push_back(0x09U);
                d.push_back(0x02U);
                const uint32_t addr_off = static_cast<uint32_t>(d.size());
                AppendLe64(d, 0);
                ln.relocs.push_back(ObjReloc{
                    addr_off, {}, 0, ObjRelocKind::kAddr64, static_cast<int32_t>(df.text_sec)});

                uint32_t cur_pc = 0;
                int64_t cur_line = 1;
                uint32_t cur_col = 0;
                for (const auto& le : df.lines) {
                    if (le.offset > cur_pc) {
                        d.push_back(0x02U); // DW_LNS_advance_pc
                        AppendUleb128(d, le.offset - cur_pc);
                        cur_pc = le.offset;
                    }
                    if (static_cast<int64_t>(le.line) != cur_line) {
                        d.push_back(0x03U); // DW_LNS_advance_line
                        AppendSleb128(d, static_cast<int64_t>(le.line) - cur_line);
                        cur_line = static_cast<int64_t>(le.line);
                    }
                    if (le.col != cur_col) {
                        d.push_back(0x05U); // DW_LNS_set_column
                        AppendUleb128(d, le.col);
                        cur_col = le.col;
                    }
                    d.push_back(0x01U); // DW_LNS_copy
                }
                if (df.code_size > cur_pc) {
                    d.push_back(0x02U); // DW_LNS_advance_pc
                    AppendUleb128(d, df.code_size - cur_pc);
                }
                // DW_LNE_end_sequence
                d.push_back(0x00U);
                d.push_back(0x01U);
                d.push_back(0x01U);
            }
            PatchLe32(d, 0, static_cast<uint32_t>(d.size() - 4));
        }

        // 4. `.debug_info` (DWARF v4)
        {
            auto& info = obj_.sections[info_sec];
            auto& d = info.data;
            AppendLe32(d, 0U); // unit_length placeholder
            AppendLe16(d, 4U); // version = 4
            const uint32_t ab_off = static_cast<uint32_t>(d.size());
            AppendLe32(d, 0U); // debug_abbrev_offset
            info.relocs.push_back(
                ObjReloc{ab_off, {}, 0, ObjRelocKind::kElf32, static_cast<int32_t>(abbrev_sec)});
            d.push_back(8U); // address_size = 8

            // CU DIE (Abbrev 1)
            AppendUleb128(d, 1);
            static constexpr std::string_view kProd = tool_name;
            d.insert(d.end(), kProd.begin(), kProd.end());
            d.push_back(0U);
            AppendLe16(d, 0x001DU); // DW_LANG_C11
            const std::string first_path = DbgFileFullPath(dbg_files_[0]);
            d.insert(d.end(), first_path.begin(), first_path.end());
            d.push_back(0U);
            d.push_back('.'); // DW_AT_comp_dir = "." so include_directories never double-prefix
            d.push_back(0U);
            const uint32_t stmt_off = static_cast<uint32_t>(d.size());
            AppendLe32(d, 0U); // DW_AT_stmt_list
            info.relocs.push_back(
                ObjReloc{stmt_off, {}, 0, ObjRelocKind::kElf32, static_cast<int32_t>(line_sec)});
            AppendLe64(d, 0ULL); // DW_AT_low_pc = 0
            const uint32_t rng_off = static_cast<uint32_t>(d.size());
            AppendLe32(d, 0U); // DW_AT_ranges
            info.relocs.push_back(
                ObjReloc{rng_off, {}, 0, ObjRelocKind::kElf32, static_cast<int32_t>(ranges_sec)});

            // Subprogram DIEs (Abbrev 2)
            for (const auto& df : dbg_funcs_) {
                if (df.code_size == 0) {
                    continue;
                }
                AppendUleb128(d, 2);
                d.insert(d.end(), df.dbg_name.begin(), df.dbg_name.end());
                d.push_back(0U);
                const uint32_t lo_off = static_cast<uint32_t>(d.size());
                AppendLe64(d, 0ULL);
                info.relocs.push_back(ObjReloc{
                    lo_off, {}, 0, ObjRelocKind::kAddr64, static_cast<int32_t>(df.text_sec)});
                AppendLe32(d, df.code_size);
            }
            d.push_back(0U); // end of CU children
            PatchLe32(d, 0, static_cast<uint32_t>(d.size() - 4));
        }
    }

}  // namespace crux::x64
