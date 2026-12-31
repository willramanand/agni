// textDocument/completion (history.md#editor-tooling-r3 R3b.6, D207, D208,
// D232): the text is re-analyzed with the probe identifier at the cursor; the
// checker records what it knew where that lookup failed (CompletionProbe) and
// the candidates are read from the checked Program.
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/CompletionInternal.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "sema/NameLookup.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;

auto Server::Completion(Document& document, const Json& params) -> Json
{
    const auto& text = document.m_Text;
    const LineIndex k_Lines(text);
    const auto k_Offset = k_Lines.Offset(params.Get("position"), m_Utf8);
    auto empty = Json::Object().Set("isIncomplete", Json::Boolean(false)).Set("items", Json::Array());
    if (!k_Offset)
    {
        return empty;
    }
    const auto k_Lexical = Scan(text, *k_Offset);
    if (k_Lexical.m_Hidden)
    {
        return empty; // inside a comment or a text literal
    }
    size_t start = *k_Offset;
    while (start > 0 && IdentifierChar(text[start - 1]))
    {
        --start;
    }
    size_t end = *k_Offset;
    while (end < text.size() && IdentifierChar(text[end]))
    {
        ++end;
    }
    const auto k_Prefix = text.substr(start, *k_Offset - start);
    size_t after = end;
    while (after < text.size() && (text[after] == ' ' || text[after] == '\t'))
    {
        ++after;
    }
    // UA.7: `@m::` annotation slot, answered from the checked program (or
    // last-good base when the incomplete `@m::` failed parsing) without probing.
    if (const auto k_Ann = AnnotationSlot(text, start, end, k_Lexical); k_Ann)
    {
        const auto* base = Current(document);
        if (m_Interrupted)
        {
            return empty;
        }
        if ((!base || !base->m_Program || base->m_Program->m_Units.empty()) && document.m_Base &&
            document.m_Base->m_Program && !document.m_Base->m_Program->m_Units.empty())
        {
            base = document.m_Base.get();
        }
        if ((!base || !base->m_Program || base->m_Program->m_Units.empty()) && document.m_ProbeBase &&
            document.m_ProbeBase->m_Program && !document.m_ProbeBase->m_Program->m_Units.empty())
        {
            base = document.m_ProbeBase.get();
        }
        if (!base || !base->m_Program || base->m_Program->m_Units.empty())
        {
            return empty;
        }
        auto items = Json::Array();
        for (const auto& candidate :
             AnnotationCandidates(*base->m_Program, *base->m_Program->m_Units.front(), k_Ann->first, k_Ann->second))
        {
            auto item = Json::Object()
                            .Set("label", Json::String(candidate.m_Label))
                            .Set("kind", Json::Number(candidate.m_Kind))
                            .Set("sortText",
                                 Json::String(std::string(1, static_cast<char>(candidate.m_Group)) + candidate.m_Label))
                            .Set("detail", Json::String(candidate.m_Detail));
            if (!candidate.m_Documentation.empty())
            {
                item.Set("documentation", Json::Object()
                                              .Set("kind", Json::String("markdown"))
                                              .Set("value", Json::String(candidate.m_Documentation)));
            }
            items.Push(std::move(item));
        }
        return Json::Object().Set("isIncomplete", Json::Boolean(false)).Set("items", std::move(items));
    }
    // IS1 C3: a conformance list / statement interface or `fn S.` method name,
    // answered from the current analysis (no probe: the slot is item-level text
    // the checker skips).
    std::string slotOwner;
    if (const auto k_Slot =
            k_Lexical.m_Open.empty() ? FindConformanceSlot(text, start, &slotOwner) : ConformanceSlot::None;
        k_Slot != ConformanceSlot::None)
    {
        auto* base = Current(document);
        if (!base || !base->m_Program || base->m_Program->m_Units.empty())
        {
            return empty;
        }
        auto items = Json::Array();
        for (const auto& candidate : ConformanceCandidates(*base, k_Slot, slotOwner))
        {
            items.Push(Json::Object()
                           .Set("label", Json::String(candidate.m_Label))
                           .Set("kind", Json::Number(candidate.m_Kind))
                           .Set("sortText",
                                Json::String(std::string(1, static_cast<char>(candidate.m_Group)) + candidate.m_Label))
                           .Set("detail", Json::String(candidate.m_Detail)));
        }
        return Json::Object().Set("isIncomplete", Json::Boolean(false)).Set("items", std::move(items));
    }
    // Probe analyses (D207): a text that already spells the probe gets scope
    // completion only.
    std::shared_ptr<Analysis> analyzed;
    // D339: the module declaration's name offers top-level keywords only (probe
    // kind None), which the current analysis answers as well; no probe, and the
    // probe base stays this module's.
    const bool k_HasCurrent = Current(document) != nullptr;
    if (m_Interrupted)
    {
        return empty;
    }
    // A checked, resolved module-qualified function call already identifies
    // the precise module the completion probe would choose. Keep the probe
    // for incomplete syntax, types, methods and ambiguous qualifiers.
    std::string module;
    if (k_HasCurrent && document.m_Analysis->m_Complete && !document.m_Analysis->m_SyntaxFailed &&
        document.m_Analysis->m_Program && !document.m_Analysis->m_Program->m_Units.empty() && start >= 3 &&
        text.compare(start - 2, 2, "::") == 0 && after < text.size() && text[after] == '(')
    {
        size_t first = start - 2;
        while (first && IdentifierChar(text[first - 1]))
        {
            --first;
        }
        const auto k_Before = SkipBlankBack(text, first);
        const auto k_Ref = ResolveAt(*document.m_Analysis, start);
        if (first < start - 2 && (!k_Before || (text[k_Before - 1] != ':' && text[k_Before - 1] != '.')) && k_Ref &&
            k_Ref->m_Kind == SymbolReference::Kind::Function && k_Ref->m_Span.m_Start == start &&
            k_Ref->m_Span.m_End == end)
        {
            const auto& program = *document.m_Analysis->m_Program;
            const auto& root = *program.m_Units.front();
            const auto* owner = ExactUnit(program, root, text.substr(first, start - 2 - first));
            if (owner && owner != &root)
            {
                module = owner->m_Module.m_Name;
            }
        }
    }
    if (!module.empty() || (k_HasCurrent && ModuleNameSlot(text, start)))
    {
        analyzed = document.m_Analysis;
    }
    else if (text.find(k_ProbeIdentifier) == std::string::npos)
    {
        // Each probe text with its probe identifier's offset (the recheck's focus,
        // D270): every in-place variant spells it at `start`.
        std::vector<std::pair<std::string, size_t>> texts;
        if (const auto k_Qualifier = TypeSlot(text, start))
        {
            if (auto slot = SlotProbeText(text, start, *k_Qualifier))
            {
                texts.push_back(std::move(*slot));
            }
        }
        for (auto& candidate : ProbeTexts(text, start, end, k_Lexical))
        {
            texts.emplace_back(std::move(candidate), start);
        }
        // Close an unclosed block body (and any inner calls/indexes inside it)
        // nested inside an enclosing call/index argument (e.g.
        // `apply(item, x => { x.` or `apply(item, x => { helper(x.`).
        if (const auto& open = k_Lexical.m_Open; open.size() >= 3)
        {
            const auto k_Outermost = std::find(open.begin(), open.end(), '{');
            if (k_Outermost != open.end())
            {
                const auto k_OutermostIdx = static_cast<size_t>(k_Outermost - open.begin());
                size_t innerBrace = open.size();
                for (size_t i = open.size(); i > k_OutermostIdx + 1; --i)
                {
                    if (open[i - 1] == '{')
                    {
                        innerBrace = i - 1;
                        break;
                    }
                }
                if (innerBrace < open.size())
                {
                    size_t closeFrom = open.size();
                    for (size_t i = innerBrace; i > k_OutermostIdx + 1; --i)
                    {
                        if (open[i - 1] == '(' || open[i - 1] == '[')
                        {
                            closeFrom = i - 1;
                        }
                    }
                    if (closeFrom < open.size())
                    {
                        std::string closers;
                        for (size_t i = open.size(); i > innerBrace + 1; --i)
                        {
                            closers += open[i - 1] == '(' ? ')' : ']';
                        }
                        closers += ';';
                        for (size_t i = innerBrace + 1; i > closeFrom; --i)
                        {
                            closers += open[i - 1] == '{' ? '}' : open[i - 1] == '(' ? ')' : ']';
                        }
                        closers += ';';
                        auto candidate =
                            text.substr(0, start) + std::string(k_ProbeIdentifier) + closers + text.substr(end);
                        const bool k_Dup = std::any_of(texts.begin(), texts.end(),
                                                       [&](const auto& entry)
                                                       {
                                                           return entry.first == candidate;
                                                       });
                        if (!k_Dup)
                        {
                            texts.emplace_back(std::move(candidate), start);
                        }
                    }
                }
            }
        }
        for (auto& [candidate, focus] : texts)
        {
            // D256: an earlier miss is let go so this probe may recheck its program;
            // kept only if this probe did not consume it. A base the recheck rejected
            // after committing keeps a half-rechecked program.
            const bool k_Offered = analyzed && analyzed->m_Reusable;
            const std::weak_ptr<Analysis> k_Miss = std::exchange(analyzed, nullptr);
            auto result = Probe(document, std::move(candidate), focus); // on the worker (D212)
            if (m_Interrupted)
            {
                return {};
            }
            if (auto kept = k_Miss.lock(); kept && kept->m_Program && (kept->m_Reusable || !k_Offered))
            {
                analyzed = std::move(kept);
            }
            if (!result)
            {
                continue; // failed (logged)
            }
            const bool k_Hit = result->m_Index.m_Probe.m_Kind != CompletionProbe::Kind::None;
            if (!analyzed || k_Hit)
            {
                analyzed = std::move(result);
            }
            if (k_Hit)
            {
                ++m_Stats.m_ProbeHits;
                break;
            }
        }
    }
    if (!analyzed || !analyzed->m_Program || analyzed->m_Program->m_Units.empty() || !analyzed->m_Program->m_Structures)
    {
        analyzed = Current(document) ? document.m_Analysis : nullptr;
        if (m_Interrupted)
        {
            return empty;
        }
    }
    // D237: details are spelled by the chosen analysis's own plan; a probe
    // analysis may be the only one (analysis is deferred to idle, and refuse()
    // drops it).
    const PackageSpellingScope k_Spelling(analyzed ? analyzed->m_Spellings : nullptr);
    std::vector<Candidate> candidates;
    const auto k_AutoImports = [&](const Analysis& chosen, bool typesOnly)
    {
        const auto k_Index = CurrentWorkspace();
        if (m_Interrupted || !k_Index)
        {
            return;
        }
        const auto& rootModule = chosen.m_Program->m_Units.front()->m_Module.m_Name;
        // Import lines go into the document's own text: its current analysis's
        // imports, else the probe's when they all end before the cursor (a probe
        // text differs only after it).
        const auto* base = Current(document);
        if (m_Interrupted)
        {
            return;
        }
        const auto& imports = base ? base->m_Imports : chosen.m_Imports;
        for (const auto& [k_Path, k_Where] : imports)
        {
            (void)k_Path;
            if (!base && k_Where.m_End > start)
            {
                return;
            }
        }
        const auto k_Place = FindImportInsertion(text, imports);
        // Group::Modules the document already imports whole -> the name each one binds
        // (its alias, else its last path segment): a symbol there is offered
        // qualified, no import edit.
        std::map<std::string, std::string> bound;
        // A symbol import (`import m::f;`) binds a symbol, not a module: never a
        // qualifier.
        const auto k_NamesSymbol = [&](const std::string& path, size_t last)
        {
            const auto k_Owner = path.substr(0, last);
            const auto k_Name = path.substr(last + 2);
            return std::any_of(k_Index->m_Symbols.begin(), k_Index->m_Symbols.end(),
                               [&](const auto& s)
                               {
                                   return s.m_Name == k_Name &&
                                          ImportModulePath(s.m_Module, s.m_PackageEntry) == k_Owner;
                               });
        };
        for (const auto& [k_Path, k_Where] : imports)
        {
            const auto k_Last = k_Path.rfind("::");
            if (k_Last != std::string::npos && k_NamesSymbol(k_Path, k_Last))
            {
                continue;
            }
            std::string name = k_Last == std::string::npos ? k_Path : k_Path.substr(k_Last + 2);
            if (k_Where.m_Start <= k_Where.m_End && k_Where.m_End <= text.size())
            {
                const auto k_Line = std::string_view(text).substr(k_Where.m_Start, k_Where.m_End - k_Where.m_Start);
                if (const auto k_As = k_Line.rfind(" as "); k_As != std::string_view::npos)
                {
                    auto alias = k_Line.substr(k_As + 4);
                    while (!alias.empty() && !IdentifierChar(alias.back()))
                    {
                        alias.remove_suffix(1);
                    }
                    while (!alias.empty() && !IdentifierChar(alias.front()))
                    {
                        alias.remove_prefix(1);
                    }
                    if (!alias.empty())
                    {
                        name = std::string(alias);
                    }
                }
            }
            bound.emplace(k_Path, std::move(name));
        }
        std::set<std::string> labels;
        for (const auto& candidate : candidates)
        {
            labels.insert(candidate.m_Label);
        }
        std::set<std::string> offered; // import paths
        size_t added = 0;
        for (const auto& symbol : k_Index->m_Symbols)
        {
            if (added >= k_MaxAutoImportItems)
            {
                break;
            }
            if (!symbol.m_PublicSymbol || symbol.m_Module.empty() || symbol.m_Module == rootModule ||
                labels.contains(symbol.m_Name) || !StartsWithFolded(symbol.m_Name, k_Prefix))
            {
                continue;
            }
            int kind = 0;
            switch (symbol.m_Kind)
            { // LSP SymbolKind -> CompletionItemKind
            case 12:
                kind = static_cast<int>(ItemKind::FunctionItem);
                break;
            case 23:
                kind = static_cast<int>(ItemKind::StructItem);
                break;
            case 10:
                kind = static_cast<int>(ItemKind::EnumItem);
                break;
            case 14:
                kind = static_cast<int>(ItemKind::ConstantItem);
                break;
            case 26:
                kind = static_cast<int>(ItemKind::TypeItem);
                break;
            default:
                continue;
            }
            if (typesOnly && kind != static_cast<int>(ItemKind::StructItem) &&
                kind != static_cast<int>(ItemKind::EnumItem) && kind != static_cast<int>(ItemKind::TypeItem))
            {
                continue;
            }
            const auto k_Module = ImportModulePath(symbol.m_Module, symbol.m_PackageEntry);
            if (!k_Module)
            {
                continue;
            }
            const auto k_Path = *k_Module + "::" + symbol.m_Name;
            if (!offered.insert(k_Path).second)
            {
                continue;
            }
            Candidate candidate{symbol.m_Name, kind, Group::AutoImports, "import " + k_Path, {}, {}, {}, 0, {}};
            if (const auto k_Whole = bound.find(*k_Module); k_Whole != bound.end())
            {
                candidate.m_Insert = k_Whole->second + "::" + symbol.m_Name;
                candidate.m_Detail = candidate.m_Insert;
            }
            else
            {
                candidate.m_ImportLine = k_Place.Line("import " + k_Path + ';');
                candidate.m_ImportAt = k_Place.m_At;
            }
            candidates.push_back(std::move(candidate));
            ++added;
        }
    };
    if (analyzed && analyzed->m_Program && !analyzed->m_Program->m_Units.empty() && analyzed->m_Program->m_Structures)
    {
        CompletionProbe effectiveProbe = analyzed->m_Index.m_Probe;
        if (!module.empty())
        {
            effectiveProbe.m_Kind = CompletionProbe::Kind::Module;
            effectiveProbe.m_Module = std::move(module);
        }
        // Edition 3 (§5.3, §8.2): leading `.` contextual factory fallback when the
        // checker did not emit a Variant probe (e.g., expected type is a struct).
        if (analyzed->m_LanguageMode == LanguageMode::Beta2026 &&
            effectiveProbe.m_Kind != CompletionProbe::Kind::Variant &&
            effectiveProbe.m_Kind != CompletionProbe::Kind::Member &&
            effectiveProbe.m_Kind != CompletionProbe::Kind::TypeMember)
        {
            const size_t k_Before = SkipBlankBack(text, start);
            const bool k_LeadingDot = k_Before > 0 && text[k_Before - 1] == '.' &&
                                      (k_Before == 1 || (!IdentifierChar(text[k_Before - 2]) &&
                                                         text[k_Before - 2] != ')' && text[k_Before - 2] != ']' &&
                                                         text[k_Before - 2] != '}' && text[k_Before - 2] != '.'));
            if (k_LeadingDot)
            {
                const auto& program = *analyzed->m_Program;
                const auto& root = *program.m_Units.front();
                const auto k_ResolveKey = [&](const std::string& raw) -> std::string
                {
                    if (raw.empty())
                    {
                        return {};
                    }
                    const auto k_Dot = raw.rfind('.');
                    std::string localKey = k_Dot == std::string::npos ? root.m_Module.m_Name + '.' + raw : raw;
                    if (program.m_Structures->contains(localKey) ||
                        (program.m_Enumerations && program.m_Enumerations->contains(localKey)))
                    {
                        return localKey;
                    }
                    if (k_Dot == std::string::npos)
                    {
                        if (const auto k_Sym = root.m_ImportedSymbols.find(raw); k_Sym != root.m_ImportedSymbols.end())
                        {
                            const auto& target = *program.m_Units.at(k_Sym->second.m_Unit);
                            const std::string k_SymKey = target.m_Module.m_Name + '.' + k_Sym->second.m_Name;
                            if (program.m_Structures->contains(k_SymKey) ||
                                (program.m_Enumerations && program.m_Enumerations->contains(k_SymKey)))
                            {
                                return k_SymKey;
                            }
                        }
                    }
                    else
                    {
                        const std::string k_Mod = raw.substr(0, k_Dot);
                        const std::string k_Name = raw.substr(k_Dot + 1);
                        if (const auto k_Imp = root.m_Imports.find(k_Mod); k_Imp != root.m_Imports.end())
                        {
                            const auto& target = *program.m_Units.at(k_Imp->second);
                            const std::string k_ModKey = target.m_Module.m_Name + '.' + k_Name;
                            if (program.m_Structures->contains(k_ModKey) ||
                                (program.m_Enumerations && program.m_Enumerations->contains(k_ModKey)))
                            {
                                return k_ModKey;
                            }
                        }
                    }
                    return {};
                };
                std::string expectedKey;
                // Case 1: `let/var/const x: Type = .|`
                const size_t k_Eq = SkipBlankBack(text, k_Before - 1);
                if (k_Eq > 0 && text[k_Eq - 1] == '=' && (k_Eq == 1 || text[k_Eq - 2] != '='))
                {
                    const size_t k_Stmt = text.find_last_of(";{}", k_Eq - 1);
                    const size_t k_LineStart = k_Stmt == std::string::npos ? 0 : k_Stmt + 1;
                    size_t colon = std::string::npos;
                    for (size_t pos = k_Eq; pos > k_LineStart; --pos)
                    {
                        const size_t k_Idx = pos - 1;
                        if (text[k_Idx] != ':')
                        {
                            continue;
                        }
                        if (k_Idx > k_LineStart && text[k_Idx - 1] == ':')
                        {
                            --pos; // skip `::` pair
                            continue;
                        }
                        colon = k_Idx;
                        break;
                    }
                    if (colon != std::string::npos)
                    {
                        std::string typeText = text.substr(colon + 1, k_Eq - 1 - (colon + 1));
                        const auto k_First = typeText.find_first_not_of(" \t\r\n");
                        const auto k_Last = typeText.find_last_not_of(" \t\r\n");
                        if (k_First != std::string::npos && k_Last != std::string::npos)
                        {
                            typeText = typeText.substr(k_First, k_Last - k_First + 1);
                            while (!typeText.empty() && typeText.back() == '?')
                            {
                                typeText.pop_back();
                            }
                            if ((typeText.starts_with("Result<") || typeText.starts_with("Future<") ||
                                 typeText.starts_with("Optional<")) &&
                                typeText.back() == '>')
                            {
                                const auto k_Open = typeText.find('<');
                                const auto k_Comma = typeText.find(',', k_Open + 1);
                                const auto k_End = k_Comma == std::string::npos ? typeText.size() - 1 : k_Comma;
                                typeText = typeText.substr(k_Open + 1, k_End - k_Open - 1);
                                const auto k_Tf = typeText.find_first_not_of(" \t\r\n");
                                const auto k_Tl = typeText.find_last_not_of(" \t\r\n");
                                typeText =
                                    k_Tf == std::string::npos ? std::string() : typeText.substr(k_Tf, k_Tl - k_Tf + 1);
                            }
                            std::string normalized;
                            for (size_t idx = 0; idx < typeText.size(); ++idx)
                            {
                                if (typeText.compare(idx, 2, "::") == 0)
                                {
                                    normalized += '.';
                                    ++idx;
                                }
                                else if (typeText[idx] == '<')
                                {
                                    break;
                                }
                                else if (IdentifierChar(typeText[idx]) || typeText[idx] == '.')
                                {
                                    normalized += typeText[idx];
                                }
                            }
                            expectedKey = k_ResolveKey(normalized);
                        }
                    }
                }
                // Case 2: `return .|` inside enclosing function.
                if (expectedKey.empty() && WordBefore(text, k_Before - 1).first == "return")
                {
                    for (const auto& fn : root.m_Module.m_Functions)
                    {
                        if (fn.m_Span.m_Start <= start && start <= fn.m_Span.m_End)
                        {
                            const Type* ret = &fn.m_Result;
                            for (int d = 0; d < 8 && ret; ++d)
                            {
                                if (ret->m_Element &&
                                    (ret->m_Form == Type::Form::Result || ret->m_Form == Type::Form::Optional ||
                                     ret->m_Name.Str() == "Future" || ret->m_Name.Str().ends_with(".Future")))
                                {
                                    ret = ret->m_Element.get();
                                }
                                else
                                {
                                    break;
                                }
                            }
                            if (ret && !ret->m_Name.Empty())
                            {
                                expectedKey = k_ResolveKey(ret->m_Name.Str());
                            }
                            break;
                        }
                    }
                }
                if (!expectedKey.empty())
                {
                    effectiveProbe.m_Kind = CompletionProbe::Kind::Variant;
                    effectiveProbe.m_Type = std::move(expectedKey);
                }
            }
        }
        const auto& probe = effectiveProbe;
        candidates = CollectCandidates(*analyzed->m_Program, probe, m_Snippets,
                                       after >= text.size() || text[after] != '(', k_Lexical.m_Open.empty());
        // Auto-import (R3c.6, D254): pub top-level workspace symbols of other
        // modules that the scope does not already offer, each adding its `import`
        // line. Unqualified scope and type slots only, once a prefix is typed.
        const bool k_TypesOnly = probe.m_Kind == CompletionProbe::Kind::Type && probe.m_Module.empty();
        if ((probe.m_Kind == CompletionProbe::Kind::Scope || k_TypesOnly) && !k_Prefix.empty())
        {
            k_AutoImports(*analyzed, k_TypesOnly);
            if (m_Interrupted)
            {
                return empty;
            }
        }
    }
    // Response cap: past max_completion_items, the prefix narrows first, then the
    // list is cut and marked incomplete so the client asks again as the user
    // types.
    bool incomplete = false;
    if (candidates.size() > k_MaxCompletionItems)
    {
        incomplete = true;
        std::stable_partition(candidates.begin(), candidates.end(),
                              [&](const Candidate& item)
                              {
                                  return StartsWithFolded(item.m_Label, k_Prefix);
                              });
        candidates.resize(k_MaxCompletionItems);
        ++m_Stats.m_TruncatedResponses;
    }
    auto items = Json::Array();
    const LineIndex k_EditLines(text);
    for (auto& candidate : candidates)
    {
        auto item = Json::Object()
                        .Set("label", Json::String(candidate.m_Label))
                        .Set("kind", Json::Number(candidate.m_Kind))
                        .Set("sortText",
                             Json::String(std::string(1, static_cast<char>(candidate.m_Group)) + candidate.m_Label));
        if (!candidate.m_Detail.empty())
        {
            item.Set("detail", Json::String(std::move(candidate.m_Detail)));
        }
        if (!candidate.m_Documentation.empty())
        {
            item.Set("documentation", Json::Object()
                                          .Set("kind", Json::String("markdown"))
                                          .Set("value", Json::String(candidate.m_Documentation)));
        }
        if (!candidate.m_Snippet.empty())
        {
            item.Set("insertText", Json::String(std::move(candidate.m_Snippet)));
            item.Set("insertTextFormat", Json::Number(2));
        }
        else if (!candidate.m_Insert.empty())
        {
            item.Set("filterText", Json::String(candidate.m_Label));
            item.Set("insertText", Json::String(std::move(candidate.m_Insert)));
        }
        if (!candidate.m_ImportLine.empty())
        {
            const Span k_At{candidate.m_ImportAt, candidate.m_ImportAt};
            item.Set("additionalTextEdits",
                     Json::Array().Push(Json::Object()
                                            .Set("range", k_EditLines.Range(k_At, m_Utf8))
                                            .Set("newText", Json::String(std::move(candidate.m_ImportLine)))));
        }
        items.Push(std::move(item));
    }
    return Json::Object().Set("isIncomplete", Json::Boolean(incomplete)).Set("items", std::move(items));
}

} // namespace Agni::Lsp
