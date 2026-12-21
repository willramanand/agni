// Language server fuzz harness (history.md#editor-tooling-r3 R3c.8). One input = one server session
// over a fixed scratch package: the harness frames `initialize` (testing on, snippets, watchers)
// and `initialized`, then the input, then `shutdown` + `exit`, and runs crux::lsp::Server on them.
// The first input byte picks the mode:
//   even: the rest is a raw framed byte stream (headers, bodies, JSON), cut by take_frames.
//   odd:  the rest decodes to an edit / request sequence over every request type (opcodes below),
//         so mutations reach the handlers instead of dying in the JSON parser. Opcode 31 also
//         mutates the package on disk (sources, manifest variants, a second package `lib`)
//         before the session starts; the next input resets the package (C batch 16).
// Raw-mode inputs whose messages name a file URI or absolute path outside the scratch package
// are skipped before the session runs, so raw mode only ever reads inside its temp root.
// A crash, an abort or an exception the dispatch loop / worker turns into an internal error fails
// the input. With CRUX_LIBFUZZER the libFuzzer runtime supplies main(); otherwise a replay main
// runs the harness over corpus files (ctest fuzz-replay-lsp).
#include "lsp/Positions.hpp"
#include "lsp/Server.hpp"
#include "lsp/Transport.hpp"
#include "platform/Files.hpp"
#include "source/SourceLimits.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
using Agni::Protocol::Json;
namespace fs = std::filesystem;

const char* const util_text = "module util;\n"
                              "/// Doubles a value.\n"
                              "pub fn twice(x: i32): i32 { return x + x; }\n"
                              "pub struct Point {\n    pub x: i32;\n    pub y: i32;\n}\n"
                              "pub enum Shape { circle, square, }\n"
                              "fn hidden(): i32 { return 1; }\n";
const char* const main_text = "module main;\n"
                              "import util;\n"
                              "fn helper(a: i32): i32 { return util::twice(a); }\n"
                              "fn main(): i32 {\n"
                              "    let p = util::Point { x: 1, y: 2 };\n"
                              "    let v = helper(p.x);\n"
                              "    return v + util::twice(p.y);\n"
                              "}\n";
const char* const extra_text = "module extra;\nfn lonely(): i32 { return twice(2); }\n";
const char* const lib_text = "module lib;\npub fn three(): i32 { return 3; }\n";
const char* const manifest_text = "[package]\nname = \"demo\"\nversion = \"0.1.0\"\n";
const char* const lib_manifest_text = "[package]\nname = \"lib\"\nversion = \"0.1.0\"\n";
const char* const manifest_variants[] = {
    manifest_text,
    "[package\nname = \"demo\"\n", // half-typed: resolution fails
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\n\n[dependencies]\n"
    "lib = { path = \"lib\", version = \"0.1.0\" }\n",
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nentry = \"src/none.agni\"\n",
};

void put(const fs::path& file, const std::string& text) {
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    std::ofstream(file, std::ios::binary) << text;
}
// The scratch package every session indexes, one per process (libFuzzer -jobs share the temp
// dir and opcode 31 writes to it). Raw-mode inputs naming other roots are skipped (outside()).
const fs::path& workspace_root() {
    static const fs::path root = [] {
#ifdef _WIN32
        const auto pid = _getpid();
#else
        const auto pid = getpid();
#endif
        auto path = fs::temp_directory_path() / ("agni-fuzz-lsp-" + std::to_string(pid));
        fs::create_directories(path / "src");
        return path.lexically_normal();
    }();
    return root;
}
// Opcode 31 dirtied the package: the next input starts from the baseline again.
bool dirty = true;
void reset_workspace() {
    if (!dirty) {
        return;
    }
    const auto& root = workspace_root();
    std::error_code error;
    fs::remove_all(root / "lib", error);
    fs::remove(root / "src" / "extra.agni", error);
    put(root / "agni.toml", manifest_text);
    put(root / "src" / "util.agni", util_text);
    put(root / "src" / "main.agni", main_text);
    dirty = false;
}
void put_lib() {
    put(workspace_root() / "lib" / "agni.toml", lib_manifest_text);
    put(workspace_root() / "lib" / "src" / "lib.agni", lib_text);
}
// A path the server may read: inside the scratch package, or under a top-level directory that
// does not exist (`file:///nowhere/...` seeds), so nothing on the host can be reached.
bool readable(const fs::path& path) {
    const auto normal = path.lexically_normal();
    const auto relative = normal.lexically_relative(workspace_root());
    if (!relative.empty() && *relative.begin() != "..") {
        return true;
    }
    const auto rest = normal.relative_path();
    std::error_code error;
    return !rest.empty() && !fs::exists(normal.root_path() / *rest.begin(), error) && !error;
}
// True when a message names a file URI or an absolute path the server must not read.
bool outside(const Json& value) {
    if (value.IsString()) {
        const auto& text = value.Text();
        if (const auto path = Agni::Lsp::UriPath(text)) {
            return !readable(*path);
        }
        const fs::path path(text);
        return path.is_absolute() && !readable(path);
    }
    for (const auto& item : value.Items()) {
        if (outside(item)) {
            return true;
        }
    }
    for (const auto& [key, member] : value.Members()) {
        if (outside(member)) {
            return true;
        }
    }
    return false;
}
bool names_outside(const std::string& body) {
    const auto parsed = Agni::Protocol::TryParseJson(body);
    if (!parsed.m_Value) {
        return false; // the server rejects it unread
    }
    return outside(*parsed.m_Value);
}

[[noreturn]] void crash(const char* what, const std::string& detail) {
    std::fprintf(stderr, "fuzz_lsp: %s: %s\n", what, detail.c_str());
    std::fflush(stderr);
#ifdef CRUX_LIBFUZZER
    std::abort();
#else
    std::_Exit(3); // no Windows abort dialog under ctest
#endif
}

class Cursor {
    const uint8_t* data;
    size_t size, at = 0;

  public:
    Cursor(const uint8_t* bytes, size_t count) : data(bytes), size(count) {}
    bool done() const {
        return at >= size;
    }
    uint8_t byte() {
        return at < size ? data[at++] : 0;
    }
    int64_t small(int64_t bound) {
        return static_cast<int64_t>(byte()) % bound;
    }
    // Up to 31 raw input bytes (any encoding: the server must take invalid UTF-8 too).
    std::string text() {
        const auto length = std::min<size_t>(byte() % 32, size - std::min(at, size));
        std::string result(reinterpret_cast<const char*>(data + at), length);
        at += length;
        return result;
    }
};

class Session {
    std::string stream;
    int64_t next_id = 1;
    std::vector<int64_t> versions = std::vector<int64_t>(3, 0);
    std::vector<std::string> uris;

    void frame(const Json& message) {
        const auto body = message.Dump();
        stream += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }
    static Json position(Cursor& in) {
        // Mostly inside the fixture texts, sometimes far outside them.
        const bool wild = in.small(16) == 0;
        return Json::Object()
            .Set("line", Json::Number(wild ? in.small(256) * 1000003 : in.small(9)))
            .Set("character", Json::Number(wild ? in.small(256) * 7919 : in.small(48)));
    }
    static Json range(Cursor& in) {
        auto start = position(in);
        return Json::Object().Set("start", std::move(start)).Set("end", position(in));
    }
    Json document(Cursor& in, size_t* which = nullptr) {
        const auto index = static_cast<size_t>(in.small(3));
        if (which) {
            *which = index;
        }
        return Json::Object().Set("uri", Json::String(uris[index]));
    }
    Json located(Cursor& in) {
        auto document_id = document(in);
        return Json::Object()
            .Set("textDocument", std::move(document_id))
            .Set("position", position(in));
    }
    void request(const char* method, Json params) {
        frame(Json::Object()
                  .Set("jsonrpc", Json::String("2.0"))
                  .Set("id", Json::Number(next_id++))
                  .Set("method", Json::String(method))
                  .Set("params", std::move(params)));
    }
    void notify(const char* method, Json params) {
        frame(Json::Object()
                  .Set("jsonrpc", Json::String("2.0"))
                  .Set("method", Json::String(method))
                  .Set("params", std::move(params)));
    }
    Json hierarchy_item(Cursor& in) {
        auto document_id = document(in);
        auto item = Json::Object()
                        .Set("name", Json::String(in.text()))
                        .Set("kind", Json::Number(in.small(30)))
                        .Set("uri", Json::String(*document_id.StringAt("uri")))
                        .Set("range", range(in))
                        .Set("selectionRange", range(in));
        if (in.small(2)) {
            item.Set("data", Json::String(in.text())); // never trusted: re-resolved
        }
        return item;
    }

    void watched(const fs::path& path, int64_t type) {
        notify("workspace/didChangeWatchedFiles",
               Json::Object().Set(
                   "changes",
                   Json::Array().Push(Json::Object()
                                          .Set("uri", Json::String(Agni::Lsp::PathUri(path)))
                                          .Set("type", Json::Number(type)))));
    }
    // Opcode 31: package changes on disk, applied before the session runs (decode only builds
    // the stream), then announced as watched-file events.
    void disk(Cursor& in) {
        const auto& root = workspace_root();
        switch (in.small(8)) {
        case 1: {
            const auto which = in.small(3);
            const char* const bases[] = {util_text, extra_text, lib_text};
            const fs::path files[] = {root / "src" / "util.agni", root / "src" / "extra.agni",
                                      root / "lib" / "src" / "lib.agni"};
            if (which == 2) {
                put_lib();
            }
            dirty = true;
            put(files[which], bases[which] + in.text());
            watched(files[which], 2);
            break;
        }
        case 2: {
            const auto file = root / "src" / (in.small(2) ? "util.agni" : "main.agni");
            std::error_code error;
            dirty = true;
            fs::remove(file, error);
            watched(file, 3);
            break;
        }
        case 3: {
            const auto variant = static_cast<size_t>(in.small(4));
            dirty = true;
            if (variant == 2) {
                put_lib();
            }
            put(root / "agni.toml", manifest_variants[variant]);
            watched(root / "agni.toml", 2);
            break;
        }
        case 4: {
            // A second package opened as its own workspace folder.
            dirty = true;
            put_lib();
            const auto folder = Json::Object()
                                    .Set("uri", Json::String(Agni::Lsp::PathUri(root / "lib")))
                                    .Set("name", Json::String("lib"));
            notify("workspace/didChangeWorkspaceFolders",
                   Json::Object().Set("event", Json::Object()
                                                   .Set("added", Json::Array().Push(folder))
                                                   .Set("removed", Json::Array())));
            break;
        }
        default:
            request("agni/stats", Json::Object());
            break;
        }
    }

  public:
    Session() {
        const auto& root = workspace_root();
        uris = {Agni::Lsp::PathUri(root / "src" / "main.agni"),
                Agni::Lsp::PathUri(root / "src" / "util.agni"),
                Agni::Lsp::PathUri(root / "src" / "extra.agni")}; // never on disk
        const auto capabilities =
            Json::Object()
                .Set("textDocument",
                     Json::Object().Set(
                         "completion", Json::Object().Set("completionItem",
                                                          Json::Object().Set("snippetSupport",
                                                                             Json::Boolean(true)))))
                .Set(
                    "workspace",
                    Json::Object()
                        .Set("inlayHint", Json::Object().Set("refreshSupport", Json::Boolean(true)))
                        .Set("didChangeWatchedFiles",
                             Json::Object().Set("dynamicRegistration", Json::Boolean(true))));
        request("initialize",
                Json::Object()
                    .Set("processId", Json{})
                    .Set("rootUri", Json::String(Agni::Lsp::PathUri(root)))
                    .Set("capabilities", capabilities)
                    .Set("initializationOptions",
                         Json::Object().Set("agni",
                                            Json::Object().Set("testing", Json::Boolean(true)))));
        notify("initialized", Json::Object());
    }
    // False (input skipped) when a raw message names a path outside the scratch package.
    bool raw(const uint8_t* data, size_t size) {
        std::string rest(reinterpret_cast<const char*>(data), size);
        std::vector<Agni::Lsp::Frame> frames;
        (void)Agni::Lsp::TakeFrames(rest, frames);
        for (const auto& frame : frames) {
            if (names_outside(frame.m_Body)) {
                return false;
            }
        }
        stream.append(reinterpret_cast<const char*>(data), size);
        return true;
    }
    void decode(Cursor& in) {
        const char* const bases[] = {main_text, util_text, extra_text};
        for (size_t steps = 0; !in.done() && steps < 64; ++steps) {
            switch (in.small(32)) {
            case 0: {
                size_t which = 0;
                auto document_id = document(in, &which);
                document_id.Set("languageId", Json::String("agni"))
                    .Set("version", Json::Number(++versions[which]))
                    .Set("text", Json::String(bases[which] + in.text()));
                notify("textDocument/didOpen",
                       Json::Object().Set("textDocument", std::move(document_id)));
                break;
            }
            case 1:
            case 2: {
                size_t which = 0;
                auto document_id = document(in, &which);
                document_id.Set("version", Json::Number(++versions[which]));
                auto change = Json::Object().Set("text", Json::String(in.text()));
                if (in.small(4)) {
                    change.Set("range", range(in));
                }
                notify("textDocument/didChange",
                       Json::Object()
                           .Set("textDocument", std::move(document_id))
                           .Set("contentChanges", Json::Array().Push(std::move(change))));
                break;
            }
            case 3:
                notify("textDocument/didClose", Json::Object().Set("textDocument", document(in)));
                break;
            case 4:
                notify("textDocument/didSave", Json::Object().Set("textDocument", document(in)));
                break;
            case 5:
                request("textDocument/hover", located(in));
                break;
            case 6:
                request("textDocument/definition", located(in));
                break;
            case 7:
                request("textDocument/completion", located(in));
                break;
            case 8:
                request("textDocument/signatureHelp", located(in));
                break;
            case 9: {
                auto params = located(in);
                params.Set("context", Json::Object().Set("includeDeclaration",
                                                         Json::Boolean(in.small(2) != 0)));
                request("textDocument/references", std::move(params));
                break;
            }
            case 10:
                request("textDocument/documentHighlight", located(in));
                break;
            case 11:
                request("textDocument/prepareRename", located(in));
                break;
            case 12: {
                auto params = located(in);
                params.Set("newName", Json::String(in.small(2) ? "renamed" : in.text()));
                request("textDocument/rename", std::move(params));
                break;
            }
            case 13:
                request("textDocument/semanticTokens/full",
                        Json::Object().Set("textDocument", document(in)));
                break;
            case 14: {
                auto document_id = document(in);
                request(
                    "textDocument/semanticTokens/full/delta",
                    Json::Object()
                        .Set("textDocument", std::move(document_id))
                        .Set("previousResultId",
                             Json::String(in.small(2) ? std::to_string(in.small(8)) : in.text())));
                break;
            }
            case 15:
            case 16: {
                const bool hints = in.small(2) != 0;
                auto document_id = document(in);
                request(hints ? "textDocument/inlayHint" : "textDocument/semanticTokens/range",
                        Json::Object()
                            .Set("textDocument", std::move(document_id))
                            .Set("range", range(in)));
                break;
            }
            case 17: {
                auto document_id = document(in);
                auto where = range(in);
                // Client diagnostics are never trusted: the server re-derives its own.
                auto diagnostic = Json::Object()
                                      .Set("range", range(in))
                                      .Set("message", Json::String(in.text()))
                                      .Set("code", Json::String(in.small(2) ? "E0101" : in.text()));
                request("textDocument/codeAction",
                        Json::Object()
                            .Set("textDocument", std::move(document_id))
                            .Set("range", std::move(where))
                            .Set("context",
                                 Json::Object().Set("diagnostics",
                                                    Json::Array().Push(std::move(diagnostic)))));
                break;
            }
            case 18:
                request("textDocument/prepareCallHierarchy", located(in));
                break;
            case 19:
            case 20:
                request(in.small(2) ? "callHierarchy/incomingCalls" : "callHierarchy/outgoingCalls",
                        Json::Object().Set("item", hierarchy_item(in)));
                break;
            case 21:
                request("workspace/symbol", Json::Object().Set("query", Json::String(in.text())));
                break;
            case 22:
                request("textDocument/documentSymbol",
                        Json::Object().Set("textDocument", document(in)));
                break;
            case 23:
                request("textDocument/foldingRange",
                        Json::Object().Set("textDocument", document(in)));
                break;
            case 24: {
                auto document_id = document(in);
                request("textDocument/selectionRange",
                        Json::Object()
                            .Set("textDocument", std::move(document_id))
                            .Set("positions", Json::Array().Push(position(in))));
                break;
            }
            case 25:
                request("textDocument/formatting",
                        Json::Object()
                            .Set("textDocument", document(in))
                            .Set("options", Json::Object()
                                                .Set("tabSize", Json::Number(4))
                                                .Set("insertSpaces", Json::Boolean(true))));
                break;
            case 26: {
                auto document_id = document(in);
                request("textDocument/rangeFormatting",
                        Json::Object()
                            .Set("textDocument", std::move(document_id))
                            .Set("range", range(in))
                            .Set("options", Json::Object()
                                                .Set("tabSize", Json::Number(4))
                                                .Set("insertSpaces", Json::Boolean(true))));
                break;
            }
            case 27:
                notify("$/cancelRequest",
                       Json::Object().Set("id", Json::Number(next_id + in.small(3) - 1)));
                break;
            case 28: {
                auto document_id = document(in);
                notify(
                    "workspace/didChangeWatchedFiles",
                    Json::Object().Set(
                        "changes", Json::Array().Push(
                                       Json::Object()
                                           .Set("uri", Json::String(*document_id.StringAt("uri")))
                                           .Set("type", Json::Number(1 + in.small(3))))));
                break;
            }
            case 29:
                notify("workspace/didChangeConfiguration",
                       Json::Object().Set(
                           "settings",
                           Json::Object().Set(
                               "agni",
                               Json::Object().Set(
                                   "inlayHints",
                                   Json::Object()
                                       .Set("bindingTypes", Json::Boolean(in.small(2) != 0))
                                       .Set("parameterNames", Json::Boolean(in.small(2) != 0))
                                       .Set("borrowSources", Json::Boolean(in.small(2) != 0))))));
                break;
            case 30: {
                // Remove or re-add the package root (an outside folder is never touched).
                const auto folder =
                    Json::Object()
                        .Set("uri", Json::String(Agni::Lsp::PathUri(workspace_root())))
                        .Set("name", Json::String("demo"));
                const bool remove = in.small(2) != 0;
                notify(
                    "workspace/didChangeWorkspaceFolders",
                    Json::Object().Set(
                        "event",
                        Json::Object()
                            .Set("added", remove ? Json::Array() : Json::Array().Push(folder))
                            .Set("removed", remove ? Json::Array().Push(folder) : Json::Array())));
                break;
            }
            default:
                disk(in);
                break;
            }
        }
    }
    std::vector<Agni::Lsp::Frame> finish() {
        request("shutdown", Json{});
        notify("exit", Json::Object());
        std::vector<Agni::Lsp::Frame> frames;
        const auto fatal = Agni::Lsp::TakeFrames(stream, frames);
        if (!fatal.empty()) {
            frames.push_back({{}, false, fatal});
        }
        frames.push_back({{}, true, {}});
        return frames;
    }
};

// Replay `--echo`: print every server message, to check what a seed reaches.
bool echo = false;
size_t skipped_raw = 0; // raw inputs naming paths outside the scratch package
void ignore(const std::string& text) {
    if (echo) {
        std::printf("%s\n", text.c_str());
    }
}
void internal_error(const std::string& what) {
    crash("internal error", what);
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const bool ready = [] {
        Agni::Lsp::g_TransportHooks.m_Output = ignore;
        Agni::Lsp::g_TransportHooks.m_Log = ignore;
        Agni::Lsp::g_TransportHooks.m_InternalError = internal_error;
        Agni::SetErrorLimit(Agni::Lsp::k_MaxDocumentErrors);
        return true;
    }();
    (void)ready;
    reset_workspace();
    Session session;
    if (size > 0 && data[0] % 2 == 0) {
        if (!session.raw(data + 1, size - 1)) {
            ++skipped_raw;
            return 0;
        }
    } else if (size > 0) {
        Cursor in(data + 1, size - 1);
        session.decode(in);
    }
    Agni::Lsp::Inbox inbox;
    inbox.Push(session.finish());
    (void)Agni::Lsp::Server(inbox).Run();
    return 0;
}

#ifndef CRUX_LIBFUZZER
int main(int argc, char** argv) {
    size_t inputs = 0;
    auto replay = [&](const fs::path& path) {
        const auto text = Agni::TryReadWholeFile(path);
        if (!text) {
            throw std::runtime_error(text.error());
        }
        LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(text->data()), text->size());
        ++inputs;
    };
    try {
        for (int i = 1; i < argc; ++i) {
            const fs::path path = argv[i];
            if (path == "--echo") {
                echo = true;
            } else if (fs::is_directory(path)) {
                for (const auto& entry : fs::recursive_directory_iterator(path)) {
                    if (entry.is_regular_file()) {
                        replay(entry.path());
                    }
                }
            } else {
                replay(path);
            }
        }
        std::error_code error;
        fs::remove_all(workspace_root(), error);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "input %zu escaped with an exception: %s\n", inputs + 1, error.what());
        return 1;
    }
    std::printf("replayed %zu lsp sessions (%zu raw skipped: outside paths)\n", inputs,
                skipped_raw);
    return inputs ? 0 : 1;
}
#endif
