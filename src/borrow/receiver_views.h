#ifndef AGNI_SRC_BORROW_RECEIVER_VIEWS_H_
#define AGNI_SRC_BORROW_RECEIVER_VIEWS_H_

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "diagnostic_render.hpp"
#include "model/ast.h"
#include "model/function.h"
#include "source/source_file.h"

namespace crux {
struct Program;
}

namespace crux::borrow_internal {

enum class TaskEffect { None, Create, Spawn, Run, Take };

struct ReceiverViewLookup {
    explicit ReceiverViewLookup(const Program& program);
    // Shared by this check's units and replays only. Source text is immutable
    // during the check, but a later editor revision may reuse a Source address.
    mutable std::mutex edit_hash_lock;
    mutable std::unordered_map<const Source*, std::string> edit_hashes;
    std::string edit_hash(const Source& source) const {
        std::lock_guard guard(edit_hash_lock);
        const auto [entry, inserted] = edit_hashes.try_emplace(&source);
        if (inserted) {
            entry->second = sha256_hex(source.text);
        }
        return entry->second;
    }
    std::unordered_map<std::string_view, std::pair<size_t, const Function*>> by_link;
    std::unordered_map<const Function*, size_t> unit_of;
    // Resolved anew from the sealed types in the current program, including on
    // a snapshot hit. No caller or cached body supplies an effect flag.
    const Function* task_new = nullptr;
    const Function* task_spawn = nullptr;
    const Function* task_run = nullptr;
    const Function* task_take = nullptr;

    std::pair<size_t, const Function*> callee(const Expr& call) const {
        if (call.instance_call && call.instance_call->generic) {
            const auto* generic = call.instance_call->generic;
            if (const auto u = unit_of.find(generic); u != unit_of.end()) {
                return {u->second, generic};
            }
        } else if (!call.link_name.empty()) {
            if (const auto found = by_link.find(call.link_name); found != by_link.end()) {
                return found->second;
            }
        }
        return {SIZE_MAX, nullptr};
    }

    TaskEffect task_effect(const Expr& e) const {
        if (!task_new || !task_spawn || !task_run || !task_take || e.kind != Expr::Call ||
            e.dyn_slot != -1 || e.args.empty()) {
            return TaskEffect::None;
        }
        if (e.instance_call) {
            const auto* callee = e.instance_call->generic;
            if (callee == task_new) {
                return TaskEffect::Create;
            }
            if (callee == task_spawn) {
                return TaskEffect::Spawn;
            }
            if (callee == task_take) {
                return TaskEffect::Take;
            }
        } else if (!e.link_name.empty() && e.link_name == task_run->link_name) {
            const auto found = by_link.find(e.link_name);
            if (found != by_link.end() && found->second.second == task_run) {
                return TaskEffect::Run;
            }
        }
        return TaskEffect::None;
    }
};

struct ResolvedCallReceiverView {
    const ReceiverView* view = nullptr;
    const Function* callee = nullptr;
    size_t callee_unit = SIZE_MAX;
    bool same_package = false;
};

ResolvedCallReceiverView resolve_call_receiver_view(const Program& program,
                                                           const ReceiverViewLookup* receiver_views,
                                                           size_t current_unit, const Expr& call);
void infer_receiver_views(Program& program, const ReceiverViewLookup& lookup,
                          const std::vector<size_t>& order, size_t workers);

} // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_RECEIVER_VIEWS_H_
