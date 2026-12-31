#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace c8 {
namespace ir {

// Physical registers that the first IR backend can use.  IY is kept in the
// enum for the next migration step, but is not offered by the allocator yet
// because the function wrapper does not save it.
enum class Reg : uint8_t {
    A, B, C, D, E, H, L,
    BC, DE, HL, IX, IY,
    None
};

// Condition used by conditional branches.  Comparisons are unsigned when the
// condition is relational; equality/inequality compare the raw byte values.
enum class Cond : uint8_t {
    Eq, Ne, Lt, Le, Gt, Ge, Truth
};

// The initial IR instruction set.  It is deliberately small: the counted-copy
// function path is migrated first, and every additional source-level operation
// gets its own instruction template here.
enum class Op : uint8_t {
    Init16FromHL,   // def = incoming first 16-bit parameter (HL)
    Init16Operand,  // def = 16-bit operand (memory or address constant)
    Init16Const,    // def = 16-bit immediate
    Init8FromParamA, // def = incoming first 8-bit parameter (A)
    Init8Operand,   // def = 8-bit operand (incoming slot or global memory)
    Init8Const,     // def = immediate byte
    Load8,          // def = *(uses[0]); def is forced to A by the selector
    Store8,         // *(uses[0]) = uses[1]
    Load8Ptr,       // defs[0] = *(uses[0]); uses[0] is a pointer pair
    Store8Ptr,      // *(uses[0]) = uses[1]; uses[0] is a pointer pair
    Load16Ptr,      // defs[0] = *(uses[0]); uses[0] is a pointer pair
    Store16Ptr,     // *(uses[0]) = uses[1]; uses[0] is a pointer pair
    Load8PtrPostInc,  // defs[0] = old *uses[0], uses[0]=defs[1]=ptr+imm
    Store8PtrPostInc, // old *uses[0] = uses[1], uses[0]=defs[0]=ptr+imm
    Load16PtrPostInc,  // defs[0] = old *(u16*)uses[0], uses[0]=defs[1]=ptr+2
    Store16PtrPostInc, // old *(u16*)uses[0] = uses[1], uses[0]=defs[0]=ptr+2
    CopyBlock,      // copy imm bytes from operand to operand2
    CopyBlockAddr,  // copy imm bytes from uses[1] to uses[0]
    FillBlockZero,  // fill imm bytes at uses[0] with zero; defs[0] = end pointer
    AsmBlock,       // raw inline assembly lines (operand, newline separated)
    Store8Operand,  // *(operand) = uses[0]
    Store16Operand, // *(operand) = uses[0]
    Store8OperandImm,  // *(operand) = imm
    Store16OperandImm, // *(operand) = imm
    Call,           // direct call; operand holds the callee label
    CallIndirectBC, // call indirect target in uses[0] via BC helper
    SetArgA,        // move uses[0] to A
    SetArgHL,       // move uses[0] to HL
    SetArgAImm,     // move imm to A
    SetArgHLImm,    // move imm to HL
    Capture8Return, // defs[0] = A
    Capture16Return,// defs[0] = HL
    Inc16,          // uses[0] = uses[0] + 1, result in defs[0]
    Dec16,          // uses[0] = uses[0] - 1, result in defs[0]
    Inc8,           // byte uses[0] + 1, result in defs[0]
    Dec8,           // byte uses[0] - 1, result in defs[0]
    IncDecBranch8,  // in-place uses[0]/defs[0] += imm (±1); branch on Z
    Djnz,           // decrement uses[0] (B) and branch to target
    PushBC,         // push saved loop pair; uses=[counter(B), outer(C)]
    PopBCDjnz,      // pop saved pair (defs=[counter(B), outer(C)]); djnz target

    // Scalar byte-expression subset used by the general byte backend.
    Move8,          // defs[0] = uses[0]
    Add8,           // defs[0] = uses[0] + uses[1]
    Sub8,           // defs[0] = uses[0] - uses[1]
    Shl8,           // defs[0] = uses[0] << count; count in imm or uses[1]
    Shr8,           // defs[0] = unsigned uses[0] >> count
    Sar8,           // defs[0] = signed uses[0] >> count
    Mul8,           // defs[0] = uses[0] * uses[1]
    DivU8,          // defs[0] = unsigned uses[0] / uses[1]
    DivS8,          // defs[0] = signed uses[0] / uses[1]
    ModU8,          // defs[0] = unsigned uses[0] % uses[1]
    ModS8,          // defs[0] = signed uses[0] % uses[1]
    And8,           // defs[0] = uses[0] & uses[1]
    Or8,            // defs[0] = uses[0] | uses[1]
    Xor8,           // defs[0] = uses[0] ^ uses[1]
    Add8Imm,        // defs[0] = uses[0] + imm
    Sub8Imm,        // defs[0] = uses[0] - imm
    And8Imm,        // defs[0] = uses[0] & imm
    Or8Imm,         // defs[0] = uses[0] | imm
    Xor8Imm,        // defs[0] = uses[0] ^ imm
    Neg8,           // defs[0] = -uses[0]
    Not8,           // defs[0] = ~uses[0]
    Return8,        // move uses[0] to A; the function epilogue emits RET
    Return8Imm,     // move imm to A; emits RET
    ReturnVoid,     // no value; emits RET
    ReturnParamA,   // first byte parameter already in A; emits RET
    ReturnParamHL,  // first word parameter already in HL; emits RET
    ZeroExtend8,    // defs[0] (16-bit) = zero-extended uses[0] (8-bit)
    SignExtend8,    // defs[0] (16-bit) = sign-extended uses[0] (8-bit)
    Truncate16To8,  // defs[0] (8-bit) = low byte of uses[0] (16-bit)
    HighByte16To8,  // defs[0] (8-bit) = high byte of uses[0] (16-bit)

    // Scalar 16-bit-expression subset used by the word backend.
    Move16,         // defs[0] = uses[0]
    Exchange16,     // defs[0] = old uses[0]; source pair is dead afterwards
    Add16,          // defs[0] = uses[0] + uses[1]
    Add16HighImm,   // defs[0] = uses[0] + imm*256 (imm in -4..-1,1..4)
    Add16Imm,       // defs[0] = uses[0] + imm (16-bit)
    Add16Pair,      // defs[0] = uses[0] + uses[1], byte-wise, no HL scratch
    Sub16,          // defs[0] = uses[0] - uses[1]
    Sub16Imm,       // defs[0] = uses[0] - imm (16-bit)
    Sub16Pair,      // defs[0] = uses[0] - uses[1], byte-wise, no HL scratch
    Shl16,
    Shl16Pair,      // constant left shift on an ordinary pair, no HL scratch
    Shr16,
    Sar16,
    Mul16,
    DivU16,
    DivS16,
    ModU16,
    ModS16,
    And16,          // defs[0] = uses[0] & uses[1]
    Or16,           // defs[0] = uses[0] | uses[1]
    Xor16,          // defs[0] = uses[0] ^ uses[1]
    Neg16,          // defs[0] = -uses[0]
    Not16,          // defs[0] = ~uses[0]
    Return16,       // move uses[0] to HL; then RET
    Return16Imm,    // move imm to HL; then RET

    // Control flow.  CmpBranch8 compares two byte values and branches to
    // targetBlock (true) or altBlock (false).  TruthBranch8 tests uses[0]
    // for non-zero.  Jump is unconditional.
    Jump,
    CmpBranch8,
    CmpBranch8Imm,  // compares uses[0] with imm and branches
    TruthBranch8,
    CmpBranch16,
    TruthBranch16,
    SignBranch16,   // 16-bit use; branch to target if negative, alt otherwise

    // Platform intrinsics with precise register contracts.  In8/Out8 expect
    // the port in BC and the byte operand/result in A (enforced by lowering's
    // forced constraints); the emitters emit the corresponding Z80 mnemonic
    // directly.
    In8,            // defs[0] (byte) = IN A,(BC); uses[0] is the port pair
    Out8,           // OUT (BC),A; uses[0] = port pair, uses[1] = byte value
    Di,
    Ei,
    Halt,

    // Fused overlay-loop forms.  The pointer/value registers are constrained
    // by the lowerer (A/HL and A/HL/C) so these emit the shortest Z80 memory
    // ALU forms and leave B/C free for a loop counter and a step byte.
    And8PtrPostInc,
    Or8PtrPostInc,  // uses[0]=acc, uses[1]=HL; defs[0]=acc', defs[1]=HL+1
    Xor8PtrPostInc,
    And8Ptr,
    Or8Ptr,
    Xor8Ptr,        // uses[0]=acc, uses[1]=HL; defs[0]=acc ^ *HL
    AddPairByReg8     // uses[0]=HL, uses[1]=C; defs[0]=HL + C (clobbers A)
};

struct VReg {
    int width = 0;  // 1 or 2
    bool parameter = false;  // initialized from an incoming parameter
};

struct Inst {
    Op op = Op::Init8Const;
    std::vector<int> defs;
    std::vector<int> uses;

    // Hard register constraints imposed by the selected Z80 instruction
    // template.  The allocator intersects these with the register class of
    // the virtual register.
    std::vector<std::pair<int, Reg>> forced;

    std::string operand;
    std::string operand2;
    int64_t imm = 0;
    int targetBlock = -1;
    int altBlock = -1;
    Cond cond = Cond::Truth;
    bool signedCmp = false;
    // CmpBranch16: imm holds the right operand as a constant bit pattern.
    // The right operand is still materialized in a register pair.
    bool cmpConst = false;
    bool asmPure = false;
    // Legacy "asm { ... }" has asmFullClobber=true and clobbers every
    // register.  Explicit asm(spec) blocks list their occupied registers in
    // asmClobbers and do not trigger the whole-register spill wrapper.
    bool asmFullClobber = true;
    bool asmContract = false;
    bool asmNoMem = false;
    uint32_t asmClobbers = 0;
    // Call/CallIndirectBC: the callee returns 16 bits in HL and therefore
    // does not preserve HL for the caller.
    bool clobbersHL = false;
    // Call/CallIndirectBC: the callee returns 8 bits in A and therefore does
    // not preserve A for the caller.
    bool clobbersA = false;
    // Post-allocation hint: Add16Imm/Sub16Imm can use DE as a short-lived
    // constant scratch because DE is not live after this instruction.
    bool pairScratch = false;
};

struct Block {
    std::vector<Inst> insts;
    std::vector<int> succ;
};

struct Function {
    std::vector<VReg> vregs;
    std::vector<Block> blocks;

    // Registers that may not be assigned to virtual registers in this
    // function.  Bits use 1u << (int)Reg.  The general byte backend reserves
    // A as its accumulator while keeping H/L available as byte variables.
    uint32_t reserved = 0;
};

struct AsmPoint {
    int block = -1;
    int inst = -1;
    std::vector<int> vregs;
};

// Collect the virtual registers live across each non-pure inline-asm
// instruction.  The caller uses this to spill them around the asm barrier.
bool liveVRegsAtAsm(const Function& function,
                    std::vector<AsmPoint>& out);

// Graph-coloring allocator with hard instruction constraints.  On success,
// assignment[vreg] is a physical register from the same class as the virtual
// register.  On failure the function is left to the legacy backend.
bool allocate(const Function& function, std::vector<Reg>& assignment,
              bool optimize = false);

std::string regName(Reg reg);
bool isPair(Reg reg);
bool clobbersA(const Inst& in);
bool clobbersHL(const Inst& in);
uint32_t clobberMask(const Inst& in);

}  // namespace ir
}  // namespace c8
