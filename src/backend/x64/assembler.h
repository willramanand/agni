#ifndef AGNI_SRC_BACKEND_X64_ASSEMBLER_H_
#define AGNI_SRC_BACKEND_X64_ASSEMBLER_H_

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>
#include "backend/x64/bytes.h"
#include "backend/x64/object.h"
#include "backend/x64/registers.h"
#include "backend/x64/unsupported.h"

namespace crux::x64 {

// Encoder for one function. Local branch displacements resolve when all
// labels have been bound. External references remain symbolic relocations.

class X64Asm {
  public:
    std::vector<uint8_t>& Code() { return code_; }
    std::vector<ObjReloc>& Relocs() { return relocs_; }

    uint32_t NewLabel() {
        const auto id = static_cast<uint32_t>(label_pos_.size());
        label_pos_.push_back(-1);
        return id;
    }

    void Bind(uint32_t lbl) {
        if (code_.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max() / 2)) {
            Unsupported("function too large for rel32");
        }
        label_pos_[lbl] = static_cast<int32_t>(code_.size());
    }

    void FinalizeLabels() {
        if (code_.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max() / 2)) {
            Unsupported("function too large for rel32");
        }
        for (const auto& fix : fixups_) {
            const int32_t target = label_pos_[fix.label];
            if (target < 0) {
                Unsupported("branch to unbound label");
            }
            const int32_t rel = target - static_cast<int32_t>(fix.patch_off + 4);
            PatchLe32(code_, fix.patch_off, static_cast<uint32_t>(rel));
        }
        fixups_.clear();
    }

    void Emit8(uint8_t b) {
        code_.push_back(b);
    }
    void Emit32(uint32_t v) {
        AppendLe32(code_, v);
    }
    void Emit64(uint64_t v) {
        AppendLe64(code_, v);
    }

    void Rex(bool w, uint8_t reg, uint8_t index, uint8_t rm, bool force = false) {
        const unsigned r = (static_cast<unsigned>(reg) >> 3U) & 1U;
        const unsigned x = (static_cast<unsigned>(index) >> 3U) & 1U;
        const unsigned b = (static_cast<unsigned>(rm) >> 3U) & 1U;
        if (w || r || x || b || force) {
            Emit8(static_cast<uint8_t>(0x40U | (w ? 8U : 0U) | (r << 2U) | (x << 1U) | b));
        }
    }

    void ModrmRr(uint8_t reg, uint8_t rm) {
        Emit8(static_cast<uint8_t>(0xC0U | ((reg & 7U) << 3U) | (rm & 7U)));
    }

    void ModrmMem(uint8_t reg, Reg base, int32_t disp) {
        const uint8_t bl = static_cast<uint8_t>(base) & 7U;
        uint8_t mod = 0;
        if (disp == 0 && bl != 5U) {
            mod = 0;
        } else if (disp >= -128 && disp <= 127) {
            mod = 1;
        } else {
            mod = 2;
        }
        Emit8(static_cast<uint8_t>((static_cast<unsigned>(mod) << 6U) |
                                   ((static_cast<unsigned>(reg) & 7U) << 3U) |
                                   static_cast<unsigned>(bl)));
        if (bl == 4U) { // RSP or R12 needs SIB
            Emit8(0x24U);
        }
        if (mod == 1) {
            Emit8(static_cast<uint8_t>(disp & 0xFF));
        } else if (mod == 2) {
            Emit32(static_cast<uint32_t>(disp));
        }
    }

    void Push(Reg r) {
        Rex(false, 0, 0, r);
        Emit8(static_cast<uint8_t>(0x50U + (r & 7U)));
    }
    void Pop(Reg r) {
        Rex(false, 0, 0, r);
        Emit8(static_cast<uint8_t>(0x58U + (r & 7U)));
    }
    void Ret() {
        Emit8(0xC3U);
    }
    void Ud2() {
        Emit8(0x0FU);
        Emit8(0x0BU);
    }
    void Mfence() {
        Emit8(0x0FU);
        Emit8(0xAEU);
        Emit8(0xF0U);
    }
    void Pause() {
        Emit8(0xF3U);
        Emit8(0x90U);
    }
    void Cld() {
        Emit8(0xFCU);
    }
    void Std() {
        Emit8(0xFDU);
    }
    void RepMovsb() {
        Emit8(0xF3U);
        Emit8(0xA4U);
    }
    void RepStosb() {
        Emit8(0xF3U);
        Emit8(0xAAU);
    }

    void Jmp(uint32_t lbl) {
        Emit8(0xE9U);
        fixups_.push_back({static_cast<uint32_t>(code_.size()), lbl});
        Emit32(0);
    }
    void Jcc(Cc cc, uint32_t lbl) {
        Emit8(0x0FU);
        Emit8(static_cast<uint8_t>(0x80U + static_cast<uint8_t>(cc)));
        fixups_.push_back({static_cast<uint32_t>(code_.size()), lbl});
        Emit32(0);
    }
    void Setcc(Cc cc, Reg dst) {
        Rex(false, 0, 0, dst, dst >= 4);
        Emit8(0x0FU);
        Emit8(static_cast<uint8_t>(0x90U + static_cast<uint8_t>(cc)));
        ModrmRr(0, dst);
    }

    void CallSym(const std::string& sym) {
        Emit8(0xE8U);
        relocs_.push_back(
            ObjReloc{static_cast<uint32_t>(code_.size()), sym, 0, ObjRelocKind::kRel32Call});
        Emit32(0);
    }
    void CallR(Reg r) {
        Rex(false, 0, 0, r);
        Emit8(0xFFU);
        ModrmRr(2, r);
    }
    void LeaRipSym(Reg dst, const std::string& sym, int64_t addend = 0) {
        Rex(true, dst, 0, 0);
        Emit8(0x8DU);
        Emit8(static_cast<uint8_t>(((dst & 7U) << 3U) | 5U));
        relocs_.push_back(
            ObjReloc{static_cast<uint32_t>(code_.size()), sym, addend, ObjRelocKind::kRel32Data});
        Emit32(0);
    }
    // PIE/PIC-safe load of a foreign symbol address via GOT (`mov dst, [rip + sym@GOTPCREL]`).
    void MovGotSym(Reg dst, const std::string& sym, int64_t addend = 0) {
        Rex(true, dst, 0, 0);
        Emit8(0x8BU);
        Emit8(static_cast<uint8_t>(((dst & 7U) << 3U) | 5U));
        relocs_.push_back(
            ObjReloc{static_cast<uint32_t>(code_.size()), sym, 0, ObjRelocKind::kGotPcRel});
        Emit32(0);
        if (addend != 0) {
            if (addend < std::numeric_limits<int32_t>::min() ||
                addend > std::numeric_limits<int32_t>::max()) {
                Unsupported("GOT symbol addend out of int32 range");
            }
            AddR64Imm32(dst, static_cast<int32_t>(addend));
        }
    }
    void LeaMem(Reg dst, Reg base, int32_t disp) {
        Rex(true, dst, 0, base);
        Emit8(0x8DU);
        ModrmMem(dst, base, disp);
    }

    void MovR64R64(Reg dst, Reg src) {
        if (dst == src) {
            return;
        }
        Rex(true, src, 0, dst);
        Emit8(0x89U);
        ModrmRr(src, dst);
    }
    void MovR32R32(Reg dst, Reg src) {
        Rex(false, src, 0, dst);
        Emit8(0x89U);
        ModrmRr(src, dst);
    }
    void MovImm64(Reg dst, uint64_t val) {
        if (val == 0) {
            XorR32R32(dst, dst);
            return;
        }
        if (val <= 0xFFFFFFFFULL) {
            Rex(false, 0, 0, dst);
            Emit8(static_cast<uint8_t>(0xB8U + (dst & 7U)));
            Emit32(static_cast<uint32_t>(val));
            return;
        }
        if (static_cast<int64_t>(val) >= std::numeric_limits<int32_t>::min() &&
            static_cast<int64_t>(val) <= std::numeric_limits<int32_t>::max()) {
            Rex(true, 0, 0, dst);
            Emit8(0xC7U);
            ModrmRr(0, dst);
            Emit32(static_cast<uint32_t>(static_cast<int32_t>(val)));
            return;
        }
        Rex(true, 0, 0, dst);
        Emit8(static_cast<uint8_t>(0xB8U + (dst & 7U)));
        Emit64(val);
    }

    // Load 1, 2, 4, or 8 bytes from [base + disp] into dst (zero-extended for 1/2/4 bytes).
    void LoadMem(unsigned bytes, Reg dst, Reg base, int32_t disp) {
        if (bytes == 1) {
            Rex(false, dst, 0, base);
            Emit8(0x0FU);
            Emit8(0xB6U); // movzx r32, byte [base+disp]
            ModrmMem(dst, base, disp);
        } else if (bytes == 2) {
            Rex(false, dst, 0, base);
            Emit8(0x0FU);
            Emit8(0xB7U); // movzx r32, word [base+disp]
            ModrmMem(dst, base, disp);
        } else if (bytes == 4) {
            Rex(false, dst, 0, base);
            Emit8(0x8BU); // mov r32, dword [base+disp]
            ModrmMem(dst, base, disp);
        } else if (bytes == 8) {
            Rex(true, dst, 0, base);
            Emit8(0x8BU); // mov r64, qword [base+disp]
            ModrmMem(dst, base, disp);
        } else {
            Unsupported("invalid load_mem size");
        }
    }

    // Store 1, 2, 4, or 8 bytes from src into [base + disp].
    void StoreMem(unsigned bytes, Reg base, int32_t disp, Reg src) {
        if (bytes == 1) {
            Rex(false, src, 0, base, src >= 4);
            Emit8(0x88U);
            ModrmMem(src, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, src, 0, base);
            Emit8(0x89U);
            ModrmMem(src, base, disp);
        } else if (bytes == 4) {
            Rex(false, src, 0, base);
            Emit8(0x89U);
            ModrmMem(src, base, disp);
        } else if (bytes == 8) {
            Rex(true, src, 0, base);
            Emit8(0x89U);
            ModrmMem(src, base, disp);
        } else {
            Unsupported("invalid store_mem size");
        }
    }

    void MovzxR64R8(Reg dst, Reg src) {
        Rex(false, dst, 0, src, src >= 4);
        Emit8(0x0FU);
        Emit8(0xB6U);
        ModrmRr(dst, src);
    }
    void MovzxR64R16(Reg dst, Reg src) {
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xB7U);
        ModrmRr(dst, src);
    }
    void MovsxR64R8(Reg dst, Reg src) {
        Rex(true, dst, 0, src, true);
        Emit8(0x0FU);
        Emit8(0xBEU);
        ModrmRr(dst, src);
    }
    void MovsxR64R16(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xBFU);
        ModrmRr(dst, src);
    }
    void MovsxR64R32(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x63U);
        ModrmRr(dst, src);
    }

    // Width-specific ALU ops (bytes in {1, 2, 4, 8}): dst op= src.
    void AluRr(unsigned bytes, uint8_t op8, uint8_t op_wide, Reg dst, Reg src) {
        if (bytes == 1) {
            Rex(false, src, 0, dst, dst >= 4 || src >= 4);
            Emit8(op8);
            ModrmRr(src, dst);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, src, 0, dst);
            Emit8(op_wide);
            ModrmRr(src, dst);
        } else if (bytes == 4) {
            Rex(false, src, 0, dst);
            Emit8(op_wide);
            ModrmRr(src, dst);
        } else if (bytes == 8) {
            Rex(true, src, 0, dst);
            Emit8(op_wide);
            ModrmRr(src, dst);
        } else {
            Unsupported("invalid alu width");
        }
    }

    void AddRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x00U, 0x01U, d, s);
    }
    void AdcR64R64(Reg d, Reg s) {
        AluRr(8, 0x10U, 0x11U, d, s);
    }
    void SbbR64R64(Reg d, Reg s) {
        AluRr(8, 0x18U, 0x19U, d, s);
    }
    void OrRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x08U, 0x09U, d, s);
    }
    void AndRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x20U, 0x21U, d, s);
    }
    void SubRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x28U, 0x29U, d, s);
    }
    void XorRr(unsigned b, Reg d, Reg s) {
        AluRr(b, 0x30U, 0x31U, d, s);
    }
    void CmpRr(unsigned b, Reg a, Reg breg) {
        AluRr(b, 0x38U, 0x39U, a, breg);
    }
    void TestRr(unsigned b, Reg a, Reg breg) {
        AluRr(b, 0x84U, 0x85U, a, breg);
    }

    void NotR(unsigned bytes, Reg r) {
        if (bytes == 1) {
            Rex(false, 0, 0, r, r >= 4);
            Emit8(0xF6U);
            ModrmRr(2, r);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(2, r);
        } else if (bytes == 4) {
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(2, r);
        } else if (bytes == 8) {
            Rex(true, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(2, r);
        } else {
            Unsupported("invalid not_r width");
        }
    }
    void NegR(unsigned bytes, Reg r) {
        if (bytes == 1) {
            Rex(false, 0, 0, r, r >= 4);
            Emit8(0xF6U);
            ModrmRr(3, r);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(3, r);
        } else if (bytes == 4) {
            Rex(false, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(3, r);
        } else if (bytes == 8) {
            Rex(true, 0, 0, r);
            Emit8(0xF7U);
            ModrmRr(3, r);
        } else {
            Unsupported("invalid neg_r width");
        }
    }

    // x86-64 TSO atomic memory operations (1, 2, 4, or 8 bytes).
    // XCHG m, r has an implicit LOCK prefix on x86-64.
    void XchgMemR(unsigned bytes, Reg base, int32_t disp, Reg reg) {
        if (bytes == 1) {
            Rex(false, reg, 0, base, reg >= 4);
            Emit8(0x86U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, reg, 0, base);
            Emit8(0x87U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 4) {
            Rex(false, reg, 0, base);
            Emit8(0x87U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 8) {
            Rex(true, reg, 0, base);
            Emit8(0x87U);
            ModrmMem(reg, base, disp);
        } else {
            Unsupported("invalid xchg_mem_r width");
        }
    }
    void LockXaddMemR(unsigned bytes, Reg base, int32_t disp, Reg reg) {
        Emit8(0xF0U); // LOCK
        if (bytes == 1) {
            Rex(false, reg, 0, base, reg >= 4);
            Emit8(0x0FU);
            Emit8(0xC0U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, reg, 0, base);
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 4) {
            Rex(false, reg, 0, base);
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(reg, base, disp);
        } else if (bytes == 8) {
            Rex(true, reg, 0, base);
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(reg, base, disp);
        } else {
            Unsupported("invalid lock_xadd_mem_r width");
        }
    }
    void LockCmpxchgMemR(unsigned bytes, Reg base, int32_t disp, Reg desired) {
        Emit8(0xF0U); // LOCK
        if (bytes == 1) {
            Rex(false, desired, 0, base, desired >= 4);
            Emit8(0x0FU);
            Emit8(0xB0U);
            ModrmMem(desired, base, disp);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, desired, 0, base);
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(desired, base, disp);
        } else if (bytes == 4) {
            Rex(false, desired, 0, base);
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(desired, base, disp);
        } else if (bytes == 8) {
            Rex(true, desired, 0, base);
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(desired, base, disp);
        } else {
            Unsupported("invalid lock_cmpxchg_mem_r width");
        }
    }

    void XorR32R32(Reg dst, Reg src) {
        Rex(false, src, 0, dst);
        Emit8(0x31U);
        ModrmRr(src, dst);
    }

    void AddR64Imm32(Reg dst, int32_t imm) {
        if (imm == 0) {
            return;
        }
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(0, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(0, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void SubR64Imm32(Reg dst, int32_t imm) {
        if (imm == 0) {
            return;
        }
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(5, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(5, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void AndR64Imm32(Reg dst, int32_t imm) {
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(4, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(4, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void CmpR64Imm32(Reg dst, int32_t imm) {
        Rex(true, 0, 0, dst);
        if (imm >= -128 && imm <= 127) {
            Emit8(0x83U);
            ModrmRr(7, dst);
            Emit8(static_cast<uint8_t>(imm & 0xFF));
        } else {
            Emit8(0x81U);
            ModrmRr(7, dst);
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void NegR64(Reg dst) {
        Rex(true, 0, 0, dst);
        Emit8(0xF7U);
        ModrmRr(3, dst);
    }
    void TestR8Imm8(Reg dst, uint8_t imm) {
        Rex(false, 0, 0, dst, dst >= 4);
        Emit8(0xF6U);
        ModrmRr(0, dst);
        Emit8(imm);
    }
    void OrMem64Imm8(Reg base, int32_t disp, int8_t imm) {
        Rex(true, 0, 0, base);
        Emit8(0x83U);
        ModrmMem(1, base, disp);
        Emit8(static_cast<uint8_t>(imm));
    }

    // Signed multiply: 16/32/64 two-operand imul dst, src; for 8-bit uses `imul src` (AL * src ->
    // AX).
    void ImulRr(unsigned bytes, Reg dst, Reg src) {
        if (bytes == 1) {
            assert(dst == kRax);
            Rex(false, 0, 0, src, src >= 4);
            Emit8(0xF6U);
            ModrmRr(5, src);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, dst, 0, src);
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(dst, src);
        } else if (bytes == 4) {
            Rex(false, dst, 0, src);
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(dst, src);
        } else if (bytes == 8) {
            Rex(true, dst, 0, src);
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(dst, src);
        }
    }

    // Unsigned multiply: RAX * src -> RDX:RAX (or AX for 8-bit), sets CF/OF.
    void MulR(unsigned bytes, Reg src) {
        if (bytes == 1) {
            Rex(false, 0, 0, src, src >= 4);
            Emit8(0xF6U);
            ModrmRr(4, src);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, src);
            Emit8(0xF7U);
            ModrmRr(4, src);
        } else if (bytes == 4) {
            Rex(false, 0, 0, src);
            Emit8(0xF7U);
            ModrmRr(4, src);
        } else if (bytes == 8) {
            Rex(true, 0, 0, src);
            Emit8(0xF7U);
            ModrmRr(4, src);
        }
    }

    // Signed/unsigned divide: dividend in RAX, divisor in src (not RAX/RDX).
    // Result: quotient in RAX, remainder in RDX (or AH for 8-bit, moved to AL when `rem`).
    void Divmod(unsigned bytes, bool is_signed, bool want_rem, Reg divisor) {
        if (bytes == 1) {
            if (is_signed) {
                Emit8(0x66U);
                Emit8(0x98U); // cbw (AL -> AX)
                Rex(false, 0, 0, divisor, divisor >= 4);
                Emit8(0xF6U);
                ModrmRr(7, divisor); // idiv r8
            } else {
                MovzxR64R8(kRax, kRax); // zero AH
                Rex(false, 0, 0, divisor, divisor >= 4);
                Emit8(0xF6U);
                ModrmRr(6, divisor); // div r8
            }
            if (want_rem) {
                // shr eax, 8 -> AL = AH
                Emit8(0xC1U);
                ModrmRr(5, kRax);
                Emit8(8);
            }
            return;
        }
        if (is_signed) {
            if (bytes == 2) {
                Emit8(0x66U);
                Emit8(0x99U); // cwd
            } else if (bytes == 4) {
                Emit8(0x99U); // cdq
            } else {
                Emit8(0x48U);
                Emit8(0x99U); // cqo
            }
        } else {
            XorR32R32(kRdx, kRdx);
        }
        if (bytes == 2) {
            Emit8(0x66U);
        }
        Rex(bytes == 8, 0, 0, divisor);
        Emit8(0xF7U);
        ModrmRr(is_signed ? 7 : 6, divisor);
        if (want_rem) {
            MovR64R64(kRax, kRdx);
        }
    }

    // Shift dst by CL (ext: 4=SHL, 5=SHR, 7=SAR).
    void ShiftCl(unsigned bytes, uint8_t ext, Reg dst) {
        if (bytes == 1) {
            Rex(false, 0, 0, dst, dst >= 4);
            Emit8(0xD2U);
            ModrmRr(ext, dst);
        } else if (bytes == 2) {
            Emit8(0x66U);
            Rex(false, 0, 0, dst);
            Emit8(0xD3U);
            ModrmRr(ext, dst);
        } else if (bytes == 4) {
            Rex(false, 0, 0, dst);
            Emit8(0xD3U);
            ModrmRr(ext, dst);
        } else if (bytes == 8) {
            Rex(true, 0, 0, dst);
            Emit8(0xD3U);
            ModrmRr(ext, dst);
        }
    }

    void ShiftImm8(unsigned bytes, uint8_t ext, Reg dst, uint8_t count) {
        if (bytes == 2) {
            Emit8(0x66U);
        }
        Rex(bytes == 8, 0, 0, dst, bytes == 1 && dst >= 4);
        Emit8(bytes == 1 ? 0xC0U : 0xC1U);
        ModrmRr(ext, dst);
        Emit8(count);
    }
    void ShldR64R64Cl(Reg dst, Reg src) {
        Rex(true, src, 0, dst);
        Emit8(0x0FU);
        Emit8(0xA5U);
        ModrmRr(src, dst);
    }
    void ShrdR64R64Cl(Reg dst, Reg src) {
        Rex(true, src, 0, dst);
        Emit8(0x0FU);
        Emit8(0xADU);
        ModrmRr(src, dst);
    }

    void BswapR(unsigned bytes, Reg r) {
        if (bytes == 2) {
            ShiftImm8(2, 0 /* ROL */, r, 8);
        } else if (bytes == 4) {
            Rex(false, 0, 0, r);
            Emit8(0x0FU);
            Emit8(static_cast<uint8_t>(0xC8U + (r & 7U)));
        } else if (bytes == 8) {
            Rex(true, 0, 0, r);
            Emit8(0x0FU);
            Emit8(static_cast<uint8_t>(0xC8U + (r & 7U)));
        }
    }
    void BsfR64R64(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xBCU);
        ModrmRr(dst, src);
    }
    void BsrR64R64(Reg dst, Reg src) {
        Rex(true, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0xBDU);
        ModrmRr(dst, src);
    }

    // SSE2 floating-point instructions
    void MovfpLoad(bool is_f64, Xmm dst, Reg base, int32_t disp) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, dst, 0, base);
        Emit8(0x0FU);
        Emit8(0x10U);
        ModrmMem(dst, base, disp);
    }
    void MovfpStore(bool is_f64, Reg base, int32_t disp, Xmm src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, src, 0, base);
        Emit8(0x0FU);
        Emit8(0x11U);
        ModrmMem(src, base, disp);
    }
    void MovfpRr(bool is_f64, Xmm dst, Xmm src) {
        if (dst == src) {
            return;
        }
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x10U);
        ModrmRr(dst, src);
    }
    void MovXmmGpr(bool is_64, Xmm dst, Reg src) {
        Emit8(0x66U);
        Rex(is_64, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x6EU);
        ModrmRr(dst, src);
    }
    void MovGprXmm(bool is_64, Reg dst, Xmm src) {
        Emit8(0x66U);
        Rex(is_64, src, 0, dst);
        Emit8(0x0FU);
        Emit8(0x7EU);
        ModrmRr(src, dst);
    }
    void Pshufd(Xmm dst, Xmm src, uint8_t imm8) {
        Emit8(0x66U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x70U);
        ModrmRr(dst, src);
        Emit8(imm8);
    }
    void FpBinop(bool is_f64, uint8_t op, Xmm dst, Xmm src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(op); // 0x58=add, 0x5C=sub, 0x59=mul, 0x5E=div, 0x51=sqrt
        ModrmRr(dst, src);
    }
    void Ucomi(bool is_f64, Xmm a, Xmm b) {
        if (is_f64) {
            Emit8(0x66U);
        }
        Rex(false, a, 0, b);
        Emit8(0x0FU);
        Emit8(0x2EU);
        ModrmRr(a, b);
    }
    void CvtSi2fp(bool is_f64, bool is_i64, Xmm dst, Reg src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(is_i64, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x2AU);
        ModrmRr(dst, src);
    }
    void CvttFp2si(bool is_f64, bool is_i64, Reg dst, Xmm src) {
        Emit8(is_f64 ? 0xF2U : 0xF3U);
        Rex(is_i64, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x2CU);
        ModrmRr(dst, src);
    }
    void Cvtss2sd(Xmm dst, Xmm src) {
        Emit8(0xF3U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x5AU);
        ModrmRr(dst, src);
    }
    void Cvtsd2ss(Xmm dst, Xmm src) {
        Emit8(0xF2U);
        Rex(false, dst, 0, src);
        Emit8(0x0FU);
        Emit8(0x5AU);
        ModrmRr(dst, src);
    }
    // x87 FPU load/store for 3- and 4-float aggregate returns (LLVM RetCC_X86_64_C ST0/ST1).
    void X87Fld(bool is_f64, Reg base, int32_t disp) {
        Rex(false, 0, 0, base);
        Emit8(is_f64 ? 0xDDU : 0xD9U);
        ModrmMem(0, base, disp);
    }
    void X87Fstp(bool is_f64, Reg base, int32_t disp) {
        Rex(false, 0, 0, base);
        Emit8(is_f64 ? 0xDDU : 0xD9U);
        ModrmMem(3, base, disp);
    }
    void X87Fldz() {
        Emit8(0xD9U);
        Emit8(0xEEU);
    }
    void X87FstpSt0() {
        Emit8(0xDDU);
        Emit8(0xD8U);
    }

  private:
    std::vector<uint8_t> code_;
    std::vector<ObjReloc> relocs_;
    struct Fixup {
        uint32_t patch_off;
        uint32_t label;
    };
    std::vector<int32_t> label_pos_;
    std::vector<Fixup> fixups_;
};

}  // namespace crux::x64

#endif  // AGNI_SRC_BACKEND_X64_ASSEMBLER_H_
