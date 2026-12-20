#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "backend/x64/Bytes.hpp"
#include "backend/x64/Object.hpp"
#include "backend/x64/Sink.hpp"
#include "support/ToolName.hpp"

namespace Agni::X64
{

void FastX64Sink::EmitDwarfDebug()
{
    // Emit DWARF v4 `.debug_abbrev`, `.debug_ranges`, `.debug_line`,
    // `.debug_info` so `llvm-symbolizer` / `addr2line` resolve exact `<fn> at
    // <file:line:col>` on Linux.
    const uint32_t k_AbbrevSec = m_Obj.AddSection(".debug_abbrev", ObjSectionKind::Debug, 1);
    const uint32_t k_RangesSec = m_Obj.AddSection(".debug_ranges", ObjSectionKind::Debug, 1);
    const uint32_t k_LineSec = m_Obj.AddSection(".debug_line", ObjSectionKind::Debug, 1);
    const uint32_t k_InfoSec = m_Obj.AddSection(".debug_info", ObjSectionKind::Debug, 1);

    // 1. `.debug_abbrev`
    {
        auto& ab = m_Obj.m_Sections[k_AbbrevSec].m_Data;
        // Abbrev 1: DW_TAG_compile_unit (0x11), DW_CHILDREN_yes (1)
        AppendUleb128(ab, 1);
        AppendUleb128(ab, 0x11);
        ab.push_back(1);
        const std::pair<uint64_t, uint64_t> k_CuAttrs[] = {
            {0x25, 0x08}, // DW_AT_producer, DW_FORM_string
            {0x13, 0x05}, // DW_AT_language, DW_FORM_data2
            {0x03, 0x08}, // DW_AT_name, DW_FORM_string
            {0x1B, 0x08}, // DW_AT_comp_dir, DW_FORM_string
            {0x10, 0x17}, // DW_AT_stmt_list, DW_FORM_sec_offset
            {0x11, 0x01}, // DW_AT_low_pc, DW_FORM_addr
            {0x55, 0x17}, // DW_AT_ranges, DW_FORM_sec_offset
        };
        for (const auto& [k_At, k_Fm] : k_CuAttrs)
        {
            AppendUleb128(ab, k_At);
            AppendUleb128(ab, k_Fm);
        }
        ab.push_back(0);
        ab.push_back(0);

        // Abbrev 2: DW_TAG_subprogram (0x2E), DW_CHILDREN_no (0)
        AppendUleb128(ab, 2);
        AppendUleb128(ab, 0x2E);
        ab.push_back(0);
        const std::pair<uint64_t, uint64_t> k_SpAttrs[] = {
            {0x03, 0x08}, // DW_AT_name, DW_FORM_string
            {0x11, 0x01}, // DW_AT_low_pc, DW_FORM_addr
            {0x12, 0x06}, // DW_AT_high_pc, DW_FORM_data4 (offset from low_pc)
        };
        for (const auto& [k_At, k_Fm] : k_SpAttrs)
        {
            AppendUleb128(ab, k_At);
            AppendUleb128(ab, k_Fm);
        }
        ab.push_back(0);
        ab.push_back(0);
        ab.push_back(0); // end of abbrev table
    }

    // 2. `.debug_ranges`
    {
        auto& rg = m_Obj.m_Sections[k_RangesSec];
        for (const auto& df : m_DbgFuncs)
        {
            if (df.m_CodeSize == 0)
            {
                continue;
            }
            const uint32_t k_Off = static_cast<uint32_t>(rg.m_Data.size());
            AppendLe64(rg.m_Data, 0);
            AppendLe64(rg.m_Data, 0);
            const auto k_SecTgt = static_cast<int32_t>(df.m_TextSec);
            rg.m_Relocs.push_back(ObjReloc{k_Off, {}, 0, ObjRelocKind::Addr64, k_SecTgt});
            rg.m_Relocs.push_back(
                ObjReloc{k_Off + 8U, {}, static_cast<int64_t>(df.m_CodeSize), ObjRelocKind::Addr64, k_SecTgt});
        }
        AppendLe64(rg.m_Data, 0);
        AppendLe64(rg.m_Data, 0);
    }

    // 3. `.debug_line` (DWARF v4)
    {
        auto& ln = m_Obj.m_Sections[k_LineSec];
        auto& d = ln.m_Data;
        AppendLe32(d, 0U); // unit_length placeholder
        AppendLe16(d, 4U); // version = 4
        const size_t k_HdrLenOff = d.size();
        AppendLe32(d, 0U); // header_length placeholder
        const size_t k_HdrStart = d.size();
        d.push_back(1U);                       // min_inst_len
        d.push_back(1U);                       // max_ops_per_inst
        d.push_back(1U);                       // default_is_stmt
        d.push_back(static_cast<uint8_t>(-5)); // line_base
        d.push_back(14U);                      // line_range
        d.push_back(13U);                      // opcode_base
        static constexpr uint8_t k_StdOps[12] = {0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1};
        d.insert(d.end(), std::begin(k_StdOps), std::end(k_StdOps));

        // Unique include directories (index 1..N; index 0 = comp_dir / ".")
        std::vector<std::string> dirs;
        std::unordered_map<std::string, uint32_t> dirMap;
        std::vector<uint32_t> fileDirIdx(m_DbgFiles.size(), 0);
        for (size_t i = 0; i < m_DbgFiles.size(); ++i)
        {
            const auto& dir = m_DbgFiles[i].m_Dir;
            if (dir.empty() || dir == ".")
            {
                fileDirIdx[i] = 0;
                continue;
            }
            if (const auto k_It = dirMap.find(dir); k_It != dirMap.end())
            {
                fileDirIdx[i] = k_It->second;
            }
            else
            {
                const uint32_t k_Idx = static_cast<uint32_t>(dirs.size()) + 1U;
                dirs.push_back(dir);
                dirMap.emplace(dir, k_Idx);
                fileDirIdx[i] = k_Idx;
            }
        }
        for (const auto& dir : dirs)
        {
            d.insert(d.end(), dir.begin(), dir.end());
            d.push_back(0U);
        }
        d.push_back(0U); // end of include_directories

        for (size_t i = 0; i < m_DbgFiles.size(); ++i)
        {
            const auto& fn = m_DbgFiles[i].m_File;
            d.insert(d.end(), fn.begin(), fn.end());
            d.push_back(0U);
            AppendUleb128(d, fileDirIdx[i]);
            AppendUleb128(d, 0); // mtime
            AppendUleb128(d, 0); // size
        }
        d.push_back(0U); // end of file_names
        PatchLe32(d, k_HdrLenOff, static_cast<uint32_t>(d.size() - k_HdrStart));

        for (const auto& df : m_DbgFuncs)
        {
            if (df.m_CodeSize == 0 || df.m_Lines.empty())
            {
                continue;
            }
            // DW_LNS_set_file (1-based)
            d.push_back(0x04U);
            AppendUleb128(d, static_cast<uint64_t>(df.m_FileIdx) + 1ULL);
            // DW_LNE_set_address (extended opcode 2, length 9)
            d.push_back(0x00U);
            d.push_back(0x09U);
            d.push_back(0x02U);
            const uint32_t k_AddrOff = static_cast<uint32_t>(d.size());
            AppendLe64(d, 0);
            ln.m_Relocs.push_back(ObjReloc{k_AddrOff, {}, 0, ObjRelocKind::Addr64, static_cast<int32_t>(df.m_TextSec)});

            uint32_t curPc = 0;
            int64_t curLine = 1;
            uint32_t curCol = 0;
            for (const auto& le : df.m_Lines)
            {
                if (le.m_Offset > curPc)
                {
                    d.push_back(0x02U); // DW_LNS_advance_pc
                    AppendUleb128(d, le.m_Offset - curPc);
                    curPc = le.m_Offset;
                }
                if (static_cast<int64_t>(le.m_Line) != curLine)
                {
                    d.push_back(0x03U); // DW_LNS_advance_line
                    AppendSleb128(d, static_cast<int64_t>(le.m_Line) - curLine);
                    curLine = static_cast<int64_t>(le.m_Line);
                }
                if (le.m_Col != curCol)
                {
                    d.push_back(0x05U); // DW_LNS_set_column
                    AppendUleb128(d, le.m_Col);
                    curCol = le.m_Col;
                }
                d.push_back(0x01U); // DW_LNS_copy
            }
            if (df.m_CodeSize > curPc)
            {
                d.push_back(0x02U); // DW_LNS_advance_pc
                AppendUleb128(d, df.m_CodeSize - curPc);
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
        auto& info = m_Obj.m_Sections[k_InfoSec];
        auto& d = info.m_Data;
        AppendLe32(d, 0U); // unit_length placeholder
        AppendLe16(d, 4U); // version = 4
        const uint32_t k_AbOff = static_cast<uint32_t>(d.size());
        AppendLe32(d, 0U); // debug_abbrev_offset
        info.m_Relocs.push_back(ObjReloc{k_AbOff, {}, 0, ObjRelocKind::Elf32, static_cast<int32_t>(k_AbbrevSec)});
        d.push_back(8U); // address_size = 8

        // CU DIE (Abbrev 1)
        AppendUleb128(d, 1);
        static constexpr std::string_view k_Prod = k_ToolName;
        d.insert(d.end(), k_Prod.begin(), k_Prod.end());
        d.push_back(0U);
        AppendLe16(d, 0x001DU); // DW_LANG_C11
        const std::string k_FirstPath = DbgFileFullPath(m_DbgFiles[0]);
        d.insert(d.end(), k_FirstPath.begin(), k_FirstPath.end());
        d.push_back(0U);
        d.push_back('.'); // DW_AT_comp_dir = "." so include_directories never
                          // double-prefix
        d.push_back(0U);
        const uint32_t k_StmtOff = static_cast<uint32_t>(d.size());
        AppendLe32(d, 0U); // DW_AT_stmt_list
        info.m_Relocs.push_back(ObjReloc{k_StmtOff, {}, 0, ObjRelocKind::Elf32, static_cast<int32_t>(k_LineSec)});
        AppendLe64(d, 0ULL); // DW_AT_low_pc = 0
        const uint32_t k_RngOff = static_cast<uint32_t>(d.size());
        AppendLe32(d, 0U); // DW_AT_ranges
        info.m_Relocs.push_back(ObjReloc{k_RngOff, {}, 0, ObjRelocKind::Elf32, static_cast<int32_t>(k_RangesSec)});

        // Subprogram DIEs (Abbrev 2)
        for (const auto& df : m_DbgFuncs)
        {
            if (df.m_CodeSize == 0)
            {
                continue;
            }
            AppendUleb128(d, 2);
            d.insert(d.end(), df.m_DbgName.begin(), df.m_DbgName.end());
            d.push_back(0U);
            const uint32_t k_LoOff = static_cast<uint32_t>(d.size());
            AppendLe64(d, 0ULL);
            info.m_Relocs.push_back(ObjReloc{k_LoOff, {}, 0, ObjRelocKind::Addr64, static_cast<int32_t>(df.m_TextSec)});
            AppendLe32(d, df.m_CodeSize);
        }
        d.push_back(0U); // end of CU children
        PatchLe32(d, 0, static_cast<uint32_t>(d.size() - 4));
    }
}

} // namespace Agni::X64
