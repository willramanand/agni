#pragma once

#include <charconv>
#include <cstddef>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace Agni
{

struct Constant;
struct Expr;
struct GenericParam;
struct Stmt;

template <typename Int>
inline void AppendSurfaceInt(std::string& out, Int v)
{
    char buf[32];
    const auto k_Result = std::to_chars(buf, buf + sizeof(buf), v);
    if (k_Result.ec == std::errc{})
    {
        out.append(buf, static_cast<size_t>(k_Result.ptr - buf));
    }
}

inline void AppendSurfaceBool(std::string& out, bool b)
{
    out.push_back(b ? '1' : '0');
}

void AppendGenericNames(std::string& out, const std::vector<GenericParam>& generics);
void CompositeConstantText(const Expr& e, std::string& out);
void AppendConstantValueText(std::string& out, const Constant& c);

// L-7 slice 5 (D1079): a const fn's checked body as interface text. Importers
// run it at compile time (constants, array lengths, static_assert), so editing
// it must rekey them. Locals spell their first-use order, not their checker
// symbol (an unrelated edit renumbers those).
struct ConstFnSpeller
{
    std::string& m_Out;
    std::unordered_map<int, int> m_Locals;
    void Symbol(int s);
    void SpellExpr(const Expr& e);
    void SpellStmt(const Stmt& st);
};

} // namespace Agni
