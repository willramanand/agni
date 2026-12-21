// Unit tests for the rejected-IR report (src/ir_failure.cpp): excerpt, bounded dump, fault kinds.
#include "backend/IrFailure.hpp"

#include "platform/Crash.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace Fs = std::filesystem;

namespace
{
void Require(bool condition, const std::string& message)
{
    if (!condition)
    {
        std::fprintf(stderr, "ir-failure: %s\n", message.c_str());
        std::fflush(stderr);
        std::exit(1);
    }
}
auto Read(const Fs::path& path) -> std::string
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
void Write(const Fs::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary);
    out << text;
}

void Excerpt()
{
    using Agni::IrErrorExcerpt;
    const std::string k_Staged = "C:\\cache\\slot\\staging\\module.ll";
    auto text =
        IrErrorExcerpt("note: first\n" + k_Staged + ":3:1: error: expected top-level entity\nnext error: line\n",
                       k_Staged, "failed-module.ll");
    Require(text == "failed-module.ll:3:1: error: expected top-level entity",
            "excerpt is the first error line with the dump name: " + text);
    // The generic spelling of the staged path is replaced too.
    text = IrErrorExcerpt("C:/cache/slot/staging/module.ll:1:1: error: x\n", k_Staged, "failed-module.ll");
    Require(text == "failed-module.ll:1:1: error: x", "generic staged path replaced: " + text);
    // Bytes outside printable ASCII become '?'; CR is dropped with the line end.
    text = IrErrorExcerpt(std::string("error: \x1b[31mred\xc3\xa9\tx\r\n"), k_Staged, "failed-module.ll");
    Require(text == "error: ?[31mred???x", "excerpt sanitized: " + text);
    // At most `limit` bytes.
    text = IrErrorExcerpt("error: " + std::string(5000, 'a') + "\n", k_Staged, "failed-module.ll");
    Require(text.size() == 512, "excerpt capped at 512 bytes");
    text = IrErrorExcerpt("error: abcdef\n", k_Staged, "failed-module.ll", 9);
    Require(text == "error: ab", "excerpt capped at the given limit: " + text);
    Require(IrErrorExcerpt("no errors here\n", k_Staged, "failed-module.ll").empty(), "no error line, no excerpt");
}

void Dump(const Fs::path& root)
{
    using Agni::FailedIrPath;
    using Agni::TrySaveFailedIr;
    Fs::remove_all(root);
    const auto k_Slot = root / "slot";
    const auto k_Staging = k_Slot / "staging";
    Fs::create_directories(k_Staging);
    const auto k_Target = FailedIrPath(k_Slot);
    Require(k_Target.parent_path() == k_Slot && k_Target.filename() == "failed-module.ll",
            "the dump is one fixed name inside the cache slot");

    // Moved whole.
    const auto k_Staged = k_Staging / "module.ll";
    Write(k_Staged, "define void @f() {\n  ret void\n}\n");
    const auto k_First = TrySaveFailedIr(k_Staged, k_Target);
    Require(k_First.has_value(), k_First.has_value() ? "" : "small module save failed: " + k_First.error());
    Require(Read(k_Target) == "define void @f() {\n  ret void\n}\n", "small module saved whole");
    Require(!Fs::exists(k_Staged), "small module moved, not copied");

    // No size cap (the old one truncated past 32 MiB): a 33 MiB module is kept whole.
    const std::string k_Big(size_t{33} << 20U, 'x');
    Write(k_Staged, k_Big);
    const auto k_Large = TrySaveFailedIr(k_Staged, k_Target);
    Require(k_Large.has_value(), k_Large.has_value() ? "" : "large module save failed: " + k_Large.error());
    Require(Read(k_Target) == k_Big, "large module saved whole");
    Require(!Fs::exists(k_Staged), "large module moved, not copied");

    // A later dump replaces the earlier one: one dump per slot.
    Write(k_Staged, "second\n");
    const auto k_Second = TrySaveFailedIr(k_Staged, k_Target);
    Require(k_Second.has_value(), k_Second.has_value() ? "" : "second dump save failed: " + k_Second.error());
    Require(Read(k_Target) == "second\n", "second dump replaces the first");
    size_t files = 0;
    for (const auto& entry : Fs::directory_iterator(k_Slot))
    {
        files += entry.is_regular_file();
    }
    Require(files == 1, "exactly one file in the slot after two dumps");
    Fs::remove_all(root);
}

// The LLVM fatal handler's reason escaping (crash.cpp): allocation-free, chunked through a fixed
// buffer, JSON body or plain text, always printable ASCII.
auto Escaped(const char* reason, bool json, size_t* largest = nullptr) -> std::string
{
    struct Collect
    {
        std::string m_Text;
        size_t m_Largest = 0;
    } collect;
    Agni::EscapeFatalReason(
        reason, json,
        [](void* context, const char* data, size_t size)
        {
            auto& into = *static_cast<Collect*>(context);
            into.m_Text.append(data, size);
            into.m_Largest = size > into.m_Largest ? size : into.m_Largest;
        },
        &collect);
    if (largest)
    {
        *largest = collect.m_Largest;
    }
    return collect.m_Text;
}
void FatalReason()
{
    const char* reason = "a\"b\\c\n\r\t\x01\x7f\xc3\xa9 z";
    Require(Escaped(reason, true) == "a\\\"b\\\\c\\n\\r\\t\\u0001??? z", "json reason: " + Escaped(reason, true));
    Require(Escaped(reason, false) == "a\"b\\c??????? z", "plain reason: " + Escaped(reason, false));
    Require(Escaped(nullptr, true).empty() && Escaped("", false).empty(), "empty reason");
    // Longer than the buffer: whole, in chunks no larger than it.
    const std::string k_LongReason(1000, '"');
    size_t largest = 0;
    const auto k_LongText = Escaped(k_LongReason.c_str(), true, &largest);
    Require(k_LongText.size() == 2000 && k_LongText.find_first_not_of("\\\"") == std::string::npos,
            "long reason kept whole");
    Require(largest > 0 && largest <= 256, "chunks bounded by the fixed buffer");
}

void FaultKinds()
{
    using Agni::IrFault;
    Require(Agni::ParseIrFault(std::string("ir-text")) == IrFault::Text, "ir-text");
    Require(Agni::ParseIrFault(std::string("ir-verify")) == IrFault::Verify, "ir-verify");
    Require(Agni::ParseIrFault(std::string("ir-type")) == IrFault::Type, "ir-type");
    Require(Agni::ParseIrFault(std::string("ir-width")) == IrFault::Width, "ir-width");
    Require(Agni::ParseIrFault(std::string("sink-mismatch")) == IrFault::SinkMismatch, "sink-mismatch");
    Require(Agni::ParseIrFault(std::string("llvm-fatal")) == IrFault::LlvmFatal, "llvm-fatal");
    Require(Agni::ParseIrFault(std::string("llvm-crash")) == IrFault::LlvmCrash, "llvm-crash");
    Require(Agni::ParseIrFault(std::string("llvm-abort")) == IrFault::LlvmAbort, "llvm-abort");
    Require(Agni::ParseIrFault(std::nullopt) == IrFault::None, "unset");
    Require(Agni::ParseIrFault(std::string("IR-TEXT")) == IrFault::None, "exact spelling only");
    std::string ir = "; module\n";
    Agni::InjectIrFault(ir, IrFault::None);
    Require(ir == "; module\n", "no fault, no change");
    Agni::InjectIrFault(ir, IrFault::SinkMismatch);
    Require(ir == "; module\n", "sink-mismatch leaves the written IR alone");
    Agni::InjectIrFault(ir, IrFault::Verify);
    Require(ir == "; module\n", "ir-verify is injected by lowering, not into the text");
    Agni::InjectSinkFault(ir, IrFault::None);
    Require(ir == "; module\n", "no sink fault, no change");
    Agni::InjectSinkFault(ir, IrFault::SinkMismatch);
    Require(ir != "; module\n", "sink-mismatch changes the checked text");
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- standard main signature
auto main(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        std::fprintf(stderr, "ir-failure: usage: agni-ir-failure-tests WORK\n");
        return 1;
    }
    Excerpt();
    Dump(Fs::path(argv[1]));
    FaultKinds();
    FatalReason();
    std::puts("ir-failure: ok");
    return 0;
}
