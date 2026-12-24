// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Synthetic Maxwell programs for tests, encoded instruction by instruction and laid out as an NVN
// game gives them (biwa::shader::StageCode).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "biwa/shader/translate.h"

namespace biwa::test::maxwell {

// The program header's first word: its type, version 3, the stage, and what a retail game's carry.
inline constexpr std::uint32_t kVertexHeader = 0x0206'0461;    // VTG, vertex
inline constexpr std::uint32_t kFragmentHeader = 0x0006'5462;  // PS, fragment, MRT enabled
inline constexpr std::size_t kOmapTarget = 0x48;               // in a fragment header: the output components

// Instructions, predicated on PT (always): MOV32I Rd, imm32 (all four bytes), EXIT, NOP, B2R.
inline constexpr std::uint64_t kPt = std::uint64_t{7} << 16;
inline constexpr std::uint64_t Mov32i(std::uint32_t reg, std::uint32_t imm) {
    return (std::uint64_t{0x010} << 52) | (std::uint64_t{imm} << 20) | kPt | (std::uint64_t{0xF} << 12) | reg;
}
// MOV Rd, c[index][offset]; AST Rsrc..Rsrc+3 into the position (attribute offset 0x70).
inline constexpr std::uint64_t MovCbuf(std::uint32_t reg, std::uint32_t index, std::uint32_t offset) {
    return (std::uint64_t{0x4C98} << 48) | (std::uint64_t{0xF} << 39) | (std::uint64_t{index} << 34) |
           (std::uint64_t{offset / 4} << 20) | kPt | reg;
}
inline constexpr std::uint64_t kRz = 255;
inline constexpr std::uint64_t Ast(std::uint32_t reg, std::uint32_t offset) {
    return (std::uint64_t{0xEFF0} << 48) | (std::uint64_t{3} << 47) | (kRz << 39) | (std::uint64_t{offset} << 20) |
           (kRz << 8) | kPt | reg;
}
inline constexpr std::uint64_t AstPosition(std::uint32_t reg) { return Ast(reg, 0x70); }
// AST Rsrc..Rsrc+3 into the attribute at `offset`; IPA Rd, a[offset] (passed through as it is).
inline constexpr std::uint64_t Ipa(std::uint32_t reg, std::uint32_t offset) {
    return (std::uint64_t{0xE0} << 56) | (std::uint64_t{offset / 4} << 30) | (kRz << 20) | (kRz << 8) | kPt | reg;
}
// ALD Rd..Rd+n-1, a[offset]: n words of an attribute (generic attribute i is at 0x80 + 0x10 * i).
inline constexpr std::uint64_t Ald(std::uint32_t reg, std::uint32_t offset, std::uint32_t words) {
    return (std::uint64_t{0xEFD8} << 48) | (std::uint64_t{words - 1} << 47) | (kRz << 39) |
           (std::uint64_t{offset} << 20) | (kRz << 8) | kPt | reg;
}
// TEX Rd..Rd+3, (Rc, Rc+1, ...), the bound texture whose handle is at `offset` (all four components;
// `type`: 2 2D, 3 2D array, 6 cube).
inline constexpr std::uint64_t Tex(std::uint32_t dest, std::uint32_t coords, std::uint32_t offset,
                                   std::uint32_t type = 2) {
    return (std::uint64_t{0x18} << 59) | (std::uint64_t{7} << 51) | (std::uint64_t{offset / 4} << 36) |
           (std::uint64_t{0xF} << 31) | (std::uint64_t{type} << 28) | (kRz << 20) | kPt | (std::uint64_t{coords} << 8) |
           dest;
}
// I2F.F32.U32 Rd, Rb: the unsigned integer in Rb as a float. FMUL Rd, Ra, Rb.
inline constexpr std::uint64_t I2fU32(std::uint32_t dest, std::uint32_t source) {
    return (std::uint64_t{0x5CB8} << 48) | (std::uint64_t{source} << 20) | kPt | (std::uint64_t{2} << 10) |
           (std::uint64_t{2} << 8) | dest;
}
inline constexpr std::uint64_t Fmul(std::uint32_t dest, std::uint32_t a, std::uint32_t b) {
    return (std::uint64_t{0x5C68} << 48) | (std::uint64_t{b} << 20) | kPt | (std::uint64_t{a} << 8) | dest;
}
// TEX.DC Rd, (Rc, Rc+1), Rref: a shadow sample of the bound 2D texture whose handle is at `offset`,
// comparing the float in `reference` with its depth.
inline constexpr std::uint64_t TexDc(std::uint32_t dest, std::uint32_t coords, std::uint32_t offset,
                                     std::uint32_t reference) {
    return (Tex(dest, coords, offset) & ~(kRz << 20)) | (std::uint64_t{1} << 50) | (std::uint64_t{reference} << 20);
}
// LDG.E Rd, [Ra + offset] and STG.E [Ra + offset], Rs: 32 bits of global memory at the 64-bit address
// in Ra, Ra+1.
inline constexpr std::uint64_t Ldg(std::uint32_t dest, std::uint32_t address, std::uint32_t offset) {
    return (std::uint64_t{0x1DDA} << 51) | (std::uint64_t{4} << 48) | (std::uint64_t{1} << 45) |
           (std::uint64_t{offset} << 20) | kPt | (std::uint64_t{address} << 8) | dest;
}
inline constexpr std::uint64_t Stg(std::uint32_t data, std::uint32_t address, std::uint32_t offset) {
    return (std::uint64_t{0x1DDB} << 51) | (std::uint64_t{4} << 48) | (std::uint64_t{1} << 45) |
           (std::uint64_t{offset} << 20) | kPt | (std::uint64_t{address} << 8) | data;
}
// The sizes LDG and STG give in place of 32 bits.
inline constexpr std::uint64_t kUnsignedByte = 0;
inline constexpr std::uint64_t kUnsignedShort = 2;
inline constexpr std::uint64_t OfSize(std::uint64_t memory, std::uint64_t size) {
    return (memory & ~(std::uint64_t{7} << 48)) | (size << 48);
}
// S2R Rd, SR: a special register (0x21 SR_TID.X, 0x25 SR_CTAID.X, 0x26 SR_CTAID.Y).
inline constexpr std::uint64_t S2r(std::uint32_t dest, std::uint32_t special) {
    return (std::uint64_t{0xF0C8} << 48) | (std::uint64_t{special} << 20) | kPt | dest;
}
// VOTE.ANY Rd, P0, PT: Rd the warp's ballot of PT, P0 whether any thread voted.
inline constexpr std::uint64_t kVoteAny =
    (std::uint64_t{0x50D8} << 48) | (std::uint64_t{1} << 48) | (std::uint64_t{7} << 39) | kPt;
// F2I.U64.F32 Rd, Rb: Rd, Rd+1 the 64-bit integer.
inline constexpr std::uint64_t F2iU64(std::uint32_t dest, std::uint32_t source) {
    return (std::uint64_t{0x5CB0} << 48) | (std::uint64_t{source} << 20) | kPt | (std::uint64_t{2} << 10) |
           (std::uint64_t{3} << 8) | dest;
}
// I2F.F32.U32 Rd, Rb and FMUL32I Rd, Ra, imm.
inline constexpr std::uint64_t I2f(std::uint32_t dest, std::uint32_t source) {
    return (std::uint64_t{0x5CB8} << 48) | (std::uint64_t{source} << 20) | kPt | (std::uint64_t{0xA} << 8) | dest;
}
inline constexpr std::uint64_t Fmul32i(std::uint32_t dest, std::uint32_t source, std::uint32_t imm) {
    return (std::uint64_t{0x1E0} << 52) | (std::uint64_t{imm} << 20) | kPt | (std::uint64_t{source} << 8) | dest;
}
// FADD Rd, Ra, Rb.
inline constexpr std::uint64_t Fadd(std::uint32_t dest, std::uint32_t a, std::uint32_t b) {
    return (std::uint64_t{0x5C58} << 48) | (std::uint64_t{b} << 20) | kPt | (std::uint64_t{a} << 8) | dest;
}
// TXQ Rd, Rd+1 = the width and height of level 0 of the bound texture whose handle is at `offset`.
inline constexpr std::uint64_t Txq(std::uint32_t dest, std::uint32_t offset) {
    return (std::uint64_t{0x1BE9} << 51) | (std::uint64_t{offset / 4} << 36) | (std::uint64_t{0x3} << 31) |
           (std::uint64_t{1} << 22) | kPt | (kRz << 8) | dest;
}
// An indirect branch through a jump table, as NVN's compiler writes one: IMNMX Rd = min(Ra, imm),
// SHL Rd = Ra << imm, LDC Rd = c[index][Ra + offset] (32 bits), BRX Ra + offset (from the next
// instruction).
inline constexpr std::uint64_t Imnmx(std::uint32_t dest, std::uint32_t source, std::uint32_t imm) {
    return 0x3820'0380'0007'0000 | (std::uint64_t{imm} << 20) | (std::uint64_t{source} << 8) | dest;
}
inline constexpr std::uint64_t Shl(std::uint32_t dest, std::uint32_t source, std::uint32_t imm) {
    return (std::uint64_t{0x3848} << 48) | (std::uint64_t{imm} << 20) | kPt | (std::uint64_t{source} << 8) | dest;
}
inline constexpr std::uint64_t Ldc(std::uint32_t dest, std::uint32_t source, std::uint32_t index,
                                   std::uint32_t offset) {
    return (std::uint64_t{0xEF94} << 48) | (std::uint64_t{index} << 36) | (std::uint64_t{offset} << 20) | kPt |
           (std::uint64_t{source} << 8) | dest;
}
inline constexpr std::uint64_t Brx(std::uint32_t source) {
    return (std::uint64_t{0xE25} << 52) | kPt | (std::uint64_t{source} << 8) | 0xF;
}
// Where StageBytes puts instruction `i` (bundles of a scheduling word and three instructions).
inline constexpr std::uint32_t InstructionAt(std::uint32_t i) { return 0x80 + (i / 3 * 32) + 8 + (i % 3 * 8); }
// SUST.P.2D (all four components, of the image's own format) of the four registers from `data` at
// the coordinates in `coords`, coords+1: the image whose handle is at `offset` of the bound
// handles' constant buffer, or (`bindless`) the handle in register `handle`. `typed` makes it
// SUST.D.32 instead (one 32-bit word, a format of the shader's own); `load` makes it SULD.P.
inline constexpr std::uint64_t Sust(std::uint32_t data, std::uint32_t coords, std::uint32_t offset) {
    return (std::uint64_t{0x759} << 53) | (std::uint64_t{1} << 51) | (std::uint64_t{offset / 4} << 36) |
           (std::uint64_t{3} << 33) | (std::uint64_t{0xF} << 20) | kPt | (std::uint64_t{coords} << 8) | data;
}
// SUST.P.3D: the same, at the coordinates in `coords`, coords+1, coords+2.
inline constexpr std::uint64_t Sust3d(std::uint32_t data, std::uint32_t coords, std::uint32_t offset) {
    return (Sust(data, coords, offset) & ~(std::uint64_t{7} << 33)) | (std::uint64_t{5} << 33);
}
inline constexpr std::uint64_t SustBindless(std::uint32_t data, std::uint32_t coords, std::uint32_t handle) {
    return (std::uint64_t{0x759} << 53) | (std::uint64_t{handle} << 39) | (std::uint64_t{3} << 33) |
           (std::uint64_t{0xF} << 20) | kPt | (std::uint64_t{coords} << 8) | data;
}
inline constexpr std::uint64_t SustTyped(std::uint32_t data, std::uint32_t coords, std::uint32_t offset) {
    return (Sust(data, coords, offset) & ~(std::uint64_t{0xF} << 20)) | (std::uint64_t{1} << 52) |
           (std::uint64_t{4} << 20);
}
inline constexpr std::uint64_t Suld(std::uint32_t dest, std::uint32_t coords, std::uint32_t offset) {
    return Sust(dest, coords, offset) & ~(std::uint64_t{1} << 53);
}
inline constexpr std::uint64_t kExit = 0xE300'0000'0007'000F;  // flow test T
inline constexpr std::uint64_t kKil = 0xE330'0000'0007'000F;   // discards the fragment: flow test T
inline constexpr std::uint64_t kNop = 0x50B0'0000'0007'0F00;
inline constexpr std::uint64_t kB2r = (std::uint64_t{0xF0B8} << 48) | kPt;
inline constexpr std::uint64_t kSchedule = 0x001F'8000'FC00'07E0;  // ignored by the recompiler

inline std::uint32_t Bits(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    return bits;
}

// NVN's 0x30 bytes, the header, then the instructions in bundles of a scheduling word and three
// instructions.
inline std::vector<std::byte> StageBytes(std::uint32_t header, std::uint32_t omap_target,
                                         const std::vector<std::uint64_t>& code) {
    std::vector<std::byte> bytes(biwa::shader::kCodeOffset);
    std::memcpy(bytes.data() + biwa::shader::kProgramHeaderOffset, &header, sizeof header);
    std::memcpy(bytes.data() + biwa::shader::kProgramHeaderOffset + kOmapTarget, &omap_target, sizeof omap_target);
    const auto put = [&](std::uint64_t word) {
        const std::size_t at = bytes.size();
        bytes.resize(at + sizeof word);
        std::memcpy(bytes.data() + at, &word, sizeof word);
    };
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (i % 3 == 0) {
            put(kSchedule);
        }
        put(code[i]);
    }
    while (bytes.size() % 32 != 0) {
        put(kNop);
    }
    return bytes;
}

}  // namespace biwa::test::maxwell
