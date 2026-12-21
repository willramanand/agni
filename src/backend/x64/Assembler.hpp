#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "backend/x64/Bytes.hpp"
#include "backend/x64/Object.hpp"
#include "backend/x64/Registers.hpp"

namespace Agni::X64
{

// Encoder for one function. Local branch displacements resolve when all
// labels have been bound. External references remain symbolic relocations.

class X64Asm
{
public:
    auto Code() -> std::vector<uint8_t>&
    {
        return m_Code;
    }
    auto Relocs() -> std::vector<ObjReloc>&
    {
        return m_Relocs;
    }

    auto NewLabel() -> uint32_t
    {
        const auto k_Id = static_cast<uint32_t>(m_LabelPos.size());
        m_LabelPos.push_back(-1);
        return k_Id;
    }

    [[nodiscard]]
    auto HasError() const noexcept -> bool
    {
        return !m_Error.empty();
    }
    [[nodiscard]]
    auto Error() const noexcept -> const std::string&
    {
        return m_Error;
    }
    void SetError(std::string msg)
    {
        if (m_Error.empty())
        {
            m_Error = std::move(msg);
        }
    }

    void Bind(uint32_t lbl)
    {
        if (m_Code.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max() / 2))
        {
            SetError("function too large for rel32");
            return;
        }
        m_LabelPos[lbl] = static_cast<int32_t>(m_Code.size());
    }

    [[nodiscard]]
    auto FinalizeLabels() -> std::expected<void, std::string>
    {
        if (!m_Error.empty())
        {
            return std::unexpected(m_Error);
        }
        if (m_Code.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max() / 2))
        {
            SetError("function too large for rel32");
            return std::unexpected(m_Error);
        }
        for (const auto& fix : m_Fixups)
        {
            const int32_t k_Target = m_LabelPos[fix.m_Label];
            if (k_Target < 0)
            {
                SetError("branch to unbound label");
                return std::unexpected(m_Error);
            }
            const int32_t k_Rel = k_Target - static_cast<int32_t>(fix.m_PatchOff + 4);
            PatchLe32(m_Code, fix.m_PatchOff, static_cast<uint32_t>(k_Rel));
        }
        m_Fixups.clear();
        return {};
    }

    void Emit8(uint8_t b)
    {
        m_Code.push_back(b);
    }
    void Emit32(uint32_t v)
    {
        AppendLe32(m_Code, v);
    }
    void Emit64(uint64_t v)
    {
        AppendLe64(m_Code, v);
    }

    void Rex(bool w, uint8_t reg, uint8_t index, uint8_t rm, bool force = false)
    {
        const unsigned k_R = (static_cast<unsigned>(reg) >> 3U) & 1U;
        const unsigned k_X = (static_cast<unsigned>(index) >> 3U) & 1U;
        const unsigned k_B = (static_cast<unsigned>(rm) >> 3U) & 1U;
        if (w || k_R || k_X || k_B || force)
        {
            Emit8(static_cast<uint8_t>(0x40U | (w ? 8U : 0U) | (k_R << 2U) | (k_X << 1U) | k_B));
        }
    }

    void ModrmRr(uint8_t reg, uint8_t rm)
    {
        Emit8(static_cast<uint8_t>(0xC0U | ((reg & 7U) << 3U) | (rm & 7U)));
    }

    void ModrmMem(uint8_t reg, Reg base, int32_t disp)
    {
        const uint8_t k_Bl = static_cast<uint8_t>(base) & 7U;
        uint8_t mod = 0;
        if (disp == 0 && k_Bl != 5U)
        {
            mod = 0;
        }
        else if (disp >= -128 && disp <= 127)
        {
            mod = 1;
        }
        else
        {
            mod = 2;
        }
        Emit8(static_cast<uint8_t>((static_cast<unsigned>(mod) << 6U) | ((static_cast<unsigned>(reg) & 7U) << 3U) |
                                   static_cast<unsigned>(k_Bl)));
        if (k_Bl == 4U)
        { // RSP or R12 needs SIB
            Emit8(0x24U);
        }
        if (mod == 1)
        {
            Emit8(static_cast<uint8_t>(static_cast<uint32_t>(disp) & 0xFFU));
        }
        else if (mod == 2)
        {
            Emit32(static_cast<uint32_t>(disp));
        }
    }

    void Push(Reg r)
    {
        Rex(false, 0, 0, RegNum(r));
        Emit8(static_cast<uint8_t>(0x50U + (RegNum(r) & 7U)));
    }
    void Pop(Reg r)
    {
        Rex(false, 0, 0, RegNum(r));
        Emit8(static_cast<uint8_t>(0x58U + (RegNum(r) & 7U)));
    }
    void Ret()
    {
        Emit8(0xC3U);
    }
    void Ud2()
    {
        Emit8(0x0FU);
        Emit8(0x0BU);
    }
    void Mfence()
    {
        Emit8(0x0FU);
        Emit8(0xAEU);
        Emit8(0xF0U);
    }
    void Pause()
    {
        Emit8(0xF3U);
        Emit8(0x90U);
    }
    void Cld()
    {
        Emit8(0xFCU);
    }
    void Std()
    {
        Emit8(0xFDU);
    }
    void RepMovsb()
    {
        Emit8(0xF3U);
        Emit8(0xA4U);
    }
    void RepStosb()
    {
        Emit8(0xF3U);
        Emit8(0xAAU);
    }

    void Jmp(uint32_t lbl)
    {
        Emit8(0xE9U);
        m_Fixups.push_back({static_cast<uint32_t>(m_Code.size()), lbl});
        Emit32(0);
    }
    void Jcc(Cc cc, uint32_t lbl)
    {
        Emit8(0x0FU);
        Emit8(static_cast<uint8_t>(0x80U + static_cast<uint8_t>(cc)));
        m_Fixups.push_back({static_cast<uint32_t>(m_Code.size()), lbl});
        Emit32(0);
    }
    void Setcc(Cc cc, Reg dst)
    {
        Rex(false, 0, 0, RegNum(dst), RegNum(dst) >= 4);
        Emit8(0x0FU);
        Emit8(static_cast<uint8_t>(0x90U + static_cast<uint8_t>(cc)));
        ModrmRr(0, RegNum(dst));
    }

    void CallSym(const std::string& sym)
    {
        Emit8(0xE8U);
        m_Relocs.push_back(ObjReloc{static_cast<uint32_t>(m_Code.size()), sym, 0, ObjRelocKind::Rel32Call});
        Emit32(0);
    }
    void CallR(Reg r)
    {
        Rex(false, 0, 0, RegNum(r));
        Emit8(0xFFU);
        ModrmRr(2, RegNum(r));
    }
    void LeaRipSym(Reg dst, const std::string& sym, int64_t addend = 0)
    {
        Rex(true, RegNum(dst), 0, 0);
        Emit8(0x8DU);
        Emit8(static_cast<uint8_t>(((RegNum(dst) & 7U) << 3U) | 5U));
        m_Relocs.push_back(ObjReloc{static_cast<uint32_t>(m_Code.size()), sym, addend, ObjRelocKind::Rel32Data});
        Emit32(0);
    }
    // PIE/PIC-safe load of a foreign symbol address via GOT (`mov dst, [rip +
    // sym@GOTPCREL]`).
    void MovGotSym(Reg dst, const std::string& sym, int64_t addend = 0)
    {
        Rex(true, RegNum(dst), 0, 0);
        Emit8(0x8BU);
        Emit8(static_cast<uint8_t>(((RegNum(dst) & 7U) << 3U) | 5U));
        m_Relocs.push_back(ObjReloc{static_cast<uint32_t>(m_Code.size()), sym, 0, ObjRelocKind::GotPcRel});
        Emit32(0);
        if (addend != 0)
        {
            if (addend < std::numeric_limits<int32_t>::min() || addend > std::numeric_limits<int32_t>::max())
            {
                SetError("GOT symbol addend out of int32 range");
                return;
            }
            AddR64Imm32(dst, static_cast<int32_t>(addend));
        }
    }
    void LeaMem(Reg dst, Reg base, int32_t disp)
    {
        Rex(true, RegNum(dst), 0, RegNum(base));
        Emit8(0x8DU);
        ModrmMem(RegNum(dst), base, disp);
    }

    void MovR64R64(Reg dst, Reg src)
    {
        if (dst == src)
        {
            return;
        }
        Rex(true, RegNum(src), 0, RegNum(dst));
        Emit8(0x89U);
        ModrmRr(RegNum(src), RegNum(dst));
    }
    void MovR32R32(Reg dst, Reg src)
    {
        Rex(false, RegNum(src), 0, RegNum(dst));
        Emit8(0x89U);
        ModrmRr(RegNum(src), RegNum(dst));
    }
    void MovImm64(Reg dst, uint64_t val)
    {
        if (val == 0)
        {
            XorR32R32(dst, dst);
            return;
        }
        if (val <= 0xFFFFFFFFULL)
        {
            Rex(false, 0, 0, RegNum(dst));
            Emit8(static_cast<uint8_t>(0xB8U + (RegNum(dst) & 7U)));
            Emit32(static_cast<uint32_t>(val));
            return;
        }
        if (static_cast<int64_t>(val) >= std::numeric_limits<int32_t>::min() &&
            static_cast<int64_t>(val) <= std::numeric_limits<int32_t>::max())
        {
            Rex(true, 0, 0, RegNum(dst));
            Emit8(0xC7U);
            ModrmRr(0, RegNum(dst));
            Emit32(static_cast<uint32_t>(static_cast<int32_t>(val)));
            return;
        }
        Rex(true, 0, 0, RegNum(dst));
        Emit8(static_cast<uint8_t>(0xB8U + (RegNum(dst) & 7U)));
        Emit64(val);
    }

    // Load 1, 2, 4, or 8 bytes from [base + disp] into dst (zero-extended for
    // 1/2/4 bytes).
    void LoadMem(unsigned bytes, Reg dst, Reg base, int32_t disp)
    {
        if (bytes == 1)
        {
            Rex(false, RegNum(dst), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xB6U); // movzx r32, byte [base+disp]
            ModrmMem(RegNum(dst), base, disp);
        }
        else if (bytes == 2)
        {
            Rex(false, RegNum(dst), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xB7U); // movzx r32, word [base+disp]
            ModrmMem(RegNum(dst), base, disp);
        }
        else if (bytes == 4)
        {
            Rex(false, RegNum(dst), 0, RegNum(base));
            Emit8(0x8BU); // mov r32, dword [base+disp]
            ModrmMem(RegNum(dst), base, disp);
        }
        else if (bytes == 8)
        {
            Rex(true, RegNum(dst), 0, RegNum(base));
            Emit8(0x8BU); // mov r64, qword [base+disp]
            ModrmMem(RegNum(dst), base, disp);
        }
        else
        {
            SetError("invalid load_mem size");
            return;
        }
    }

    // Store 1, 2, 4, or 8 bytes from src into [base + disp].
    void StoreMem(unsigned bytes, Reg base, int32_t disp, Reg src)
    {
        if (bytes == 1)
        {
            Rex(false, RegNum(src), 0, RegNum(base), RegNum(src) >= 4);
            Emit8(0x88U);
            ModrmMem(RegNum(src), base, disp);
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, RegNum(src), 0, RegNum(base));
            Emit8(0x89U);
            ModrmMem(RegNum(src), base, disp);
        }
        else if (bytes == 4)
        {
            Rex(false, RegNum(src), 0, RegNum(base));
            Emit8(0x89U);
            ModrmMem(RegNum(src), base, disp);
        }
        else if (bytes == 8)
        {
            Rex(true, RegNum(src), 0, RegNum(base));
            Emit8(0x89U);
            ModrmMem(RegNum(src), base, disp);
        }
        else
        {
            SetError("invalid store_mem size");
            return;
        }
    }

    void MovzxR64R8(Reg dst, Reg src)
    {
        Rex(false, RegNum(dst), 0, RegNum(src), RegNum(src) >= 4);
        Emit8(0x0FU);
        Emit8(0xB6U);
        ModrmRr(RegNum(dst), RegNum(src));
    }
    void MovzxR64R16(Reg dst, Reg src)
    {
        Rex(false, RegNum(dst), 0, RegNum(src));
        Emit8(0x0FU);
        Emit8(0xB7U);
        ModrmRr(RegNum(dst), RegNum(src));
    }
    void MovsxR64R8(Reg dst, Reg src)
    {
        Rex(true, RegNum(dst), 0, RegNum(src), true);
        Emit8(0x0FU);
        Emit8(0xBEU);
        ModrmRr(RegNum(dst), RegNum(src));
    }
    void MovsxR64R16(Reg dst, Reg src)
    {
        Rex(true, RegNum(dst), 0, RegNum(src));
        Emit8(0x0FU);
        Emit8(0xBFU);
        ModrmRr(RegNum(dst), RegNum(src));
    }
    void MovsxR64R32(Reg dst, Reg src)
    {
        Rex(true, RegNum(dst), 0, RegNum(src));
        Emit8(0x63U);
        ModrmRr(RegNum(dst), RegNum(src));
    }

    // Width-specific ALU ops (bytes in {1, 2, 4, 8}): dst op= src.
    void AluRr(unsigned bytes, uint8_t op8, uint8_t opWide, Reg dst, Reg src)
    {
        if (bytes == 1)
        {
            Rex(false, RegNum(src), 0, RegNum(dst), RegNum(dst) >= 4 || RegNum(src) >= 4);
            Emit8(op8);
            ModrmRr(RegNum(src), RegNum(dst));
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, RegNum(src), 0, RegNum(dst));
            Emit8(opWide);
            ModrmRr(RegNum(src), RegNum(dst));
        }
        else if (bytes == 4)
        {
            Rex(false, RegNum(src), 0, RegNum(dst));
            Emit8(opWide);
            ModrmRr(RegNum(src), RegNum(dst));
        }
        else if (bytes == 8)
        {
            Rex(true, RegNum(src), 0, RegNum(dst));
            Emit8(opWide);
            ModrmRr(RegNum(src), RegNum(dst));
        }
        else
        {
            SetError("invalid alu width");
            return;
        }
    }

    void AddRr(unsigned b, Reg d, Reg s)
    {
        AluRr(b, 0x00U, 0x01U, d, s);
    }
    void AdcR64R64(Reg d, Reg s)
    {
        AluRr(8, 0x10U, 0x11U, d, s);
    }
    void SbbR64R64(Reg d, Reg s)
    {
        AluRr(8, 0x18U, 0x19U, d, s);
    }
    void OrRr(unsigned b, Reg d, Reg s)
    {
        AluRr(b, 0x08U, 0x09U, d, s);
    }
    void AndRr(unsigned b, Reg d, Reg s)
    {
        AluRr(b, 0x20U, 0x21U, d, s);
    }
    void SubRr(unsigned b, Reg d, Reg s)
    {
        AluRr(b, 0x28U, 0x29U, d, s);
    }
    void XorRr(unsigned b, Reg d, Reg s)
    {
        AluRr(b, 0x30U, 0x31U, d, s);
    }
    void CmpRr(unsigned b, Reg a, Reg breg)
    {
        AluRr(b, 0x38U, 0x39U, a, breg);
    }
    void TestRr(unsigned b, Reg a, Reg breg)
    {
        AluRr(b, 0x84U, 0x85U, a, breg);
    }

    void NotR(unsigned bytes, Reg r)
    {
        if (bytes == 1)
        {
            Rex(false, 0, 0, RegNum(r), RegNum(r) >= 4);
            Emit8(0xF6U);
            ModrmRr(2, RegNum(r));
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, 0, 0, RegNum(r));
            Emit8(0xF7U);
            ModrmRr(2, RegNum(r));
        }
        else if (bytes == 4)
        {
            Rex(false, 0, 0, RegNum(r));
            Emit8(0xF7U);
            ModrmRr(2, RegNum(r));
        }
        else if (bytes == 8)
        {
            Rex(true, 0, 0, RegNum(r));
            Emit8(0xF7U);
            ModrmRr(2, RegNum(r));
        }
        else
        {
            SetError("invalid not_r width");
            return;
        }
    }
    void NegR(unsigned bytes, Reg r)
    {
        if (bytes == 1)
        {
            Rex(false, 0, 0, RegNum(r), RegNum(r) >= 4);
            Emit8(0xF6U);
            ModrmRr(3, RegNum(r));
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, 0, 0, RegNum(r));
            Emit8(0xF7U);
            ModrmRr(3, RegNum(r));
        }
        else if (bytes == 4)
        {
            Rex(false, 0, 0, RegNum(r));
            Emit8(0xF7U);
            ModrmRr(3, RegNum(r));
        }
        else if (bytes == 8)
        {
            Rex(true, 0, 0, RegNum(r));
            Emit8(0xF7U);
            ModrmRr(3, RegNum(r));
        }
        else
        {
            SetError("invalid neg_r width");
            return;
        }
    }

    // x86-64 TSO atomic memory operations (1, 2, 4, or 8 bytes).
    // XCHG m, r has an implicit LOCK prefix on x86-64.
    void XchgMemR(unsigned bytes, Reg base, int32_t disp, Reg reg)
    {
        if (bytes == 1)
        {
            Rex(false, RegNum(reg), 0, RegNum(base), RegNum(reg) >= 4);
            Emit8(0x86U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, RegNum(reg), 0, RegNum(base));
            Emit8(0x87U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else if (bytes == 4)
        {
            Rex(false, RegNum(reg), 0, RegNum(base));
            Emit8(0x87U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else if (bytes == 8)
        {
            Rex(true, RegNum(reg), 0, RegNum(base));
            Emit8(0x87U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else
        {
            SetError("invalid xchg_mem_r width");
            return;
        }
    }
    void LockXaddMemR(unsigned bytes, Reg base, int32_t disp, Reg reg)
    {
        Emit8(0xF0U); // LOCK
        if (bytes == 1)
        {
            Rex(false, RegNum(reg), 0, RegNum(base), RegNum(reg) >= 4);
            Emit8(0x0FU);
            Emit8(0xC0U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, RegNum(reg), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else if (bytes == 4)
        {
            Rex(false, RegNum(reg), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else if (bytes == 8)
        {
            Rex(true, RegNum(reg), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xC1U);
            ModrmMem(RegNum(reg), base, disp);
        }
        else
        {
            SetError("invalid lock_xadd_mem_r width");
            return;
        }
    }
    void LockCmpxchgMemR(unsigned bytes, Reg base, int32_t disp, Reg desired)
    {
        Emit8(0xF0U); // LOCK
        if (bytes == 1)
        {
            Rex(false, RegNum(desired), 0, RegNum(base), RegNum(desired) >= 4);
            Emit8(0x0FU);
            Emit8(0xB0U);
            ModrmMem(RegNum(desired), base, disp);
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, RegNum(desired), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(RegNum(desired), base, disp);
        }
        else if (bytes == 4)
        {
            Rex(false, RegNum(desired), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(RegNum(desired), base, disp);
        }
        else if (bytes == 8)
        {
            Rex(true, RegNum(desired), 0, RegNum(base));
            Emit8(0x0FU);
            Emit8(0xB1U);
            ModrmMem(RegNum(desired), base, disp);
        }
        else
        {
            SetError("invalid lock_cmpxchg_mem_r width");
            return;
        }
    }

    void XorR32R32(Reg dst, Reg src)
    {
        Rex(false, RegNum(src), 0, RegNum(dst));
        Emit8(0x31U);
        ModrmRr(RegNum(src), RegNum(dst));
    }

    void AddR64Imm32(Reg dst, int32_t imm)
    {
        if (imm == 0)
        {
            return;
        }
        Rex(true, 0, 0, RegNum(dst));
        if (imm >= -128 && imm <= 127)
        {
            Emit8(0x83U);
            ModrmRr(0, RegNum(dst));
            Emit8(static_cast<uint8_t>(static_cast<uint32_t>(imm) & 0xFFU));
        }
        else
        {
            Emit8(0x81U);
            ModrmRr(0, RegNum(dst));
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void SubR64Imm32(Reg dst, int32_t imm)
    {
        if (imm == 0)
        {
            return;
        }
        Rex(true, 0, 0, RegNum(dst));
        if (imm >= -128 && imm <= 127)
        {
            Emit8(0x83U);
            ModrmRr(5, RegNum(dst));
            Emit8(static_cast<uint8_t>(static_cast<uint32_t>(imm) & 0xFFU));
        }
        else
        {
            Emit8(0x81U);
            ModrmRr(5, RegNum(dst));
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void AndR64Imm32(Reg dst, int32_t imm)
    {
        Rex(true, 0, 0, RegNum(dst));
        if (imm >= -128 && imm <= 127)
        {
            Emit8(0x83U);
            ModrmRr(4, RegNum(dst));
            Emit8(static_cast<uint8_t>(static_cast<uint32_t>(imm) & 0xFFU));
        }
        else
        {
            Emit8(0x81U);
            ModrmRr(4, RegNum(dst));
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void CmpR64Imm32(Reg dst, int32_t imm)
    {
        Rex(true, 0, 0, RegNum(dst));
        if (imm >= -128 && imm <= 127)
        {
            Emit8(0x83U);
            ModrmRr(7, RegNum(dst));
            Emit8(static_cast<uint8_t>(static_cast<uint32_t>(imm) & 0xFFU));
        }
        else
        {
            Emit8(0x81U);
            ModrmRr(7, RegNum(dst));
            Emit32(static_cast<uint32_t>(imm));
        }
    }
    void NegR64(Reg dst)
    {
        Rex(true, 0, 0, RegNum(dst));
        Emit8(0xF7U);
        ModrmRr(3, RegNum(dst));
    }
    void TestR8Imm8(Reg dst, uint8_t imm)
    {
        Rex(false, 0, 0, RegNum(dst), RegNum(dst) >= 4);
        Emit8(0xF6U);
        ModrmRr(0, RegNum(dst));
        Emit8(imm);
    }
    void OrMem64Imm8(Reg base, int32_t disp, int8_t imm)
    {
        Rex(true, 0, 0, RegNum(base));
        Emit8(0x83U);
        ModrmMem(1, base, disp);
        Emit8(static_cast<uint8_t>(imm));
    }

    // Signed multiply: 16/32/64 two-operand imul dst, src; for 8-bit uses `imul
    // src` (AL * src -> AX).
    void ImulRr(unsigned bytes, Reg dst, Reg src)
    {
        if (bytes == 1)
        {
            assert(dst == Reg::Rax);
            Rex(false, 0, 0, RegNum(src), RegNum(src) >= 4);
            Emit8(0xF6U);
            ModrmRr(5, RegNum(src));
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, RegNum(dst), 0, RegNum(src));
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(RegNum(dst), RegNum(src));
        }
        else if (bytes == 4)
        {
            Rex(false, RegNum(dst), 0, RegNum(src));
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(RegNum(dst), RegNum(src));
        }
        else if (bytes == 8)
        {
            Rex(true, RegNum(dst), 0, RegNum(src));
            Emit8(0x0FU);
            Emit8(0xAFU);
            ModrmRr(RegNum(dst), RegNum(src));
        }
    }

    // Unsigned multiply: RAX * src -> RDX:RAX (or AX for 8-bit), sets CF/OF.
    void MulR(unsigned bytes, Reg src)
    {
        if (bytes == 1)
        {
            Rex(false, 0, 0, RegNum(src), RegNum(src) >= 4);
            Emit8(0xF6U);
            ModrmRr(4, RegNum(src));
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, 0, 0, RegNum(src));
            Emit8(0xF7U);
            ModrmRr(4, RegNum(src));
        }
        else if (bytes == 4)
        {
            Rex(false, 0, 0, RegNum(src));
            Emit8(0xF7U);
            ModrmRr(4, RegNum(src));
        }
        else if (bytes == 8)
        {
            Rex(true, 0, 0, RegNum(src));
            Emit8(0xF7U);
            ModrmRr(4, RegNum(src));
        }
    }

    // Signed/unsigned divide: dividend in RAX, divisor in src (not RAX/RDX).
    // Result: quotient in RAX, remainder in RDX (or AH for 8-bit, moved to AL
    // when `rem`).
    void Divmod(unsigned bytes, bool isSigned, bool wantRem, Reg divisor)
    {
        if (bytes == 1)
        {
            if (isSigned)
            {
                Emit8(0x66U);
                Emit8(0x98U); // cbw (AL -> AX)
                Rex(false, 0, 0, RegNum(divisor), RegNum(divisor) >= 4);
                Emit8(0xF6U);
                ModrmRr(7, RegNum(divisor)); // idiv r8
            }
            else
            {
                MovzxR64R8(Reg::Rax, Reg::Rax); // zero AH
                Rex(false, 0, 0, RegNum(divisor), RegNum(divisor) >= 4);
                Emit8(0xF6U);
                ModrmRr(6, RegNum(divisor)); // div r8
            }
            if (wantRem)
            {
                // shr eax, 8 -> AL = AH
                Emit8(0xC1U);
                ModrmRr(5, RegNum(Reg::Rax));
                Emit8(8);
            }
            return;
        }
        if (isSigned)
        {
            if (bytes == 2)
            {
                Emit8(0x66U);
                Emit8(0x99U); // cwd
            }
            else if (bytes == 4)
            {
                Emit8(0x99U); // cdq
            }
            else
            {
                Emit8(0x48U);
                Emit8(0x99U); // cqo
            }
        }
        else
        {
            XorR32R32(Reg::Rdx, Reg::Rdx);
        }
        if (bytes == 2)
        {
            Emit8(0x66U);
        }
        Rex(bytes == 8, 0, 0, RegNum(divisor));
        Emit8(0xF7U);
        ModrmRr(isSigned ? 7 : 6, RegNum(divisor));
        if (wantRem)
        {
            MovR64R64(Reg::Rax, Reg::Rdx);
        }
    }

    // Shift dst by CL (ext: 4=SHL, 5=SHR, 7=SAR).
    void ShiftCl(unsigned bytes, uint8_t ext, Reg dst)
    {
        if (bytes == 1)
        {
            Rex(false, 0, 0, RegNum(dst), RegNum(dst) >= 4);
            Emit8(0xD2U);
            ModrmRr(ext, RegNum(dst));
        }
        else if (bytes == 2)
        {
            Emit8(0x66U);
            Rex(false, 0, 0, RegNum(dst));
            Emit8(0xD3U);
            ModrmRr(ext, RegNum(dst));
        }
        else if (bytes == 4)
        {
            Rex(false, 0, 0, RegNum(dst));
            Emit8(0xD3U);
            ModrmRr(ext, RegNum(dst));
        }
        else if (bytes == 8)
        {
            Rex(true, 0, 0, RegNum(dst));
            Emit8(0xD3U);
            ModrmRr(ext, RegNum(dst));
        }
    }

    void ShiftImm8(unsigned bytes, uint8_t ext, Reg dst, uint8_t count)
    {
        if (bytes == 2)
        {
            Emit8(0x66U);
        }
        Rex(bytes == 8, 0, 0, RegNum(dst), bytes == 1 && RegNum(dst) >= 4);
        Emit8(bytes == 1 ? 0xC0U : 0xC1U);
        ModrmRr(ext, RegNum(dst));
        Emit8(count);
    }
    void ShldR64R64Cl(Reg dst, Reg src)
    {
        Rex(true, RegNum(src), 0, RegNum(dst));
        Emit8(0x0FU);
        Emit8(0xA5U);
        ModrmRr(RegNum(src), RegNum(dst));
    }
    void ShrdR64R64Cl(Reg dst, Reg src)
    {
        Rex(true, RegNum(src), 0, RegNum(dst));
        Emit8(0x0FU);
        Emit8(0xADU);
        ModrmRr(RegNum(src), RegNum(dst));
    }

    void BswapR(unsigned bytes, Reg r)
    {
        if (bytes == 2)
        {
            ShiftImm8(2, 0 /* ROL */, r, 8);
        }
        else if (bytes == 4)
        {
            Rex(false, 0, 0, RegNum(r));
            Emit8(0x0FU);
            Emit8(static_cast<uint8_t>(0xC8U + (RegNum(r) & 7U)));
        }
        else if (bytes == 8)
        {
            Rex(true, 0, 0, RegNum(r));
            Emit8(0x0FU);
            Emit8(static_cast<uint8_t>(0xC8U + (RegNum(r) & 7U)));
        }
    }
    void BsfR64R64(Reg dst, Reg src)
    {
        Rex(true, RegNum(dst), 0, RegNum(src));
        Emit8(0x0FU);
        Emit8(0xBCU);
        ModrmRr(RegNum(dst), RegNum(src));
    }
    void BsrR64R64(Reg dst, Reg src)
    {
        Rex(true, RegNum(dst), 0, RegNum(src));
        Emit8(0x0FU);
        Emit8(0xBDU);
        ModrmRr(RegNum(dst), RegNum(src));
    }

    // SSE2 floating-point instructions
    void MovfpLoad(bool isF64, Xmm dst, Reg base, int32_t disp)
    {
        Emit8(isF64 ? 0xF2U : 0xF3U);
        Rex(false, XmmNum(dst), 0, RegNum(base));
        Emit8(0x0FU);
        Emit8(0x10U);
        ModrmMem(XmmNum(dst), base, disp);
    }
    void MovfpStore(bool isF64, Reg base, int32_t disp, Xmm src)
    {
        Emit8(isF64 ? 0xF2U : 0xF3U);
        Rex(false, XmmNum(src), 0, RegNum(base));
        Emit8(0x0FU);
        Emit8(0x11U);
        ModrmMem(XmmNum(src), base, disp);
    }
    void MovfpRr(bool isF64, Xmm dst, Xmm src)
    {
        if (dst == src)
        {
            return;
        }
        Emit8(isF64 ? 0xF2U : 0xF3U);
        Rex(false, XmmNum(dst), 0, XmmNum(src));
        Emit8(0x0FU);
        Emit8(0x10U);
        ModrmRr(XmmNum(dst), XmmNum(src));
    }
    void MovXmmGpr(bool is64, Xmm dst, Reg src)
    {
        Emit8(0x66U);
        Rex(is64, XmmNum(dst), 0, RegNum(src));
        Emit8(0x0FU);
        Emit8(0x6EU);
        ModrmRr(XmmNum(dst), RegNum(src));
    }
    void MovGprXmm(bool is64, Reg dst, Xmm src)
    {
        Emit8(0x66U);
        Rex(is64, XmmNum(src), 0, RegNum(dst));
        Emit8(0x0FU);
        Emit8(0x7EU);
        ModrmRr(XmmNum(src), RegNum(dst));
    }
    void Pshufd(Xmm dst, Xmm src, uint8_t imm8)
    {
        Emit8(0x66U);
        Rex(false, XmmNum(dst), 0, XmmNum(src));
        Emit8(0x0FU);
        Emit8(0x70U);
        ModrmRr(XmmNum(dst), XmmNum(src));
        Emit8(imm8);
    }
    void FpBinop(bool isF64, uint8_t op, Xmm dst, Xmm src)
    {
        Emit8(isF64 ? 0xF2U : 0xF3U);
        Rex(false, XmmNum(dst), 0, XmmNum(src));
        Emit8(0x0FU);
        Emit8(op); // 0x58=add, 0x5C=sub, 0x59=mul, 0x5E=div, 0x51=sqrt
        ModrmRr(XmmNum(dst), XmmNum(src));
    }
    void Ucomi(bool isF64, Xmm a, Xmm b)
    {
        if (isF64)
        {
            Emit8(0x66U);
        }
        Rex(false, XmmNum(a), 0, XmmNum(b));
        Emit8(0x0FU);
        Emit8(0x2EU);
        ModrmRr(XmmNum(a), XmmNum(b));
    }
    void CvtSi2fp(bool isF64, bool isI64, Xmm dst, Reg src)
    {
        Emit8(isF64 ? 0xF2U : 0xF3U);
        Rex(isI64, XmmNum(dst), 0, RegNum(src));
        Emit8(0x0FU);
        Emit8(0x2AU);
        ModrmRr(XmmNum(dst), RegNum(src));
    }
    void CvttFp2si(bool isF64, bool isI64, Reg dst, Xmm src)
    {
        Emit8(isF64 ? 0xF2U : 0xF3U);
        Rex(isI64, RegNum(dst), 0, XmmNum(src));
        Emit8(0x0FU);
        Emit8(0x2CU);
        ModrmRr(RegNum(dst), XmmNum(src));
    }
    void Cvtss2sd(Xmm dst, Xmm src)
    {
        Emit8(0xF3U);
        Rex(false, XmmNum(dst), 0, XmmNum(src));
        Emit8(0x0FU);
        Emit8(0x5AU);
        ModrmRr(XmmNum(dst), XmmNum(src));
    }
    void Cvtsd2ss(Xmm dst, Xmm src)
    {
        Emit8(0xF2U);
        Rex(false, XmmNum(dst), 0, XmmNum(src));
        Emit8(0x0FU);
        Emit8(0x5AU);
        ModrmRr(XmmNum(dst), XmmNum(src));
    }
    // x87 FPU load/store for 3- and 4-float aggregate returns (LLVM
    // RetCC_X86_64_C ST0/ST1).
    void X87Fld(bool isF64, Reg base, int32_t disp)
    {
        Rex(false, 0, 0, RegNum(base));
        Emit8(isF64 ? 0xDDU : 0xD9U);
        ModrmMem(0, base, disp);
    }
    void X87Fstp(bool isF64, Reg base, int32_t disp)
    {
        Rex(false, 0, 0, RegNum(base));
        Emit8(isF64 ? 0xDDU : 0xD9U);
        ModrmMem(3, base, disp);
    }
    void X87Fldz()
    {
        Emit8(0xD9U);
        Emit8(0xEEU);
    }
    void X87FstpSt0()
    {
        Emit8(0xDDU);
        Emit8(0xD8U);
    }

private:
    std::vector<uint8_t> m_Code;
    std::vector<ObjReloc> m_Relocs;
    struct Fixup
    {
        uint32_t m_PatchOff;
        uint32_t m_Label;
    };
    std::vector<int32_t> m_LabelPos;
    std::vector<Fixup> m_Fixups;
    std::string m_Error;
};

} // namespace Agni::X64
