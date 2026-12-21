// UTF-8 offsets, generated aliases, UIX scoping and consumer-only refresh.
#include "DiagnosticRender.hpp"
#include "integrations/veyl/SymbolIndex.hpp"
#include "protocol/Json.hpp"
#include "platform/Files.hpp"
#include "package/PackageGraph.hpp"

#include <cstdio>
#include <cstdlib>
#include <set>
#include <system_error>

namespace
{
namespace Fs = std::filesystem;
using namespace Agni;
using Agni::Protocol::Json;

[[noreturn]]
void Fail(const std::string& message)
{
    std::fprintf(stderr, "Veyl symbol index: %s\n", message.c_str());
    std::fflush(stderr);
    std::_Exit(1);
}

void Expect(bool condition, const std::string& message)
{
    if (!condition)
    {
        Fail(message);
    }
}

auto CanonicalPath(const Fs::path& path) -> Fs::path
{
    std::error_code ec;
    const auto k_Canonical = Fs::canonical(path, ec);
    Expect(!ec, ec.message());
    return k_Canonical;
}

auto Symbol(const Json& report, const std::string& key) -> const Json&
{
    for (const auto& item : report.Get("symbols")->Items())
    {
        if (item.StringAt("qualified") && *item.StringAt("qualified") == key)
        {
            return item;
        }
    }
    Fail("missing symbol " + key);
}

auto RequireInteger(const Json& object, const char* key) -> size_t
{
    const auto k_Value = object.IntegerAt(key);
    if (!k_Value.has_value())
    {
        Fail(std::string("missing integer ") + key);
    }
    return static_cast<size_t>(*k_Value);
}

auto Offsets(const Json& item, const Fs::path& path) -> std::set<size_t>
{
    std::set<size_t> result;
    const auto k_Canonical = CanonicalPath(path).string();
    for (const auto& ref : item.Get("uses")->Items())
    {
        if (*ref.StringAt("file") == k_Canonical)
        {
            result.insert(RequireInteger(ref, "start"));
        }
    }
    return result;
}

void Run(const Fs::path& root)
{
    std::error_code ec;
    Project::Package owner;
    owner.m_Root = Fs::absolute(root, ec);
    Expect(!ec, ec.message());
    owner.m_SourceRoot = owner.m_Root / "src";
    owner.m_Entry = owner.m_SourceRoot / "main.agni";
    const auto k_Revision = owner.m_Root / "revision";
    const auto k_Src = owner.m_Root / "generated";
    const auto k_Input = owner.m_Root / "ui/Settings.uix";
    const auto k_Native = owner.m_SourceRoot / "app/types.agni";
    const auto k_Model = k_Revision / "models/types.uix";
    const auto k_Wrapper = k_Src / "demo_settings.agni";
    const std::string k_Ui = R"(@ui 2
@component demo.Settings
@import app::types::{Mode}
@prop title: string
@state selected: i64 = 0
@state mode: Mode = Mode.light
@event changed(id: i64)
@fn choose(id: i64) {
    selected = id
    emit changed(selected)
}
<column title="selected">
    <!-- selected -->
    <button on:click={choose}>selected</button>
    <text>Don't count selected {selected}</text>
</column>
)";
    const std::string k_Consumer = R"agni(module main;
import ui::Settings;
import app::types::Mode;
fn change(view: &Settings) {
    // view.set_selected(111)
    /* view.get_selected() */
    let text = "view.set_selected(222)";
    try view.set_selected(1);
    let unrelated = Other.new();
    unrelated.set_selected(333);
    let mode = Mode.light;
}
)agni";
    const std::string k_Generated =
        "module demo_settings;\npub fn Settings.get_selected(self: &Self): i64 { return 0; }\n";
    const std::string k_NativeText = "module app::types;\npub enum Mode: i32 { light = 8, }\n";
    const std::string k_ModelText = "@ui 2\n@module app.types\n@enum Mode { light = 8 }\n";
    const auto k_Write = [](const Fs::path& path, std::string_view text)
    {
        const auto k_Wrote = TryWriteWholeFile(path, text);
        Expect(k_Wrote.has_value(), k_Wrote ? "" : k_Wrote.error());
    };
    auto read = [](const Fs::path& path)
    {
        const auto k_Content = TryReadWholeFile(path);
        Expect(k_Content.has_value(), k_Content ? "" : k_Content.error());
        return *k_Content;
    };
    k_Write(k_Input, std::string("// UTF-8: \xc3\xa9\n") + k_Ui);
    k_Write(owner.m_Entry, k_Consumer);
    k_Write(k_Wrapper, k_Generated);
    k_Write(k_Native, k_NativeText);
    k_Write(k_Model, k_ModelText);
    auto deps = Json::Array();
    for (const auto& path : {k_Input, k_Model})
    {
        deps.Push(Json::String(path.string()));
    }
    k_Write(k_Revision / "inputs.json", Json::Object().Set("inputs", std::move(deps)).Dump());
    auto metadataOutcome = Agni::Protocol::TryParseJson(R"({
        "format":2,"component":"demo.Settings",
        "slots":[{"name":"selected","kind":"state","type":"i64"},{"name":"title","kind":"prop","type":"string"}],
        "events":[{"name":"changed","args":[{"name":"id","type":"i64"}]}],
        "types":[{"name":"app.types.Mode","kind":"enum","members":[{"name":"light","tag":8}]}]
    })");
    if (!metadataOutcome.m_Value)
    {
        Fail(metadataOutcome.m_Error);
    }
    auto& metadata = *metadataOutcome.m_Value;
    const auto k_Text = read(k_Input);
    auto decls = Json::Array();
    const auto k_Declare = [&](const std::string& kind, const std::string& suffix, const std::string& name, size_t pos,
                               const std::string& unit = "demo.Settings")
    {
        auto d = Json::Object();
        d.Set("kind", Json::String(kind)).Set("name", Json::String(unit + suffix)).Set("unit", Json::String(unit));
        d.Set("start", Json::Number(static_cast<int64_t>(pos)));
        d.Set("end", Json::Number(static_cast<int64_t>(pos + name.size())));
        decls.Push(std::move(d));
    };
    k_Declare("component", "", "demo.Settings", k_Text.find("demo.Settings"));
    k_Declare("slot", ".selected", "selected", k_Text.find("selected"));
    k_Declare("slot", ".title", "title", k_Text.find("title"));
    k_Declare("event", ".changed", "changed", k_Text.find("changed"));
    k_Declare("handler", ".choose", "choose", k_Text.find("choose"));
    k_Declare("parameter", ".choose.id", "id", k_Text.find("id:", k_Text.find("choose")));
    k_Declare("enum", ".Mode", "Mode", k_ModelText.find("Mode"), "app.types");
    k_Declare("member", ".Mode.light", "light", k_ModelText.find("light"), "app.types");
    metadata.Set("source", Json::Object().Set("declarations", std::move(decls)));
    k_Write(k_Revision / "meta/demo_settings.meta.json", metadata.Dump());
    k_Write(k_Revision / "models/types.origin.json", R"({"schema":1,"declarations":[
        {"id":"app.types.Mode","file":"app/types.agni","native":"app::types::Mode","start":19,"end":52},
        {"id":"app.types.Mode.light","file":"app/types.agni","native":"app::types::Mode.light","start":40,"end":49}
    ]})");
    const auto k_Refresh = [&]()
    {
        const auto k_Indexed = Project::TryIndexSymbols(owner, "ui", k_Revision, k_Src);
        Expect(k_Indexed.has_value(), k_Indexed ? "" : k_Indexed.error());
        return *k_Indexed;
    };
    k_Refresh();
    const auto k_File = k_Revision / "symbols.json";
    const auto k_Notes = Project::TryBindingNotes(k_Revision, CanonicalPath(k_Src),
                                                  CanonicalPath(k_Wrapper).string() + ":2:20: error E0102");
    Expect(k_Notes.has_value(), k_Notes ? "" : k_Notes.error());
    Expect(k_Notes->find("Settings.uix:6:8: note: source of demo.Settings.selected") != std::string::npos,
           "missing related UIX declaration");
    const auto k_UnrelatedNotes = Project::TryBindingNotes(k_Revision, k_Src, "user.agni:2:20: error");
    Expect(k_UnrelatedNotes && k_UnrelatedNotes->empty(), "unrelated diagnostic");
    const auto k_Stamp = Fs::last_write_time(k_File, ec);
    Expect(!ec, ec.message());
    const bool k_Refreshed = k_Refresh();
    const auto k_AfterStamp = Fs::last_write_time(k_File, ec);
    Expect(!ec, ec.message());
    Expect(!k_Refreshed && k_AfterStamp == k_Stamp, "no-op rewrote index");
    const auto k_ResultOutcome = Agni::Protocol::TryParseJson(read(k_File));
    if (!k_ResultOutcome.m_Value)
    {
        Fail(k_ResultOutcome.m_Error);
    }
    const auto& result = *k_ResultOutcome.m_Value;
    Expect(result.IntegerAt("format") == 1, "index format");
    for (const auto& item : result.Get("symbols")->Items())
    {
        const auto k_Check = [&](const Json& pos)
        {
            const auto& path = *pos.StringAt("file");
            const auto k_Body = read(path);
            const auto k_Start = RequireInteger(pos, "start");
            const auto k_End = RequireInteger(pos, "end");
            Expect(k_Body.substr(k_Start, k_End - k_Start) == *item.StringAt("name"), "imprecise byte range");
            Expect(*result.Get("sha256")->StringAt(path) == Sha256Hex(k_Body), "stale digest");
        };
        k_Check(item);
        for (const auto& ref : item.Get("uses")->Items())
        {
            k_Check(ref);
        }
    }
    const auto& selected = Symbol(result, "demo.Settings.selected");
    Expect(*selected.StringAt("detail") == "state selected: i64", "slot signature");
    Expect(Offsets(selected, k_Input) ==
               std::set<size_t>{k_Text.find("selected ="), k_Text.find("selected)"), k_Text.rfind("selected")},
           "markup or string indexed");
    Expect(Offsets(selected, owner.m_Entry) == std::set<size_t>{k_Consumer.find("selected(1);")},
           "comment, string, or unrelated receiver indexed");
    Expect(Offsets(selected, k_Wrapper) == std::set<size_t>{k_Generated.find("selected")}, "missing wrapper accessor");
    Expect(Offsets(Symbol(result, "demo.Settings.title"), k_Input).empty(), "native attribute mistaken for prop");
    Expect(*Symbol(result, "demo.Settings.changed").StringAt("detail") == "event changed(id: i64)", "event signature");
    const auto& fn = Symbol(result, "demo.Settings.choose");
    Expect(*fn.StringAt("detail") == "fn choose(id: i64)" && Offsets(fn, k_Input).contains(k_Text.rfind("choose")),
           "named handler");
    Expect(Offsets(Symbol(result, "demo.Settings.choose.id"), k_Input).contains(k_Text.find("id\n")),
           "handler parameter");
    const auto& item = Symbol(result, "app.types.Mode.light");
    Expect(*item.StringAt("file") == CanonicalPath(k_Native).string(), "native declaration");
    for (const auto& path : {k_Model, owner.m_Entry, k_Input})
    {
        Expect(Offsets(item, path).size() == 1, "enum reference");
    }
    k_Write(owner.m_Entry, "// shifted\n" + k_Consumer);
    Expect(k_Refresh(), "consumer-only edit ignored");
    const auto k_NextOutcome = Agni::Protocol::TryParseJson(read(k_File));
    if (!k_NextOutcome.m_Value)
    {
        Fail(k_NextOutcome.m_Error);
    }
    const auto& next = *k_NextOutcome.m_Value;
    Expect(
        Offsets(Symbol(next, "demo.Settings.selected"), owner.m_Entry).contains(k_Consumer.find("selected(1);") + 11),
        "stale location after edit");
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    Run(argv[1]);
    return 0;
}
