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
// the input. With AGNI_LIBFUZZER the libFuzzer runtime supplies main(); otherwise a replay main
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
#include <cstring>
#include <system_error>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{
using Agni::Protocol::Json;
namespace Fs = std::filesystem;

const char* const k_UtilText = "module util;\n"
                               "/// Doubles a value.\n"
                               "pub fn twice(x: i32): i32 { return x + x; }\n"
                               "pub struct Point {\n    pub x: i32;\n    pub y: i32;\n}\n"
                               "pub enum Shape { circle, square, }\n"
                               "fn hidden(): i32 { return 1; }\n";
const char* const k_MainText = "module main;\n"
                               "import util;\n"
                               "fn helper(a: i32): i32 { return util::twice(a); }\n"
                               "fn main(): i32 {\n"
                               "    let p = util::Point { x: 1, y: 2 };\n"
                               "    let v = helper(p.x);\n"
                               "    return v + util::twice(p.y);\n"
                               "}\n";
const char* const k_ExtraText = "module extra;\nfn lonely(): i32 { return twice(2); }\n";
const char* const k_LibText = "module lib;\npub fn three(): i32 { return 3; }\n";
const char* const k_ManifestText = "[package]\nname = \"demo\"\nversion = \"0.1.0\"\n";
const char* const k_LibManifestText = "[package]\nname = \"lib\"\nversion = \"0.1.0\"\n";
const char* const k_ManifestVariants[] = {
    k_ManifestText,
    "[package\nname = \"demo\"\n", // half-typed: resolution fails
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\n\n[dependencies]\n"
    "lib = { path = \"lib\", version = \"0.1.0\" }\n",
    "[package]\nname = \"demo\"\nversion = \"0.1.0\"\nentry = \"src/none.agni\"\n",
};

[[noreturn]]
void Crash(const char* what, const std::string& detail)
{
    std::fprintf(stderr, "fuzz_lsp: %s: %s\n", what, detail.c_str());
    std::fflush(stderr);
#ifdef AGNI_LIBFUZZER
    std::abort();
#else
    std::_Exit(3); // no Windows abort dialog under ctest
#endif
}
void Put(const Fs::path& file, const std::string& text)
{
    if (const auto k_Wrote = Agni::TryWriteWholeFile(file, text); !k_Wrote)
    {
        Crash("workspace", k_Wrote.error());
    }
}
// The scratch package every session indexes, one per process (libFuzzer -jobs share the temp
// dir and opcode 31 writes to it). Raw-mode inputs naming other roots are skipped (outside()).
auto CopyText(const uint8_t* data, size_t size) -> std::string
{
    std::string text(size, '\0');
    if (size > 0)
    {
        std::memcpy(text.data(), data, size);
    }
    return text;
}
auto WorkspaceRoot() -> const Fs::path&
{
    static const Fs::path k_Root = []
    {
#ifdef _WIN32
        const auto k_Pid = _getpid();
#else
        const auto k_Pid = getpid();
#endif
        std::error_code ec;
        const auto k_Temp = Fs::temp_directory_path(ec);
        if (ec)
        {
            Crash("workspace", ec.message());
        }
        const auto k_Path = k_Temp / ("agni-fuzz-lsp-" + std::to_string(k_Pid));
        Fs::remove_all(k_Path, ec);
        if (ec)
        {
            Crash("workspace", ec.message());
        }
        Fs::create_directories(k_Path / "src", ec);
        if (ec)
        {
            Crash("workspace", ec.message());
        }
        return k_Path.lexically_normal();
    }();
    return k_Root;
}
// Opcode 31 dirtied the package: the next input starts from the baseline again.
auto Dirty() -> bool&
{
    static bool dirty = true;
    return dirty;
}
void ResetWorkspace()
{
    if (!Dirty())
    {
        return;
    }
    const auto& root = WorkspaceRoot();
    std::error_code error;
    Fs::remove_all(root / "lib", error);
    if (error)
    {
        Crash("workspace", "cannot remove lib: " + error.message());
    }
    Fs::remove(root / "src" / "extra.agni", error);
    if (error)
    {
        Crash("workspace", "cannot remove src/extra.agni: " + error.message());
    }
    Put(root / "agni.toml", k_ManifestText);
    Put(root / "src" / "util.agni", k_UtilText);
    Put(root / "src" / "main.agni", k_MainText);
    Dirty() = false;
}
void PutLib()
{
    Put(WorkspaceRoot() / "lib" / "agni.toml", k_LibManifestText);
    Put(WorkspaceRoot() / "lib" / "src" / "lib.agni", k_LibText);
}
// A path the server may read: inside the scratch package, or under a top-level directory that
// does not exist (`file:///nowhere/...` seeds), so nothing on the host can be reached.
auto Readable(const Fs::path& path) -> bool
{
    const auto k_Normal = path.lexically_normal();
    const auto k_Relative = k_Normal.lexically_relative(WorkspaceRoot());
    if (!k_Relative.empty() && *k_Relative.begin() != "..")
    {
        return true;
    }
    const auto k_Rest = k_Normal.relative_path();
    std::error_code error;
    return !k_Rest.empty() && !Fs::exists(k_Normal.root_path() / *k_Rest.begin(), error) && !error;
}
// True when a message names a file URI or an absolute path the server must not read.
auto Outside(const Json& value) -> bool
{
    if (value.IsString())
    {
        const auto& text = value.Text();
        if (const auto k_Path = Agni::Lsp::UriPath(text))
        {
            return !Readable(*k_Path);
        }
        const Fs::path k_Path(text);
        return k_Path.is_absolute() && !Readable(k_Path);
    }
    for (const auto& item : value.Items())
    {
        if (Outside(item))
        {
            return true;
        }
    }
    for (const auto& [k_Key, k_Member] : value.Members())
    {
        if (Outside(k_Member))
        {
            return true;
        }
    }
    return false;
}
auto NamesOutside(const std::string& body) -> bool
{
    const auto k_Parsed = Agni::Protocol::TryParseJson(body);
    if (!k_Parsed.m_Value)
    {
        return false; // the server rejects it unread
    }
    return Outside(*k_Parsed.m_Value);
}

class Cursor
{
    const uint8_t* m_Data;
    size_t m_Size;
    size_t m_At = 0;

public:
    Cursor(const uint8_t* bytes, size_t count) : m_Data(bytes), m_Size(count)
    {
    }
    [[nodiscard]]
    auto Done() const -> bool
    {
        return m_At >= m_Size;
    }
    auto Byte() -> uint8_t
    {
        return m_At < m_Size ? m_Data[m_At++] : 0;
    }
    auto Small(int64_t bound) -> int64_t
    {
        return static_cast<int64_t>(Byte()) % bound;
    }
    // Up to 31 raw input bytes (any encoding: the server must take invalid UTF-8 too).
    auto Text() -> std::string
    {
        const auto k_Length = std::min<size_t>(Byte() % 32, m_Size - std::min(m_At, m_Size));
        std::string result = CopyText(m_Data + m_At, k_Length);
        m_At += k_Length;
        return result;
    }
};

class Session
{
    std::string m_Stream;
    int64_t m_NextId = 1;
    std::vector<int64_t> m_Versions = std::vector<int64_t>(3, 0);
    std::vector<std::string> m_Uris;

    void Frame(const Json& message)
    {
        const auto k_Body = message.Dump();
        m_Stream += "Content-Length: " + std::to_string(k_Body.size()) + "\r\n\r\n" + k_Body;
    }
    static auto Position(Cursor& in) -> Json
    {
        // Mostly inside the fixture texts, sometimes far outside them.
        const bool k_Wild = in.Small(16) == 0;
        return Json::Object()
            .Set("line", Json::Number(k_Wild ? in.Small(256) * 1000003 : in.Small(9)))
            .Set("character", Json::Number(k_Wild ? in.Small(256) * 7919 : in.Small(48)));
    }
    static auto Range(Cursor& in) -> Json
    {
        auto start = Position(in);
        return Json::Object().Set("start", std::move(start)).Set("end", Position(in));
    }
    auto Document(Cursor& in, size_t* which = nullptr) -> Json
    {
        const auto k_Index = static_cast<size_t>(in.Small(3));
        if (which)
        {
            *which = k_Index;
        }
        return Json::Object().Set("uri", Json::String(m_Uris[k_Index]));
    }
    auto Located(Cursor& in) -> Json
    {
        auto documentId = Document(in);
        return Json::Object().Set("textDocument", std::move(documentId)).Set("position", Position(in));
    }
    void Request(const char* method, Json params)
    {
        Frame(Json::Object()
                  .Set("jsonrpc", Json::String("2.0"))
                  .Set("id", Json::Number(m_NextId++))
                  .Set("method", Json::String(method))
                  .Set("params", std::move(params)));
    }
    void Notify(const char* method, Json params)
    {
        Frame(Json::Object()
                  .Set("jsonrpc", Json::String("2.0"))
                  .Set("method", Json::String(method))
                  .Set("params", std::move(params)));
    }
    auto HierarchyItem(Cursor& in) -> Json
    {
        auto documentId = Document(in);
        auto item = Json::Object()
                        .Set("name", Json::String(in.Text()))
                        .Set("kind", Json::Number(in.Small(30)))
                        .Set("uri", Json::String(*documentId.StringAt("uri")))
                        .Set("range", Range(in))
                        .Set("selectionRange", Range(in));
        if (in.Small(2))
        {
            item.Set("data", Json::String(in.Text())); // never trusted: re-resolved
        }
        return item;
    }

    void Watched(const Fs::path& path, int64_t type)
    {
        Notify("workspace/didChangeWatchedFiles",
               Json::Object().Set("changes", Json::Array().Push(Json::Object()
                                                                    .Set("uri", Json::String(Agni::Lsp::PathUri(path)))
                                                                    .Set("type", Json::Number(type)))));
    }
    // Opcode 31: package changes on disk, applied before the session runs (decode only builds
    // the stream), then announced as watched-file events.
    void Disk(Cursor& in)
    {
        const auto& root = WorkspaceRoot();
        switch (in.Small(8))
        {
        case 1:
        {
            const auto k_Which = in.Small(3);
            const char* const k_Bases[] = {k_UtilText, k_ExtraText, k_LibText};
            const Fs::path k_Files[] = {root / "src" / "util.agni", root / "src" / "extra.agni",
                                        root / "lib" / "src" / "lib.agni"};
            if (k_Which == 2)
            {
                PutLib();
            }
            Dirty() = true;
            Put(k_Files[k_Which], k_Bases[k_Which] + in.Text());
            Watched(k_Files[k_Which], 2);
            break;
        }
        case 2:
        {
            const auto k_File = root / "src" / (in.Small(2) ? "util.agni" : "main.agni");
            std::error_code error;
            Dirty() = true;
            Fs::remove(k_File, error);
            Watched(k_File, 3);
            break;
        }
        case 3:
        {
            const auto k_Variant = static_cast<size_t>(in.Small(4));
            Dirty() = true;
            if (k_Variant == 2)
            {
                PutLib();
            }
            Put(root / "agni.toml", k_ManifestVariants[k_Variant]);
            Watched(root / "agni.toml", 2);
            break;
        }
        case 4:
        {
            // A second package opened as its own workspace folder.
            Dirty() = true;
            PutLib();
            const auto k_Folder = Json::Object()
                                      .Set("uri", Json::String(Agni::Lsp::PathUri(root / "lib")))
                                      .Set("name", Json::String("lib"));
            Notify(
                "workspace/didChangeWorkspaceFolders",
                Json::Object().Set(
                    "event", Json::Object().Set("added", Json::Array().Push(k_Folder)).Set("removed", Json::Array())));
            break;
        }
        default:
            Request("agni/stats", Json::Object());
            break;
        }
    }

public:
    Session()
    {
        const auto& root = WorkspaceRoot();
        m_Uris = {Agni::Lsp::PathUri(root / "src" / "main.agni"), Agni::Lsp::PathUri(root / "src" / "util.agni"),
                  Agni::Lsp::PathUri(root / "src" / "extra.agni")}; // never on disk
        const auto k_Capabilities =
            Json::Object()
                .Set("textDocument",
                     Json::Object().Set("completion",
                                        Json::Object().Set("completionItem",
                                                           Json::Object().Set("snippetSupport", Json::Boolean(true)))))
                .Set("workspace",
                     Json::Object()
                         .Set("inlayHint", Json::Object().Set("refreshSupport", Json::Boolean(true)))
                         .Set("didChangeWatchedFiles", Json::Object().Set("dynamicRegistration", Json::Boolean(true))));
        Request("initialize", Json::Object()
                                  .Set("processId", Json{})
                                  .Set("rootUri", Json::String(Agni::Lsp::PathUri(root)))
                                  .Set("capabilities", k_Capabilities)
                                  .Set("initializationOptions",
                                       Json::Object().Set("agni", Json::Object().Set("testing", Json::Boolean(true)))));
        Notify("initialized", Json::Object());
    }
    // False (input skipped) when a raw message names a path outside the scratch package.
    auto Raw(const uint8_t* data, size_t size) -> bool
    {
        const std::string k_Chunk = CopyText(data, size);
        std::string rest = k_Chunk;
        std::vector<Agni::Lsp::Frame> frames;
        (void)Agni::Lsp::TakeFrames(rest, frames);
        for (const auto& frame : frames)
        {
            if (NamesOutside(frame.m_Body))
            {
                return false;
            }
        }
        m_Stream.append(k_Chunk);
        return true;
    }
    void Decode(Cursor& in)
    {
        const char* const k_Bases[] = {k_MainText, k_UtilText, k_ExtraText};
        for (size_t steps = 0; !in.Done() && steps < 64; ++steps)
        {
            switch (in.Small(32))
            {
            case 0:
            {
                size_t which = 0;
                auto documentId = Document(in, &which);
                documentId.Set("languageId", Json::String("agni"))
                    .Set("version", Json::Number(++m_Versions[which]))
                    .Set("text", Json::String(k_Bases[which] + in.Text()));
                Notify("textDocument/didOpen", Json::Object().Set("textDocument", std::move(documentId)));
                break;
            }
            case 1:
            case 2:
            {
                size_t which = 0;
                auto documentId = Document(in, &which);
                documentId.Set("version", Json::Number(++m_Versions[which]));
                auto change = Json::Object().Set("text", Json::String(in.Text()));
                if (in.Small(4))
                {
                    change.Set("range", Range(in));
                }
                Notify("textDocument/didChange", Json::Object()
                                                     .Set("textDocument", std::move(documentId))
                                                     .Set("contentChanges", Json::Array().Push(std::move(change))));
                break;
            }
            case 3:
                Notify("textDocument/didClose", Json::Object().Set("textDocument", Document(in)));
                break;
            case 4:
                Notify("textDocument/didSave", Json::Object().Set("textDocument", Document(in)));
                break;
            case 5:
                Request("textDocument/hover", Located(in));
                break;
            case 6:
                Request("textDocument/definition", Located(in));
                break;
            case 7:
                Request("textDocument/completion", Located(in));
                break;
            case 8:
                Request("textDocument/signatureHelp", Located(in));
                break;
            case 9:
            {
                auto params = Located(in);
                params.Set("context", Json::Object().Set("includeDeclaration", Json::Boolean(in.Small(2) != 0)));
                Request("textDocument/references", std::move(params));
                break;
            }
            case 10:
                Request("textDocument/documentHighlight", Located(in));
                break;
            case 11:
                Request("textDocument/prepareRename", Located(in));
                break;
            case 12:
            {
                auto params = Located(in);
                params.Set("newName", Json::String(in.Small(2) ? "renamed" : in.Text()));
                Request("textDocument/rename", std::move(params));
                break;
            }
            case 13:
                Request("textDocument/semanticTokens/full", Json::Object().Set("textDocument", Document(in)));
                break;
            case 14:
            {
                auto documentId = Document(in);
                Request(
                    "textDocument/semanticTokens/full/delta",
                    Json::Object()
                        .Set("textDocument", std::move(documentId))
                        .Set("previousResultId", Json::String(in.Small(2) ? std::to_string(in.Small(8)) : in.Text())));
                break;
            }
            case 15:
            case 16:
            {
                const bool k_Hints = in.Small(2) != 0;
                auto documentId = Document(in);
                Request(k_Hints ? "textDocument/inlayHint" : "textDocument/semanticTokens/range",
                        Json::Object().Set("textDocument", std::move(documentId)).Set("range", Range(in)));
                break;
            }
            case 17:
            {
                auto documentId = Document(in);
                auto where = Range(in);
                // Client diagnostics are never trusted: the server re-derives its own.
                auto diagnostic = Json::Object()
                                      .Set("range", Range(in))
                                      .Set("message", Json::String(in.Text()))
                                      .Set("code", Json::String(in.Small(2) ? "E0101" : in.Text()));
                Request(
                    "textDocument/codeAction",
                    Json::Object()
                        .Set("textDocument", std::move(documentId))
                        .Set("range", std::move(where))
                        .Set("context", Json::Object().Set("diagnostics", Json::Array().Push(std::move(diagnostic)))));
                break;
            }
            case 18:
                Request("textDocument/prepareCallHierarchy", Located(in));
                break;
            case 19:
            case 20:
                Request(in.Small(2) ? "callHierarchy/incomingCalls" : "callHierarchy/outgoingCalls",
                        Json::Object().Set("item", HierarchyItem(in)));
                break;
            case 21:
                Request("workspace/symbol", Json::Object().Set("query", Json::String(in.Text())));
                break;
            case 22:
                Request("textDocument/documentSymbol", Json::Object().Set("textDocument", Document(in)));
                break;
            case 23:
                Request("textDocument/foldingRange", Json::Object().Set("textDocument", Document(in)));
                break;
            case 24:
            {
                auto documentId = Document(in);
                Request("textDocument/selectionRange", Json::Object()
                                                           .Set("textDocument", std::move(documentId))
                                                           .Set("positions", Json::Array().Push(Position(in))));
                break;
            }
            case 25:
                Request(
                    "textDocument/formatting",
                    Json::Object()
                        .Set("textDocument", Document(in))
                        .Set("options",
                             Json::Object().Set("tabSize", Json::Number(4)).Set("insertSpaces", Json::Boolean(true))));
                break;
            case 26:
            {
                auto documentId = Document(in);
                Request(
                    "textDocument/rangeFormatting",
                    Json::Object()
                        .Set("textDocument", std::move(documentId))
                        .Set("range", Range(in))
                        .Set("options",
                             Json::Object().Set("tabSize", Json::Number(4)).Set("insertSpaces", Json::Boolean(true))));
                break;
            }
            case 27:
                Notify("$/cancelRequest", Json::Object().Set("id", Json::Number(m_NextId + in.Small(3) - 1)));
                break;
            case 28:
            {
                auto documentId = Document(in);
                Notify("workspace/didChangeWatchedFiles",
                       Json::Object().Set("changes",
                                          Json::Array().Push(Json::Object()
                                                                 .Set("uri", Json::String(*documentId.StringAt("uri")))
                                                                 .Set("type", Json::Number(1 + in.Small(3))))));
                break;
            }
            case 29:
                Notify("workspace/didChangeConfiguration",
                       Json::Object().Set(
                           "settings",
                           Json::Object().Set(
                               "agni", Json::Object().Set(
                                           "inlayHints", Json::Object()
                                                             .Set("bindingTypes", Json::Boolean(in.Small(2) != 0))
                                                             .Set("parameterNames", Json::Boolean(in.Small(2) != 0))
                                                             .Set("borrowSources", Json::Boolean(in.Small(2) != 0))))));
                break;
            case 30:
            {
                // Remove or re-add the package root (an outside folder is never touched).
                const auto k_Folder = Json::Object()
                                          .Set("uri", Json::String(Agni::Lsp::PathUri(WorkspaceRoot())))
                                          .Set("name", Json::String("demo"));
                const bool k_Remove = in.Small(2) != 0;
                Notify("workspace/didChangeWorkspaceFolders",
                       Json::Object().Set(
                           "event", Json::Object()
                                        .Set("added", k_Remove ? Json::Array() : Json::Array().Push(k_Folder))
                                        .Set("removed", k_Remove ? Json::Array().Push(k_Folder) : Json::Array())));
                break;
            }
            default:
                Disk(in);
                break;
            }
        }
    }
    auto Finish() -> std::vector<Agni::Lsp::Frame>
    {
        Request("shutdown", Json{});
        Notify("exit", Json::Object());
        std::vector<Agni::Lsp::Frame> frames;
        const auto k_Fatal = Agni::Lsp::TakeFrames(m_Stream, frames);
        if (!k_Fatal.empty())
        {
            frames.push_back({{}, false, k_Fatal});
        }
        frames.push_back({{}, true, {}});
        return frames;
    }
};

// Replay `--echo`: print every server message, to check what a seed reaches.
auto Echo() -> bool&
{
    static bool echo = false;
    return echo;
}
auto SkippedRaw() -> size_t&
{
    static size_t skipped = 0; // raw inputs naming paths outside the scratch package
    return skipped;
}
void Ignore(const std::string& text)
{
    if (Echo())
    {
        std::printf("%s\n", text.c_str());
    }
}
void InternalError(const std::string& what)
{
    Crash("internal error", what);
}
} // namespace

extern "C" auto LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) -> int
{
    static const bool k_Ready = []
    {
        Agni::Lsp::g_TransportHooks.m_Output = Ignore;
        Agni::Lsp::g_TransportHooks.m_Log = Ignore;
        Agni::Lsp::g_TransportHooks.m_InternalError = InternalError;
        Agni::SetErrorLimit(Agni::Lsp::k_MaxDocumentErrors);
        return true;
    }();
    (void)k_Ready;
    ResetWorkspace();
    Session session;
    if (size > 0 && data[0] % 2 == 0)
    {
        if (!session.Raw(data + 1, size - 1))
        {
            ++SkippedRaw();
            return 0;
        }
    }
    else if (size > 0)
    {
        Cursor in(data + 1, size - 1);
        session.Decode(in);
    }
    Agni::Lsp::Inbox inbox;
    inbox.Push(session.Finish());
    (void)Agni::Lsp::Server(inbox).Run();
    return 0;
}

#ifndef AGNI_LIBFUZZER
// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    size_t accepted = 0;
    size_t failed = 0;
    const auto k_Replay = [&](const Fs::path& path) -> bool
    {
        const auto k_Text = Agni::TryReadWholeFile(path);
        if (!k_Text)
        {
            ++failed;
            std::fprintf(stderr, "input %zu failed to read %s: %s\n", accepted + SkippedRaw() + failed,
                         path.string().c_str(), k_Text.error().c_str());
            return false;
        }
        std::vector<uint8_t> bytes(k_Text->size());
        if (!bytes.empty())
        {
            std::memcpy(bytes.data(), k_Text->data(), k_Text->size());
        }
        const size_t k_SkippedBefore = SkippedRaw();
        LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
        if (SkippedRaw() == k_SkippedBefore)
        {
            ++accepted;
        }
        return true;
    };
    bool ok = true;
    for (int i = 1; i < argc && ok; ++i)
    {
        const Fs::path k_Path = argv[i];
        std::error_code ec;
        if (k_Path == "--echo")
        {
            Echo() = true;
        }
        else if (Fs::is_directory(k_Path, ec))
        {
            const Fs::recursive_directory_iterator k_End;
            for (Fs::recursive_directory_iterator it(k_Path, ec); !ec && it != k_End; it.increment(ec))
            {
                std::error_code fileEc;
                if (it->is_regular_file(fileEc) && !k_Replay(it->path()))
                {
                    ok = false;
                    break;
                }
            }
            if (ec)
            {
                ++failed;
                std::fprintf(stderr, "input %zu failed to walk %s: %s\n", accepted + SkippedRaw() + failed,
                             k_Path.string().c_str(), ec.message().c_str());
                ok = false;
            }
        }
        else if (!k_Replay(k_Path))
        {
            ok = false;
        }
    }
    const size_t k_Skipped = SkippedRaw();
    std::error_code error;
    Fs::remove_all(WorkspaceRoot(), error);
    std::printf("replayed %zu lsp sessions (%zu accepted, %zu skipped: outside paths, %zu failed)\n",
                accepted + k_Skipped + failed, accepted, k_Skipped, failed);
    return (ok && accepted > 0 && failed == 0) ? 0 : 1;
}
#endif
