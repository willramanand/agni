#include "lsp/WorkspaceCache.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <unordered_map>
#include <string_view>
#include <utility>

#include "AnalysisSession.hpp"
#include "base/Cancellation.hpp"
#include "base/Hash.hpp"
#include "base/LengthPrefix.hpp"
#include "build_id.hpp"
#include "diagnostics/Recovery.hpp"
#include "platform/Files.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceLimits.hpp"
#include "Target.hpp"

namespace Agni::Lsp
{
namespace
{
constexpr size_t k_MemoryBudget = size_t{128} << 20U;
auto Cancelled() -> bool
{
    if (!PollCancellationNonThrowing())
    {
        return false;
    }
    RecordThreadCancelled();
    return true;
}

// One stable slot per root, even across edits and compiler upgrades. The
// fingerprint in the signed body selects the exact semantic configuration.
auto Slot(const WorkspaceRoot& root) -> std::string
{
    return HashHex(ProbePathBytes(root.m_Path));
}
auto Context(const WorkspaceRoot& root, const WorkspaceJob& job) -> std::string
{
    Hasher hash;
    hash.UpdateField(AGNI_BUILD_ID);
    hash.UpdateField(ProbePathBytes(ShippedStdRoot()));
    hash.UpdateField(ProbePathBytes(root.m_Entry));
    hash.UpdateField(job.m_Target ? TargetDescriptionJson(*job.m_Target) : "");
    hash.UpdateField(job.m_TestBuild ? "test" : "normal");
    hash.UpdateField(std::to_string(static_cast<int>(root.m_LanguageMode)));
    hash.UpdateField(std::to_string(SourceSizeLimit()));
    hash.UpdateField(std::to_string(EmbedSizeLimit()));
    hash.UpdateField(std::to_string(EmbedDirSizeLimit()));
    hash.UpdateField(std::to_string(EmbedDirFileLimit()));
    hash.UpdateField(std::to_string(job.m_Folders.size()));
    for (const auto& folder : job.m_Folders)
    {
        hash.UpdateField(ProbePathBytes(folder));
    }
    hash.UpdateField(root.m_Plan ? root.m_Plan->m_Identity : "");
    hash.UpdateField(root.m_Plan ? root.m_Plan->m_EntryPackage : "");
    hash.UpdateField(std::to_string(ErrorLimit()));
    hash.UpdateField(std::to_string(BorrowWorkScale()));
    for (const auto& file : root.m_Files)
    {
        hash.UpdateField(ProbePathBytes(file));
    }
    return hash.GetHexDigest();
}

// Length-prefixed strings and decimal unsigned fields. Never reserve from
// persisted counts. A bad record is discarded before any part is merged.
struct Writer
{
    std::string m_Bytes;
    void Text(std::string_view value)
    {
        AppendLengthPrefixed(m_Bytes, value);
    }
    void Number(size_t value)
    {
        m_Bytes += std::to_string(value);
        m_Bytes += ' ';
    }
    void Range(Span span)
    {
        Number(span.m_Start);
        Number(span.m_End);
    }
    [[nodiscard]]
    auto Full() const -> bool
    {
        return m_Bytes.size() > IndexStorage::k_MaxRecord || Cancelled();
    }
};
struct Reader
{
    std::string_view m_Left;
    bool m_Ok = true;
    auto Text() -> std::string
    {
        const auto k_Value = TakeLengthPrefixed(m_Left, IndexStorage::k_MaxRecord);
        if (!k_Value)
        {
            m_Ok = false;
            return {};
        }
        return std::string(*k_Value);
    }
    auto Number() -> uint32_t
    {
        uint32_t value = 0;
        const auto* begin = m_Left.data();
        const auto* end = begin + m_Left.size();
        const auto [k_Ptr, k_Ec] = std::from_chars(begin, end, value);
        if (k_Ec != std::errc{} || k_Ptr == end || *k_Ptr != ' ')
        {
            m_Ok = false;
            return 0;
        }
        m_Left.remove_prefix(static_cast<size_t>(k_Ptr - begin) + 1);
        return value;
    }
    auto Range() -> Span
    {
        return {Number(), Number()};
    }
    [[nodiscard]]
    auto Valid(const WorkspaceIndex& index, uint32_t id, Span span) const -> bool
    {
        return m_Ok && id < index.m_Files.size() && span.m_Start <= span.m_End &&
               span.m_End <= index.m_Files[id].m_Text->size();
    }
};
auto ProbeRecord(const InputProbe& probe) -> std::string
{
    Writer out;
    out.m_Bytes += static_cast<char>(probe.m_Kind);
    out.Text(probe.m_Path);
    out.Text(probe.m_Other);
    out.Text(probe.m_Result);
    return std::move(out.m_Bytes);
}
auto WriteIndex(Writer& out, const WorkspaceIndex& index) -> bool
{
    out.Number(index.m_Files.size());
    for (const auto& file : index.m_Files)
    {
        out.Text(file.m_Path);
    }
    out.Number(index.m_Symbols.size());
    for (const auto& symbol : index.m_Symbols)
    {
        if (out.Full())
        {
            return false;
        }
        out.Text(symbol.m_Name);
        out.Text(symbol.m_Container);
        out.Number(static_cast<size_t>(symbol.m_Kind));
        out.Number(symbol.m_File);
        out.Range(symbol.m_Span);
        out.Text(symbol.m_Module);
        out.Number(symbol.m_PublicSymbol);
        out.Number(symbol.m_PackageEntry);
        out.Range(symbol.m_Extent);
    }
    // Declaration identities repeat long absolute paths for every name.
    // Intern the prefix within this root. Preserve the exact span suffix.
    std::unordered_map<std::string_view, size_t> paths;
    out.Number(index.m_References.size());
    for (const auto& [k_Identity, k_Sites] : index.m_References)
    {
        const auto k_Split = k_Identity.rfind('#');
        if (k_Split == std::string::npos)
        {
            return false;
        }
        const std::string_view k_Key(k_Identity);
        const auto [k_At, k_New] = paths.try_emplace(k_Key.substr(0, k_Split), paths.size());
        out.Number(k_At->second);
        if (k_New)
        {
            out.Text(k_At->first);
        }
        out.Text(k_Key.substr(k_Split));
        out.Number(k_Sites.size());
        for (const auto& site : k_Sites)
        {
            if (out.Full())
            {
                return false;
            }
            out.Number(site.m_File);
            out.Range(site.m_Span);
            out.Number(site.m_Declaration);
        }
    }
    return !out.Full();
}
auto ReadIndex(Reader& in, WorkspaceIndex& index) -> bool
{
    for (auto n = in.Number(); n > 0; --n)
    {
        WorkspaceIndex::Symbol symbol;
        symbol.m_Name = in.Text();
        symbol.m_Container = in.Text();
        symbol.m_Kind = static_cast<int>(in.Number());
        symbol.m_File = in.Number();
        symbol.m_Span = in.Range();
        symbol.m_Module = in.Text();
        symbol.m_PublicSymbol = in.Number() != 0;
        symbol.m_PackageEntry = in.Number() != 0;
        symbol.m_Extent = in.Range();
        if (!in.Valid(index, symbol.m_File, symbol.m_Span) || !in.Valid(index, symbol.m_File, symbol.m_Extent) ||
            Cancelled())
        {
            return false;
        }
        index.m_Symbols.push_back(std::move(symbol));
    }
    std::vector<std::string> paths;
    for (auto n = in.Number(); n > 0; --n)
    {
        const auto k_Id = in.Number();
        if (k_Id == paths.size())
        {
            paths.push_back(in.Text());
        }
        if (!in.m_Ok || k_Id >= paths.size())
        {
            return false;
        }
        auto& sites = index.m_References[paths[k_Id] + in.Text()];
        if (!in.m_Ok || Cancelled())
        {
            return false;
        }
        for (auto count = in.Number(); count > 0; --count)
        {
            const WorkspaceIndex::Site k_Site{in.Number(), in.Range(), in.Number() != 0};
            if (!in.Valid(index, k_Site.m_File, k_Site.m_Span) || Cancelled())
            {
                return false;
            }
            sites.push_back(k_Site);
        }
    }
    return in.m_Ok && in.m_Left.empty();
}
} // namespace
void WorkspaceCache::EndBuild()
{
    m_Validated.clear();
    m_Inputs.clear();
    m_Storage.Trim();
}

void WorkspaceCache::Remember(const std::string& slot, Record record)
{
    // Do not flush all earlier roots when a workspace exceeds the budget.
    // Prefer live edits over records which already have a disk copy.
    if (const auto k_Old = m_Records.find(slot); k_Old != m_Records.end())
    {
        m_Bytes -= k_Old->second.m_Bytes.size();
        m_Records.erase(k_Old);
    }
    const size_t k_Size = record.m_Bytes.size();
    if (!record.m_Unsaved.empty())
    {
        for (auto at = m_Records.begin(); at != m_Records.end() && m_Bytes + k_Size > k_MemoryBudget;)
        {
            if (at->second.m_Unsaved.empty())
            {
                m_Bytes -= at->second.m_Bytes.size();
                at = m_Records.erase(at);
            }
            else
            {
                ++at;
            }
        }
    }
    if (m_Bytes + k_Size <= k_MemoryBudget)
    {
        m_Bytes += k_Size;
        m_Records.emplace(slot, std::move(record));
    }
}

auto WorkspaceCache::Restore(const WorkspaceRoot& root, const WorkspaceJob& job, WorkspaceIndex& index) -> bool
{
    const auto k_Slot = Slot(root);
    const auto k_Context = Context(root, job);
    const std::string k_Empty;
    const WorkspaceEntry k_Sources(*job.m_Overlays, PathKey(root.m_Path / std::string(k_WorkspaceEntryName)), k_Empty);
    const auto k_Try = [&](std::string_view bytes)
    {
        if (!bytes.starts_with(k_Context))
        {
            return false;
        }
        WorkspaceIndex candidate;
        if (!Decode(bytes.substr(k_Context.size()), job, k_Sources, candidate))
        {
            return false;
        }
        index = std::move(candidate);
        index.m_Programs = 1;
        return true;
    };
    const auto k_Known = m_Records.find(k_Slot);
    if (k_Known != m_Records.end() && k_Try(k_Known->second.m_Bytes))
    {
        // didSave can leave every semantic input unchanged. Promote the
        // memory-only record only after verifying the formerly dirty bytes.
        auto& record = k_Known->second;
        const auto k_Saved = [&](const std::string& path)
        {
            const auto k_At = m_Inputs.find(path);
            if (k_At == m_Inputs.end() || Cancelled())
            {
                return false;
            }
            const auto k_Read = ReadBounded(Fs::path(path), SourceSizeLimit());
            return k_Read.m_Status == BoundedRead::Status::Ok && k_Read.m_Text == *k_At->second.m_Text;
        };
        if (!record.m_Unsaved.empty() && std::all_of(record.m_Unsaved.begin(), record.m_Unsaved.end(), k_Saved) &&
            m_Storage.Write(k_Slot, record.m_Bytes))
        {
            record.m_Unsaved.clear();
            ++index.m_Writes;
        }
        ++index.m_MemoryHits;
        return true;
    }
    if (Cancelled())
    {
        return false;
    }
    auto saved = m_Storage.Read(k_Slot);
    if (saved && (k_Known == m_Records.end() || k_Known->second.m_Bytes != *saved) && k_Try(*saved))
    {
        ++index.m_DiskHits;
        Remember(k_Slot, {std::move(*saved), {}});
        return true;
    }
    return false;
}

void WorkspaceCache::Save(const WorkspaceRoot& root, const WorkspaceJob& job, const Program& program,
                          WorkspaceIndex& index)
{
    Writer out{Context(root, job)};
    std::vector<std::string> unsaved;
    // Hash the actual loader inputs, including imports outside the folders.
    // Never store source text. A buffer differing from disk is memory-only.
    out.Number(program.m_Units.size() - 1);
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        const auto& unit = *program.m_Units[i];
        const auto& source = *unit.m_Source;
        if (out.Full())
        {
            return;
        }
        if (!job.m_Overlays->m_Texts.empty() && job.m_Overlays->Text(Fs::path(source.m_Path)))
        {
            const auto k_Read = ReadBounded(Fs::path(source.m_Path), SourceSizeLimit());
            if (k_Read.m_Status != BoundedRead::Status::Ok || k_Read.m_Text != source.m_Text)
            {
                unsaved.push_back(source.m_Path);
            }
        }
        out.Text(source.m_Path);
        out.Text(HashHex(source.m_Text));
        out.Number(unit.m_Embedded.size());
        for (const auto& embed : unit.m_Embedded)
        {
            out.Text(embed.m_Path);
            out.Text(HashHex(embed.m_Bytes));
        }
    }
    std::unordered_set<std::string> probes;
    size_t probeBytes = 0;
    for (const auto& probe : program.m_InputsLog)
    {
        if (Cancelled())
        {
            return;
        }
        const auto [k_At, k_New] = probes.insert(ProbeRecord(probe));
        if (k_New)
        {
            probeBytes += k_At->size();
            if (probeBytes > IndexStorage::k_MaxRecord)
            {
                return;
            }
        }
    }
    out.Number(probes.size());
    for (const auto& probe : probes)
    {
        if (out.Full())
        {
            return;
        }
        out.Text(probe);
    }
    if (!WriteIndex(out, index))
    {
        return;
    }
    const auto k_Slot = Slot(root);
    if (unsaved.empty() && m_Storage.Write(k_Slot, out.m_Bytes))
    {
        ++index.m_Writes;
    }
    Remember(k_Slot, {std::move(out.m_Bytes), std::move(unsaved)});
}

auto WorkspaceCache::Decode(std::string_view bytes, const WorkspaceJob& job, const WorkspaceEntry& sources,
                            WorkspaceIndex& index) -> bool
{
    Reader in{bytes};
    for (auto n = in.Number(); n > 0; --n)
    {
        const auto k_Path = in.Text();
        const auto k_Digest = in.Text();
        if (!in.m_Ok || Cancelled())
        {
            return false;
        }
        auto& input = m_Inputs[k_Path];
        if (!input.m_Text)
        {
            const Fs::path k_File(k_Path);
            input.m_Key = PathKey(k_File);
            const auto k_Open = job.m_Overlays->m_Texts.find(input.m_Key);
            if (k_Open != job.m_Overlays->m_Texts.end())
            {
                input.m_Text = k_Open->second;
            }
            else
            {
                auto read = ReadBounded(k_File, SourceSizeLimit());
                if (read.m_Status != BoundedRead::Status::Ok)
                {
                    return false;
                }
                input.m_Text = std::make_shared<const std::string>(std::move(read.m_Text));
            }
            input.m_Digest = HashHex(*input.m_Text);
        }
        if (input.m_Digest != k_Digest)
        {
            return false;
        }
        for (auto count = in.Number(); count > 0; --count)
        {
            const auto k_Embed = in.Text();
            const auto k_Hash = in.Text();
            if (!in.m_Ok || Cancelled())
            {
                return false;
            }
            const auto k_Read = ReadBounded(Fs::path(k_Embed), EmbedSizeLimit());
            if (k_Read.m_Status != BoundedRead::Status::Ok || HashHex(k_Read.m_Text) != k_Hash)
            {
                return false;
            }
        }
    }
    // Replay negative as well as positive observations. A new local file can
    // change import resolution even when every previously loaded byte matches.
    for (auto n = in.Number(); n > 0; --n)
    {
        auto record = in.Text();
        if (!in.m_Ok || record.empty() || Cancelled())
        {
            return false;
        }
        if (m_Validated.contains(record))
        {
            continue;
        }
        Reader fields{std::string_view(record).substr(1)};
        const InputProbe k_Probe{static_cast<InputProbe::Kind>(record.front()), fields.Text(), fields.Text(),
                                 fields.Text()};
        if (!fields.m_Ok || !fields.m_Left.empty() || EditorProbeAnswer(k_Probe, sources) != k_Probe.m_Result)
        {
            return false;
        }
        m_Validated.insert(std::move(record));
    }
    for (auto n = in.Number(); n > 0; --n)
    {
        auto path = in.Text();
        const auto k_Input = m_Inputs.find(path);
        if (!in.m_Ok || k_Input == m_Inputs.end() || !k_Input->second.m_Text || Cancelled())
        {
            return false;
        }
        index.m_Files.push_back({std::move(path), k_Input->second.m_Key, k_Input->second.m_Text});
    }
    return ReadIndex(in, index);
}
} // namespace Agni::Lsp
