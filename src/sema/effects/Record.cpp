#include "sema/effects/Record.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "target.hpp"

namespace Agni {

namespace {
void AppendLenPrefixed(std::string& out, std::string_view text) {
  out += std::to_string(text.size());
  out.push_back(':');
  out.append(text);
}

bool EncodeSummaryTypeInto(const Program& program, const Type& type,
                           std::string& out, size_t depth) {
  if (depth > k_SummaryEffectDepthLimit) {
    return false;
  }
  switch (type.m_Form) {
    case Type::Form::Named: {
      if (type.IsTupleType()) {
        out.push_back('T');
        AppendLenPrefixed(out, std::to_string(type.m_Params->size()));
        for (const auto& elem : *type.m_Params) {
          if (!EncodeSummaryTypeInto(program, elem, out, depth + 1)) {
            return false;
          }
        }
        return true;
      }
      if (type.Simd()) {
        out.push_back('S');
        AppendLenPrefixed(out, std::to_string(type.m_Length));
        return EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
      }
      if (program.m_Structures) {
        if (const auto s = program.m_Structures->find(type.m_Name);
            s != program.m_Structures->end() && s->second->m_InstanceOf) {
          out.append("GS");
          AppendLenPrefixed(out, s->second->m_InstanceOf->m_Type.m_Name.Str());
          AppendLenPrefixed(out,
                            std::to_string(s->second->m_InstanceArgs.size()));
          for (const auto& arg : s->second->m_InstanceArgs) {
            if (!EncodeSummaryTypeInto(program, arg, out, depth + 1)) {
              return false;
            }
          }
          return true;
        }
      }
      if (program.m_Enumerations) {
        if (const auto e = program.m_Enumerations->find(type.m_Name);
            e != program.m_Enumerations->end() && e->second->m_InstanceOf) {
          out.append("GE");
          AppendLenPrefixed(out, e->second->m_InstanceOf->m_Type.m_Name.Str());
          AppendLenPrefixed(out,
                            std::to_string(e->second->m_InstanceArgs.size()));
          for (const auto& arg : e->second->m_InstanceArgs) {
            if (!EncodeSummaryTypeInto(program, arg, out, depth + 1)) {
              return false;
            }
          }
          return true;
        }
      }
      out.push_back('N');
      AppendLenPrefixed(out, type.m_Name.Str());
      return true;
    }
    case Type::Form::Tuple:
      if (!type.m_Params) {
        return false;
      }
      out.push_back('u');
      AppendLenPrefixed(out, std::to_string(type.m_Params->size()));
      for (const auto& elem : *type.m_Params) {
        if (!EncodeSummaryTypeInto(program, elem, out, depth + 1)) {
          return false;
        }
      }
      return true;
    case Type::Form::Optional:
      out.push_back('?');
      return type.m_Element &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::SharedReference:
      out.push_back('&');
      return type.m_Element &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::MutableReference:
      out.push_back('M');
      return type.m_Element &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::Owner:
      out.push_back('O');
      return type.m_Element &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::Pointer:
      out.push_back('P');
      return type.m_Element &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::ConstPointer:
      out.push_back('C');
      return type.m_Element &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::Result:
      out.push_back('R');
      return type.m_Element && type.m_Error &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1) &&
             EncodeSummaryTypeInto(program, *type.m_Error, out, depth + 1);
    case Type::Form::Array:
      out.push_back('A');
      AppendLenPrefixed(out, std::to_string(type.m_Length));
      return type.m_Element &&
             EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    case Type::Form::FnPointer: {
      if (!type.m_Params || !type.m_Element) {
        return false;
      }
      out.push_back('F');
      out.push_back(type.CFnPointer() ? '1' : '0');
      out.push_back(type.CVariadic() ? '1' : '0');
      AppendLenPrefixed(out, Agni::AbiName(type.FnAbi()));
      AppendLenPrefixed(out, std::to_string(type.m_Params->size()));
      for (const auto& p : *type.m_Params) {
        if (!EncodeSummaryTypeInto(program, p, out, depth + 1)) {
          return false;
        }
      }
      return EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
    }
    case Type::Form::Interface: {
      if (type.m_Params && type.m_Element) {
        const std::string_view full = type.m_Name.Str();
        const size_t paren = full.find('(');
        if (paren == std::string_view::npos) {
          return false;
        }
        out.push_back('f');
        AppendLenPrefixed(out, full.substr(0, paren));
        AppendLenPrefixed(out, std::to_string(type.m_Params->size()));
        for (const auto& p : *type.m_Params) {
          if (!EncodeSummaryTypeInto(program, p, out, depth + 1)) {
            return false;
          }
        }
        return EncodeSummaryTypeInto(program, *type.m_Element, out, depth + 1);
      }
      out.push_back('I');
      AppendLenPrefixed(out, type.m_Name.Str());
      return true;
    }
    case Type::Form::Parameter:
      return false;
  }
  return false;
}

std::optional<std::string> EncodeSummaryType(const Program& program,
                                             const Type& type) {
  std::string out;
  if (!EncodeSummaryTypeInto(program, type, out, 0) || out.empty() ||
      out.size() > k_SummaryEffectStrLimit) {
    return std::nullopt;
  }
  return out;
}

}  // namespace

void EffectRecorder::Push(RecordedEffect effect) {
  if (!pending_) {
    return;
  }
  if (trace_) {
    trace_->Add(effect.m_Kind);
  }
  if (!ValidateRecordedEffect(effect) ||
      pending_->size() >= k_SummaryEffectLimit) {
    failed_ = true;
    return;
  }
  pending_->push_back(std::move(effect));
}

void EffectRecorder::TypeInstance(const Structure* structure,
                                  const Enumeration* enumeration,
                                  const std::vector<Type>& args) {
  if ((!structure && !enumeration) || args.size() > k_SummaryEffectArgLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.m_Kind = SummaryEffect::TypeInstance;
  fx.m_Primary = structure ? "S" : "E";
  fx.m_Member = (structure ? structure->m_Type.m_Name : enumeration->m_Type.m_Name).Str();
  fx.m_Args.reserve(args.size());
  for (const auto& arg : args) {
    auto enc = EncodeSummaryType(program_, arg);
    if (!enc) {
      failed_ = true;
      return;
    }
    fx.m_Args.push_back(std::move(*enc));
  }
  Push(std::move(fx));
}

void EffectRecorder::Tuple(const std::vector<Type>& elements) {
  if (elements.size() > k_SummaryEffectArgLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.m_Kind = SummaryEffect::Tuple;
  fx.m_Args.reserve(elements.size());
  for (const auto& elem : elements) {
    auto enc = EncodeSummaryType(program_, elem);
    if (!enc) {
      failed_ = true;
      return;
    }
    fx.m_Args.push_back(std::move(*enc));
  }
  Push(std::move(fx));
}

void EffectRecorder::ResultShape(const Type& result) {
  if (!result.m_Element || !result.m_Error) {
    failed_ = true;
    return;
  }
  auto ok = EncodeSummaryType(program_, *result.m_Element);
  auto err = EncodeSummaryType(program_, *result.m_Error);
  if (!ok || !err) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.m_Kind = SummaryEffect::ResultShape;
  fx.m_Args.push_back(std::move(*ok));
  fx.m_Args.push_back(std::move(*err));
  Push(std::move(fx));
}

void EffectRecorder::DynamicCall(
    const Interface& iface, const Type& concrete,
    const std::vector<std::shared_ptr<const InstanceCall>>& slot_calls) {
  const auto& plain_fn = function_;
  if (plain_fn.empty()) {
    failed_ = true;
    return;
  }
  auto enc = EncodeSummaryType(program_, concrete);
  if (!enc) {
    failed_ = true;
    return;
  }
  std::string slots_enc;
  AppendLenPrefixed(slots_enc, plain_fn);
  bool any_slot = false;
  for (const auto& c : slot_calls) {
    if (!c || !c->m_Generic || c->m_Generic->m_LinkName.empty()) {
      continue;
    }
    AppendLenPrefixed(slots_enc, c->m_Generic->m_LinkName);
    any_slot = true;
  }
  if (!any_slot || slots_enc.size() > k_SummaryEffectStrLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.m_Kind = SummaryEffect::DynamicCall;
  fx.m_Primary = iface.m_ModuleName + '.' + iface.m_Name;
  fx.m_Member = std::move(slots_enc);
  fx.m_Args.push_back(std::move(*enc));
  Push(std::move(fx));
}

void EffectRecorder::FunctionArgs(SummaryEffect kind, const Function& fn,
                                  const std::vector<Type>& args,
                                  bool concrete) {
  if (kind == SummaryEffect::GenericCall && fn.m_Builtin) {
    if (trace_) {
      trace_->Add(kind);
    }
    return;
  }
  const auto& plain_fn = function_;
  if (!concrete || fn.m_LinkName.empty() || plain_fn.empty() ||
      args.size() > k_SummaryEffectArgLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.m_Kind = kind;
  fx.m_Primary = fn.m_LinkName;
  fx.m_Member = plain_fn;
  fx.m_Args.reserve(args.size());
  for (const auto& arg : args) {
    auto enc = EncodeSummaryType(program_, arg);
    if (!enc) {
      failed_ = true;
      return;
    }
    fx.m_Args.push_back(std::move(*enc));
  }
  Push(std::move(fx));
}

void EffectRecorder::AsyncOperation(const Function& fn) {
  if (fn.m_LinkName.empty()) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.m_Kind = SummaryEffect::AsyncOperation;
  fx.m_Primary = fn.m_LinkName;
  Push(std::move(fx));
}

}  // namespace Agni
