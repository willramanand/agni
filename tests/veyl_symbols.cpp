// UTF-8 offsets, generated aliases, UIX scoping and consumer-only refresh.
#include "diagnostic_render.hpp"
#include "integrations/veyl/SymbolIndex.hpp"
#include "protocol/Json.hpp"
#include "platform/Files.hpp"
#include "package/PackageGraph.hpp"

#include <cstdio>
#include <set>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using namespace Agni;
using Agni::Protocol::Json;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

const Json& symbol(const Json& report, const std::string& key) {
    for (const auto& item : report.Get("symbols")->Items()) {
        if (item.StringAt("qualified") && *item.StringAt("qualified") == key) {
            return item;
        }
    }
    throw std::runtime_error("missing symbol " + key);
}

std::set<size_t> offsets(const Json& item, const fs::path& path) {
    std::set<size_t> result;
    for (const auto& ref : item.Get("uses")->Items()) {
        if (*ref.StringAt("file") == fs::canonical(path).string()) {
            result.insert(static_cast<size_t>(ref.IntegerAt("start").value()));
        }
    }
    return result;
}

void run(const fs::path& root) {
    Project::Package owner;
    owner.m_Root = fs::absolute(root);
    owner.m_SourceRoot = owner.m_Root / "src";
    owner.m_Entry = owner.m_SourceRoot / "main.agni";
    const auto revision = owner.m_Root / "revision";
    const auto src = owner.m_Root / "generated";
    const auto input = owner.m_Root / "ui/Settings.uix";
    const auto native = owner.m_SourceRoot / "app/types.agni";
    const auto model = revision / "models/types.uix";
    const auto wrapper = src / "demo_settings.agni";
    const std::string ui = R"(@ui 2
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
    const std::string consumer = R"agni(module main;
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
    const std::string generated =
        "module demo_settings;\npub fn Settings.get_selected(self: &Self): i64 { return 0; }\n";
    const std::string native_text = "module app::types;\npub enum Mode: i32 { light = 8, }\n";
    const std::string model_text = "@ui 2\n@module app.types\n@enum Mode { light = 8 }\n";
    auto write = [](const fs::path& path, std::string_view text) {
        const auto wrote = TryWriteWholeFile(path, text);
        expect(wrote.has_value(), wrote ? "" : wrote.error());
    };
    auto read = [](const fs::path& path) {
        const auto content = TryReadWholeFile(path);
        expect(content.has_value(), content ? "" : content.error());
        return *content;
    };
    write(input, std::string("// UTF-8: \xc3\xa9\n") + ui);
    write(owner.m_Entry, consumer);
    write(wrapper, generated);
    write(native, native_text);
    write(model, model_text);
    auto deps = Json::Array();
    for (const auto& path : {input, model}) {
        deps.Push(Json::String(path.string()));
    }
    write(revision / "inputs.json", Json::Object().Set("inputs", std::move(deps)).Dump());
    auto metadata_outcome = Agni::Protocol::TryParseJson(R"({
        "format":2,"component":"demo.Settings",
        "slots":[{"name":"selected","kind":"state","type":"i64"},{"name":"title","kind":"prop","type":"string"}],
        "events":[{"name":"changed","args":[{"name":"id","type":"i64"}]}],
        "types":[{"name":"app.types.Mode","kind":"enum","members":[{"name":"light","tag":8}]}]
    })");
    if (!metadata_outcome.m_Value) {
        throw std::runtime_error(metadata_outcome.m_Error);
    }
    auto& metadata = *metadata_outcome.m_Value;
    const auto text = read(input);
    auto decls = Json::Array();
    auto declare = [&](const std::string& kind, const std::string& suffix, const std::string& name,
                       size_t pos, const std::string& unit = "demo.Settings") {
        auto d = Json::Object();
        d.Set("kind", Json::String(kind))
            .Set("name", Json::String(unit + suffix))
            .Set("unit", Json::String(unit));
        d.Set("start", Json::Number(static_cast<int64_t>(pos)));
        d.Set("end", Json::Number(static_cast<int64_t>(pos + name.size())));
        decls.Push(std::move(d));
    };
    declare("component", "", "demo.Settings", text.find("demo.Settings"));
    declare("slot", ".selected", "selected", text.find("selected"));
    declare("slot", ".title", "title", text.find("title"));
    declare("event", ".changed", "changed", text.find("changed"));
    declare("handler", ".choose", "choose", text.find("choose"));
    declare("parameter", ".choose.id", "id", text.find("id:", text.find("choose")));
    declare("enum", ".Mode", "Mode", model_text.find("Mode"), "app.types");
    declare("member", ".Mode.light", "light", model_text.find("light"), "app.types");
    metadata.Set("source", Json::Object().Set("declarations", std::move(decls)));
    write(revision / "meta/demo_settings.meta.json", metadata.Dump());
    write(revision / "models/types.origin.json", R"({"schema":1,"declarations":[
        {"id":"app.types.Mode","file":"app/types.agni","native":"app::types::Mode","start":19,"end":52},
        {"id":"app.types.Mode.light","file":"app/types.agni","native":"app::types::Mode.light","start":40,"end":49}
    ]})");
    auto refresh = [&]() {
        const auto indexed = Project::TryIndexSymbols(owner, "ui", revision, src);
        expect(indexed.has_value(), indexed ? "" : indexed.error());
        return *indexed;
    };
    refresh();
    const auto file = revision / "symbols.json";
    const auto notes = Project::TryBindingNotes(
        revision, fs::canonical(src), fs::canonical(wrapper).string() + ":2:20: error E0102");
    expect(notes.has_value(), notes ? "" : notes.error());
    expect(notes->find("Settings.uix:6:8: note: source of demo.Settings.selected") !=
               std::string::npos,
           "missing related UIX declaration");
    const auto unrelated_notes = Project::TryBindingNotes(revision, src, "user.agni:2:20: error");
    expect(unrelated_notes && unrelated_notes->empty(), "unrelated diagnostic");
    auto stamp = fs::last_write_time(file);
    expect(!refresh() && fs::last_write_time(file) == stamp, "no-op rewrote index");
    const auto result_outcome = Agni::Protocol::TryParseJson(read(file));
    if (!result_outcome.m_Value) {
        throw std::runtime_error(result_outcome.m_Error);
    }
    const auto& result = *result_outcome.m_Value;
    expect(result.IntegerAt("format") == 1, "index format");
    for (const auto& item : result.Get("symbols")->Items()) {
        auto check = [&](const Json& pos) {
            const auto& path = *pos.StringAt("file");
            const auto body = read(path);
            const auto start = static_cast<size_t>(pos.IntegerAt("start").value());
            const auto end = static_cast<size_t>(pos.IntegerAt("end").value());
            expect(body.substr(start, end - start) == *item.StringAt("name"),
                   "imprecise byte range");
            expect(*result.Get("sha256")->StringAt(path) == sha256_hex(body), "stale digest");
        };
        check(item);
        for (const auto& ref : item.Get("uses")->Items()) {
            check(ref);
        }
    }
    const auto& selected = symbol(result, "demo.Settings.selected");
    expect(*selected.StringAt("detail") == "state selected: i64", "slot signature");
    expect(offsets(selected, input) == std::set<size_t>{text.find("selected ="),
                                                        text.find("selected)"),
                                                        text.rfind("selected")},
           "markup or string indexed");
    expect(offsets(selected, owner.m_Entry) == std::set<size_t>{consumer.find("selected(1);")},
           "comment, string, or unrelated receiver indexed");
    expect(offsets(selected, wrapper) == std::set<size_t>{generated.find("selected")},
           "missing wrapper accessor");
    expect(offsets(symbol(result, "demo.Settings.title"), input).empty(),
           "native attribute mistaken for prop");
    expect(*symbol(result, "demo.Settings.changed").StringAt("detail") == "event changed(id: i64)",
           "event signature");
    const auto& fn = symbol(result, "demo.Settings.choose");
    expect(*fn.StringAt("detail") == "fn choose(id: i64)" &&
               offsets(fn, input).contains(text.rfind("choose")),
           "named handler");
    expect(offsets(symbol(result, "demo.Settings.choose.id"), input).contains(text.find("id\n")),
           "handler parameter");
    const auto& item = symbol(result, "app.types.Mode.light");
    expect(*item.StringAt("file") == fs::canonical(native).string(), "native declaration");
    for (const auto& path : {model, owner.m_Entry, input}) {
        expect(offsets(item, path).size() == 1, "enum reference");
    }
    write(owner.m_Entry, "// shifted\n" + consumer);
    expect(refresh(), "consumer-only edit ignored");
    const auto next_outcome = Agni::Protocol::TryParseJson(read(file));
    if (!next_outcome.m_Value) {
        throw std::runtime_error(next_outcome.m_Error);
    }
    const auto& next = *next_outcome.m_Value;
    expect(offsets(symbol(next, "demo.Settings.selected"), owner.m_Entry)
               .contains(consumer.find("selected(1);") + 11),
           "stale location after edit");
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    try {
        run(argv[1]);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Veyl symbol index: %s\n", e.what());
        return 1;
    }
}
