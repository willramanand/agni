#include <cstddef>
#include <string>

#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "abi/CallingConvention.hpp"

namespace Agni
{

namespace
{
// Use the same spelling for pointers, slices, tuples and other wrappers in
// diagnostics and editor displays. Only generated nominal names need context.
auto RenderType(const Type& type, const auto& named) -> std::string
{
    const auto k_Nested = [&](const Type& child)
    {
        return RenderType(child, named);
    };
    switch (type.m_Form)
    {
    case Type::Form::Parameter:
        return type.m_Name.Str();
    case Type::Form::Interface:
        if (type.FnInterface())
        { // R4d d3 slice 3: `Fn(A): R`
            const std::string& spelled = type.m_Name.Str();
            std::string text = spelled.substr(0, spelled.find('(') + 1);
            for (size_t i = 0; i < type.m_Params->size(); ++i)
            {
                text += (i ? ", " : "") + k_Nested((*type.m_Params)[i]);
            }
            text += ')';
            return type.m_Element->m_Name == "void" ? text : text + ": " + k_Nested(*type.m_Element);
        }
        return DisplayName(type.m_Name.Str());
    case Type::Form::Tuple:
    {
        std::string text = "(";
        for (size_t i = 0; type.m_Params && i < type.m_Params->size(); ++i)
        {
            text += (i ? ", " : "") + k_Nested((*type.m_Params)[i]);
        }
        text += ')';
        return text;
    }
    case Type::Form::Named:
        if (type.m_Params)
        {
            std::string text = "(";
            for (size_t i = 0; i < type.m_Params->size(); ++i)
            {
                text += (i ? ", " : "") + k_Nested((*type.m_Params)[i]);
            }
            text += ')';
            return text;
        }
        // String literals have type StringView without an import: show the short
        // name.
        if (type.StringView())
        {
            return "StringView";
        }
        if (type.LiteralRole() == LiteralRole::CText)
        {
            return "CStr"; // SA.5: the lang item's short name, like StringView
        }
        if (type.LiteralRole() == LiteralRole::WText)
        {
            return "WStr";
        }
        return named(type);
    case Type::Form::Optional:
        return type.m_Element->m_Form == Type::Form::Optional || type.m_Element->m_Form == Type::Form::ConstPointer ||
                       type.m_Element->FnPointer()
                   ? '(' + k_Nested(*type.m_Element) + ")?"
                   : k_Nested(*type.m_Element) + '?';
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    {
        const auto& element = *type.m_Element;
        auto text = k_Nested(element);
        if (element.m_Form == Type::Form::Optional || element.Reference() || element.m_Form == Type::Form::Owner ||
            (type.m_Form == Type::Form::ConstPointer && element.Pointer()))
        {
            text = '(' + text + ')';
        }
        return (type.m_Form == Type::Form::ConstPointer ? "const " : "") + text + '*';
    }
    case Type::Form::SharedReference:
        if (type.Slice())
        {
            return "Slice<" + k_Nested(*type.m_Element->m_Element) + '>';
        }
        if (type.ShareQualifiedInterfaceRef())
        {
            return "&(" + k_Nested(*type.m_Element) + " + Share)";
        }
        return '&' + k_Nested(*type.m_Element);
    case Type::Form::MutableReference:
        if (type.Slice())
        {
            return "SliceMut<" + k_Nested(*type.m_Element->m_Element) + '>';
        }
        return "&mut " + k_Nested(*type.m_Element);
    case Type::Form::Array:
    {
        // `T[N]`; a reference, optional or owner element is parenthesized, as in
        // the source.
        const auto& element = *type.m_Element;
        auto text = k_Nested(element);
        if (element.m_Form == Type::Form::Optional || element.Reference() || element.m_Form == Type::Form::Owner ||
            element.FnPointer())
        {
            text = '(' + text + ')';
        }
        if (type.m_Length == Type::k_Unsized)
        {
            return text + "[]";
        }
        return text + '[' + (type.m_LengthText.Empty() ? std::to_string(type.m_Length) : type.m_LengthText.Str()) + ']';
    }
    case Type::Form::Owner:
        return "own " + k_Nested(*type.m_Element);
    case Type::Form::Result:
        return "Result<" + k_Nested(*type.m_Element) + ", " + k_Nested(*type.m_Error) + '>';
    case Type::Form::FnPointer:
    {
        std::string text = type.CFnPointer() ? std::string("extern ") + Agni::AbiName(type.FnAbi()) + " fn(" : "fn(";
        for (size_t i = 0; i < type.m_Params->size(); ++i)
        {
            text += (i ? ", " : "") + k_Nested((*type.m_Params)[i]);
        }
        text += ')';
        return type.m_Element->m_Name == "void" ? text : text + ": " + k_Nested(*type.m_Element);
    }
    }
    return DisplayName(type.m_Name.Str());
}
// A closure environment is a compiler-created struct. Point to the literal that
// created it, including when explaining a failing capture in a structural
// bound.
auto DiagnosticName(const Program& program, const Type& type) -> std::string
{
    if (program.m_Structures && type.m_Name.Str().find('$') != std::string::npos)
    {
        // The ordinary spelling of a generic embeds the internal names of its
        // arguments. Render those arguments from the checked types instead.
        const auto k_Instance = [&](const auto& value)
        {
            std::string text = DisplayType(value.m_InstanceOf->m_Type) + "<";
            for (size_t i = 0; i < value.m_InstanceArgs.size(); ++i)
            {
                text += (i ? ", " : "") + DisplayDiagnosticType(program, value.m_InstanceArgs[i]);
            }
            return text + ">";
        };
        const auto k_Found = program.m_Structures->find(type.m_Name);
        if (k_Found != program.m_Structures->end())
        {
            const auto& st = *k_Found->second;
            const auto& root = st.m_InstanceOf ? *st.m_InstanceOf : st;
            if (root.m_Closure)
            {
                for (const auto& unit : program.m_Units)
                {
                    if (unit && unit->m_Source && unit->m_Module.m_Name == root.m_ModuleName)
                    {
                        const Source& source = *unit->m_Source;
                        const auto [k_Line, k_Column] = source.Position(root.m_Span.m_Start);
                        const auto k_File = source.m_Path.substr(source.m_Path.find_last_of("/\\") + 1);
                        return "closure at " + k_File + ":" + std::to_string(k_Line) + ":" + std::to_string(k_Column);
                    }
                }
                return "closure";
            }
            if (root.m_AsyncFn)
            {
                const auto& f = *root.m_AsyncFn;
                return std::string("operation from ") + DisplayName(root.m_ModuleName + "." + f.m_Name);
            }
            if (st.m_InstanceOf)
            {
                return k_Instance(st);
            }
        }
        else if (program.m_Enumerations)
        {
            const auto k_E = program.m_Enumerations->find(type.m_Name);
            if (k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
            {
                return k_Instance(*k_E->second);
            }
        }
    }
    return DisplayName(type.m_Name.Str());
}
} // namespace
auto DisplayType(const Type& type) -> std::string
{
    return RenderType(type,
                      [](const Type& named)
                      {
                          return DisplayName(named.m_Name.Str());
                      });
}
auto DisplayDiagnosticType(const Program& program, const Type& type) -> std::string
{
    return RenderType(type,
                      [&](const Type& named)
                      {
                          return DiagnosticName(program, named);
                      });
}

} // namespace Agni
