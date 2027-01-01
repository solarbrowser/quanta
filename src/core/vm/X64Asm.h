/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_VM_X64ASM_H
#define QUANTA_VM_X64ASM_H

// A deliberately tiny x86-64 encoder: only the instruction forms the baseline
// JIT (Jit.inc) emits. It writes into a growable byte buffer and resolves
// forward/backward branches through Labels. Nothing here touches executable
// memory -- the finished buffer is copied into a fresh mapping by the caller.

#include <cstdint>
#include <cstring>
#include <vector>

namespace Quanta {
namespace x64 {

enum Reg : uint8_t {
    RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
    R8, R9, R10, R11, R12, R13, R14, R15
};
enum Xmm : uint8_t { XMM0 = 0, XMM1, XMM2, XMM3, XMM4, XMM5, XMM6, XMM7, XMM8, XMM9, XMM10, XMM11, XMM12, XMM13, XMM14, XMM15 };

// Condition codes (the low nibble of Jcc/SETcc/CMOVcc).
enum Cond : uint8_t {
    CC_O = 0, CC_NO = 1, CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7,
    CC_S = 8, CC_NS = 9, CC_P = 10, CC_NP = 11, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15
};

struct Label {
    int32_t pos = -1;                 // bound position in the buffer, -1 while unbound
    std::vector<uint32_t> fixups;     // positions of rel32 fields waiting for the bind
};

// A constant kept after a unit's code (bind_pool), read relative to the instruction that wants it.
struct PoolLabel { std::vector<uint32_t> fixups; };
// [base + index*scale + disp]; index < 0 means no index.
struct Mem {
    Reg base;
    int8_t index = -1;
    uint8_t scale = 1;   // 1, 2, 4, 8
    int32_t disp = 0;
};
inline Mem mem(Reg base, int32_t disp = 0) { return Mem{base, -1, 1, disp}; }
inline Mem mem_idx(Reg base, Reg index, uint8_t scale, int32_t disp = 0) {
    return Mem{base, static_cast<int8_t>(index), scale, disp};
}

class Assembler {
public:
    std::vector<uint8_t> buf;

    size_t size() const { return buf.size(); }
    // A64's branches have a limited reach; x86's rel32 always has enough.
    bool failed() const { return false; }
    // A64 must save the link register around a nested call; x86 keeps the return address on the stack.
    void save_link() {}
    void restore_link() {}

    void byte(uint8_t b) { buf.push_back(b); }
    void u32(uint32_t v) { for (int i = 0; i < 4; i++) buf.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void u64(uint64_t v) { for (int i = 0; i < 8; i++) buf.push_back(static_cast<uint8_t>(v >> (8 * i))); }

    // ---- labels --------------------------------------------------------
    uint32_t binds = 0;      // labels bound so far (a place another path can come in at)
    std::vector<uint32_t> rel_sites;      // every label's rel32 field (forward_jumps)
    // A jump or conditional jump whose target is itself a `jmp rel32` (an empty block, a loop's back edge that only jumps): aimed at where that one goes.
    // Only the code's own jumps are touched, and only once everything is bound; the code does not move.
    uint32_t forward_jumps() {
        uint32_t n = 0;
        auto is_jmp = [&](uint32_t at) { return at + 5 <= buf.size() && buf[at] == 0xE9; };
        auto dest = [&](uint32_t at) { int32_t r; std::memcpy(&r, &buf[at + 1], 4); return static_cast<int64_t>(at) + 5 + r; };
        for (uint32_t site : rel_sites) {
            if (site < 1 || site + 4 > buf.size()) continue;
            const bool jmp = buf[site - 1] == 0xE9;
            const bool jcc = site >= 2 && buf[site - 2] == 0x0F && (buf[site - 1] & 0xF0) == 0x80;
            if (!jmp && !jcc) continue;
            int32_t r;
            std::memcpy(&r, &buf[site], 4);
            int64_t t = static_cast<int64_t>(site) + 4 + r;
            int64_t to = t;
            for (int k = 0; k < 8 && to >= 0 && to < static_cast<int64_t>(buf.size()) && is_jmp(static_cast<uint32_t>(to)); k++) {
                const int64_t nx = dest(static_cast<uint32_t>(to));
                if (nx == to || nx == static_cast<int64_t>(site) - (jmp ? 1 : 2)) break;
                to = nx;
            }
            if (to != t && to >= 0 && to <= static_cast<int64_t>(buf.size())) {
                patch32(site, static_cast<int32_t>(to - (static_cast<int64_t>(site) + 4)));
                n++;
            }
        }
        return n;
    }
    void bind(Label& l) {
        binds++;
        l.pos = static_cast<int32_t>(buf.size());
        for (uint32_t at : l.fixups) patch32(at, static_cast<int32_t>(l.pos) - static_cast<int32_t>(at + 4));
        l.fixups.clear();
    }
    void patch32(uint32_t at, int32_t v) { std::memcpy(&buf[at], &v, 4); }

    // What the general scratch registers (rax, rcx, rdx) still hold: the place in the code up to which nothing has written each since the unit noted it there
    // (Emitter::use_g, a spilled value's reload). An instruction that says what it writes moves the others' places past itself; any other leaves them
    // behind, and what was noted no longer stands.
    size_t held_at[3] = {SIZE_MAX, SIZE_MAX, SIZE_MAX};
    struct Keep {
        Assembler& a;
        const size_t at;
        const int writes;
        explicit Keep(Assembler& as, int reg = -1) : a(as), at(as.buf.size()), writes(reg) {}
        ~Keep() { for (int i = 0; i < 3; i++) if (i != writes && a.held_at[i] == at) a.held_at[i] = a.buf.size(); }
    };

    // ---- moves ---------------------------------------------------------
    void mov(Reg dst, Reg src) { const Keep keep(*this, dst); rex_rr(true, src, dst); byte(0x89); modrm_rr(src, dst); }
    void mov32(Reg dst, Reg src) { const Keep keep(*this, dst); rex_rr(false, src, dst); byte(0x89); modrm_rr(src, dst); }
    void mov_imm64(Reg dst, uint64_t imm) { const Keep keep(*this, dst);
        if (imm <= 0xFFFFFFFFull) { mov_imm32(dst, static_cast<uint32_t>(imm)); return; }
        rex(true, 0, 0, dst >> 3); byte(0xB8 + (dst & 7)); u64(imm);
    }
    void mov_imm32(Reg dst, uint32_t imm) { const Keep keep(*this, dst);   // zero-extends into the full register
        if (dst >> 3) byte(0x41);
        byte(0xB8 + (dst & 7)); u32(imm);
    }
    void mov_load(Reg dst, Mem m) { const Keep keep(*this, dst); rex_rm(true, dst, m); byte(0x8B); modrm_mem(dst, m); }
    void mov_store(Mem m, Reg src) { const Keep keep(*this); rex_rm(true, src, m); byte(0x89); modrm_mem(src, m); }
    void mov_load32(Reg dst, Mem m) { const Keep keep(*this, dst); rex_rm(false, dst, m); byte(0x8B); modrm_mem(dst, m); }
    void mov_store32(Mem m, Reg src) { const Keep keep(*this); rex_rm(false, src, m); byte(0x89); modrm_mem(src, m); }
    void mov_store8_imm(Mem m, uint8_t imm) { const Keep keep(*this); rex_rm(false, RAX, m); byte(0xC6); modrm_mem(RAX, m); byte(imm); }
    void mov_store32_imm(Mem m, uint32_t imm) { const Keep keep(*this); rex_rm(false, RAX, m); byte(0xC7); modrm_mem(RAX, m); u32(imm); }
    void movzx8_load(Reg dst, Mem m) { const Keep keep(*this, dst); rex_rm(false, dst, m); byte(0x0F); byte(0xB6); modrm_mem(dst, m); }
    void movsx8_load(Reg dst, Mem m) { const Keep keep(*this, dst); rex_rm(false, dst, m); byte(0x0F); byte(0xBE); modrm_mem(dst, m); }
    void movzx16_load(Reg dst, Mem m) { const Keep keep(*this, dst); rex_rm(false, dst, m); byte(0x0F); byte(0xB7); modrm_mem(dst, m); }
    void movsx16_load(Reg dst, Mem m) { const Keep keep(*this, dst); rex_rm(false, dst, m); byte(0x0F); byte(0xBF); modrm_mem(dst, m); }
    // The low byte / word of src into memory. A REX prefix is always present so that SIL and DIL name themselves rather than
    // DH and BH.
    void mov_store8(Mem m, Reg src) { const Keep keep(*this);
        byte(static_cast<uint8_t>(0x40 | ((src >> 3) ? 4 : 0) | (m.index >= 0 && (m.index >> 3) ? 2 : 0) | ((m.base >> 3) ? 1 : 0)));
        byte(0x88);
        modrm_mem(src, m);
    }
    void mov_store16(Mem m, Reg src) { const Keep keep(*this); byte(0x66); rex_rm(false, src, m); byte(0x89); modrm_mem(src, m); }
    void movzx8(Reg dst, Reg src) { const Keep keep(*this, dst);          // movzx dst32, src8
        // A REX prefix (even an empty one) is what makes SIL/DIL etc. addressable.
        byte(static_cast<uint8_t>(0x40 | ((dst >> 3) << 2) | (src >> 3)));
        byte(0x0F); byte(0xB6); modrm_rr(dst, src);
    }
    void lea(Reg dst, Mem m) { const Keep keep(*this, dst); rex_rm(true, dst, m); byte(0x8D); modrm_mem(dst, m); }
    void prefetcht0(Mem m) { const Keep keep(*this); rex_rm(false, static_cast<Reg>(1), m); byte(0x0F); byte(0x18); modrm_mem(static_cast<Reg>(1), m); }

    // ---- ALU (64-bit unless marked) -----------------------------------
    void add(Reg d, Reg s) { const Keep keep(*this, d); alu_rr(0x01, d, s); }
    void sub(Reg d, Reg s) { const Keep keep(*this, d); alu_rr(0x29, d, s); }
    void and_(Reg d, Reg s) { const Keep keep(*this, d); alu_rr(0x21, d, s); }
    void or_(Reg d, Reg s) { const Keep keep(*this, d); alu_rr(0x09, d, s); }
    void xor_(Reg d, Reg s) { const Keep keep(*this, d); alu_rr(0x31, d, s); }
    void cmp(Reg d, Reg s) { const Keep keep(*this); alu_rr(0x39, d, s); }
    void test(Reg d, Reg s) { const Keep keep(*this); alu_rr(0x85, d, s); }
    void add32(Reg d, Reg s) { const Keep keep(*this, d); alu_rr32(0x01, d, s); }
    void sub32(Reg d, Reg s) { const Keep keep(*this, d); alu_rr32(0x29, d, s); }
    void and32(Reg d, Reg s) { const Keep keep(*this, d); alu_rr32(0x21, d, s); }
    void or32(Reg d, Reg s) { const Keep keep(*this, d); alu_rr32(0x09, d, s); }
    void xor32(Reg d, Reg s) { const Keep keep(*this, d); alu_rr32(0x31, d, s); }
    void cmp32(Reg d, Reg s) { const Keep keep(*this); alu_rr32(0x39, d, s); }
    void test32(Reg d, Reg s) { const Keep keep(*this); alu_rr32(0x85, d, s); }
    void add_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(0, d, imm, true); }
    void or_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(1, d, imm, true); }
    void and_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(4, d, imm, true); }
    void sub_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(5, d, imm, true); }
    void cmp_imm(Reg d, int32_t imm) { const Keep keep(*this); alu_ri(7, d, imm, true); }
    void add32_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(0, d, imm, false); }
    void and32_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(4, d, imm, false); }
    void sub32_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(5, d, imm, false); }
    void or32_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(1, d, imm, false); }
    void xor32_imm(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(6, d, imm, false); }
    void sar32_imm(Reg r, uint8_t n) { const Keep keep(*this, r); shift_imm(7, r, n, false); }
    void cmp32_imm(Reg d, int32_t imm) { const Keep keep(*this); alu_ri(7, d, imm, false); }
    void add32_imm_o(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(0, d, imm, false); }      // the same, for an overflow test after it (on arm64 the flags are set only by this form)
    void sub32_imm_o(Reg d, int32_t imm) { const Keep keep(*this, d); alu_ri(5, d, imm, false); }
    void cmp_load(Reg a, Mem m) { const Keep keep(*this); rex_rm(true, a, m); byte(0x3B); modrm_mem(a, m); }       // cmp a, [m]
    void cmp32_load(Reg a, Mem m) { const Keep keep(*this); rex_rm(false, a, m); byte(0x3B); modrm_mem(a, m); }
    void cmp_mem_imm(Mem m, int32_t imm) { const Keep keep(*this);                                                   // cmp qword [m], imm32
        rex_rm(true, RAX, m); cmp_imm_tail(m, imm);
    }
    void cmp32_mem_imm(Mem m, int32_t imm) { const Keep keep(*this);                                                 // cmp dword [m], imm32
        rex_rm(false, RAX, m); cmp_imm_tail(m, imm);
    }
    void cmp8_mem_imm(Mem m, uint8_t imm) { const Keep keep(*this);
        rex_rm(false, RAX, m); byte(0x80); modrm_mem(static_cast<Reg>(7), m); byte(imm);
    }
    void cmp16_mem_imm16(Mem m, uint16_t imm) { const Keep keep(*this);                                              // cmp word [m], imm16
        byte(0x66); rex_rm(false, RAX, m); byte(0x81); modrm_mem(static_cast<Reg>(7), m); byte(static_cast<uint8_t>(imm)); byte(static_cast<uint8_t>(imm >> 8));
    }
    void cmp16_mem_imm(Mem m, uint8_t imm) { const Keep keep(*this);                                                 // cmp word [m], imm8 (sign-extended)
        byte(0x66); rex_rm(false, RAX, m); byte(0x83); modrm_mem(static_cast<Reg>(7), m); byte(imm);
    }
    void sub32_mem_imm(Mem m, int32_t imm) { const Keep keep(*this);                                                 // sub dword [m], imm32
        rex_rm(false, RAX, m); byte(0x81); modrm_mem(static_cast<Reg>(5), m); u32(static_cast<uint32_t>(imm));
    }
    void test8_mem_imm(Mem m, uint8_t imm) { const Keep keep(*this);
        rex_rm(false, RAX, m); byte(0xF6); modrm_mem(RAX, m); byte(imm);
    }
    void imul32(Reg d, Reg s) { const Keep keep(*this, d); rex_rr(false, d, s); byte(0x0F); byte(0xAF); modrm_rr(d, s); }
    void bsf(Reg d, Reg s) { rex_rr(true, d, s); byte(0x0F); byte(0xBC); modrm_rr(d, s); }      // d = index of s's lowest set bit (s nonzero)
    void not64(Reg r) { const Keep keep(*this, r); rex(true, 0, 0, r >> 3); byte(0xF7); modrm_rr(static_cast<Reg>(2), r); }
    void bts_rr(Reg d, Reg bit) { rex_rr(true, bit, d); byte(0x0F); byte(0xAB); modrm_rr(bit, d); }   // bts d, bit (register form: one uop, where the memory form is microcoded)
    void bts_store(Mem m, Reg bit) { rex_rm(true, bit, m); byte(0x0F); byte(0xAB); modrm_mem(bit, m); }   // bts qword [m], bit (bit < 64)
    void neg32(Reg r) { const Keep keep(*this, r); if (r >> 3) byte(0x41); byte(0xF7); modrm_rr(static_cast<Reg>(3), r); }
    void neg64(Reg r) { const Keep keep(*this, r); rex(true, 0, 0, r >> 3); byte(0xF7); modrm_rr(static_cast<Reg>(3), r); }
    void not32(Reg r) { const Keep keep(*this, r); if (r >> 3) byte(0x41); byte(0xF7); modrm_rr(static_cast<Reg>(2), r); }
    void cdq() { byte(0x99); }
    void idiv32(Reg r) { if (r >> 3) byte(0x41); byte(0xF7); modrm_rr(static_cast<Reg>(7), r); }

    void shl_imm(Reg r, uint8_t n) { const Keep keep(*this, r); shift_imm(4, r, n, true); }
    void shr_imm(Reg r, uint8_t n) { const Keep keep(*this, r); shift_imm(5, r, n, true); }
    void sar_imm(Reg r, uint8_t n) { const Keep keep(*this, r); shift_imm(7, r, n, true); }
    void rol_imm(Reg r, uint8_t n) { const Keep keep(*this, r); shift_imm(0, r, n, true); }
    void cmp16_imm(Reg r, uint16_t imm) { const Keep keep(*this); byte(0x66); if (r >> 3) byte(0x41); byte(0x81); modrm_rr(static_cast<Reg>(7), r); byte(static_cast<uint8_t>(imm & 0xFF)); byte(static_cast<uint8_t>(imm >> 8)); }
    void shl32_imm(Reg r, uint8_t n) { const Keep keep(*this, r); shift_imm(4, r, n, false); }
    void shr32_imm(Reg r, uint8_t n) { const Keep keep(*this, r); shift_imm(5, r, n, false); }
    void shl32_cl(Reg r) { if (r >> 3) byte(0x41); byte(0xD3); modrm_rr(static_cast<Reg>(4), r); }
    void shr32_cl(Reg r) { if (r >> 3) byte(0x41); byte(0xD3); modrm_rr(static_cast<Reg>(5), r); }
    void sar32_cl(Reg r) { if (r >> 3) byte(0x41); byte(0xD3); modrm_rr(static_cast<Reg>(7), r); }
    void bt(Reg r, Reg bit) { const Keep keep(*this);                                                                // bt r64, r64 -> CF (bit `bit` of r)
        rex_rr(true, bit, r); byte(0x0F); byte(0xA3); modrm_rr(bit, r);
    }
    void bt_imm(Reg r, uint8_t bit) { const Keep keep(*this);                                                        // bt r64, imm8 -> CF
        rex(true, 0, 0, r >> 3); byte(0x0F); byte(0xBA); modrm_rr(static_cast<Reg>(4), r); byte(bit);
    }

    void setcc(Cond c, Reg r) { const Keep keep(*this, r);              // setcc r8 (REX forces SIL/DIL, not DH/BH)
        byte(static_cast<uint8_t>(0x40 | (r >> 3))); byte(0x0F); byte(0x90 + c); modrm_rr(RAX, r);
    }
    void cmov(Cond c, Reg d, Reg s) { const Keep keep(*this, d); rex_rr(true, d, s); byte(0x0F); byte(0x40 + c); modrm_rr(d, s); }

    // ---- control flow --------------------------------------------------
    void jmp(Label& l) { const Keep keep(*this); byte(0xE9); rel32(l); }
    void jcc(Cond c, Label& l) { const Keep keep(*this); byte(0x0F); byte(0x80 + c); rel32(l); }
    void jmp_reg(Reg r) { if (r >> 3) byte(0x41); byte(0xFF); modrm_rr(static_cast<Reg>(4), r); }
    void call_reg(Reg r) { if (r >> 3) byte(0x41); byte(0xFF); modrm_rr(static_cast<Reg>(2), r); }
    void call_abs(const void* fn) { mov_imm64(RAX, reinterpret_cast<uint64_t>(fn)); call_reg(RAX); }
    void ret() { byte(0xC3); }
    void call(Label& l) { byte(0xE8); rel32(l); }
    void clc() { byte(0xF8); }
    void stc() { byte(0xF9); }
    void call_mem(Mem m) { rex_rm(false, RAX, m); byte(0xFF); modrm_mem(static_cast<Reg>(2), m); }
    void push(Reg r) { const Keep keep(*this); if (r >> 3) byte(0x41); byte(0x50 + (r & 7)); }
    void pop(Reg r) { const Keep keep(*this, r); if (r >> 3) byte(0x41); byte(0x58 + (r & 7)); }
    void int3() { byte(0xCC); }
    void ud2() { byte(0x0F); byte(0x0B); }

    // ---- SSE2 ----------------------------------------------------------
    void movq_to_xmm(Xmm x, Reg r) { const Keep keep(*this); byte(0x66); rex(true, x >> 3, 0, r >> 3); byte(0x0F); byte(0x6E); modrm_rr(static_cast<Reg>(x), r); }
    void movq_from_xmm(Reg r, Xmm x) { const Keep keep(*this, r); byte(0x66); rex(true, x >> 3, 0, r >> 3); byte(0x0F); byte(0x7E); modrm_rr(static_cast<Reg>(x), r); }
    void addsd(Xmm d, Xmm s) { const Keep keep(*this); sse(0xF2, 0x58, d, s); }
    void movapd(Xmm d, Xmm s) { const Keep keep(*this); sse(0x66, 0x28, d, s); }
    void xorpd(Xmm d, Xmm s) { const Keep keep(*this); sse(0x66, 0x57, d, s); }
    void andpd(Xmm d, Xmm s) { const Keep keep(*this); sse(0x66, 0x54, d, s); }
    void sqrtsd(Xmm d, Xmm s) { const Keep keep(*this); sse(0xF2, 0x51, d, s); }
    // Full 128-bit moves, for saving the callee-saved xmm registers of the Microsoft convention.
    void movups_load(Xmm d, Mem m) { const Keep keep(*this); rex_rm(false, static_cast<Reg>(d), m); byte(0x0F); byte(0x10); modrm_mem(static_cast<Reg>(d), m); }
    void movups_store(Mem m, Xmm s) { const Keep keep(*this); rex_rm(false, static_cast<Reg>(s), m); byte(0x0F); byte(0x11); modrm_mem(static_cast<Reg>(s), m); }
    // vmovdqu ymm, m256 and m256, ymm (AVX: VEX.256.F3.0F 6F / 7F): 32 bytes at a time. Follow a run of them with vzeroupper, or the SSE code after pays for the
    // upper halves.
    void vmovdqu_load(Xmm d, Mem m) { const Keep keep(*this); vex256_f3_0f(static_cast<Reg>(d), m, 0x6F); }
    void vmovdqu_store(Mem m, Xmm s) { const Keep keep(*this); vex256_f3_0f(static_cast<Reg>(s), m, 0x7F); }
    void vzeroupper() { const Keep keep(*this); byte(0xC5); byte(0xF8); byte(0x77); }
    void vex256_f3_0f(Reg reg, const Mem& m, uint8_t op) {
        const int r = (reg >> 3) & 1, x = m.index >= 0 ? (m.index >> 3) & 1 : 0, b = (m.base >> 3) & 1;
        byte(0xC4);
        byte(static_cast<uint8_t>(((r ^ 1) << 7) | ((x ^ 1) << 6) | ((b ^ 1) << 5) | 0x01));
        byte(0x7E);      // W0, vvvv unused (1111), L 256, pp F3
        byte(op);
        modrm_mem(reg, m);
    }
    void movsd_load(Xmm d, Mem m) { const Keep keep(*this); byte(0xF2); rex_rm(false, static_cast<Reg>(d), m); byte(0x0F); byte(0x10); modrm_mem(static_cast<Reg>(d), m); }
    void movss_load(Xmm d, Mem m) { const Keep keep(*this); byte(0xF3); rex_rm(false, static_cast<Reg>(d), m); byte(0x0F); byte(0x10); modrm_mem(static_cast<Reg>(d), m); }
    void movss_store(Mem m, Xmm s) { const Keep keep(*this); byte(0xF3); rex_rm(false, static_cast<Reg>(s), m); byte(0x0F); byte(0x11); modrm_mem(static_cast<Reg>(s), m); }
    void cvtss2sd(Xmm d, Xmm s) { const Keep keep(*this); sse(0xF3, 0x5A, d, s); }
    void cvtsd2ss(Xmm d, Xmm s) { const Keep keep(*this); sse(0xF2, 0x5A, d, s); }
    void movsd_store(Mem m, Xmm s) { const Keep keep(*this); byte(0xF2); rex_rm(false, static_cast<Reg>(s), m); byte(0x0F); byte(0x11); modrm_mem(static_cast<Reg>(s), m); }
    // d = num % den (signed 32-bit); idiv's fixed registers: num in RAX, den in RCX, remainder in RDX.
    void rem32(Reg rem, Reg num, Reg den) { (void)rem; (void)num; (void)den; cdq(); idiv32(RCX); }
    void cvttsd2si64(Reg d, Xmm s) { const Keep keep(*this, d); byte(0xF2); rex(true, d >> 3, 0, s >> 3); byte(0x0F); byte(0x2C); modrm_rr(d, static_cast<Reg>(s)); }
    void addsd_mem(Xmm d, Mem m) { const Keep keep(*this); byte(0xF2); rex_rm(false, static_cast<Reg>(d), m); byte(0x0F); byte(0x58); modrm_mem(static_cast<Reg>(d), m); }
    void subsd(Xmm d, Xmm s) { const Keep keep(*this); sse(0xF2, 0x5C, d, s); }
    void mulsd(Xmm d, Xmm s) { const Keep keep(*this); sse(0xF2, 0x59, d, s); }
    void divsd(Xmm d, Xmm s) { const Keep keep(*this); sse(0xF2, 0x5E, d, s); }
    void ucomisd(Xmm a, Xmm b) { const Keep keep(*this); sse(0x66, 0x2E, a, b); }
    // (cvtsi2sd writes the low half of d and keeps the rest, so it waits for whatever wrote d last: a zeroing idiom first cuts that false dependency, which in a
    // loop chains every conversion to the one before.)
    void cvtsi2sd32(Xmm d, Reg r) { const Keep keep(*this); xorpd(d, d); byte(0xF2); rex(false, d >> 3, 0, r >> 3); byte(0x0F); byte(0x2A); modrm_rr(static_cast<Reg>(d), r); }
    void cvtsi2sd64(Xmm d, Reg r) { const Keep keep(*this); xorpd(d, d); byte(0xF2); rex(true, d >> 3, 0, r >> 3); byte(0x0F); byte(0x2A); modrm_rr(static_cast<Reg>(d), r); }
    void cvttsd2si32_load(Reg d, Mem m) { const Keep keep(*this, d); byte(0xF2); rex_rm(false, d, m); byte(0x0F); byte(0x2C); modrm_mem(d, m); }
    void cvttsd2si32(Reg d, Xmm s) { const Keep keep(*this, d); byte(0xF2); rex(false, d >> 3, 0, s >> 3); byte(0x0F); byte(0x2C); modrm_rr(d, static_cast<Reg>(s)); }

    // ---- additions for the WebAssembly JIT ----------------------------------
    void alu_rm(uint8_t opcode, Reg r, Mem m, bool w) { const Keep keep(*this, r); rex_rm(w, r, m); byte(opcode); modrm_mem(r, m); }   // op r, [m]: 03 add, 2B sub, 23 and, 0B or, 33 xor, 3B cmp
    void alu_mr(uint8_t opcode, Mem m, Reg r, bool w) { const Keep keep(*this); rex_rm(w, r, m); byte(opcode); modrm_mem(r, m); }   // op [m], r: 01 add, 29 sub, 21 and, 09 or, 31 xor, 39 cmp
    void imul_rm(Reg r, Mem m, bool w) { const Keep keep(*this, r); rex_rm(w, r, m); byte(0x0F); byte(0xAF); modrm_mem(r, m); }
    void imul64(Reg d, Reg s) { rex_rr(true, d, s); byte(0x0F); byte(0xAF); modrm_rr(d, s); }
    void shift_cl(uint8_t ext, Reg r, bool w) { rex(w, 0, 0, r >> 3); byte(0xD3); modrm_rr(static_cast<Reg>(ext), r); }   // 0 rol, 1 ror, 4 shl, 5 shr, 7 sar (by cl)
    void unary_f7(uint8_t ext, Reg r, bool w) { rex(w, 0, 0, r >> 3); byte(0xF7); modrm_rr(static_cast<Reg>(ext), r); }  // 2 not, 3 neg, 4 mul, 6 div, 7 idiv
    void shift_imm_n(uint8_t ext, Reg r, uint8_t n, bool w) { shift_imm(ext, r, n, w); }
    void sse_op(uint8_t prefix, uint8_t op, Xmm d, Xmm s) { if (prefix) byte(prefix); rex(false, d >> 3, 0, s >> 3); byte(0x0F); byte(op); modrm_rr(static_cast<Reg>(d), static_cast<Reg>(s)); }
    void sse_gpr(uint8_t prefix, uint8_t op, Xmm d, Reg r, bool w) { byte(prefix); rex(w, d >> 3, 0, r >> 3); byte(0x0F); byte(op); modrm_rr(static_cast<Reg>(d), r); }   // cvtsi2ss / cvtsi2sd
    void movd_from_xmm(Reg r, Xmm x) { byte(0x66); rex(false, x >> 3, 0, r >> 3); byte(0x0F); byte(0x7E); modrm_rr(static_cast<Reg>(x), r); }   // the low 32 bits, the rest of r zero
    void sse_op_imm(uint8_t prefix, uint8_t op, Xmm d, Xmm s, uint8_t imm) { sse_op(prefix, op, d, s); byte(imm); }   // pshufd and the like
    void movd_to_xmm(Xmm x, Reg r) { byte(0x66); rex(false, x >> 3, 0, r >> 3); byte(0x0F); byte(0x6E); modrm_rr(static_cast<Reg>(x), r); }   // the low 32 bits, the rest of x zero
    void pmovmskb(Reg r, Xmm x) { byte(0x66); rex(false, r >> 3, 0, x >> 3); byte(0x0F); byte(0xD7); modrm_rr(r, static_cast<Reg>(x)); }
    void sse_mem(uint8_t prefix, uint8_t op, Xmm d, Mem m) { const Keep keep(*this); byte(prefix); rex_rm(false, static_cast<Reg>(d), m); byte(0x0F); byte(op); modrm_mem(static_cast<Reg>(d), m); }
    void sse_rip(uint8_t prefix, uint8_t op, Xmm d, PoolLabel& l) { const Keep keep(*this);      // op d, [rip + the constant]
        byte(prefix); rex(false, d >> 3, 0, 0); byte(0x0F); byte(op); byte(static_cast<uint8_t>(((d & 7) << 3) | 5));
        l.fixups.push_back(static_cast<uint32_t>(buf.size())); u32(0);
    }
    void test32_imm(Reg r, int32_t imm) { const Keep keep(*this);
        if (r < RSP && imm >= 0 && imm <= 127) { byte(0xF6); modrm_rr(static_cast<Reg>(0), r); byte(static_cast<uint8_t>(imm)); return; }      // (al, cl, dl, bl: ZF and SF as of 32 bits)
        rex_rr(false, static_cast<Reg>(0), r); byte(0xF7); modrm_rr(static_cast<Reg>(0), r); u32(static_cast<uint32_t>(imm));
    }
    void lea_rip(Reg d, PoolLabel& l) { const Keep keep(*this, d);
        rex(true, d >> 3, 0, 0); byte(0x8D); byte(static_cast<uint8_t>(((d & 7) << 3) | 5));
        l.fixups.push_back(static_cast<uint32_t>(buf.size())); u32(0);
    }
    void bind_pool(PoolLabel& l) {
        for (uint32_t at : l.fixups) patch32(at, static_cast<int32_t>(buf.size()) - static_cast<int32_t>(at + 4));
        l.fixups.clear();
    }
    void imul32_imm(Reg d, Reg s, int32_t imm) { const Keep keep(*this, d);
        rex_rr(false, d, s);
        if (imm >= -128 && imm <= 127) { byte(0x6B); modrm_rr(d, s); byte(static_cast<uint8_t>(imm)); }
        else { byte(0x69); modrm_rr(d, s); u32(static_cast<uint32_t>(imm)); }
    }
    void roundsd(Xmm d, Xmm s, uint8_t mode) { const Keep keep(*this); byte(0x66); rex(false, d >> 3, 0, s >> 3); byte(0x0F); byte(0x3A); byte(0x0B); modrm_rr(static_cast<Reg>(d), static_cast<Reg>(s)); byte(mode); }      // (SSE4.1)
    void rep_stosq() { byte(0xF3); byte(0x48); byte(0xAB); }      // rcx words of rax at rdi
    void cqo() { byte(0x48); byte(0x99); }
    void movsx8_load64(Reg d, Mem m) { rex_rm(true, d, m); byte(0x0F); byte(0xBE); modrm_mem(d, m); }
    void movsx16_load64(Reg d, Mem m) { rex_rm(true, d, m); byte(0x0F); byte(0xBF); modrm_mem(d, m); }
    void movsxd_load(Reg d, Mem m) { const Keep keep(*this, d); rex_rm(true, d, m); byte(0x63); modrm_mem(d, m); }
    void movsxd(Reg d, Reg s) { const Keep keep(*this, d); rex_rr(true, d, s); byte(0x63); modrm_rr(d, s); }
    void cmp_mem_reg(Mem m, Reg r, bool w) { const Keep keep(*this); alu_mr(0x39, m, r, w); }
    void mov_store64_imm32(Mem m, int32_t imm) { const Keep keep(*this); rex_rm(true, RAX, m); byte(0xC7); modrm_mem(RAX, m); u32(static_cast<uint32_t>(imm)); }   // mov qword [m], sign-extended imm32

private:
    void cmp_imm_tail(const Mem& m, int32_t imm) {
        if (imm >= -128 && imm <= 127) { byte(0x83); modrm_mem(static_cast<Reg>(7), m); byte(static_cast<uint8_t>(imm)); }
        else { byte(0x81); modrm_mem(static_cast<Reg>(7), m); u32(static_cast<uint32_t>(imm)); }
    }
    void rex(bool w, int r, int x, int b) {
        uint8_t v = static_cast<uint8_t>(0x40 | (w ? 8 : 0) | (r ? 4 : 0) | (x ? 2 : 0) | (b ? 1 : 0));
        if (v != 0x40 || w) byte(v);
    }
    // reg field = `reg`, rm = register `rm`.
    void rex_rr(bool w, Reg reg, Reg rm) { rex(w, reg >> 3, 0, rm >> 3); }
    void rex_rm(bool w, Reg reg, const Mem& m) {
        rex(w, reg >> 3, m.index >= 0 ? (m.index >> 3) : 0, m.base >> 3);
    }
    void modrm_rr(Reg reg, Reg rm) { byte(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7))); }
    void modrm_mem(Reg reg, const Mem& m) {
        const uint8_t r = static_cast<uint8_t>((reg & 7) << 3);
        const bool need_sib = m.index >= 0 || (m.base & 7) == 4;
        uint8_t mod;
        if (m.disp == 0 && (m.base & 7) != 5) mod = 0x00;
        else if (m.disp >= -128 && m.disp <= 127) mod = 0x40;
        else mod = 0x80;
        if (need_sib) {
            byte(static_cast<uint8_t>(mod | r | 4));
            uint8_t ss = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
            uint8_t idx = m.index >= 0 ? static_cast<uint8_t>(m.index & 7) : 4;
            byte(static_cast<uint8_t>((ss << 6) | (idx << 3) | (m.base & 7)));
        } else {
            byte(static_cast<uint8_t>(mod | r | (m.base & 7)));
        }
        if (mod == 0x40) byte(static_cast<uint8_t>(m.disp));
        else if (mod == 0x80) u32(static_cast<uint32_t>(m.disp));
    }
    void alu_rr(uint8_t opcode, Reg d, Reg s) { rex_rr(true, s, d); byte(opcode); modrm_rr(s, d); }
    void alu_rr32(uint8_t opcode, Reg d, Reg s) { rex_rr(false, s, d); byte(opcode); modrm_rr(s, d); }
    void alu_ri(uint8_t ext, Reg d, int32_t imm, bool w) {
        rex(w, 0, 0, d >> 3);
        if (imm >= -128 && imm <= 127) { byte(0x83); modrm_rr(static_cast<Reg>(ext), d); byte(static_cast<uint8_t>(imm)); }
        else { byte(0x81); modrm_rr(static_cast<Reg>(ext), d); u32(static_cast<uint32_t>(imm)); }
    }
    void shift_imm(uint8_t ext, Reg r, uint8_t n, bool w) {
        rex(w, 0, 0, r >> 3); byte(0xC1); modrm_rr(static_cast<Reg>(ext), r); byte(n);
    }
    void sse(uint8_t prefix, uint8_t op, Xmm d, Xmm s) {
        byte(prefix); rex(false, d >> 3, 0, s >> 3); byte(0x0F); byte(op); modrm_rr(static_cast<Reg>(d), static_cast<Reg>(s));
    }
    void rel32(Label& l) {
        rel_sites.push_back(static_cast<uint32_t>(buf.size()));
        if (l.pos >= 0) {
            u32(static_cast<uint32_t>(l.pos - static_cast<int32_t>(buf.size() + 4)));
        } else {
            l.fixups.push_back(static_cast<uint32_t>(buf.size()));
            u32(0);
        }
    }
};

}  // namespace x64
}  // namespace Quanta

#endif
