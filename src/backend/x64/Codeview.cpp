#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/x64/Bytes.hpp"
#include "backend/x64/Object.hpp"
#include "backend/x64/Sink.hpp"
#include "support/ToolName.hpp"

namespace Agni::X64
{

void FastX64Sink::EmitCodeviewDebug()
{
    // 1. Emit minimal `.debug$T` type stream:
    //    0x1000 = LF_ARGLIST (empty)
    //    0x1001 = LF_PROCEDURE (void ())
    //    0x1002 + i = LF_FUNC_ID for dbg_funcs_[i]
    const uint32_t k_Tsec = m_Obj.AddSection(".debug$T", ObjSectionKind::Debug, 4);
    auto& tdata = m_Obj.m_Sections[k_Tsec].m_Data;
    AppendLe32(tdata, 4U); // CV_SIGNATURE_C13

    const auto k_PushCvType = [&](uint16_t leaf, const std::vector<uint8_t>& body)
    {
        const size_t k_RawTotal = 4 + body.size();
        const size_t k_Pad = (4 - (k_RawTotal & 3U)) & 3U;
        const auto k_RecLen = static_cast<uint16_t>(2 + body.size() + k_Pad);
        AppendLe16(tdata, k_RecLen);
        AppendLe16(tdata, leaf);
        tdata.insert(tdata.end(), body.begin(), body.end());
        for (size_t p = k_Pad; p > 0; --p)
        {
            tdata.push_back(static_cast<uint8_t>(0xF0U + p)); // LF_PAD3..LF_PAD1
        }
    };

    // 0x1000: LF_ARGLIST (0x1201), count = 0
    {
        std::vector<uint8_t> b;
        AppendLe32(b, 0U);
        k_PushCvType(0x1201U, b);
    }
    // 0x1001: LF_PROCEDURE (0x1008), void ()
    {
        std::vector<uint8_t> b;
        AppendLe32(b, 0x0003U); // T_VOID
        b.push_back(0U);        // NearC
        b.push_back(0U);        // FunctionOptions
        AppendLe16(b, 0U);      // NumParameters
        AppendLe32(b, 0x1000U); // ArgListType
        k_PushCvType(0x1008U, b);
    }
    for (const auto& df : m_DbgFuncs)
    {
        std::vector<uint8_t> b;
        AppendLe32(b, 0U);      // ParentScope
        AppendLe32(b, 0x1001U); // FunctionType
        b.insert(b.end(), df.m_DbgName.begin(), df.m_DbgName.end());
        b.push_back(0U);
        k_PushCvType(0x1601U, b); // LF_FUNC_ID
    }

    // Helper to append a CodeView symbol record (4-byte padded with zeros) into a
    // subsection.
    auto appendCvSymRecord = [](std::vector<uint8_t>& sub, uint16_t kind, const std::vector<uint8_t>& body) -> uint32_t
    {
        const uint32_t k_Start = static_cast<uint32_t>(sub.size());
        const size_t k_RawTotal = 4 + body.size();
        const size_t k_Pad = (4 - (k_RawTotal & 3U)) & 3U;
        AppendLe16(sub, static_cast<uint16_t>(2 + body.size() + k_Pad));
        AppendLe16(sub, kind);
        sub.insert(sub.end(), body.begin(), body.end());
        sub.insert(sub.end(), k_Pad, 0U);
        return k_Start;
    };

    auto appendSubsection = [&](uint32_t secIdx, uint32_t subType, const std::vector<uint8_t>& payload,
                                const std::vector<ObjReloc>& subRelocs)
    {
        auto& sec = m_Obj.m_Sections[secIdx];
        AppendLe32(sec.m_Data, subType);
        AppendLe32(sec.m_Data, static_cast<uint32_t>(payload.size()));
        const uint32_t k_Base = static_cast<uint32_t>(sec.m_Data.size());
        sec.m_Data.insert(sec.m_Data.end(), payload.begin(), payload.end());
        while ((sec.m_Data.size() & 3U) != 0)
        {
            sec.m_Data.push_back(0U);
        }
        for (auto rel : subRelocs)
        {
            rel.m_Offset += k_Base;
            sec.m_Relocs.push_back(std::move(rel));
        }
    };

    // Helper to append a function's DEBUG_S_SYMBOLS + DEBUG_S_LINES to `sec_idx`.
    const auto k_EmitFuncCv = [&](uint32_t secIdx, const DbgFuncRecord& df, uint32_t funcIdTi)
    {
        // DEBUG_S_SYMBOLS (0xF1): S_GPROC32_ID / S_LPROC32_ID + S_PROC_ID_END
        {
            std::vector<uint8_t> sub;
            std::vector<ObjReloc> rels;
            std::vector<uint8_t> body;
            AppendLe32(body, 0U);            // PtrParent
            AppendLe32(body, 0U);            // PtrEnd
            AppendLe32(body, 0U);            // PtrNext
            AppendLe32(body, df.m_CodeSize); // CodeSize
            AppendLe32(body, 0U);            // DbgStart
            AppendLe32(body, 0U);            // DbgEnd
            AppendLe32(body, funcIdTi);      // FunctionType (LF_FUNC_ID)
            const uint32_t k_CodeOffInBody = static_cast<uint32_t>(body.size());
            AppendLe32(body, 0U); // CodeOffset (SECREL)
            const uint32_t k_SegOffInBody = static_cast<uint32_t>(body.size());
            AppendLe16(body, 0U); // Segment (SECTION)
            body.push_back(0U);   // Flags
            body.insert(body.end(), df.m_DbgName.begin(), df.m_DbgName.end());
            body.push_back(0U);

            const uint16_t k_ProcKind = df.m_Linkage == ObjLinkage::Local ? 0x1146U /* S_LPROC32_ID */
                                                                          : 0x1147U /* S_GPROC32_ID */;
            const uint32_t k_RecStart = appendCvSymRecord(sub, k_ProcKind, body);
            rels.push_back(ObjReloc{k_RecStart + 4U + k_CodeOffInBody, df.m_LinkName, 0, ObjRelocKind::CoffSecRel});
            rels.push_back(ObjReloc{k_RecStart + 4U + k_SegOffInBody, df.m_LinkName, 0, ObjRelocKind::CoffSection});

            // S_PROC_ID_END (0x114F)
            appendCvSymRecord(sub, 0x114FU, {});
            appendSubsection(secIdx, 0xF1U, sub, rels);
        }

        // DEBUG_S_LINES (0xF2)
        if (!df.m_Lines.empty() && df.m_CodeSize > 0)
        {
            std::vector<uint8_t> sub;
            std::vector<ObjReloc> rels;
            // Header (12 bytes)
            AppendLe32(sub, 0U); // CodeOffset (SECREL)
            AppendLe16(sub, 0U); // Segment (SECTION)
            AppendLe16(sub, 1U); // Flags: CV_LINES_HAVE_COLUMNS (0x0001)
            AppendLe32(sub, df.m_CodeSize);
            rels.push_back(ObjReloc{0U, df.m_LinkName, 0, ObjRelocKind::CoffSecRel});
            rels.push_back(ObjReloc{4U, df.m_LinkName, 0, ObjRelocKind::CoffSection});

            // File block header (12 bytes)
            const uint32_t k_Nlines = static_cast<uint32_t>(df.m_Lines.size());
            AppendLe32(sub, df.m_FileIdx * 8U); // FileChecksumOffset
            AppendLe32(sub, k_Nlines);          // NumLines
            AppendLe32(sub,
                       12U + k_Nlines * 8U + k_Nlines * 4U); // BlockSize (lines + cols)

            for (const auto& le : df.m_Lines)
            {
                AppendLe32(sub, le.m_Offset);
                const uint32_t k_LineBits = (le.m_Line & 0x00FFFFFFU) | 0x80000000U;
                AppendLe32(sub, k_LineBits);
            }
            for (const auto& le : df.m_Lines)
            {
                const uint16_t k_Col = static_cast<uint16_t>(std::min<uint32_t>(le.m_Col, 0xFFFFU));
                AppendLe16(sub, k_Col);
                AppendLe16(sub, 0U);
            }
            appendSubsection(secIdx, 0xF2U, sub, rels);
        }
    };

    // 2. Primary `.debug$S` section (module symbols + string table + file
    // checksums +
    //    all non-COMDAT functions).
    const uint32_t k_Ssec = m_Obj.AddSection(".debug$S", ObjSectionKind::Debug, 4);
    AppendLe32(m_Obj.m_Sections[k_Ssec].m_Data, 4U); // CV_SIGNATURE_C13

    // Module-level DEBUG_S_SYMBOLS: S_OBJNAME + S_COMPILE3
    {
        std::vector<uint8_t> sub;
        // S_OBJNAME (0x1101)
        {
            std::vector<uint8_t> b;
            AppendLe32(b, 0U); // signature
            b.push_back(0U);   // empty object name (deterministic)
            appendCvSymRecord(sub, 0x1101U, b);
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
            static constexpr std::string_view k_Prod = k_ToolName;
            b.insert(b.end(), k_Prod.begin(), k_Prod.end());
            b.push_back(0U);
            appendCvSymRecord(sub, 0x113CU, b);
        }
        appendSubsection(k_Ssec, 0xF1U, sub, {});
    }

    // Build DEBUG_S_STRINGTABLE (0xF3) and DEBUG_S_FILECHKSMS (0xF4)
    {
        std::vector<uint8_t> strtab(1, 0U);
        std::vector<uint8_t> chksms;
        for (const auto& f : m_DbgFiles)
        {
            const uint32_t k_Off = static_cast<uint32_t>(strtab.size());
            const std::string k_P = DbgFileFullPath(f);
            strtab.insert(strtab.end(), k_P.begin(), k_P.end());
            strtab.push_back(0U);
            AppendLe32(chksms, k_Off);
            chksms.push_back(0U); // checksum size = 0
            chksms.push_back(0U); // CHKSUM_TYPE_NONE = 0
            chksms.push_back(0U);
            chksms.push_back(0U); // 4-byte align
        }
        appendSubsection(k_Ssec, 0xF4U, chksms, {});
        appendSubsection(k_Ssec, 0xF3U, strtab, {});
    }

    // Emit non-COMDAT functions in primary `.debug$S`, and COMDAT functions in
    // associative
    // `.debug$S` sections so COMDAT discarding drops their debug info cleanly.
    for (size_t i = 0; i < m_DbgFuncs.size(); ++i)
    {
        const auto& df = m_DbgFuncs[i];
        const uint32_t k_FuncIdTi = 0x1002U + static_cast<uint32_t>(i);
        if (df.m_IsComdat)
        {
            const uint32_t k_Csec =
                m_Obj.AddSection(".debug$S", ObjSectionKind::Debug, 4, false, {}, df.m_TextSec + 1U);
            AppendLe32(m_Obj.m_Sections[k_Csec].m_Data, 4U); // CV_SIGNATURE_C13
            k_EmitFuncCv(k_Csec, df, k_FuncIdTi);
        }
        else
        {
            k_EmitFuncCv(k_Ssec, df, k_FuncIdTi);
        }
    }
}

} // namespace Agni::X64
