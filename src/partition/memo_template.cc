#include "partition/memo_template.h"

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
#include "partition/instance_queries.h"
#include "partition/instantiator.h"
#include "sema/reflection.h"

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
    RecordType(tmpl_.result);
    for (const auto& p : tmpl_.parameters) {
      RecordType(p.type);
    }

    meta_.parallel = true;
    Inspect(*tmpl_.body);
  }

 private:
  void RecordType(const Type& t) {
    if (((t.traits && t.traits->parametric) || t.form == Type::Result) &&
        !t.name.empty() && seen_types_.insert(t.name.str()).second) {
      Instantiator::ParamWarmSpec spec{&t, nullptr, -1};
      if (t.traits && t.traits->parametric) {
        const void* owner_decl = nullptr;
        const std::vector<Type>* inst_args = nullptr;
        if (const Structure* st = instantiator_.FindStructure(t.name);
            st && st->instance_of) {
          owner_decl = st->instance_of;
          inst_args = &st->instance_args;
        } else if (const Enumeration* en =
                       instantiator_.FindEnumeration(t.name);
                   en && en->instance_of) {
          owner_decl = en->instance_of;
          inst_args = &en->instance_args;
        }
        if (owner_decl && inst_args && inst_args->size() == 1 &&
            (*inst_args)[0].form == Type::Parameter) {
          for (size_t gi = 0; gi < tmpl_.generics.size(); ++gi) {
            if (tmpl_.generics[gi].name == (*inst_args)[0].name) {
              spec.owner_decl = owner_decl;
              spec.single_arg_idx = static_cast<int>(gi);
              break;
            }
          }
        }
      }
      meta_.param_types.push_back(spec);
    }
    if (t.element) {
      RecordType(*t.element);
    }
    if (t.error) {
      RecordType(*t.error);
    }
    if (t.params) {
      for (const auto& p : *t.params) {
        RecordType(p);
      }
    }
  }
  void Inspect(const Expr& e) {
    if (e.kind == Expr::Boolean && e.link_name == deferred_static_assert_mark) {
      meta_.parallel = false;
    }
    RecordType(e.type);
    RecordType(e.cast_type);
    for (const auto& a : e.args) {
      if (a) {
        Inspect(*a);
      }
    }
    for (const auto& arm : e.arms) {
      if (arm) {
        if (arm->guard) {
          Inspect(*arm->guard);
        }
        if (arm->expr) {
          Inspect(*arm->expr);
        }
        if (arm->body) {
          Inspect(*arm->body);
        }
      }
    }
  }
  void Inspect(const Stmt& st) {
    if (st.kind == Stmt::ConstFor) {
      meta_.parallel = false;
    }
    RecordType(st.type);
    if (st.destructure) {
      RecordType(st.destructure->type);
    }
    if (st.init) {
      Inspect(*st.init);
    }
    if (st.condition) {
      Inspect(*st.condition);
    }
    if (st.place) {
      Inspect(*st.place);
    }
    if (st.expr) {
      Inspect(*st.expr);
    }
    if (st.increment) {
      Inspect(*st.increment);
    }
    for (const auto& ch : st.statements) {
      if (ch) {
        Inspect(*ch);
      }
    }
    if (st.body) {
      Inspect(*st.body);
    }
    if (st.otherwise) {
      Inspect(*st.otherwise);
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
  if (tmpl.body) {
    TemplateScan(instantiator, tmpl, meta).Run();
  }
  return meta;
}

}  // namespace Agni
