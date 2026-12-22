#include "sema/surface/Describe.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/surface/DescribeInternal.hpp"
#include "Target.hpp"

namespace Agni
{

auto DescribeInterface(const Program& program, size_t unitIdx) -> std::expected<SplitInterfaceText, std::string>
{
    const Module& module = program.m_Units[unitIdx]->m_Module;
    SplitInterfaceText parts;
    parts.m_Decl.reserve(256 + module.m_Functions.size() * 64 + module.m_Structures.size() * 64);
    parts.m_Layout.reserve(128 + module.m_Structures.size() * 64);
    parts.m_BorrowExport.reserve(128 + module.m_Functions.size() * 32);
    parts.m_InlineBody.reserve(128 + module.m_Functions.size() * 32);

    parts.m_Decl += module.m_Name;
    parts.m_Decl.push_back('\n');

    const auto k_AppendDirectives =
        [](std::string& dst, const std::vector<BuiltinAnnotation>& list, bool layoutOnly, bool skipLayout)
    {
        for (const auto& a : list)
        {
            const bool k_IsLayout = a.m_Space == "layout";
            if ((layoutOnly && !k_IsLayout) || (skipLayout && k_IsLayout))
            {
                continue;
            }
            dst += " @";
            dst += a.m_Space;
            dst += "::";
            dst += a.m_Name;
            if (a.m_Number)
            {
                dst.push_back('(');
                AppendSurfaceInt(dst, *a.m_Number);
                dst.push_back(')');
            }
            else if (a.m_Text)
            {
                dst += "(\"";
                AppendSurfaceInt(dst, a.m_Text->size());
                dst.push_back(':');
                dst += *a.m_Text;
                dst.push_back('"');
                for (const auto& more : a.m_MoreTexts)
                {
                    dst += ",\"";
                    AppendSurfaceInt(dst, more.size());
                    dst.push_back(':');
                    dst += more;
                    dst.push_back('"');
                }
                dst.push_back(')');
            }
        }
    };
    const auto k_AppendUserAnns = [](std::string& dst, const std::vector<UserAnnotation>& list)
    {
        for (const auto& ua : list)
        {
            if (!ua.m_ResolvedStruct.empty())
            {
                dst += " @@";
                dst += ua.m_ResolvedStruct;
                dst.push_back('=');
                dst += ua.m_CanonicalValue;
            }
        }
    };
    const auto k_AppendCaps = [&](const Caps& storage, const Type& t, const CapFormulas& formulas, bool isGeneric,
                                  std::string_view kindTag, std::string_view nm)
    {
        parts.m_Layout += kindTag;
        parts.m_Layout += nm;
        parts.m_Layout += " copyable=";
        AppendSurfaceBool(parts.m_Layout, storage.m_Copyable);
        parts.m_Layout += " cleanup=";
        AppendSurfaceBool(parts.m_Layout, storage.m_Cleanup);
        parts.m_Layout += " plain=";
        AppendSurfaceBool(parts.m_Layout, storage.m_Plain);
        parts.m_Layout += " zero_valid=";
        AppendSurfaceBool(parts.m_Layout, storage.m_ZeroValid);
        parts.m_Layout.push_back('\n');

        parts.m_Decl += " results=";
        AppendSurfaceBool(parts.m_Decl, t.ContainsResult());

        parts.m_BorrowExport += kindTag;
        parts.m_BorrowExport += nm;
        parts.m_BorrowExport += " released_linear=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_ReleasedLinear);
        parts.m_BorrowExport += " interior=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_Interior);
        parts.m_BorrowExport += " borrows=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_Borrows);
        parts.m_BorrowExport += " mutable_borrows=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_MutableBorrows);
        parts.m_BorrowExport += " loan_drop=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_LoanDrop);
        parts.m_BorrowExport += " share=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_Share);
        parts.m_BorrowExport += " transfer=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_Transfer);
        parts.m_BorrowExport += " reload_safe=";
        AppendSurfaceBool(parts.m_BorrowExport, storage.m_ReloadSafe);
        parts.m_BorrowExport += " strict_promises=";
        AppendSurfaceBool(parts.m_BorrowExport, k_StrictCapabilityPromises);
        if (isGeneric && formulas.m_Valid)
        {
            parts.m_BorrowExport += " formulas=";
            parts.m_BorrowExport += formulas.CanonicalText();
        }
    };
    const auto k_AppendCapContracts = [&](const auto& decl)
    {
        if (decl.m_NotShare)
        {
            parts.m_BorrowExport += " !share";
        }
        if (decl.m_NotTransfer)
        {
            parts.m_BorrowExport += " !transfer";
        }
        if (decl.m_NotReloadSafe)
        {
            parts.m_BorrowExport += " !reload_safe";
        }
        if (decl.m_NotCopy)
        {
            parts.m_BorrowExport += " !copy";
        }
        if (decl.m_PromisedCopy)
        {
            parts.m_BorrowExport += " promised_copy";
            if (!decl.m_CopyNeeds.empty())
            {
                parts.m_BorrowExport.push_back('[');
                for (const uint8_t k_Need : decl.m_CopyNeeds)
                {
                    AppendSurfaceInt(parts.m_BorrowExport, k_Need);
                    parts.m_BorrowExport.push_back(',');
                }
                parts.m_BorrowExport.push_back(']');
            }
        }
        if (decl.m_PromisedPlain)
        {
            parts.m_BorrowExport += " promised_plain";
            if (!decl.m_PlainNeeds.empty())
            {
                parts.m_BorrowExport.push_back('[');
                for (const uint8_t k_Need : decl.m_PlainNeeds)
                {
                    AppendSurfaceInt(parts.m_BorrowExport, k_Need);
                    parts.m_BorrowExport.push_back(',');
                }
                parts.m_BorrowExport.push_back(']');
            }
        }
        parts.m_BorrowExport.push_back('\n');
    };

    for (const auto& enumeration : module.m_Enumerations)
    {
        parts.m_Decl += "enum ";
        parts.m_Decl += enumeration.m_Name;
        AppendGenericNames(parts.m_Decl, enumeration.m_Generics);
        parts.m_Decl += " public=";
        AppendSurfaceBool(parts.m_Decl, enumeration.m_PublicSymbol);
        k_AppendCaps(enumeration.m_Type.Caps(), enumeration.m_Type, enumeration.m_CapFormulas,
                     !enumeration.m_Generics.empty(), "enum ", enumeration.m_Name);
        k_AppendCapContracts(enumeration);
        parts.m_Layout += "enum ";
        parts.m_Layout += enumeration.m_Name;
        parts.m_Layout += " drop=";
        AppendSurfaceBool(parts.m_Layout, enumeration.m_Destructor != nullptr);
        k_AppendDirectives(parts.m_Layout, enumeration.m_Annotations, true, false);
        parts.m_Layout.push_back('\n');
        if (enumeration.m_Linear)
        {
            parts.m_Decl += " linear";
        }
        if (enumeration.m_RefEnum)
        {
            parts.m_Decl += " ref";
        }
        k_AppendDirectives(parts.m_Decl, enumeration.m_Annotations, false, true);
        k_AppendUserAnns(parts.m_Decl, enumeration.m_UserAnnotations);
        parts.m_Decl += " {";
        for (const auto& variant : enumeration.m_Variants)
        {
            parts.m_Decl += variant.m_Name;
            if (variant.m_Inactive)
            {
                parts.m_Decl += " off";
            }
            k_AppendUserAnns(parts.m_Decl, variant.m_UserAnnotations);
            parts.m_Decl += variant.m_Wraps ? " wraps{" : "{";
            for (const auto& field : variant.m_Fields)
            {
                parts.m_Decl += field.m_Name;
                parts.m_Decl.push_back(':');
                parts.m_Decl += field.m_Type.m_Name.Str();
                parts.m_Decl += " public=";
                AppendSurfaceBool(parts.m_Decl, field.m_PublicSymbol);
                k_AppendUserAnns(parts.m_Decl, field.m_UserAnnotations);
                parts.m_Decl.push_back(';');
            }
            parts.m_Decl.push_back('}');
        }
        parts.m_Decl += "}\n";
    }
    for (const auto& structure : module.m_Structures)
    {
        parts.m_Decl += "struct ";
        parts.m_Decl += structure.m_Name;
        AppendGenericNames(parts.m_Decl, structure.m_Generics);
        parts.m_Decl += " public=";
        AppendSurfaceBool(parts.m_Decl, structure.m_PublicSymbol);
        k_AppendCaps(structure.m_Type.Caps(), structure.m_Type, structure.m_CapFormulas, !structure.m_Generics.empty(),
                     "struct ", structure.m_Name);
        k_AppendCapContracts(structure);
        parts.m_Layout += "struct ";
        parts.m_Layout += structure.m_Name;
        parts.m_Layout += " destructor=";
        AppendSurfaceBool(parts.m_Layout, structure.m_Destructor != nullptr);
        parts.m_Layout += " c=";
        AppendSurfaceBool(parts.m_Layout, structure.m_CLayout);
        parts.m_Layout += " u=";
        AppendSurfaceBool(parts.m_Layout, structure.m_CUnion);
        k_AppendDirectives(parts.m_Layout, structure.m_Annotations, true, false);
        if (structure.m_Linear)
        {
            parts.m_Decl += " linear";
        }
        if (structure.m_Distinct)
        {
            parts.m_Decl += " distinct";
        }
        if (structure.m_RefStruct)
        {
            parts.m_Decl += " ref";
        }
        if (structure.m_Reflect)
        {
            parts.m_Decl += " reflect";
        }
        if (structure.m_COpaque)
        {
            parts.m_Decl += " opaque";
        }
        if (structure.m_CEnum)
        {
            parts.m_Decl += " cenum";
            for (const auto& member : structure.m_CEnumMembers)
            {
                parts.m_Decl.push_back(' ');
                parts.m_Decl += member.m_Name;
                parts.m_Decl.push_back('=');
                parts.m_Decl += member.m_Value;
            }
        }
        k_AppendDirectives(parts.m_Decl, structure.m_Annotations, false, true);
        k_AppendUserAnns(parts.m_Decl, structure.m_UserAnnotations);
        parts.m_Decl += " {";
        for (const auto& field : structure.m_Fields)
        {
            parts.m_Decl += field.m_Name;
            parts.m_Decl.push_back(':');
            parts.m_Decl += field.m_Type.m_Name.Str();
            parts.m_Decl += " public=";
            AppendSurfaceBool(parts.m_Decl, field.m_PublicSymbol);
            if (field.m_PackageOnly)
            {
                parts.m_Decl += " pkg";
            }
            if (field.m_HasDefault)
            {
                const auto k_Hidden = DefaultConstantName(structure.m_Name, field.m_Name);
                if (module.m_ConstantIndex)
                {
                    if (const auto k_Ci = module.m_ConstantIndex->find(k_Hidden);
                        k_Ci != module.m_ConstantIndex->end() && k_Ci->second < module.m_Constants.size())
                    {
                        parts.m_Decl += " default ";
                        AppendConstantValueText(parts.m_Decl, module.m_Constants[k_Ci->second]);
                    }
                }
                else
                {
                    for (const auto& c : module.m_Constants)
                    {
                        if (c.m_Name == k_Hidden)
                        {
                            parts.m_Decl += " default ";
                            AppendConstantValueText(parts.m_Decl, c);
                            break;
                        }
                    }
                }
            }
            k_AppendDirectives(parts.m_Layout, field.m_Annotations, true, false);
            k_AppendDirectives(parts.m_Decl, field.m_Annotations, false, true);
            k_AppendUserAnns(parts.m_Decl, field.m_UserAnnotations);
            parts.m_Decl.push_back(';');
        }
        parts.m_Decl += "}\n";
        parts.m_Layout.push_back('\n');
    }
    std::set<std::string> defaultConstLinks;
    const auto k_CollectDefaultLinks = [&](const auto& self, const Expr& expr) -> void
    {
        if (expr.m_Kind == Expr::Kind::Name && !expr.m_LinkName.Empty())
        {
            defaultConstLinks.insert(expr.m_LinkName.Str());
        }
        for (const auto& arg : expr.m_Args)
        {
            if (arg)
            {
                self(self, *arg);
            }
        }
    };
    for (const auto& iface : module.m_Interfaces)
    {
        if (!iface.m_PublicSymbol)
        {
            continue;
        }
        for (const auto& r : iface.m_Requirements)
        {
            for (const auto& p : r.m_Parameters)
            {
                if (p.m_HasDefault && p.m_DefaultExpr)
                {
                    k_CollectDefaultLinks(k_CollectDefaultLinks, *p.m_DefaultExpr);
                }
            }
        }
    }
    for (const auto& f : module.m_Functions)
    {
        if (!f.m_PublicSymbol)
        {
            continue;
        }
        for (const auto& p : f.m_Parameters)
        {
            if (p.m_HasDefault && p.m_DefaultExpr)
            {
                k_CollectDefaultLinks(k_CollectDefaultLinks, *p.m_DefaultExpr);
            }
        }
    }
    for (const auto& c : module.m_Constants)
    {
        if (c.m_PublicSymbol || c.m_Name.find('.') != std::string::npos ||
            (!c.m_LinkName.empty() && defaultConstLinks.contains(c.m_LinkName)))
        {
            parts.m_Decl += "const ";
            parts.m_Decl += c.m_Name;
            parts.m_Decl.push_back(':');
            AppendConstantValueText(parts.m_Decl, c);
            if (!c.m_PublicSymbol)
            {
                parts.m_Decl += " private";
            }
            parts.m_Decl.push_back('\n');
        }
    }
    for (const auto& alias : module.m_Aliases)
    {
        if (alias.m_PublicSymbol && alias.m_Resolved)
        {
            parts.m_Decl += "type ";
            parts.m_Decl += alias.m_Name;
            AppendGenericNames(parts.m_Decl, alias.m_Generics);
            parts.m_Decl.push_back('=');
            parts.m_Decl += alias.m_Resolved->m_Name.Str();
            parts.m_Decl.push_back('\n');
        }
    }
    for (const auto& g : module.m_Globals)
    {
        if (!g.m_PublicSymbol || (!g.m_IsStatic && !g.m_CExtern))
        {
            continue;
        }
        parts.m_Decl += g.m_CExtern ? "extern " : "static ";
        parts.m_Decl += g.m_Name;
        parts.m_Decl.push_back(':');
        parts.m_Decl += g.m_Type.m_Name.Str();
        parts.m_Decl += " link=";
        parts.m_Decl += g.m_LinkName;
        parts.m_Decl += " var=";
        AppendSurfaceBool(parts.m_Decl, g.m_MutableBinding);
        parts.m_Decl += " tls=";
        AppendSurfaceBool(parts.m_Decl, g.m_PerThread);
        k_AppendDirectives(parts.m_Decl, g.m_Annotations, false, true);
        k_AppendDirectives(parts.m_Layout, g.m_Annotations, true, false);
        parts.m_Decl.push_back('\n');
    }
    for (const auto& [k_Name, k_Written] : module.m_StdOnly)
    {
        (void)k_Written;
        parts.m_Decl += "std_only ";
        parts.m_Decl += k_Name;
        parts.m_Decl.push_back('\n');
    }
    for (const auto& [k_Name, k_Written] : module.m_PkgOnly)
    {
        (void)k_Written;
        parts.m_Decl += "pkg_only ";
        parts.m_Decl += k_Name;
        parts.m_Decl.push_back('\n');
    }
    const auto k_Spell = [](const auto& self, std::string& to, const Type& t) -> void
    {
        to += t.m_Name.Str();
        to.push_back('/');
        AppendSurfaceInt(to, static_cast<int>(t.m_Form));
        if (t.m_Element)
        {
            to.push_back('[');
            self(self, to, *t.m_Element);
            to.push_back(']');
        }
        if (t.m_Args)
        {
            to.push_back('<');
            for (const auto& a : *t.m_Args)
            {
                self(self, to, a.m_Type);
                to.push_back(',');
            }
            to.push_back('>');
        }
    };
    const auto k_Written = [&](std::string& to, const Type& t)
    {
        k_Spell(k_Spell, to, t);
    };
    for (const auto& interface : module.m_Interfaces)
    {
        if (!interface.m_PublicSymbol)
        {
            continue;
        }
        if (interface.m_UnsafeInterface)
        {
            parts.m_Decl += "unsafe ";
        }
        parts.m_Decl += "interface ";
        parts.m_Decl += interface.m_Name;
        AppendGenericNames(parts.m_Decl, interface.m_Generics);
        if (!interface.m_Parents.empty())
        {
            parts.m_Decl += ": ";
            for (size_t i = 0; i < interface.m_Parents.size(); ++i)
            {
                if (i != 0)
                {
                    parts.m_Decl += ", ";
                }
                const auto& parent = interface.m_Parents[i];
                k_Written(parts.m_Decl, parent.m_Type);
                if (parent.m_Resolved)
                {
                    parts.m_Decl.push_back('=');
                    parts.m_Decl += parent.m_Resolved->m_ModuleName;
                    parts.m_Decl += "::";
                    parts.m_Decl += parent.m_Resolved->m_Name;
                }
                if (!parent.m_Args.empty())
                {
                    parts.m_Decl.push_back('<');
                    for (const auto& arg : parent.m_Args)
                    {
                        k_Written(parts.m_Decl, arg);
                        parts.m_Decl.push_back(',');
                    }
                    parts.m_Decl.push_back('>');
                }
            }
        }
        k_AppendDirectives(parts.m_Decl, interface.m_Annotations, false, false);
        parts.m_Decl += " {";
        for (const auto& a : interface.m_Types)
        {
            parts.m_Decl += a.m_Ref ? "ref type " : "type ";
            parts.m_Decl += a.m_Name;
            AppendGenericNames(parts.m_Decl, a.m_Bound);
            parts.m_Decl.push_back(';');
        }
        for (const auto& c : interface.m_Constants)
        {
            parts.m_Decl += "const ";
            parts.m_Decl += c.m_Name;
            parts.m_Decl.push_back(':');
            parts.m_Decl += c.m_Type.m_Name.Str();
            parts.m_Decl.push_back(';');
        }
        for (const auto& r : interface.m_Requirements)
        {
            parts.m_Decl += "fn ";
            parts.m_Decl += r.m_Name;
            AppendGenericNames(parts.m_Decl, r.m_Generics);
            parts.m_Decl.push_back('(');
            for (const auto& p : r.m_Parameters)
            {
                if (p.m_Params)
                {
                    parts.m_Decl += "params ";
                }
                parts.m_Decl += p.m_Type.m_Name.Str();
                if (p.m_HasDefault)
                {
                    parts.m_Decl += "=default:";
                    if (p.m_DefaultExpr)
                    {
                        if (p.m_DefaultExpr->m_Literal != Expr::Literal::Number)
                        {
                            parts.m_Decl += "lit";
                            AppendSurfaceInt(parts.m_Decl, static_cast<int>(p.m_DefaultExpr->m_Literal));
                            parts.m_Decl.push_back(':');
                        }
                        CompositeConstantText(*p.m_DefaultExpr, parts.m_Decl);
                    }
                    else
                    {
                        parts.m_Decl += "none";
                    }
                }
                parts.m_Decl.push_back(',');
            }
            parts.m_Decl += "):";
            parts.m_Decl += r.m_Result.m_Name.Str();
            parts.m_Decl += " from=";
            parts.m_Decl += r.m_BorrowFrom;
            for (const auto& more : r.m_BorrowFromMore)
            {
                parts.m_Decl.push_back(',');
                parts.m_Decl += more;
            }
            for (const auto& field : r.m_BorrowFromFields)
            {
                parts.m_Decl.push_back('.');
                parts.m_Decl += field;
            }
            parts.m_Decl += " unsafe=";
            AppendSurfaceBool(parts.m_Decl, r.m_UnsafeFunction);
            parts.m_Decl += " never=";
            AppendSurfaceBool(parts.m_Decl, r.m_NeverResult);
            parts.m_Decl += " async=";
            AppendSurfaceBool(parts.m_Decl, r.m_AsyncFunction);
            parts.m_Decl += r.m_HasDefaultBody ? "=default;" : ";";
        }
        parts.m_Decl += "}\n";
    }
    for (const auto& c : module.m_Conformances)
    {
        parts.m_Decl += "conform ";
        if (c.m_UnsafeMarker)
        {
            parts.m_Decl += "unsafe ";
        }
        k_Written(parts.m_Decl, c.m_InterfaceType);
        parts.m_Decl += " for ";
        k_Written(parts.m_Decl, c.m_Target);
        if (!c.m_DelegateField.empty())
        {
            parts.m_Decl += " delegate=";
            parts.m_Decl += c.m_DelegateField;
        }
        const auto& head = c.m_StatementRecord && *c.m_StatementRecord < module.m_StatementRecords.size()
                               ? module.m_StatementRecords[*c.m_StatementRecord].m_StatementGenerics
                               : c.m_StatementGenerics;
        for (const auto& p : head)
        {
            parts.m_Decl.push_back(' ');
            parts.m_Decl += p.m_Name;
            parts.m_Decl.push_back(':');
            for (size_t i = 0; i < p.m_Bounds.size(); ++i)
            {
                parts.m_Decl += p.m_Bounds[i];
                if (i < p.m_BoundArgs.size() && p.m_BoundArgs[i])
                {
                    parts.m_Decl.push_back('<');
                    for (const auto& argument : *p.m_BoundArgs[i])
                    {
                        k_Written(parts.m_Decl, argument.m_Type);
                        parts.m_Decl.push_back(',');
                    }
                    parts.m_Decl.push_back('>');
                }
                parts.m_Decl.push_back('+');
            }
            for (const auto& arguments : p.m_InterfaceArgs)
            {
                for (const auto& argument : arguments)
                {
                    parts.m_Decl.push_back('=');
                    k_Written(parts.m_Decl, argument);
                }
            }
        }
        if (c.m_Statement)
        {
            parts.m_Decl += " stmt";
            if (const auto k_Record = c.m_StatementRecord; k_Record && *k_Record < module.m_StatementRecords.size())
            {
                for (const auto& a : module.m_StatementRecords[*k_Record].m_Types)
                {
                    parts.m_Decl += " type ";
                    parts.m_Decl += a.m_Name;
                    parts.m_Decl.push_back('=');
                    parts.m_Decl += a.m_Resolved ? a.m_Resolved->m_Name.Str() : std::string_view("?");
                    parts.m_Decl.push_back(';');
                }
            }
        }
        parts.m_Decl.push_back('\n');
    }
    for (const auto& d : module.m_AssociatedDefinitions)
    {
        parts.m_Decl += "assoc ";
        parts.m_Decl += d.m_Owner.m_Name.Str();
        parts.m_Decl.push_back('.');
        if (d.m_Interface)
        {
            k_Written(parts.m_Decl, *d.m_Interface);
            parts.m_Decl.push_back('.');
        }
        parts.m_Decl += d.m_Name;
        parts.m_Decl.push_back('=');
        parts.m_Decl += d.m_Resolved ? d.m_Resolved->m_Name.Str() : std::string_view("?");
        parts.m_Decl.push_back('\n');
    }
    for (const auto& f : module.m_Functions)
    {
        if (f.m_ConstFn && f.m_Body)
        {
            ConstFnSpeller speller{parts.m_InlineBody, {}};
            parts.m_InlineBody += "const fn ";
            parts.m_InlineBody += f.m_LinkName;
            parts.m_InlineBody.push_back(' ');
            for (const auto& p : f.m_Parameters)
            {
                speller.Symbol(p.m_Symbol);
            }
            speller.SpellStmt(*f.m_Body);
            parts.m_InlineBody.push_back('\n');
        }
        else if (f.m_PublicSymbol && f.m_Body &&
                 (f.m_InlineHint == "inline" || !f.m_Generics.empty() || f.m_OwnerGenerics != 0))
        {
            ConstFnSpeller speller{parts.m_InlineBody, {}};
            parts.m_InlineBody += "inline_body ";
            parts.m_InlineBody += f.m_LinkName;
            parts.m_InlineBody.push_back(' ');
            parts.m_InlineBody += f.m_InlineHint;
            for (const auto& p : f.m_Parameters)
            {
                speller.Symbol(p.m_Symbol);
            }
            speller.SpellStmt(*f.m_Body);
            parts.m_InlineBody.push_back('\n');
        }
        if (f.m_PublicSymbol)
        {
            parts.m_Decl += "fn ";
            if (f.m_ConformanceQualifier)
            {
                parts.m_Decl += QualifiedMemberName(f);
            }
            else
            {
                parts.m_Decl += f.m_Name;
            }
            AppendGenericNames(parts.m_Decl, f.m_Generics);
            for (const auto& g : f.m_Generics)
            {
                if (g.m_RequiresValue)
                {
                    parts.m_Decl += " requires-value(" + g.m_Name + ")";
                }
                for (const auto& b : g.m_Bounds)
                {
                    parts.m_Decl.push_back(' ');
                    parts.m_Decl += g.m_Name;
                    parts.m_Decl.push_back(':');
                    parts.m_Decl += b;
                }
            }
            parts.m_Decl.push_back('(');
            for (const auto& p : f.m_Parameters)
            {
                if (p.m_Params)
                {
                    parts.m_Decl += "params ";
                }
                parts.m_Decl += p.m_Type.m_Name.Str();
                if (p.m_HasDefault)
                {
                    parts.m_Decl += "=default:";
                    if (p.m_DefaultExpr)
                    {
                        if (p.m_DefaultExpr->m_Literal != Expr::Literal::Number)
                        {
                            parts.m_Decl += "lit";
                            AppendSurfaceInt(parts.m_Decl, static_cast<int>(p.m_DefaultExpr->m_Literal));
                            parts.m_Decl.push_back(':');
                        }
                        CompositeConstantText(*p.m_DefaultExpr, parts.m_Decl);
                    }
                    else
                    {
                        parts.m_Decl += "none";
                    }
                }
                parts.m_Decl.push_back(',');
            }
            if (f.m_CVariadic)
            {
                parts.m_Decl += "...,";
            }
            parts.m_Decl += "):";
            parts.m_Decl += f.m_Result.m_Name.Str();
            parts.m_Decl += " receiver=";
            AppendSurfaceBool(parts.m_Decl, f.m_Receiver);
            parts.m_Decl += " abi=";
            AppendSurfaceInt(parts.m_Decl, static_cast<int>(f.m_CAbi));
            parts.m_Decl += Agni::AbiName(f.m_Abi);
            parts.m_Decl += " references=";
            if (const auto k_BorrowSource = f.m_BorrowSource; k_BorrowSource)
            {
                parts.m_Decl += "from:";
                AppendSurfaceInt(parts.m_Decl, *k_BorrowSource);
                for (const size_t k_Field : f.m_BorrowField)
                {
                    parts.m_Decl.push_back('.');
                    AppendSurfaceInt(parts.m_Decl, k_Field);
                }
                if (f.m_BorrowSourcesMore)
                {
                    for (const size_t k_More : *f.m_BorrowSourcesMore)
                    {
                        parts.m_Decl.push_back(',');
                        AppendSurfaceInt(parts.m_Decl, k_More);
                    }
                }
            }
            else
            {
                parts.m_Decl += "non_escaping";
            }
            parts.m_Decl += " unsafe=";
            AppendSurfaceBool(parts.m_Decl, f.m_UnsafeFunction);
            parts.m_Decl += " never=";
            AppendSurfaceBool(parts.m_Decl, f.m_NeverResult);
            parts.m_Decl += " async=";
            AppendSurfaceBool(parts.m_Decl, f.m_AsyncFunction);
            if (f.m_AsyncFunction && !TaskPolicy(f).empty())
            {
                parts.m_Decl += " task=";
                parts.m_Decl += TaskPolicy(f);
            }
            parts.m_Decl += " const=";
            AppendSurfaceBool(parts.m_Decl, f.m_ConstFn);
            parts.m_Decl += " features=";
            for (const auto& feature : f.m_TargetFeatures)
            {
                parts.m_Decl += feature;
                parts.m_Decl.push_back(',');
            }
            if (f.m_CAbi != Function::CAbi::None)
            {
                parts.m_Decl += " link=";
                parts.m_Decl += f.m_LinkName;
                k_AppendDirectives(parts.m_Decl, f.m_Annotations, false, true);
            }
            k_AppendUserAnns(parts.m_Decl, f.m_UserAnnotations);
            parts.m_Decl.push_back('\n');

            parts.m_BorrowExport += "fn ";
            parts.m_BorrowExport += f.m_LinkName;
            if (f.m_BorrowCarried)
            {
                parts.m_BorrowExport += " carried";
            }
            if (f.m_ReceiverViewWritten)
            {
                parts.m_BorrowExport += " rview=";
                for (size_t i = 0; i < f.m_ReceiverViewEntries.size(); ++i)
                {
                    if (i != 0)
                    {
                        parts.m_BorrowExport.push_back(',');
                    }
                    parts.m_BorrowExport += f.m_ReceiverViewEntries[i];
                }
            }
            parts.m_BorrowExport += " replace=";
            for (size_t pi = 0; pi < f.m_Parameters.size(); ++pi)
            {
                AppendSurfaceBool(parts.m_BorrowExport,
                                  pi < f.m_ReplacesParameters.size() && f.m_ReplacesParameters[pi]);
            }
            parts.m_BorrowExport.push_back('\n');

            if (const auto* proj = InlineProjection(f))
            {
                parts.m_InlineBody += "inline ";
                parts.m_InlineBody += f.m_LinkName;
                parts.m_InlineBody.push_back(' ');
                parts.m_InlineBody += ProjectionText(f, *proj);
                parts.m_InlineBody.push_back('\n');
            }
        }
    }
    parts.m_Decl += "reexports\n";
    const auto k_Reexports = ImportedSymbolIdentities(program, unitIdx, true);
    if (!k_Reexports)
    {
        return std::unexpected(k_Reexports.error());
    }
    parts.m_Decl += *k_Reexports;
    return parts;
}

} // namespace Agni
