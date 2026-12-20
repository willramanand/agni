// Unit tests for the rejected-IR report (src/ir_failure.cpp): excerpt, bounded dump, fault kinds.
#include "backend/IrFailure.hpp"

#include "platform/Crash.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
void write(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

void excerpt() {
    using Agni::ir_error_excerpt;
    const std::string staged = "C:\\cache\\slot\\staging\\module.ll";
    auto text = ir_error_excerpt("note: first\n" + staged +
                                     ":3:1: error: expected top-level entity\nnext error: line\n",
                                 staged, "failed-module.ll");
    require(text == "failed-module.ll:3:1: error: expected top-level entity",
            "excerpt is the first error line with the dump name: " + text);
    // The generic spelling of the staged path is replaced too.
    text = ir_error_excerpt("C:/cache/slot/staging/module.ll:1:1: error: x\n", staged,
                            "failed-module.ll");
    require(text == "failed-module.ll:1:1: error: x", "generic staged path replaced: " + text);
    // Bytes outside printable ASCII become '?'; CR is dropped with the line end.
    text = ir_error_excerpt(std::string("error: \x1b[31mred\xc3\xa9\tx\r\n"), staged,
                            "failed-module.ll");
    require(text == "error: ?[31mred???x", "excerpt sanitized: " + text);
    // At most `limit` bytes.
    text = ir_error_excerpt("error: " + std::string(5000, 'a') + "\n", staged, "failed-module.ll");
    require(text.size() == 512, "excerpt capped at 512 bytes");
    text = ir_error_excerpt("error: abcdef\n", staged, "failed-module.ll", 9);
    require(text == "error: ab", "excerpt capped at the given limit: " + text);
    require(ir_error_excerpt("no errors here\n", staged, "failed-module.ll").empty(),
            "no error line, no excerpt");
}

void dump(const fs::path& root) {
    using Agni::failed_ir_path;
    using Agni::try_save_failed_ir;
    fs::remove_all(root);
    const auto slot = root / "slot", staging = slot / "staging";
    fs::create_directories(staging);
    const auto target = failed_ir_path(slot);
    require(target.parent_path() == slot && target.filename() == "failed-module.ll",
            "the dump is one fixed name inside the cache slot");

    // Moved whole.
    const auto staged = staging / "module.ll";
    write(staged, "define void @f() {\n  ret void\n}\n");
    const auto first = try_save_failed_ir(staged, target);
    require(first.has_value(),
            first.has_value() ? "" : "small module save failed: " + first.error());
    require(read(target) == "define void @f() {\n  ret void\n}\n", "small module saved whole");
    require(!fs::exists(staged), "small module moved, not copied");

    // No size cap (the old one truncated past 32 MiB): a 33 MiB module is kept whole.
    const std::string big(size_t{33} << 20, 'x');
    write(staged, big);
    const auto large = try_save_failed_ir(staged, target);
    require(large.has_value(),
            large.has_value() ? "" : "large module save failed: " + large.error());
    require(read(target) == big, "large module saved whole");
    require(!fs::exists(staged), "large module moved, not copied");

    // A later dump replaces the earlier one: one dump per slot.
    write(staged, "second\n");
    const auto second = try_save_failed_ir(staged, target);
    require(second.has_value(),
            second.has_value() ? "" : "second dump save failed: " + second.error());
    require(read(target) == "second\n", "second dump replaces the first");
    size_t files = 0;
    for (const auto& entry : fs::directory_iterator(slot)) {
        files += entry.is_regular_file();
    }
    require(files == 1, "exactly one file in the slot after two dumps");
    fs::remove_all(root);
}

// The LLVM fatal handler's reason escaping (crash.cpp): allocation-free, chunked through a fixed
// buffer, JSON body or plain text, always printable ASCII.
std::string escaped(const char* reason, bool json, size_t* largest = nullptr) {
    struct Collect {
        std::string text;
        size_t largest = 0;
    } collect;
    Agni::EscapeFatalReason(
        reason, json,
        [](void* context, const char* data, size_t size) {
            auto& into = *static_cast<Collect*>(context);
            into.text.append(data, size);
            into.largest = size > into.largest ? size : into.largest;
        },
        &collect);
    if (largest) {
        *largest = collect.largest;
    }
    return collect.text;
}
void fatal_reason() {
    const char* reason = "a\"b\\c\n\r\t\x01\x7f\xc3\xa9 z";
    require(escaped(reason, true) == "a\\\"b\\\\c\\n\\r\\t\\u0001??? z",
            "json reason: " + escaped(reason, true));
    require(escaped(reason, false) == "a\"b\\c??????? z",
            "plain reason: " + escaped(reason, false));
    require(escaped(nullptr, true).empty() && escaped("", false).empty(), "empty reason");
    // Longer than the buffer: whole, in chunks no larger than it.
    const std::string long_reason(1000, '"');
    size_t largest = 0;
    const auto long_text = escaped(long_reason.c_str(), true, &largest);
    require(long_text.size() == 2000 && long_text.find_first_not_of("\\\"") == std::string::npos,
            "long reason kept whole");
    require(largest > 0 && largest <= 256, "chunks bounded by the fixed buffer");
}

void fault_kinds() {
    using Agni::IrFault;
    require(Agni::ir_fault(std::string("ir-text")) == IrFault::Text, "ir-text");
    require(Agni::ir_fault(std::string("ir-verify")) == IrFault::Verify, "ir-verify");
    require(Agni::ir_fault(std::string("ir-type")) == IrFault::Type, "ir-type");
    require(Agni::ir_fault(std::string("ir-width")) == IrFault::Width, "ir-width");
    require(Agni::ir_fault(std::string("sink-mismatch")) == IrFault::SinkMismatch, "sink-mismatch");
    require(Agni::ir_fault(std::string("llvm-fatal")) == IrFault::LlvmFatal, "llvm-fatal");
    require(Agni::ir_fault(std::string("llvm-crash")) == IrFault::LlvmCrash, "llvm-crash");
    require(Agni::ir_fault(std::string("llvm-abort")) == IrFault::LlvmAbort, "llvm-abort");
    require(Agni::ir_fault(std::nullopt) == IrFault::None, "unset");
    require(Agni::ir_fault(std::string("IR-TEXT")) == IrFault::None, "exact spelling only");
    std::string ir = "; module\n";
    Agni::inject_ir_fault(ir, IrFault::None);
    require(ir == "; module\n", "no fault, no change");
    Agni::inject_ir_fault(ir, IrFault::SinkMismatch);
    require(ir == "; module\n", "sink-mismatch leaves the written IR alone");
    Agni::inject_ir_fault(ir, IrFault::Verify);
    require(ir == "; module\n", "ir-verify is injected by lowering, not into the text");
    Agni::inject_sink_fault(ir, IrFault::None);
    require(ir == "; module\n", "no sink fault, no change");
    Agni::inject_sink_fault(ir, IrFault::SinkMismatch);
    require(ir != "; module\n", "sink-mismatch changes the checked text");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) {
            throw std::runtime_error("usage: crux-ir-failure-tests WORK");
        }
        excerpt();
        dump(fs::path(argv[1]));
        fault_kinds();
        fatal_reason();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ir-failure: %s\n", error.what());
        return 1;
    }
    std::puts("ir-failure: ok");
    return 0;
}
