#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{
struct EmitSourceBlock
{
    std::string m_File;
    std::size_t m_Line = 0;
    std::size_t m_Col = 0;
    std::string m_Symbol;
    std::string m_Text;
};

struct EmitArtifactBlocks
{
    std::string m_Kind;
    std::vector<EmitSourceBlock> m_Blocks;
};

auto ParseLlvmIrSourceMapBlocks(std::string_view llvmIr) -> std::vector<EmitSourceBlock>;
auto ParseAsmSourceMapBlocks(std::string_view asmText) -> std::vector<EmitSourceBlock>;

auto FormatEmitSourceMapJson(std::string_view kind, std::string_view target, int optLevel,
                             const std::vector<EmitSourceBlock>& blocks) -> std::string;
auto FormatMultiEmitSourceMapJson(std::string_view target, int optLevel,
                                  const std::vector<EmitArtifactBlocks>& artifacts) -> std::string;

auto BuildLlvmIrSourceMapJson(std::string_view llvmIr, std::string_view target, int optLevel) -> std::string;
auto BuildAsmSourceMapJson(std::string_view asmText, std::string_view target, int optLevel) -> std::string;
} // namespace Agni
