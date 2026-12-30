#pragma once

#include <cstddef>
#include <string_view>

#include "base/Hash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "source/ExportRoute.hpp"

namespace Agni::SnapshotInternal
{

inline auto ValidExportToken(std::string_view s) -> bool
{
    if (s.empty() || s.size() > 4096)
    {
        return false;
    }
    return s.find('\0') == std::string_view::npos && s.find('\x1f') == std::string_view::npos;
}

inline auto ValidExportRelPath(std::string_view p) -> bool
{
    if (!ValidExportToken(p) || p.front() == '/' || p.find('\\') != std::string_view::npos ||
        p.find(':') != std::string_view::npos)
    {
        return false;
    }
    size_t start = 0;
    while (start <= p.size())
    {
        const size_t k_Slash = p.find('/', start);
        const std::string_view k_Comp =
            k_Slash == std::string_view::npos ? p.substr(start) : p.substr(start, k_Slash - start);
        if (k_Comp.empty() || k_Comp == "." || k_Comp == "..")
        {
            return false;
        }
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        start = k_Slash + 1;
    }
    return true;
}

inline void WriteSourceStamp(BinWriter& w, const ModuleExportHop& file)
{
    w.WriteRawString(file.m_RelPath);
    w.Bytes(file.m_SourceBlake3.data(), k_HashSize);
    w.WriteU64(file.m_Stat.m_Dev);
    w.WriteU64(file.m_Stat.m_FileIdLo);
    w.WriteU64(file.m_Stat.m_FileIdHi);
    w.WriteU64(file.m_Stat.m_Size);
    w.WriteI64(file.m_Stat.m_MtimeNs);
    w.WriteI64(file.m_Stat.m_CtimeNs);
    w.WriteI64(file.m_StoredAtNs);
}

inline auto ReadSourceStamp(BinReader& r, ModuleExportHop& file) -> bool
{
    file.m_RelPath = r.ReadRawString();
    if (r.m_Failed || !ValidExportRelPath(file.m_RelPath) || !r.ReadBytes(file.m_SourceBlake3.data(), k_HashSize))
    {
        return false;
    }
    file.m_Stat.m_Dev = r.ReadU64();
    file.m_Stat.m_FileIdLo = r.ReadU64();
    file.m_Stat.m_FileIdHi = r.ReadU64();
    file.m_Stat.m_Size = r.ReadU64();
    file.m_Stat.m_MtimeNs = r.ReadI64();
    file.m_Stat.m_CtimeNs = r.ReadI64();
    file.m_StoredAtNs = r.ReadI64();
    return !r.m_Failed;
}

void WriteSourceStamp(BinWriter& w, const auto& file)
{
    w.WriteRawString(file.m_RelPath);
    if constexpr (requires { file.m_RuntimePath; })
    {
        w.WriteRawString(file.m_RuntimePath);
    }
    w.Bytes(file.m_SourceBlake3.data(), k_HashSize);
    w.WriteU64(file.m_Stat.m_Dev);
    w.WriteU64(file.m_Stat.m_FileIdLo);
    w.WriteU64(file.m_Stat.m_FileIdHi);
    w.WriteU64(file.m_Stat.m_Size);
    w.WriteI64(file.m_Stat.m_MtimeNs);
    w.WriteI64(file.m_Stat.m_CtimeNs);
    w.WriteI64(file.m_StoredAtNs);
}

auto ReadSourceStamp(BinReader& r, auto& file) -> bool
{
    file.m_RelPath = r.ReadRawString();
    if constexpr (requires { file.m_RuntimePath; })
    {
        file.m_RuntimePath = r.ReadRawString();
    }
    if (r.m_Failed || !ValidExportRelPath(file.m_RelPath) || !r.ReadBytes(file.m_SourceBlake3.data(), k_HashSize))
    {
        return false;
    }
    file.m_Stat.m_Dev = r.ReadU64();
    file.m_Stat.m_FileIdLo = r.ReadU64();
    file.m_Stat.m_FileIdHi = r.ReadU64();
    file.m_Stat.m_Size = r.ReadU64();
    file.m_Stat.m_MtimeNs = r.ReadI64();
    file.m_Stat.m_CtimeNs = r.ReadI64();
    file.m_StoredAtNs = r.ReadI64();
    return !r.m_Failed;
}

} // namespace Agni::SnapshotInternal
