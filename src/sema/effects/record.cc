#include "sema/effects/record.h"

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
  if (depth > kSummaryEffectDepthLimit) {
    return false;
  }
  switch (type.form) {
    case Type::Named: {
      if (type.is_tuple_type()) {
        out.push_back('T');
        AppendLenPrefixed(out, std::to_string(type.params->size()));
        for (const auto& elem : *type.params) {
          if (!EncodeSummaryTypeInto(program, elem, out, depth + 1)) {
            return false;
          }
        }
        return true;
      }
      if (type.simd()) {
        out.push_back('S');
        AppendLenPrefixed(out, std::to_string(type.length));
        return EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
      }
      if (program.structures) {
        if (const auto s = program.structures->find(type.name);
            s != program.structures->end() && s->second->instance_of) {
          out.append("GS");
          AppendLenPrefixed(out, s->second->instance_of->type.name.str());
          AppendLenPrefixed(out,
                            std::to_string(s->second->instance_args.size()));
          for (const auto& arg : s->second->instance_args) {
            if (!EncodeSummaryTypeInto(program, arg, out, depth + 1)) {
              return false;
            }
          }
          return true;
        }
      }
      if (program.enumerations) {
        if (const auto e = program.enumerations->find(type.name);
            e != program.enumerations->end() && e->second->instance_of) {
          out.append("GE");
          AppendLenPrefixed(out, e->second->instance_of->type.name.str());
          AppendLenPrefixed(out,
                            std::to_string(e->second->instance_args.size()));
          for (const auto& arg : e->second->instance_args) {
            if (!EncodeSummaryTypeInto(program, arg, out, depth + 1)) {
              return false;
            }
          }
          return true;
        }
      }
      out.push_back('N');
      AppendLenPrefixed(out, type.name.str());
      return true;
    }
    case Type::Tuple:
      if (!type.params) {
        return false;
      }
      out.push_back('u');
      AppendLenPrefixed(out, std::to_string(type.params->size()));
      for (const auto& elem : *type.params) {
        if (!EncodeSummaryTypeInto(program, elem, out, depth + 1)) {
          return false;
        }
      }
      return true;
    case Type::Optional:
      out.push_back('?');
      return type.element &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    case Type::SharedReference:
      out.push_back('&');
      return type.element &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    case Type::MutableReference:
      out.push_back('M');
      return type.element &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    case Type::Owner:
      out.push_back('O');
      return type.element &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    case Type::Pointer:
      out.push_back('P');
      return type.element &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    case Type::ConstPointer:
      out.push_back('C');
      return type.element &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    case Type::Result:
      out.push_back('R');
      return type.element && type.error &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1) &&
             EncodeSummaryTypeInto(program, *type.error, out, depth + 1);
    case Type::Array:
      out.push_back('A');
      AppendLenPrefixed(out, std::to_string(type.length));
      return type.element &&
             EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    case Type::FnPointer: {
      if (!type.params || !type.element) {
        return false;
      }
      out.push_back('F');
      out.push_back(type.c_fn_pointer() ? '1' : '0');
      out.push_back(type.c_variadic() ? '1' : '0');
      AppendLenPrefixed(out, Agni::AbiName(type.fn_abi()));
      AppendLenPrefixed(out, std::to_string(type.params->size()));
      for (const auto& p : *type.params) {
        if (!EncodeSummaryTypeInto(program, p, out, depth + 1)) {
          return false;
        }
      }
      return EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
    }
    case Type::Interface: {
      if (type.params && type.element) {
        const std::string_view full = type.name.str();
        const size_t paren = full.find('(');
        if (paren == std::string_view::npos) {
          return false;
        }
        out.push_back('f');
        AppendLenPrefixed(out, full.substr(0, paren));
        AppendLenPrefixed(out, std::to_string(type.params->size()));
        for (const auto& p : *type.params) {
          if (!EncodeSummaryTypeInto(program, p, out, depth + 1)) {
            return false;
          }
        }
        return EncodeSummaryTypeInto(program, *type.element, out, depth + 1);
      }
      out.push_back('I');
      AppendLenPrefixed(out, type.name.str());
      return true;
    }
    case Type::Parameter:
      return false;
  }
  return false;
}

std::optional<std::string> EncodeSummaryType(const Program& program,
                                             const Type& type) {
  std::string out;
  if (!EncodeSummaryTypeInto(program, type, out, 0) || out.empty() ||
      out.size() > kSummaryEffectStrLimit) {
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
    trace_->Add(effect.kind);
  }
  if (!ValidateRecordedEffect(effect) ||
      pending_->size() >= kSummaryEffectLimit) {
    failed_ = true;
    return;
  }
  pending_->push_back(std::move(effect));
}

void EffectRecorder::TypeInstance(const Structure* structure,
                                  const Enumeration* enumeration,
                                  const std::vector<Type>& args) {
  if ((!structure && !enumeration) || args.size() > kSummaryEffectArgLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.kind = SummaryEffect::kTypeInstance;
  fx.primary = structure ? "S" : "E";
  fx.member = (structure ? structure->type.name : enumeration->type.name).str();
  fx.args.reserve(args.size());
  for (const auto& arg : args) {
    auto enc = EncodeSummaryType(program_, arg);
    if (!enc) {
      failed_ = true;
      return;
    }
    fx.args.push_back(std::move(*enc));
  }
  Push(std::move(fx));
}

void EffectRecorder::Tuple(const std::vector<Type>& elements) {
  if (elements.size() > kSummaryEffectArgLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.kind = SummaryEffect::kTuple;
  fx.args.reserve(elements.size());
  for (const auto& elem : elements) {
    auto enc = EncodeSummaryType(program_, elem);
    if (!enc) {
      failed_ = true;
      return;
    }
    fx.args.push_back(std::move(*enc));
  }
  Push(std::move(fx));
}

void EffectRecorder::ResultShape(const Type& result) {
  if (!result.element || !result.error) {
    failed_ = true;
    return;
  }
  auto ok = EncodeSummaryType(program_, *result.element);
  auto err = EncodeSummaryType(program_, *result.error);
  if (!ok || !err) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.kind = SummaryEffect::kResultShape;
  fx.args.push_back(std::move(*ok));
  fx.args.push_back(std::move(*err));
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
    if (!c || !c->generic || c->generic->link_name.empty()) {
      continue;
    }
    AppendLenPrefixed(slots_enc, c->generic->link_name);
    any_slot = true;
  }
  if (!any_slot || slots_enc.size() > kSummaryEffectStrLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.kind = SummaryEffect::kDynamicCall;
  fx.primary = iface.module_name + '.' + iface.name;
  fx.member = std::move(slots_enc);
  fx.args.push_back(std::move(*enc));
  Push(std::move(fx));
}

void EffectRecorder::FunctionArgs(SummaryEffect kind, const Function& fn,
                                  const std::vector<Type>& args,
                                  bool concrete) {
  if (kind == SummaryEffect::kGenericCall && fn.builtin) {
    if (trace_) {
      trace_->Add(kind);
    }
    return;
  }
  const auto& plain_fn = function_;
  if (!concrete || fn.link_name.empty() || plain_fn.empty() ||
      args.size() > kSummaryEffectArgLimit) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.kind = kind;
  fx.primary = fn.link_name;
  fx.member = plain_fn;
  fx.args.reserve(args.size());
  for (const auto& arg : args) {
    auto enc = EncodeSummaryType(program_, arg);
    if (!enc) {
      failed_ = true;
      return;
    }
    fx.args.push_back(std::move(*enc));
  }
  Push(std::move(fx));
}

void EffectRecorder::AsyncOperation(const Function& fn) {
  if (fn.link_name.empty()) {
    failed_ = true;
    return;
  }
  RecordedEffect fx;
  fx.kind = SummaryEffect::kAsyncOperation;
  fx.primary = fn.link_name;
  Push(std::move(fx));
}

}  // namespace Agni
