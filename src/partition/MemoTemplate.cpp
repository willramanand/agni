#include "partition/MemoTemplate.hpp"

#include <cstddef>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "sema/Reflection.hpp"

namespace Agni {

namespace {
// Preserve first use of each parametric name. The serial phase resolves
// these identities before workers can read the checked type maps.
class TemplateScan {
 public:
  TemplateScan(const Instantiator& instantiator, const Function& tmpl,
               MemoTemplate& meta)
      : instantiator_(instantiator), tmpl_(tmpl), meta_(meta) {}
  void Run() {
    RecordType(tmpl_.m_Result);
    for (const auto& p : tmpl_.m_Parameters) {
      RecordType(p.m_Type);
    }

    meta_.parallel = true;
    Inspect(*tmpl_.m_Body);
  }

 private:
  void RecordType(const Type& t) {
    if (((t.m_Traits && t.m_Traits->m_Parametric) || t.m_Form == Type::Form::Result) &&
        !t.m_Name.Empty() && seen_types_.insert(t.m_Name.Str()).second) {
      Instantiator::ParamWarmSpec spec{&t, nullptr, -1};
      if (t.m_Traits && t.m_Traits->m_Parametric) {
        const void* owner_decl = nullptr;
        const std::vector<Type>* inst_args = nullptr;
        if (const Structure* st = instantiator_.FindStructure(t.m_Name);
            st && st->m_InstanceOf) {
          owner_decl = st->m_InstanceOf;
          inst_args = &st->m_InstanceArgs;
        } else if (const Enumeration* en =
                       instantiator_.FindEnumeration(t.m_Name);
                   en && en->m_InstanceOf) {
          owner_decl = en->m_InstanceOf;
          inst_args = &en->m_InstanceArgs;
        }
        if (owner_decl && inst_args && inst_args->size() == 1 &&
            (*inst_args)[0].m_Form == Type::Form::Parameter) {
          for (size_t gi = 0; gi < tmpl_.m_Generics.size(); ++gi) {
            if (tmpl_.m_Generics[gi].m_Name == (*inst_args)[0].m_Name) {
              spec.owner_decl = owner_decl;
              spec.single_arg_idx = static_cast<int>(gi);
              break;
            }
          }
        }
      }
      meta_.param_types.push_back(spec);
    }
    if (t.m_Element) {
      RecordType(*t.m_Element);
    }
    if (t.m_Error) {
      RecordType(*t.m_Error);
    }
    if (t.m_Params) {
      for (const auto& p : *t.m_Params) {
        RecordType(p);
      }
    }
  }
  void Inspect(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Boolean && e.m_LinkName == k_DeferredStaticAssertMark) {
      meta_.parallel = false;
    }
    RecordType(e.m_Type);
    RecordType(e.m_CastType);
    for (const auto& a : e.m_Args) {
      if (a) {
        Inspect(*a);
      }
    }
    for (const auto& arm : e.m_Arms) {
      if (arm) {
        if (arm->m_Guard) {
          Inspect(*arm->m_Guard);
        }
        if (arm->m_Expr) {
          Inspect(*arm->m_Expr);
        }
        if (arm->m_Body) {
          Inspect(*arm->m_Body);
        }
      }
    }
  }
  void Inspect(const Stmt& st) {
    if (st.m_Kind == Stmt::Kind::ConstFor) {
      meta_.parallel = false;
    }
    RecordType(st.m_Type);
    if (st.m_Destructure) {
      RecordType(st.m_Destructure->m_Type);
    }
    if (st.m_Init) {
      Inspect(*st.m_Init);
    }
    if (st.m_Condition) {
      Inspect(*st.m_Condition);
    }
    if (st.m_Place) {
      Inspect(*st.m_Place);
    }
    if (st.m_Expr) {
      Inspect(*st.m_Expr);
    }
    if (st.m_Increment) {
      Inspect(*st.m_Increment);
    }
    for (const auto& ch : st.m_Statements) {
      if (ch) {
        Inspect(*ch);
      }
    }
    if (st.m_Body) {
      Inspect(*st.m_Body);
    }
    if (st.m_Otherwise) {
      Inspect(*st.m_Otherwise);
    }
  }
  const Instantiator& instantiator_;
  const Function& tmpl_;
  MemoTemplate& meta_;
  std::unordered_set<std::string_view> seen_types_;
};
}  // namespace

MemoTemplate AnalyzeMemoTemplate(const Instantiator& instantiator,
                                 const Function& tmpl) {
  MemoTemplate meta;
  meta.next_sym = MaxSymbolInFn(tmpl) + 1;
  if (tmpl.m_Body) {
    TemplateScan(instantiator, tmpl, meta).Run();
  }
  return meta;
}

}  // namespace Agni
