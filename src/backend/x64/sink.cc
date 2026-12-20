#include "backend/x64/sink.h"
#include "backend/x64/intrinsics.h"
#include "backend/x64/function.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "backend/x64/object.h"
#include "backend/x64/unsupported.h"
#include "lowering/builder.hpp"
#include "backend/x64/abi.h"
#include "backend/x64/bytes.h"
#include "backend/x64/function_ir.h"
#include "backend/x64/value_types.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <string_view>
#include <iterator>
#include "lowering/sink.hpp"

namespace crux::x64 {

using lowering::Attributes;
using lowering::Callee;
using lowering::IrType;
using lowering::IrTypes;
using lowering::Parameter;
using lowering::Ref;

FastX64Sink::FastX64Sink(IrTypes& ir_types, bool is_windows, bool debug_lines)
        : types_(ir_types), is_windows_(is_windows), debug_lines_(debug_lines) {
        // Reserve module value 0 as null sentinel; 1 as NullPtr.
        mod_vals_.push_back(ModVal{ModVal::kNullPtr, {}});
        null_ptr_ref_ = EncodeRef(0, 1);
    }

void FastX64Sink::debug_file(const std::string& directory, const std::string& file) {
        if (!debug_lines_) {
            return;
        }
        const std::string key = directory + '\0' + file;
        if (const auto it = dbg_file_map_.find(key); it != dbg_file_map_.end()) {
            cur_dbg_file_idx_ = it->second;
            has_dbg_file_ = true;
            return;
        }
        const auto idx = static_cast<uint32_t>(dbg_files_.size());
        dbg_files_.push_back(DbgFile{directory, file});
        dbg_file_map_.emplace(key, idx);
        cur_dbg_file_idx_ = idx;
        has_dbg_file_ = true;
    }

void FastX64Sink::debug_function(const std::string& name, const std::string& /*link_name*/, size_t line,
                        const lowering::DebugSignature& /*signature*/) {
        if (!debug_lines_ || !has_dbg_file_) {
            return;
        }
        cur_.has_debug = true;
        cur_.is_artificial = false;
        cur_.dbg_file_idx = cur_dbg_file_idx_;
        cur_.dbg_name = name;
        cur_.dbg_line = static_cast<uint32_t>(line);
        cur_dbg_line_ = static_cast<uint32_t>(line);
        cur_dbg_col_ = 1;
    }

void FastX64Sink::debug_artificial(const std::string& link_name) {
        if (!debug_lines_ || !has_dbg_file_) {
            return;
        }
        cur_.has_debug = true;
        cur_.is_artificial = true;
        cur_.dbg_file_idx = cur_dbg_file_idx_;
        cur_.dbg_name = link_name;
        cur_.dbg_line = 0;
        cur_dbg_line_ = 0;
        cur_dbg_col_ = 0;
    }

void FastX64Sink::location(size_t line, size_t column) {
        if (!debug_lines_) {
            return;
        }
        cur_dbg_line_ = static_cast<uint32_t>(line);
        cur_dbg_col_ = static_cast<uint32_t>(column);
    }

void FastX64Sink::define(const std::string& linkage_str, const Callee& callee,
                const std::vector<Parameter>& parameter_list, const Attributes&) {
        if (callee.variadic) {
            Unsupported("variadic definition not supported in fast_x64");
        }
        (void)PlanReturnAbi(types_, callee);
        (void)PlanCallAbi(types_, callee, is_windows_);

        ObjLinkage link = ObjLinkage::kLocal;
        if (linkage_str == "internal" || linkage_str == "private") {
            link = ObjLinkage::kLocal;
        } else if (linkage_str == "external") {
            link = ObjLinkage::kExternal;
        } else if (linkage_str == "hidden") {
            link = ObjLinkage::kHidden;
        } else if (linkage_str == "linkonce_odr hidden") {
            link = ObjLinkage::kLinkOnceOdr;
        } else if (linkage_str == "dllexport") {
            Unsupported("dllexport function -> LLVM fallback");
        } else {
            Unsupported("unknown function linkage: " + linkage_str);
        }

        cur_ = FastFunc{};
        cur_.name = lowering::symbol_of(callee);
        cur_.linkage = link;
        cur_.callee = callee;
        // Reserve value 0 as unused sentinel
        cur_.vals.push_back(FnVal{});

        if (callee.sret) {
            const uint32_t v = AddFnVal(ValKind::kSlot, types_.ptr());
            cur_.param_names.emplace_back("%ret");
            cur_.param_vals.push_back(v);
            cur_.param_map.emplace("%ret", v);
        }
        if (parameter_list.size() != callee.params.size()) {
            Unsupported("parameter count mismatch");
        }
        for (size_t i = 0; i < parameter_list.size(); ++i) {
            const uint32_t v = AddFnVal(ValKind::kSlot, callee.params[i]);
            cur_.param_names.push_back(parameter_list[i].name);
            cur_.param_vals.push_back(v);
            cur_.param_map.emplace(parameter_list[i].name, v);
        }
    }

std::string FastX64Sink::EmitObjectBytes() {
        // Track strictly DSO-local symbols (Local/Hidden/LinkOnceOdr) for ELF64 PIC safety:
        // default-visibility (External) defined symbols and undefined symbols must go through GOT
        // (`R_X86_64_REX_GOTPCRELX`) on ELF so static archives also link cleanly into `-shared`.
        dso_local_syms_.clear();
        for (const auto& def : obj_.symbols) {
            if (def.linkage != ObjLinkage::kExternal) {
                dso_local_syms_.insert(def.name);
            }
        }
        for (const auto& fn : funcs_) {
            if (fn.linkage != ObjLinkage::kExternal) {
                dso_local_syms_.insert(fn.name);
            }
        }
        for (auto& fn : funcs_) {
            EmitFunction(fn);
        }
        if (obj_.sections.empty()) {
            (void)EnsureTextSection();
        }
        if (debug_lines_ && !dbg_files_.empty() && !dbg_funcs_.empty()) {
            if (is_windows_) {
                EmitCodeviewDebug();
            } else {
                EmitDwarfDebug();
            }
        }
        return is_windows_ ? obj_.EmitCoff() : obj_.EmitElf64();
    }

Ref FastX64Sink::InternModSym(const std::string& sym) {
        if (const auto it = mod_sym_refs_.find(sym); it != mod_sym_refs_.end()) {
            return it->second;
        }
        const auto idx = static_cast<uint32_t>(mod_vals_.size());
        mod_vals_.push_back(ModVal{ModVal::kSymbolAddr, sym});
        const Ref r = EncodeRef(idx, 1);
        mod_sym_refs_.emplace(sym, r);
        return r;
    }

uint32_t FastX64Sink::AddFnVal(ValKind kind, IrType type) {
        const auto idx = static_cast<uint32_t>(cur_.vals.size());
        cur_.vals.push_back(FnVal{kind, type, 0, 0, 0, {}, 0, std::nullopt, false, false});
        return idx;
    }

uint32_t FastX64Sink::GetOrCreateBlock(const std::string& label) {
        if (const auto it = cur_.block_map.find(label); it != cur_.block_map.end()) {
            return it->second;
        }
        const auto idx = static_cast<uint32_t>(cur_.blocks.size());
        cur_.blocks.push_back(FastBlock{label, false, {}});
        cur_.block_map.emplace(label, idx);
        return idx;
    }

void FastX64Sink::PushInst(FastInst inst) {
        inst.dbg_line = cur_dbg_line_;
        inst.dbg_col = cur_dbg_col_;
        cur_.blocks[cur_block_].insts.push_back(std::move(inst));
    }

void FastX64Sink::CheckSupportedIntrinsic(std::string_view sym, const Callee& callee) {
        if (sym == "llvm.memcpy.p0.p0.i64" || sym == "llvm.memmove.p0.p0.i64" ||
            sym == "llvm.memset.p0.i64") {
            return;
        }
        if (IsSupportedOverflowIntrinsic(sym)) {
            CheckSupportedType(types_, callee.result);
            for (const auto p : callee.params) {
                CheckSupportedType(types_, p);
            }
            return;
        }
        if (sym == "llvm.fabs.f32" || sym == "llvm.fabs.f64" || sym == "llvm.sqrt.f32" ||
            sym == "llvm.sqrt.f64" || sym == "llvm.copysign.f32" || sym == "llvm.copysign.f64" ||
            sym == "llvm.x86.sse2.pause" || sym == "llvm.bswap.i16" || sym == "llvm.bswap.i32" ||
            sym == "llvm.bswap.i64" || sym == "llvm.bswap.i128" || sym == "llvm.ctlz.i8" ||
            sym == "llvm.ctlz.i16" || sym == "llvm.ctlz.i32" || sym == "llvm.ctlz.i64" ||
            sym == "llvm.ctlz.i128" || sym == "llvm.cttz.i8" || sym == "llvm.cttz.i16" ||
            sym == "llvm.cttz.i32" || sym == "llvm.cttz.i64" || sym == "llvm.cttz.i128" ||
            sym == "llvm.ctpop.i8" || sym == "llvm.ctpop.i16" || sym == "llvm.ctpop.i32" ||
            sym == "llvm.ctpop.i64" || sym == "llvm.ctpop.i128" || sym == "llvm.fshl.i8" ||
            sym == "llvm.fshl.i16" || sym == "llvm.fshl.i32" || sym == "llvm.fshl.i64" ||
            sym == "llvm.fshl.i128" || sym == "llvm.fshr.i8" || sym == "llvm.fshr.i16" ||
            sym == "llvm.fshr.i32" || sym == "llvm.fshr.i64" || sym == "llvm.fshr.i128" ||
            sym == "llvm.abs.i8" || sym == "llvm.abs.i16" || sym == "llvm.abs.i32" ||
            sym == "llvm.abs.i64" || sym == "llvm.abs.i128") {
            return;
        }
        Unsupported("unsupported intrinsic: " + std::string(sym));
    }

std::string FastX64Sink::DbgFileFullPath(const DbgFile& f) const {
        if (f.dir.empty() || f.dir == ".") {
            return f.file;
        }
        if (f.dir.back() == '/' || f.dir.back() == '\\') {
            return f.dir + f.file;
        }
        return f.dir + "/" + f.file;
    }

void FastX64Sink::EmitFunction(FastFunc& fn) {
    auto encoded = EncodeFunction(fn, {types_, mod_vals_, dso_local_syms_, is_windows_, debug_lines_});

        // 5. Place each function into its own `.text$<name>` section (COMDAT with SELECT_ANY for
        //    LinkOnceOdr or SELECT_NODUPLICATES otherwise on Windows COFF; SHT_GROUP COMDAT for
        //    LinkOnceOdr or standalone `.text.<name>` for `--gc-sections` on ELF64).
        const bool is_linkonce = fn.linkage == ObjLinkage::kLinkOnceOdr;
        const bool placed_comdat = is_windows_ || is_linkonce;
        const uint8_t coff_sel = is_linkonce ? 2U : 1U;
        const uint32_t placed_sec = obj_.AddSection(
            ".text$" + fn.name, ObjSectionKind::kText, 16, placed_comdat,
            placed_comdat ? fn.name : std::string{}, 0, is_windows_ ? coff_sel : 0U);
        const auto placed_size = static_cast<uint32_t>(encoded.code.size());
        obj_.sections[placed_sec].data = std::move(encoded.code);
        obj_.sections[placed_sec].relocs = std::move(encoded.relocs);
        obj_.AddSymbol(fn.name, placed_sec, 0, placed_size, fn.linkage, true);
        if (is_windows_) {
            AddWin64Pdata(fn.name, placed_size, placed_sec, true);
        }
        if (debug_lines_ && fn.has_debug && placed_size > 0) {
            dbg_funcs_.push_back(DbgFuncRecord{fn.name, fn.dbg_name, fn.linkage, placed_sec,
                                               placed_size, fn.dbg_file_idx, placed_comdat,
                                               fn.is_artificial, std::move(encoded.lines)});
        }
    }

}  // namespace crux::x64
