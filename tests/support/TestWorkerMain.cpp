#include "CompilerTestSession.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

#include "support/json_escape/JsonEscape.hpp"

namespace Agni
{
namespace
{

constexpr uint32_t k_MaxFrameBytes = 16U * 1024U * 1024U;

auto ReadExact(void* dst, size_t count) -> bool
{
    return count == 0 || std::fread(dst, 1, count, stdin) == count;
}

auto WriteExact(const void* src, size_t count) -> bool
{
    return count == 0 || std::fwrite(src, 1, count, stdout) == count;
}

auto ReadFrame(std::string& payload) -> bool
{
    std::array<uint8_t, 4> hdr{};
    if (!ReadExact(hdr.data(), hdr.size()))
    {
        return false;
    }
    const uint32_t k_Len = static_cast<uint32_t>(hdr[0]) | (static_cast<uint32_t>(hdr[1]) << 8U) |
                           (static_cast<uint32_t>(hdr[2]) << 16U) | (static_cast<uint32_t>(hdr[3]) << 24U);
    if (k_Len > k_MaxFrameBytes)
    {
        return false;
    }
    payload.resize(k_Len);
    return ReadExact(payload.data(), k_Len);
}

auto WriteFrame(std::string_view payload) -> bool
{
    if (payload.size() > k_MaxFrameBytes)
    {
        return false;
    }
    const auto k_Len = static_cast<uint32_t>(payload.size());
    const std::array<uint8_t, 4> k_Hdr = {
        static_cast<uint8_t>(k_Len & 0xFFU),
        static_cast<uint8_t>((k_Len >> 8U) & 0xFFU),
        static_cast<uint8_t>((k_Len >> 16U) & 0xFFU),
        static_cast<uint8_t>((k_Len >> 24U) & 0xFFU),
    };
    if (!WriteExact(k_Hdr.data(), k_Hdr.size()) || !WriteExact(payload.data(), payload.size()))
    {
        return false;
    }
    return std::fflush(stdout) == 0;
}

auto StageName(TestStage stage) -> const char*
{
    switch (stage)
    {
    case TestStage::Lex:
        return "lex";
    case TestStage::Parse:
        return "parse";
    case TestStage::Check:
        return "check";
    case TestStage::Borrow:
        return "borrow";
    case TestStage::Lint:
        return "lint";
    }
    return "borrow";
}

auto ParseStage(std::string_view name) -> TestStage
{
    if (name == "lex")
    {
        return TestStage::Lex;
    }
    if (name == "parse")
    {
        return TestStage::Parse;
    }
    if (name == "check")
    {
        return TestStage::Check;
    }
    if (name == "lint")
    {
        return TestStage::Lint;
    }
    return TestStage::Borrow;
}

// Simple line-oriented key=value payload parser inside a binary length-prefixed frame:
// Every message has header lines `key=value\n`, optional `source_len=<N>\n` followed by
// `\n` and exact N raw bytes of source (preserves NUL, invalid UTF-8, CRLF, arbitrary text).
struct ParsedMessage
{
    std::string m_Type;
    std::string m_RequestId;
    std::string m_CaseId;
    std::string m_Path = "fixture.agni";
    std::string m_Target;
    std::string m_Stage = "borrow";
    std::string m_Language;
    std::string m_Source;
    uint64_t m_Generation = 1;
    bool m_DenyWarnings = false;
    bool m_StrictBuild = false;
    bool m_CrashAfterBegan = false;
    bool m_Valid = false;
};

auto ParseMessage(std::string_view frame) -> ParsedMessage
{
    ParsedMessage msg;
    size_t pos = 0;
    size_t sourceLen = 0;
    bool hasSourceLen = false;

    while (pos < frame.size())
    {
        const size_t k_Nl = frame.find('\n', pos);
        if (k_Nl == std::string_view::npos)
        {
            return msg;
        }
        const std::string_view k_Line = frame.substr(pos, k_Nl - pos);
        pos = k_Nl + 1;
        if (k_Line.empty())
        {
            break;
        }
        const size_t k_Eq = k_Line.find('=');
        if (k_Eq == std::string_view::npos)
        {
            return msg;
        }
        const std::string_view k_Key = k_Line.substr(0, k_Eq);
        const std::string_view k_Val = k_Line.substr(k_Eq + 1);
        if (k_Key == "type")
        {
            msg.m_Type = std::string(k_Val);
        }
        else if (k_Key == "request_id")
        {
            msg.m_RequestId = std::string(k_Val);
        }
        else if (k_Key == "case_id")
        {
            msg.m_CaseId = std::string(k_Val);
        }
        else if (k_Key == "path")
        {
            msg.m_Path = std::string(k_Val);
        }
        else if (k_Key == "target")
        {
            msg.m_Target = std::string(k_Val);
        }
        else if (k_Key == "stage")
        {
            msg.m_Stage = std::string(k_Val);
        }
        else if (k_Key == "language")
        {
            msg.m_Language = std::string(k_Val);
        }
        else if (k_Key == "deny_warnings")
        {
            msg.m_DenyWarnings = (k_Val == "1" || k_Val == "true");
        }
        else if (k_Key == "strict_build")
        {
            msg.m_StrictBuild = (k_Val == "1" || k_Val == "true");
        }
        else if (k_Key == "generation")
        {
            msg.m_Generation = std::strtoull(std::string(k_Val).c_str(), nullptr, 10);
        }
        else if (k_Key == "crash_after_began")
        {
            msg.m_CrashAfterBegan = (k_Val == "1" || k_Val == "true");
        }
        else if (k_Key == "source_len")
        {
            sourceLen = static_cast<size_t>(std::strtoull(std::string(k_Val).c_str(), nullptr, 10));
            hasSourceLen = true;
        }
    }

    if (hasSourceLen)
    {
        if (frame.size() - pos != sourceLen)
        {
            return msg;
        }
        msg.m_Source.assign(frame.data() + pos, sourceLen);
    }
    msg.m_Valid = !msg.m_Type.empty();
    return msg;
}

auto FormatCompletedJson(const ParsedMessage& req, const CaseObservation& obs, uint64_t generation) -> std::string
{
    std::string out =
        "{\"type\":\"Completed\",\"schema\":\"agni-test-worker/1\",\"generation\":" + std::to_string(generation) +
        ",\"request_id\":" + Support::JsonString(req.m_RequestId) +
        ",\"case_id\":" + Support::JsonString(obs.m_CaseId) + ",\"outcome\":" + Support::JsonString(obs.m_Outcome) +
        ",\"succeeded\":" + (obs.m_Succeeded ? "true" : "false") +
        ",\"cancelled\":" + (obs.m_Cancelled ? "true" : "false") +
        ",\"stage\":" + Support::JsonString(StageName(obs.m_StageReached)) +
        ",\"target\":" + Support::JsonString(obs.m_TargetResolved) +
        ",\"borrow_work\":" + std::to_string(obs.m_BorrowWork) +
        ",\"elapsed_us\":" + std::to_string(obs.m_ElapsedMicros) + ",\"epoch\":" + std::to_string(obs.m_Epoch) +
        ",\"audit_clean\":" + (obs.m_Audit.IsClean() ? "true" : "false") + ",\"diagnostics\":[";
    for (size_t i = 0; i < obs.m_Diagnostics.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        const auto& d = obs.m_Diagnostics[i];
        out += "{\"code\":" + Support::JsonString(d.m_Code) + ",\"severity\":" + Support::JsonString(d.m_Severity) +
               ",\"rule\":" + Support::JsonString(d.m_Rule) + ",\"message\":" + Support::JsonString(d.m_Message) +
               ",\"file\":" + Support::JsonString(d.m_File) + ",\"start\":" + std::to_string(d.m_Start) +
               ",\"end\":" + std::to_string(d.m_End) + ",\"line\":" + std::to_string(d.m_Line) +
               ",\"column\":" + std::to_string(d.m_Column) + "}";
    }
    out += "]}";
    return out;
}

} // namespace
} // namespace Agni

// NOLINTNEXTLINE(misc-const-correctness)
auto main(int argc, char** argv) -> int
{
#if defined(_WIN32)
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
    uint64_t generation = 1;
    if (argc >= 2)
    {
        generation = std::strtoull(argv[1], nullptr, 10);
        if (generation == 0)
        {
            generation = 1;
        }
    }

    const std::string k_Ready =
        "{\"type\":\"Ready\",\"schema\":\"agni-test-worker/1\",\"generation\":" + std::to_string(generation) +
        ",\"max_frame_bytes\":" + std::to_string(Agni::k_MaxFrameBytes) +
        ",\"capabilities\":[\"lex\",\"parse\",\"check\",\"borrow\",\"lint\"]}";
    if (!Agni::WriteFrame(k_Ready))
    {
        return 1;
    }

    Agni::CompilerTestSession session;
    std::string frame;
    while (Agni::ReadFrame(frame))
    {
        const auto k_Msg = Agni::ParseMessage(frame);
        if (!k_Msg.m_Valid)
        {
            (void)Agni::WriteFrame("{\"type\":\"Error\",\"reason\":\"malformed_frame\"}");
            return 2;
        }
        if (k_Msg.m_Type == "Retire")
        {
            (void)Agni::WriteFrame("{\"type\":\"Retired\",\"generation\":" + std::to_string(generation) + "}");
            return 0;
        }
        if (k_Msg.m_Type == "Reset")
        {
            const auto k_Audit = session.ResetAndAudit();
            const std::string k_Ack = "{\"type\":\"ResetAck\",\"generation\":" + std::to_string(generation) +
                                      ",\"epoch\":" + std::to_string(k_Audit.m_Epoch) +
                                      ",\"clean\":" + (k_Audit.IsClean() ? "true" : "false") + "}";
            if (!Agni::WriteFrame(k_Ack))
            {
                return 1;
            }
            if (!k_Audit.IsClean())
            {
                return 3;
            }
            continue;
        }
        if (k_Msg.m_Type == "Run")
        {
            const std::string k_Began = "{\"type\":\"Began\",\"generation\":" + std::to_string(generation) +
                                        ",\"request_id\":" + Agni::Support::JsonString(k_Msg.m_RequestId) +
                                        ",\"case_id\":" + Agni::Support::JsonString(k_Msg.m_CaseId) + "}";
            if (!Agni::WriteFrame(k_Began))
            {
                return 1;
            }
            if (k_Msg.m_CrashAfterBegan)
            {
                std::_Exit(99);
            }
            Agni::TestRequest req;
            req.m_CaseId = k_Msg.m_CaseId;
            req.m_Fixture.m_Path = k_Msg.m_Path;
            req.m_Fixture.m_TargetName = k_Msg.m_Target;
            req.m_Fixture.m_Source = k_Msg.m_Source;
            req.m_Stage = Agni::ParseStage(k_Msg.m_Stage);
            if (!k_Msg.m_Language.empty())
            {
                if (const auto k_Mode = Agni::ParseLanguageMode(k_Msg.m_Language))
                {
                    req.m_LanguageMode = *k_Mode;
                }
            }
            req.m_DenyWarnings = k_Msg.m_DenyWarnings;
            req.m_StrictBuild = k_Msg.m_StrictBuild;
            const auto k_Obs = session.Run(req);
            if (!Agni::WriteFrame(Agni::FormatCompletedJson(k_Msg, k_Obs, generation)))
            {
                return 1;
            }
            continue;
        }
        (void)Agni::WriteFrame("{\"type\":\"Error\",\"reason\":\"unknown_type\"}");
        return 4;
    }
    return 0;
}
