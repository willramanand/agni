// UTF-8 offsets, generated aliases, UIX scoping and consumer-only refresh.
#include "integrations/veyl/symbol_index.h"

#include "diagnostic_render.hpp"
#include "lsp_json.hpp"
#include "platform/files.h"

#include <cstdio>
#include <set>

namespace {
namespace fs = std::filesystem;
using namespace crux;
using lsp::Json;

void expect(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

const Json& symbol(const Json& report, const std::string& key) {
    for (const auto& item : report.get("symbols")->items()) {
        if (item.string_at("qualified") && *item.string_at("qualified") == key) {
            return item;
        }
    }
    throw std::runtime_error("missing symbol " + key);
}

std::set<size_t> offsets(const Json& item, const fs::path& path) {
    std::set<size_t> result;
    for (const auto& ref : item.get("uses")->items()) {
        if (*ref.string_at("file") == fs::canonical(path).string()) {
            result.insert(static_cast<size_t>(ref.integer_at("start").value()));
        }
    }
    return result;
}

void run(const fs::path& root) {
    project::Package owner;
    owner.root = fs::absolute(root);
    owner.source_root = owner.root / "src";
    owner.entry = owner.source_root / "main.agni";
    owner.veyl = std::make_shared<project::VeylOptions>();
    const auto revision = owner.root / "revision";
    const auto src = owner.root / "generated";
    const auto input = owner.root / "ui/Settings.uix";
    const auto native = owner.source_root / "app/types.agni";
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
    WriteWholeFile(input, std::string("// UTF-8: \xc3\xa9\n") + ui);
    WriteWholeFile(owner.entry, consumer);
    WriteWholeFile(wrapper, generated);
    WriteWholeFile(native, native_text);
    WriteWholeFile(model, model_text);
    auto deps = Json::array();
    for (const auto& path : {input, model}) {
        deps.push(Json::string(path.string()));
    }
    WriteWholeFile(revision / "inputs.json", Json::object().set("inputs", std::move(deps)).dump());
    auto metadata = lsp::parse_json(R"({
        "format":2,"component":"demo.Settings",
        "slots":[{"name":"selected","kind":"state","type":"i64"},{"name":"title","kind":"prop","type":"string"}],
        "events":[{"name":"changed","args":[{"name":"id","type":"i64"}]}],
        "types":[{"name":"app.types.Mode","kind":"enum","members":[{"name":"light","tag":8}]}]
    })");
    const auto text = ReadWholeFile(input);
    auto decls = Json::array();
    auto declare = [&](const std::string& kind, const std::string& suffix, const std::string& name,
                       size_t pos, const std::string& unit = "demo.Settings") {
        auto d = Json::object();
        d.set("kind", Json::string(kind))
            .set("name", Json::string(unit + suffix))
            .set("unit", Json::string(unit));
        d.set("start", Json::number(static_cast<int64_t>(pos)));
        d.set("end", Json::number(static_cast<int64_t>(pos + name.size())));
        decls.push(std::move(d));
    };
    declare("component", "", "demo.Settings", text.find("demo.Settings"));
    declare("slot", ".selected", "selected", text.find("selected"));
    declare("slot", ".title", "title", text.find("title"));
    declare("event", ".changed", "changed", text.find("changed"));
    declare("handler", ".choose", "choose", text.find("choose"));
    declare("parameter", ".choose.id", "id", text.find("id:", text.find("choose")));
    declare("enum", ".Mode", "Mode", model_text.find("Mode"), "app.types");
    declare("member", ".Mode.light", "light", model_text.find("light"), "app.types");
    metadata.set("source", Json::object().set("declarations", std::move(decls)));
    WriteWholeFile(revision / "meta/demo_settings.meta.json", metadata.dump());
    WriteWholeFile(revision / "models/types.origin.json", R"({"schema":1,"declarations":[
        {"id":"app.types.Mode","file":"app/types.agni","native":"app::types::Mode","start":19,"end":52},
        {"id":"app.types.Mode.light","file":"app/types.agni","native":"app::types::Mode.light","start":40,"end":49}
    ]})");
    auto refresh = [&]() { return project::index_veyl(owner, revision, src); };
    refresh();
    const auto file = revision / "symbols.json";
    const auto notes = project::veyl_binding_notes(
        revision, fs::canonical(src), fs::canonical(wrapper).string() + ":2:20: error E0102");
    expect(notes.find("Settings.uix:6:8: note: source of demo.Settings.selected") !=
               std::string::npos,
           "missing related UIX declaration");
    expect(project::veyl_binding_notes(revision, src, "user.agni:2:20: error").empty(),
           "unrelated diagnostic");
    auto stamp = fs::last_write_time(file);
    expect(!refresh() && fs::last_write_time(file) == stamp, "no-op rewrote index");
    const auto result = lsp::parse_json(ReadWholeFile(file));
    expect(result.integer_at("format") == 1, "index format");
    for (const auto& item : result.get("symbols")->items()) {
        auto check = [&](const Json& pos) {
            const auto& path = *pos.string_at("file");
            const auto body = ReadWholeFile(path);
            const auto start = static_cast<size_t>(pos.integer_at("start").value());
            const auto end = static_cast<size_t>(pos.integer_at("end").value());
            expect(body.substr(start, end - start) == *item.string_at("name"),
                   "imprecise byte range");
            expect(*result.get("sha256")->string_at(path) == sha256_hex(body), "stale digest");
        };
        check(item);
        for (const auto& ref : item.get("uses")->items()) {
            check(ref);
        }
    }
    const auto& selected = symbol(result, "demo.Settings.selected");
    expect(*selected.string_at("detail") == "state selected: i64", "slot signature");
    expect(offsets(selected, input) == std::set<size_t>{text.find("selected ="),
                                                        text.find("selected)"),
                                                        text.rfind("selected")},
           "markup or string indexed");
    expect(offsets(selected, owner.entry) == std::set<size_t>{consumer.find("selected(1);")},
           "comment, string, or unrelated receiver indexed");
    expect(offsets(selected, wrapper) == std::set<size_t>{generated.find("selected")},
           "missing wrapper accessor");
    expect(offsets(symbol(result, "demo.Settings.title"), input).empty(),
           "native attribute mistaken for prop");
    expect(*symbol(result, "demo.Settings.changed").string_at("detail") == "event changed(id: i64)",
           "event signature");
    const auto& fn = symbol(result, "demo.Settings.choose");
    expect(*fn.string_at("detail") == "fn choose(id: i64)" &&
               offsets(fn, input).contains(text.rfind("choose")),
           "named handler");
    expect(offsets(symbol(result, "demo.Settings.choose.id"), input).contains(text.find("id\n")),
           "handler parameter");
    const auto& item = symbol(result, "app.types.Mode.light");
    expect(*item.string_at("file") == fs::canonical(native).string(), "native declaration");
    for (const auto& path : {model, owner.entry, input}) {
        expect(offsets(item, path).size() == 1, "enum reference");
    }
    WriteWholeFile(owner.entry, "// shifted\n" + consumer);
    expect(refresh(), "consumer-only edit ignored");
    const auto next = lsp::parse_json(ReadWholeFile(file));
    expect(offsets(symbol(next, "demo.Settings.selected"), owner.entry)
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
