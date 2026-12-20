#include "backend/x64/sink.h"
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
using lowering::CastOp;
using lowering::Init;
using lowering::IrType;
using lowering::IrTypeNode;
using lowering::IrTypes;
using lowering::Parameter;
using lowering::Ref;
using lowering::Sink;
using lowering::StartupHooks;
using lowering::ThreadLocal;

void FastX64Sink::named_type(IrType, IrType) {
        // IrTypes already registered the body before calling Sink::named_type.
    }

Ref FastX64Sink::global(const std::string& name, const std::string& linkage_str, IrType type,
               const Init& init) {
        CheckSupportedType(types_, type);
        const std::string sym = Unsigiled(name);
        ObjLinkage link = ObjLinkage::kExternal;
        bool is_const = false;
        std::string tok;
        for (size_t i = 0; i <= linkage_str.size(); ++i) {
            if (i == linkage_str.size() || linkage_str[i] == ' ') {
                if (!tok.empty()) {
                    if (tok == "private" || tok == "internal") {
                        link = ObjLinkage::kLocal;
                    } else if (tok == "unnamed_addr") {
                        // fine
                    } else if (tok == "constant") {
                        is_const = true;
                    } else if (tok == "global") {
                        is_const = false;
                    } else if (tok == "dllexport") {
                        Unsupported("dllexport global -> LLVM fallback");
                    } else {
                        Unsupported("unsupported global linkage token: " + tok);
                    }
                    tok.clear();
                }
            } else {
                tok.push_back(linkage_str[i]);
            }
        }
        AddDataGlobal(sym, type, &init, !is_const, static_cast<uint32_t>(types_.alignment(type)),
                        link, false);
        return InternModSym(sym);
    }

Ref FastX64Sink::external_global(const std::string& name, IrType type, bool dllimport) {
        if (dllimport) {
            Unsupported("dllimport global -> LLVM fallback");
        }
        CheckSupportedType(types_, type);
        return InternModSym(Unsigiled(name));
    }

Ref FastX64Sink::static_storage(const std::string& name, IrType type, const Init* init, bool writable,
                       uint64_t align, ThreadLocal tls) {
        if (tls != ThreadLocal::none) {
            Unsupported("thread_local static -> LLVM fallback");
        }
        CheckSupportedType(types_, type);
        const std::string sym = Unsigiled(name);
        if (init) {
            const uint32_t a =
                static_cast<uint32_t>(std::max<uint64_t>(align, types_.alignment(type)));
            AddDataGlobal(sym, type, init, writable, a, ObjLinkage::kHidden, false);
        }
        return InternModSym(sym);
    }

void FastX64Sink::entry_point(const Callee& main_callee, const Attributes&,
                     const StartupHooks& hooks) {
        const auto main_ret_plan = PlanReturnAbi(types_, main_callee);
        (void)main_ret_plan;
        // Build a synthetic FastFunc for C `main`.
        Callee c_main;
        c_main.name = "main";
        c_main.result = types_.i32();
        std::vector<Parameter> c_params;
        if (hooks.takes_arguments()) {
            c_main.params = {types_.i32(), types_.ptr()};
            c_params = {{{}, "%argc"}, {{}, "%argv"}};
        }
        define("external", c_main, c_params, {});
        open("main", types_.i32());
        debug_artificial("main");

        auto call_hook = [&](const char* nm, std::vector<IrType> pts,
                             const std::vector<Ref>& args) {
            Callee hc;
            hc.name = nm;
            hc.result = types_.void_type();
            hc.params = std::move(pts);
            call(hc, args, {});
        };
        if (hooks.args) {
            call_hook("crux_rt_set_args", {types_.i32(), types_.ptr()},
                      {parameter("%argc"), parameter("%argv")});
        }
        if (hooks.ignore_sigpipe) {
            call_hook("crux_rt_ignore_sigpipe", {}, {});
        }
        if (hooks.main_thread) {
            call_hook("crux_rt_record_main_thread", {}, {});
        }
        if (hooks.executable) {
            call_hook("crux_rt_mark_executable", {}, {});
        }
        if (!hooks.panic_hook.empty()) {
            Callee ph;
            ph.name = hooks.panic_hook;
            ph.result = types_.void_type();
            ph.params = {types_.ptr()};
            call_hook("crux_rt_set_panic_hook", {types_.ptr()}, {function_address(ph)});
        }
        const Ref res = call(main_callee, {}, {});
        if (main_callee.result->kind == IrTypeNode::Int) {
            Ref status = res;
            if (main_callee.result->bits > 32) {
                status = cast(CastOp::Trunc, main_callee.result, res, types_.i32());
            } else if (main_callee.result->bits < 32) {
                status = cast(hooks.signed_status ? CastOp::Sext : CastOp::Zext, main_callee.result,
                              res, types_.i32());
            }
            ret(types_.i32(), status);
        } else {
            ret(types_.i32(), integer(types_.i32(), "0"));
        }
        close();
    }

void FastX64Sink::fuzz_entry_point(const Callee&, const Attributes&) {
        Unsupported("fuzz_entry_point -> LLVM fallback");
    }

void FastX64Sink::test_entry_point(const std::vector<Callee>& tests, const std::string& list,
                          const Attributes& attributes) {
        EmitRunnerEntryPoint("crux_test_main", ".test.table", ".test.list", tests, list,
                                attributes);
    }

void FastX64Sink::bench_entry_point(const std::vector<Callee>& benches, const std::string& list,
                           const Attributes& attributes) {
        EmitRunnerEntryPoint("crux_bench_main", ".bench.table", ".bench.list", benches, list,
                                attributes);
    }

Ref FastX64Sink::vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
               const std::vector<uint64_t>& words) {
        std::vector<uint8_t> bytes;
        bytes.reserve((slots.size() + words.size()) * 8);
        std::vector<ObjReloc> rels;
        for (const auto& s : slots) {
            if (!s.name.empty()) {
                rels.push_back(ObjReloc{static_cast<uint32_t>(bytes.size()), lowering::symbol_of(s),
                                        0, ObjRelocKind::kAddr64});
            }
            AppendLe64(bytes, 0);
        }
        for (const uint64_t w : words) {
            AppendLe64(bytes, w);
        }
        if (bytes.empty()) {
            AppendLe64(bytes, 0);
        }
        if (comdat) {
            const uint32_t sec =
                obj_.AddSection(".rdata$" + name, ObjSectionKind::kRData, 8, true, name);
            obj_.sections[sec].data = std::move(bytes);
            obj_.sections[sec].relocs = std::move(rels);
            obj_.AddSymbol(name, sec, 0, static_cast<uint32_t>(obj_.sections[sec].data.size()),
                            ObjLinkage::kLinkOnceOdr, false);
        } else {
            const uint32_t sec =
                rels.empty() ? EnsureRdataSection(8) : EnsureRdataRelSection(8);
            const uint32_t off = AlignSectionData(sec, 8);
            for (auto& r : rels) {
                r.offset += off;
                obj_.sections[sec].relocs.push_back(std::move(r));
            }
            const uint32_t sz = static_cast<uint32_t>(bytes.size());
            obj_.sections[sec].data.insert(obj_.sections[sec].data.end(), bytes.begin(),
                                           bytes.end());
            obj_.AddSymbol(name, sec, off, sz, ObjLinkage::kLocal, false);
        }
        return InternModSym(name);
    }

Ref FastX64Sink::function_address(const Callee& callee) {
        return InternModSym(lowering::symbol_of(callee));
    }

uint32_t FastX64Sink::EnsureTextSection() {
        if (!text_sec_) {
            text_sec_ = obj_.AddSection(".text", ObjSectionKind::kText, 16);
        }
        return *text_sec_;
    }

uint32_t FastX64Sink::EnsureRdataSection(uint32_t align) {
        if (!rdata_sec_) {
            rdata_sec_ =
                obj_.AddSection(".rdata", ObjSectionKind::kRData, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*rdata_sec_].align = std::max(obj_.sections[*rdata_sec_].align, align);
        }
        return *rdata_sec_;
    }

uint32_t FastX64Sink::EnsureRdataRelSection(uint32_t align) {
        if (is_windows_) {
            return EnsureRdataSection(align);
        }
        if (!rdata_rel_sec_) {
            rdata_rel_sec_ =
                obj_.AddSection(".rdata$rel", ObjSectionKind::kRData, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*rdata_rel_sec_].align =
                std::max(obj_.sections[*rdata_rel_sec_].align, align);
        }
        return *rdata_rel_sec_;
    }

uint32_t FastX64Sink::EnsureDataSection(uint32_t align) {
        if (!data_sec_) {
            data_sec_ =
                obj_.AddSection(".data", ObjSectionKind::kData, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*data_sec_].align = std::max(obj_.sections[*data_sec_].align, align);
        }
        return *data_sec_;
    }

uint32_t FastX64Sink::EnsureBssSection(uint32_t align) {
        if (!bss_sec_) {
            bss_sec_ = obj_.AddSection(".bss", ObjSectionKind::kBss, std::max<uint32_t>(1, align));
        } else {
            obj_.sections[*bss_sec_].align = std::max(obj_.sections[*bss_sec_].align, align);
        }
        return *bss_sec_;
    }

void FastX64Sink::EnsureWin64UnwindInfo() {
        if (xdata_sec_) {
            return;
        }
        xdata_sec_ = obj_.AddSection(".xdata", ObjSectionKind::kRData, 4);
        // UNWIND_INFO for uniform Win64 6-byte prologue `push rbp; push rdi; push rsi; mov rbp,
        // rsp`:
        //   Version=1, Flags=0, SizeOfProlog=6, CountOfCodes=4, FrameReg=RBP(5), FrameOff=0
        //   Code[0]: offset=6, UWOP_SET_FPREG(3), info=0
        //   Code[1]: offset=3, UWOP_PUSH_NONVOL(0), info=RSI(6)
        //   Code[2]: offset=2, UWOP_PUSH_NONVOL(0), info=RDI(7)
        //   Code[3]: offset=1, UWOP_PUSH_NONVOL(0), info=RBP(5)
        static constexpr uint8_t kUnwindInfo[12] = {0x01, 0x06, 0x04, 0x05, 0x06, 0x03,
                                                    0x03, 0x60, 0x02, 0x70, 0x01, 0x50};
        obj_.sections[*xdata_sec_].data.assign(std::begin(kUnwindInfo), std::end(kUnwindInfo));
        obj_.AddSymbol(".fast_x64.unwind", *xdata_sec_, 0, 12, ObjLinkage::kLocal, false);
    }

void FastX64Sink::AddWin64Pdata(const std::string& fn_sym, uint32_t fn_size, uint32_t comdat_text_sec,
                         bool is_comdat) {
        EnsureWin64UnwindInfo();
        uint32_t psec = 0;
        if (is_comdat) {
            psec = obj_.AddSection(".pdata", ObjSectionKind::kRData, 4, false, {},
                                    comdat_text_sec + 1U);
        } else {
            if (!pdata_sec_) {
                pdata_sec_ = obj_.AddSection(".pdata", ObjSectionKind::kRData, 4);
            }
            psec = *pdata_sec_;
        }
        auto& pd = obj_.sections[psec];
        const auto off = static_cast<uint32_t>(pd.data.size());
        AppendLe32(pd.data, 0);
        AppendLe32(pd.data, 0);
        AppendLe32(pd.data, 0);
        pd.relocs.push_back(ObjReloc{off + 0, fn_sym, 0, ObjRelocKind::kAddr32Nb});
        pd.relocs.push_back(
            ObjReloc{off + 4, fn_sym, static_cast<int64_t>(fn_size), ObjRelocKind::kAddr32Nb});
        pd.relocs.push_back(ObjReloc{off + 8, ".fast_x64.unwind", 0, ObjRelocKind::kAddr32Nb});
    }

uint32_t FastX64Sink::AlignSectionData(uint32_t sec, uint32_t align) {
        auto& data = obj_.sections[sec].data;
        const uint32_t off =
            static_cast<uint32_t>(RoundUpU64(data.size(), std::max<uint32_t>(1, align)));
        data.resize(off, 0);
        return off;
    }

void FastX64Sink::SerializeInit(IrType ir, const Init& init, std::vector<uint8_t>& out,
                        std::vector<ObjReloc>& rels, size_t base_off) {
        const size_t total = static_cast<size_t>(types_.alloc_size(ir));
        if (out.size() < base_off + total) {
            out.resize(base_off + total, 0);
        }
        switch (init.kind) {
        case Init::Kind::Zero:
            return;
        case Init::Kind::Integer: {
            const auto [lo, hi] = ParseDecimalU128(init.text, ir->bits);
            const size_t lo_bytes = std::min<size_t>(total, 8);
            for (size_t b = 0; b < lo_bytes; ++b) {
                out[base_off + b] = static_cast<uint8_t>((lo >> (b * 8U)) & 0xFFU);
            }
            for (size_t b = 8; b < total; ++b) {
                out[base_off + b] = static_cast<uint8_t>((hi >> ((b - 8) * 8U)) & 0xFFU);
            }
            return;
        }
        case Init::Kind::Floating: {
            const uint64_t val = ParseFloatBits(ir, init.text);
            for (size_t b = 0; b < total; ++b) {
                out[base_off + b] = static_cast<uint8_t>((val >> (b * 8U)) & 0xFFU);
            }
            return;
        }
        case Init::Kind::Bytes: {
            if (init.text.size() + 1 > total) {
                Unsupported("Init::Bytes exceeds type size");
            }
            std::memcpy(out.data() + base_off, init.text.data(), init.text.size());
            out[base_off + init.text.size()] = 0;
            return;
        }
        case Init::Kind::Address: {
            if (total != 8) {
                Unsupported("Init::Address on non-8-byte type");
            }
            rels.push_back(ObjReloc{static_cast<uint32_t>(base_off), Unsigiled(init.text), 0,
                                    ObjRelocKind::kAddr64});
            return;
        }
        case Init::Kind::Array: {
            const size_t elem_sz = static_cast<size_t>(types_.alloc_size(init.element));
            for (size_t i = 0; i < init.elements.size(); ++i) {
                SerializeInit(init.element, init.elements[i], out, rels, base_off + i * elem_sz);
            }
            return;
        }
        case Init::Kind::Struct: {
            const auto* fields = types_.fields(init.element);
            if (!fields || fields->size() != init.elements.size()) {
                Unsupported("Init::Struct field count mismatch");
            }
            for (size_t i = 0; i < fields->size(); ++i) {
                const size_t foff =
                    static_cast<size_t>(PhysicalFieldOffset(types_, init.element, i));
                SerializeInit((*fields)[i], init.elements[i], out, rels, base_off + foff);
            }
            return;
        }
        }
        Unsupported("unknown Init kind");
    }

void FastX64Sink::AddDataGlobal(const std::string& sym, IrType type, const Init* init, bool writable,
                         uint32_t align, ObjLinkage link, bool is_comdat) {
        if (align > 4096) {
            Unsupported("global alignment > 4096");
        }
        const uint64_t sz64 = types_.alloc_size(type);
        if (sz64 > (uint64_t{1} << 28U)) {
            Unsupported("global exceeds 256 MiB");
        }
        const uint32_t sz = std::max<uint32_t>(1, static_cast<uint32_t>(sz64));
        if (writable && init && init->kind == Init::Kind::Zero && !is_comdat) {
            const uint32_t sec = EnsureBssSection(align);
            auto& bss = obj_.sections[sec].bss_size;
            const uint32_t off =
                static_cast<uint32_t>(RoundUpU64(bss, std::max<uint32_t>(1, align)));
            bss = off + sz;
            obj_.AddSymbol(sym, sec, off, sz, link, false);
            return;
        }
        std::vector<uint8_t> bytes(sz, 0);
        std::vector<ObjReloc> rels;
        if (init && sz64 > 0) {
            SerializeInit(type, *init, bytes, rels, 0);
        }
        const uint32_t sec = writable        ? EnsureDataSection(align)
                             : !rels.empty() ? EnsureRdataRelSection(align)
                                             : EnsureRdataSection(align);
        const uint32_t off = AlignSectionData(sec, align);
        for (auto& r : rels) {
            r.offset += off;
            obj_.sections[sec].relocs.push_back(std::move(r));
        }
        obj_.sections[sec].data.insert(obj_.sections[sec].data.end(), bytes.begin(), bytes.end());
        obj_.AddSymbol(sym, sec, off, sz, link, false);
    }

void FastX64Sink::EmitRunnerEntryPoint(const char* runner_name, const char* table_name,
                                 const char* list_name, const std::vector<Callee>& entries,
                                 const std::string& list, const Attributes&) {
        // Emit table global
        std::vector<uint8_t> table_bytes;
        std::vector<ObjReloc> table_rels;
        for (const auto& entry : entries) {
            table_rels.push_back(ObjReloc{static_cast<uint32_t>(table_bytes.size()),
                                          lowering::symbol_of(entry), 0, ObjRelocKind::kAddr64});
            AppendLe64(table_bytes, 0);
        }
        if (table_bytes.empty()) {
            AppendLe64(table_bytes, 0);
        }
        const uint32_t rsec =
            table_rels.empty() ? EnsureRdataSection(8) : EnsureRdataRelSection(8);
        const uint32_t toff = AlignSectionData(rsec, 8);
        for (auto& r : table_rels) {
            r.offset += toff;
            obj_.sections[rsec].relocs.push_back(std::move(r));
        }
        const uint32_t tsz = static_cast<uint32_t>(table_bytes.size());
        obj_.sections[rsec].data.insert(obj_.sections[rsec].data.end(), table_bytes.begin(),
                                        table_bytes.end());
        obj_.AddSymbol(table_name, rsec, toff, tsz, ObjLinkage::kLocal, false);

        // Emit list global
        const uint32_t lsec = EnsureRdataSection(1);
        const uint32_t loff = AlignSectionData(lsec, 1);
        obj_.sections[lsec].data.insert(obj_.sections[lsec].data.end(), list.begin(), list.end());
        obj_.sections[lsec].data.push_back(0);
        obj_.AddSymbol(list_name, lsec, loff, static_cast<uint32_t>(list.size() + 1),
                        ObjLinkage::kLocal, false);

        const Ref table_ref = InternModSym(table_name);
        const Ref list_ref = InternModSym(list_name);

        Callee c_main;
        c_main.name = "main";
        c_main.result = types_.i32();
        c_main.params = {types_.i32(), types_.ptr()};
        define("external", c_main, {{{}, "%argc"}, {{}, "%argv"}}, {});
        open("main", types_.i32());
        debug_artificial("main");
        Callee runner;
        runner.name = runner_name;
        runner.result = types_.i32();
        runner.params = {types_.i32(), types_.ptr(), types_.i64(), types_.ptr(), types_.ptr()};
        const Ref status =
            call(runner,
                 {parameter("%argc"), parameter("%argv"),
                  integer(types_.i64(), std::to_string(entries.size())), table_ref, list_ref},
                 {});
        ret(types_.i32(), status);
        close();
    }

}  // namespace crux::x64
