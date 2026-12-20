#ifndef AGNI_SRC_BORROW_TABLES_H_
#define AGNI_SRC_BORROW_TABLES_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/loan_set.h"
#include "borrow/places.h"
#include "borrow_cfg.hpp"
#include "borrow_place.hpp"
#include "model/ast.h"
#include "model/function.h"
#include "model/type.h"

namespace crux::borrow_internal {

struct PermitEntry {
    uint64_t generation;
    IdSet permits;
};
struct EscapeSummary {
    int max_scope = std::numeric_limits<int>::min();
    bool temp_resource = false;
    bool temp_root = false;
    bool foreign = false; // a root other than the `from` input (verify_return)
    bool operator==(const EscapeSummary&) const = default;
};
struct EscapeEntry {
    uint64_t generation;
    uint64_t scopes;
    EscapeSummary summary;
};
// Phase 5B: reusable per-thread scratch tables for BorrowChecker. On MSVC STL, each empty
// std::unordered_map / std::unordered_set / std::map / std::set allocates 1-2 heap blocks on
// construction and frees them on destruction (~57 alloc/free pairs per function x 4,555 fns
// contending on the heap lock across 10 worker threads). Pooling tables per thread eliminates
// that churn while keeping nested/reentrant BorrowChecker runs completely isolated.
struct BorrowTables {
    std::vector<Loan> loans;
    std::map<const Expr*, std::map<std::pair<Path, bool>, int>> identities;
    std::unordered_map<const MatchArm*, std::vector<Path>> guard_frozen;
    std::map<const Expr*, size_t> returned_origins;
    std::unordered_map<Root, int, RootHash> root_scopes;
    std::unordered_set<Root, RootHash> temporary_resources;
    std::unordered_set<Root, RootHash> temporary_roots;
    std::unordered_map<Root, uint64_t, RootHash> temporary_full_expr;
    std::unordered_map<Root, size_t, RootHash> parameter_roots;
    std::unordered_map<int, std::vector<Reference>> carried_parameters;
    std::unordered_map<int, size_t> value_loan_parameter;
    std::unordered_map<int, std::vector<std::pair<Projection, Reference>>> carried_nested;
    std::unordered_map<int, std::vector<Reference>> borrowed_carried;
    std::unordered_map<int, int> returned_input_of;
    std::set<ReplacementCall> replacement_edges;
    std::unordered_map<const Expr*, S> spawn_sites;
    std::unordered_map<uint64_t, IdSet> exit_memo;
    std::unordered_map<RefRegions::Handle, PermitEntry> permit_memo;
    std::unordered_map<Root, std::vector<int>, RootHash> loans_by_root;
    std::unordered_map<int, std::vector<int>> loan_children;
    std::unordered_set<uint64_t> child_edges;
    std::unordered_map<int, std::vector<RefRegions::Handle>> loan_bases;
    std::unordered_map<RefRegions::Handle, EscapeEntry> escape_memo;
    std::vector<const Type*> summary_types;
    std::unordered_map<const Type*, size_t> summary_index;
    std::unordered_map<std::string, int> global_roots;
    std::vector<const std::string*> global_names;
    std::unordered_set<int> destructured;
    borrow_cfg::Graph cfg;
    borrow_cfg::Forward forward_cfg;
    bool forward_cfg_in_use = false;

    template <typename C> static void reset_hash(C& c) {
        if (!c.empty()) {
            c.clear();
        }
        if (c.bucket_count() > 256) {
            C{}.swap(c);
        }
    }
    void reset() {
        loans.clear();
        if (loans.capacity() > 512) {
            loans.shrink_to_fit();
        }
        if (!identities.empty()) {
            identities.clear();
        }
        reset_hash(guard_frozen);
        if (!returned_origins.empty()) {
            returned_origins.clear();
        }
        reset_hash(root_scopes);
        reset_hash(temporary_resources);
        reset_hash(temporary_roots);
        reset_hash(temporary_full_expr);
        reset_hash(parameter_roots);
        reset_hash(carried_parameters);
        reset_hash(value_loan_parameter);
        reset_hash(carried_nested);
        reset_hash(borrowed_carried);
        reset_hash(returned_input_of);
        if (!replacement_edges.empty()) {
            replacement_edges.clear();
        }
        reset_hash(spawn_sites);
        reset_hash(exit_memo);
        reset_hash(permit_memo);
        reset_hash(loans_by_root);
        reset_hash(loan_children);
        reset_hash(child_edges);
        reset_hash(loan_bases);
        reset_hash(escape_memo);
        summary_types.clear();
        if (summary_types.capacity() > 256) {
            summary_types.shrink_to_fit();
        }
        reset_hash(summary_index);
        reset_hash(global_roots);
        global_names.clear();
        if (global_names.capacity() > 256) {
            global_names.shrink_to_fit();
        }
        reset_hash(destructured);
        cfg.clear();
        forward_cfg.clear();
        forward_cfg_in_use = false;
    }
};
struct BorrowTablesSlot {
    static std::vector<std::unique_ptr<BorrowTables>>& pool() {
        thread_local std::vector<std::unique_ptr<BorrowTables>> free_list = [] {
            std::vector<std::unique_ptr<BorrowTables>> v;
            v.reserve(4);
            return v;
        }();
        return free_list;
    }
    std::unique_ptr<BorrowTables> owned;
    BorrowTablesSlot() {
        auto& fl = pool();
        if (!fl.empty()) {
            owned = std::move(fl.back());
            fl.pop_back();
        } else {
            owned = std::make_unique<BorrowTables>();
        }
    }
    BorrowTablesSlot(const BorrowTablesSlot&) = delete;
    BorrowTablesSlot& operator=(const BorrowTablesSlot&) = delete;
    ~BorrowTablesSlot() {
        if (owned) {
            try {
                owned->reset();
                auto& fl = pool();
                if (fl.size() < 4) {
                    fl.push_back(std::move(owned));
                }
            } catch (...) { // NOLINT(bugprone-empty-catch): destructor must never throw; drop
                            // table cleanly on OOM.
            }
        }
    }
    BorrowTables& get() const noexcept {
        return *owned;
    }
};

} // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_TABLES_H_
