#include "ir.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace c8 {
namespace ir {
namespace {

// Resource bits for physical registers.  A and the V/R flags are not paired
// here; only the data registers used by C8 are represented.  IX/IY are single
// resources, disjoint from the ordinary byte registers.
uint32_t physMask(Reg r) {
    switch (r) {
        case Reg::A: return 1u << 0;
        case Reg::B: return 1u << 1;
        case Reg::C: return 1u << 2;
        case Reg::D: return 1u << 3;
        case Reg::E: return 1u << 4;
        case Reg::H: return 1u << 5;
        case Reg::L: return 1u << 6;
        case Reg::IX: return 1u << 7;
        case Reg::IY: return 1u << 8;
        case Reg::BC: return (1u << 1) | (1u << 2);
        case Reg::DE: return (1u << 3) | (1u << 4);
        case Reg::HL: return (1u << 5) | (1u << 6);
        case Reg::None: return 0;
    }
    return 0;
}

bool isByte(Reg r) {
    return r == Reg::A || r == Reg::B || r == Reg::C || r == Reg::D ||
           r == Reg::E || r == Reg::H || r == Reg::L;
}

bool isWide(Reg r) {
    return r == Reg::BC || r == Reg::DE || r == Reg::HL || r == Reg::IX ||
           r == Reg::IY;
}

uint32_t allowedForWidth(int width) {
    if (width == 1) {
        return (1u << (int)Reg::A) | (1u << (int)Reg::B) |
               (1u << (int)Reg::C) | (1u << (int)Reg::D) |
               (1u << (int)Reg::E) | (1u << (int)Reg::H) |
               (1u << (int)Reg::L);
    }
    if (width == 2) {
        // IY is reserved for a later migration step: the current function
        // wrapper does not save it.
        return (1u << (int)Reg::BC) | (1u << (int)Reg::DE) |
               (1u << (int)Reg::HL) | (1u << (int)Reg::IX);
    }
    return 0;
}

const Reg* preferenceOrder(int width, int& count) {
    static const Reg bytePrefs[] = {
        Reg::A, Reg::B, Reg::C, Reg::D, Reg::E, Reg::H, Reg::L
    };
    static const Reg widePrefs[] = {
        Reg::DE, Reg::HL, Reg::BC, Reg::IX
    };
    if (width == 1) {
        count = (int)(sizeof(bytePrefs) / sizeof(bytePrefs[0]));
        return bytePrefs;
    }
    if (width == 2) {
        count = (int)(sizeof(widePrefs) / sizeof(widePrefs[0]));
        return widePrefs;
    }
    count = 0;
    return nullptr;
}

using Set = std::vector<uint8_t>;

Set makeSet(int n) {
    return Set((size_t)n, 0);
}

Set setFromIds(const std::vector<int>& ids, int n) {
    Set s = makeSet(n);
    for (int id : ids) {
        if (id >= 0 && id < n) s[(size_t)id] = 1;
    }
    return s;
}

void setOr(Set& dst, const Set& src) {
    for (size_t i = 0; i < dst.size() && i < src.size(); ++i)
        if (src[i]) dst[i] = 1;
}

void addPair(std::vector<Set>& adj, int a, int b) {
    if (a == b || a < 0 || b < 0 || a >= (int)adj.size() ||
        b >= (int)adj.size()) {
        return;
    }
    adj[(size_t)a][(size_t)b] = 1;
    adj[(size_t)b][(size_t)a] = 1;
}

void addClique(std::vector<Set>& adj, const Set& set) {
    for (int i = 0; i < (int)set.size(); ++i) {
        if (!set[(size_t)i]) continue;
        for (int j = i + 1; j < (int)set.size(); ++j) {
            if (set[(size_t)j]) addPair(adj, i, j);
        }
    }
}

bool validId(int id, int n) {
    return id >= 0 && id < n;
}

// Physical registers that an instruction writes as scratch or through a fixed
// ABI role.  These values are live only inside the instruction and cannot hold
// a virtual register across it.  IY is intentionally never used.
uint32_t instClobberMask(const Inst& in) {
    uint32_t mask = 0;
    // Writing HL through its pair also destroys any live byte value in H or
    // L (the byte backend can keep byte vregs in H/L).
    auto clobberHL = [&]() {
        mask |= (1u << (int)Reg::H) | (1u << (int)Reg::L) |
                (1u << (int)Reg::HL);
    };
    auto clobberA = [&]() { mask |= 1u << (int)Reg::A; };
    switch (in.op) {
        case Op::Add16:
        case Op::Sub16:
        case Op::And16:
        case Op::Or16:
        case Op::Xor16:
        case Op::Shl16:
        case Op::Shr16:
        case Op::Sar16:
        case Op::Mul16:
        case Op::DivU16:
        case Op::DivS16:
        case Op::ModU16:
        case Op::ModS16:
        case Op::Neg16:
        case Op::Not16:
        case Op::Load16Ptr:
        case Op::Store16Ptr:
        case Op::CopyBlock:
        case Op::CopyBlockAddr:
        case Op::FillBlockZero:
        case Op::SetArgHL:
        case Op::SetArgHLImm:
        case Op::Store16OperandImm:
        case Op::Return16:
        case Op::Return16Imm:
        case Op::Capture16Return:
        case Op::CmpBranch16:
        case Op::SignExtend8:
            clobberHL();
            break;
        case Op::Call:
        case Op::CallIndirectBC:
            if (in.clobbersHL) clobberHL();
            break;
        case Op::AsmBlock:
            if (in.asmFullClobber) {
                if (!in.asmPure) clobberHL();
            } else {
                mask |= in.asmClobbers;
            }
            break;
        default:
            break;
    }
    switch (in.op) {
        case Op::Add8:
        case Op::Sub8:
        case Op::And8:
        case Op::Or8:
        case Op::Xor8:
        case Op::Add8Imm:
        case Op::Sub8Imm:
        case Op::And8Imm:
        case Op::Or8Imm:
        case Op::Xor8Imm:
        case Op::Shl8:
        case Op::Shr8:
        case Op::Sar8:
        case Op::Mul8:
        case Op::DivU8:
        case Op::DivS8:
        case Op::ModU8:
        case Op::ModS8:
        case Op::Neg8:
        case Op::Not8:
        case Op::Load8Ptr:
        case Op::Load16Ptr:
        case Op::Load8PtrPostInc:
        case Op::Store8Ptr:
        case Op::Store8PtrPostInc:
        case Op::Load16PtrPostInc:
        case Op::Store16PtrPostInc:
        case Op::Store8Operand:
        case Op::Store8OperandImm:
        case Op::Init8Operand:
        case Op::SetArgA:
        case Op::SetArgAImm:
        case Op::Capture8Return:
        case Op::Return8:
        case Op::Return8Imm:
        case Op::CmpBranch8:
        case Op::CmpBranch8Imm:
        case Op::TruthBranch8:
        case Op::CmpBranch16:
        case Op::TruthBranch16:
        case Op::Add16Imm:
        case Op::Sub16Imm:
        case Op::Add16Pair:
        case Op::Sub16Pair:
        case Op::Shl16Pair:
        case Op::Sub16:
        case Op::And16:
        case Op::Or16:
        case Op::Xor16:
        case Op::Shl16:
        case Op::Shr16:
        case Op::Sar16:
        case Op::Mul16:
        case Op::DivU16:
        case Op::DivS16:
        case Op::ModU16:
        case Op::ModS16:
        case Op::Neg16:
        case Op::Not16:
        case Op::SignExtend8:
            clobberA();
            break;
        case Op::Call:
        case Op::CallIndirectBC:
            if (in.clobbersA) clobberA();
            break;
        case Op::AsmBlock:
            if (in.asmFullClobber) {
                if (!in.asmPure) clobberA();
            } else {
                mask |= in.asmClobbers;
            }
            break;
        case Op::In8:
            clobberA();
            break;
        case Op::And8PtrPostInc:
        case Op::Or8PtrPostInc:
        case Op::Xor8PtrPostInc:
            clobberA();
            clobberHL();
            break;
        case Op::And8Ptr:
        case Op::Or8Ptr:
        case Op::Xor8Ptr:
        case Op::AddPairByReg8:
            clobberA();
            break;
        default:
            break;
    }
    return mask;
}

// Operand positions whose Z80 template cannot use HL: the template loads the
// left operand into HL first, so a right operand already in HL would be lost.
// CopyBlockAddr loads both addresses through HL/DE and currently accepts only
// BC/DE/IX; Store16Ptr copies the stored value into DE after loading the
// pointer into HL.
void addOperandForbiddenRegs(const Inst& in,
                             std::vector<uint32_t>& forbidden) {
    auto forbidHL = [&](int v) {
        if (v >= 0 && v < (int)forbidden.size())
            forbidden[(size_t)v] |= 1u << (int)Reg::HL;
    };
    auto forbidA = [&](int v) {
        if (v >= 0 && v < (int)forbidden.size())
            forbidden[(size_t)v] |= 1u << (int)Reg::A;
    };
    auto forbidIX = [&](int v) {
        if (v >= 0 && v < (int)forbidden.size())
            forbidden[(size_t)v] |= 1u << (int)Reg::IX;
    };
    switch (in.op) {
        case Op::Add16:
        case Op::Sub16:
        case Op::And16:
        case Op::Or16:
        case Op::Xor16:
        case Op::Mul16:
        case Op::DivU16:
        case Op::DivS16:
        case Op::ModU16:
        case Op::ModS16:
        case Op::CmpBranch16:
            // IX is not a direct operand of the 16-bit ALU forms (except
            // add ix, which has a different destination).  Keeping a right
            // operand out of IX avoids saving DE, copying IX through the
            // stack and restoring DE at every use.  IX can still be chosen
            // for the left operand or for pure pointer/counter values.
            if (in.uses.size() >= 2) {
                forbidHL(in.uses[1]);
                forbidIX(in.uses[1]);
            }
            break;
        case Op::Store16Ptr:
            if (in.uses.size() >= 2) forbidHL(in.uses[1]);
            break;
        case Op::CopyBlockAddr:
            for (int v : in.uses) forbidHL(v);
            break;
        case Op::Add8:
        case Op::Sub8:
        case Op::And8:
        case Op::Or8:
        case Op::Xor8:
        case Op::Shl8:
        case Op::Shr8:
        case Op::Sar8:
        case Op::Mul8:
        case Op::DivU8:
        case Op::DivS8:
        case Op::ModU8:
        case Op::ModS8:
        case Op::CmpBranch8:
            if (in.uses.size() >= 2) forbidA(in.uses[1]);
            break;
        case Op::SignBranch16:
            if (!in.uses.empty()) forbidIX(in.uses[0]);
            break;
        case Op::TruthBranch16:
            if (!in.uses.empty()) forbidIX(in.uses[0]);
            break;
        case Op::AddPairByReg8:
            if (in.uses.size() >= 2) {
                forbidIX(in.uses[0]);
                int byte = in.uses[1];
                if (byte >= 0 && byte < (int)forbidden.size())
                    forbidden[(size_t)byte] |=
                        (1u << (int)Reg::A) |
                        (1u << (int)Reg::H) |
                        (1u << (int)Reg::L);
            }
            break;
        case Op::Load8PtrPostInc:
            // With HL as the post-incremented pointer, loading directly into
            // H or L would destroy the new pointer before it is used next.
            if (!in.defs.empty()) {
                int d = in.defs[0];
                if (d >= 0 && d < (int)forbidden.size())
                    forbidden[(size_t)d] |=
                        (1u << (int)Reg::H) | (1u << (int)Reg::L);
            }
            break;
        default:
            break;
    }
}

}  // namespace

uint32_t clobberMask(const Inst& in) { return instClobberMask(in); }

bool clobbersHL(const Inst& in) {
    const uint32_t hl = (1u << (int)Reg::H) | (1u << (int)Reg::L) |
                        (1u << (int)Reg::HL);
    return (instClobberMask(in) & hl) != 0;
}

bool clobbersA(const Inst& in) {
    return (instClobberMask(in) & (1u << (int)Reg::A)) != 0;
}

std::string regName(Reg r) {
    switch (r) {
        case Reg::A: return "a";
        case Reg::B: return "b";
        case Reg::C: return "c";
        case Reg::D: return "d";
        case Reg::E: return "e";
        case Reg::H: return "h";
        case Reg::L: return "l";
        case Reg::BC: return "bc";
        case Reg::DE: return "de";
        case Reg::HL: return "hl";
        case Reg::IX: return "ix";
        case Reg::IY: return "iy";
        case Reg::None: return "none";
    }
    return "none";
}

bool isPair(Reg r) {
    return r == Reg::BC || r == Reg::DE || r == Reg::HL || r == Reg::IX ||
           r == Reg::IY;
}

bool liveVRegsAtAsm(const Function& function,
                    std::vector<AsmPoint>& out) {
    out.clear();
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    if (nb == 0) return true;

    std::vector<Set> useB;
    std::vector<Set> defB;
    useB.reserve((size_t)nb);
    defB.reserve((size_t)nb);
    for (int b = 0; b < nb; ++b) {
        Set use = makeSet(nv);
        Set def = makeSet(nv);
        for (const Inst& in : function.blocks[(size_t)b].insts) {
            for (int v : in.uses) {
                if (v < 0 || v >= nv) continue;
                if (!def[(size_t)v]) use[(size_t)v] = 1;
            }
            for (int v : in.defs) {
                if (v >= 0 && v < nv) def[(size_t)v] = 1;
            }
        }
        useB.push_back(std::move(use));
        defB.push_back(std::move(def));
    }
    std::vector<Set> liveIn;
    std::vector<Set> liveOut;
    liveIn.reserve((size_t)nb);
    liveOut.reserve((size_t)nb);
    for (int b = 0; b < nb; ++b) {
        liveIn.push_back(makeSet(nv));
        liveOut.push_back(makeSet(nv));
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (int b = nb - 1; b >= 0; --b) {
            Set outSet = makeSet(nv);
            for (int s : function.blocks[(size_t)b].succ) {
                if (s < 0 || s >= nb) continue;
                setOr(outSet, liveIn[(size_t)s]);
            }
            Set inSet = makeSet(nv);
            for (int v = 0; v < nv; ++v) {
                inSet[(size_t)v] =
                    (useB[(size_t)b][(size_t)v] ||
                     (outSet[(size_t)v] &&
                      !defB[(size_t)b][(size_t)v]))
                        ? 1
                        : 0;
            }
            if (outSet != liveOut[(size_t)b]) {
                liveOut[(size_t)b] = std::move(outSet);
                changed = true;
            }
            if (inSet != liveIn[(size_t)b]) {
                liveIn[(size_t)b] = std::move(inSet);
                changed = true;
            }
        }
    }

    for (int b = 0; b < nb; ++b) {
        Set live = liveOut[(size_t)b];
        const std::vector<Inst>& insts =
            function.blocks[(size_t)b].insts;
        for (int i = (int)insts.size() - 1; i >= 0; --i) {
            const Inst& in = insts[(size_t)i];
            if (in.op == Op::AsmBlock && in.asmFullClobber && !in.asmPure) {
                AsmPoint point;
                point.block = b;
                point.inst = i;
                for (int v = 0; v < nv; ++v) {
                    if (live[(size_t)v]) point.vregs.push_back(v);
                }
                if (!point.vregs.empty())
                    out.push_back(std::move(point));
            }
            for (int v : in.defs) {
                if (v >= 0 && v < nv) live[(size_t)v] = 0;
            }
            for (int v : in.uses) {
                if (v >= 0 && v < nv) live[(size_t)v] = 1;
            }
        }
    }
    return true;
}

bool allocate(const Function& function, std::vector<Reg>& assignment,
              bool optimize) {
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    assignment.assign((size_t)nv, Reg::None);
    if (nb == 0) return false;

    std::vector<uint32_t> forbidden((size_t)nv, 0);

    // Validate the virtual register references up front.  A malformed IR
    // must never send the caller down a half-emitted path.
    for (const Block& b : function.blocks) {
        for (int s : b.succ) {
            if (s < 0 || s >= nb) return false;
        }
        for (const Inst& in : b.insts) {
            for (int v : in.uses)
                if (!validId(v, nv)) return false;
            for (int v : in.defs)
                if (!validId(v, nv)) return false;
            addOperandForbiddenRegs(in, forbidden);
            for (const auto& f : in.forced) {
                if (!validId(f.first, nv)) return false;
                if (function.vregs[(size_t)f.first].width == 1 &&
                    !isByte(f.second)) {
                    return false;
                }
                if (function.vregs[(size_t)f.first].width == 2 &&
                    !isWide(f.second)) {
                    return false;
                }
            }
        }
    }

    std::vector<Set> useB((size_t)nb), defB((size_t)nb);
    for (int b = 0; b < nb; ++b) {
        Set use = makeSet(nv);
        Set def = makeSet(nv);
        for (const Inst& in : function.blocks[(size_t)b].insts) {
            Set u = setFromIds(in.uses, nv);
            Set d = setFromIds(in.defs, nv);
            for (int v = 0; v < nv; ++v) {
                if (u[(size_t)v] && !def[(size_t)v]) use[(size_t)v] = 1;
            }
            for (int v = 0; v < nv; ++v) {
                if (d[(size_t)v]) def[(size_t)v] = 1;
            }
        }
        useB[(size_t)b] = use;
        defB[(size_t)b] = def;
    }

    std::vector<Set> liveIn((size_t)nb), liveOut((size_t)nb);
    for (int b = 0; b < nb; ++b) {
        liveIn[(size_t)b] = makeSet(nv);
        liveOut[(size_t)b] = makeSet(nv);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (int b = 0; b < nb; ++b) {
            Set out = makeSet(nv);
            for (int s : function.blocks[(size_t)b].succ)
                setOr(out, liveIn[(size_t)s]);
            Set in = makeSet(nv);
            for (int v = 0; v < nv; ++v) {
                bool live = useB[(size_t)b][(size_t)v] ||
                            (out[(size_t)v] &&
                             !defB[(size_t)b][(size_t)v]);
                in[(size_t)v] = live ? 1 : 0;
            }
            if (out != liveOut[(size_t)b]) {
                liveOut[(size_t)b] = out;
                changed = true;
            }
            if (in != liveIn[(size_t)b]) {
                liveIn[(size_t)b] = in;
                changed = true;
            }
        }
    }

    std::vector<Set> adj((size_t)nv, makeSet(nv));

    // Add a clique for every block boundary.  This covers empty blocks and
    // makes loop-carried values explicitly interfere at loop headers.
    for (int b = 0; b < nb; ++b) {
        addClique(adj, liveIn[(size_t)b]);
        addClique(adj, liveOut[(size_t)b]);
        Set live = liveOut[(size_t)b];
        for (int i = (int)function.blocks[(size_t)b].insts.size() - 1;
             i >= 0; --i) {
            const Inst& in = function.blocks[(size_t)b].insts[(size_t)i];
            Set u = setFromIds(in.uses, nv);
            Set d = setFromIds(in.defs, nv);
            Set before = makeSet(nv);
            for (int v = 0; v < nv; ++v) {
                before[(size_t)v] =
                    (u[(size_t)v] ||
                     (live[(size_t)v] && !d[(size_t)v]))
                        ? 1
                        : 0;
            }
            // Values that stay live across an instruction which uses a
            // physical register as scratch cannot be assigned that register.
            uint32_t clob = instClobberMask(in);
            if (clob) {
                for (int v = 0; v < nv; ++v) {
                    if (!live[(size_t)v] || d[(size_t)v]) continue;
                    uint32_t c = clob;
                    // These branches load the left/tested byte into A and
                    // then preserve A (CP / OR A / BIT only set flags).  If
                    // that value is the one assigned to A, a value live
                    // across the branch can stay in A instead of being moved
                    // to B/C just to survive the branch.
                    if ((in.op == Op::CmpBranch8 ||
                         in.op == Op::CmpBranch8Imm ||
                         in.op == Op::TruthBranch8) &&
                        !in.uses.empty() && in.uses[0] == v) {
                        c &= ~(1u << (int)Reg::A);
                    }
                    forbidden[(size_t)v] |= c;
                }
            }
            // All values live before the instruction interfere, and so do
            // all values live after it.  A destination may share a register
            // with a use that dies here: instruction selection reads every
            // operand before writing its destination.  It must still avoid
            // every value that remains live after the instruction.
            addClique(adj, before);
            addClique(adj, live);
            for (int v = 0; v < nv; ++v) {
                if (!d[(size_t)v]) continue;
                for (int w = 0; w < nv; ++w) {
                    if (w == v || !live[(size_t)w]) continue;
                    adj[(size_t)v][(size_t)w] = 1;
                    adj[(size_t)w][(size_t)v] = 1;
                }
            }
            live = before;
        }
    }

    std::vector<uint32_t> allowed((size_t)nv);
    std::vector<char> noIX((size_t)nv, 0);
    std::vector<char> constDef((size_t)nv, 0);
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            if (in.op == Op::ZeroExtend8) {
                for (int d : in.defs)
                    if (d >= 0 && d < nv) noIX[(size_t)d] = 1;
            } else if (in.op == Op::Add16Imm ||
                       in.op == Op::Sub16Imm) {
                for (int v : in.uses)
                    if (v >= 0 && v < nv) noIX[(size_t)v] = 1;
                for (int v : in.defs)
                    if (v >= 0 && v < nv) noIX[(size_t)v] = 1;
            } else if (in.op == Op::Add16Pair ||
                       in.op == Op::Sub16Pair ||
                       in.op == Op::Shl16Pair) {
                for (int v : in.uses)
                    if (v >= 0 && v < nv) noIX[(size_t)v] = 1;
                for (int v : in.defs)
                    if (v >= 0 && v < nv) noIX[(size_t)v] = 1;
            } else if (in.op == Op::Init16Const) {
                for (int d : in.defs)
                    if (d >= 0 && d < nv) constDef[(size_t)d] = 1;
            }
        }
    }
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            if (in.op == Op::CmpBranch16 || in.op == Op::Sub16 ||
                in.op == Op::Add16) {
                if (in.uses.size() >= 2) {
                    int u = in.uses[1];
                    if (u >= 0 && u < nv && constDef[(size_t)u])
                        noIX[(size_t)u] = 1;
                }
            }
        }
    }
    for (int v = 0; v < nv; ++v) {
        int width = function.vregs[(size_t)v].width;
        allowed[(size_t)v] = allowedForWidth(width);
        if (allowed[(size_t)v] == 0) return false;
        // Zero extension and constants used as the right operand of a wide
        // compare/add/subtract have direct forms in BC/DE/HL.  Keeping them
        // out of IX avoids the prefix/shuffle path that such a use would need.
        if (noIX[(size_t)v]) allowed[(size_t)v] &= ~(1u << (int)Reg::IX);
    }
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            for (const auto& f : in.forced) {
                allowed[(size_t)f.first] &= (1u << (int)f.second);
            }
        }
    }
    for (int v = 0; v < nv; ++v) {
        allowed[(size_t)v] &= ~function.reserved;
        allowed[(size_t)v] &= ~forbidden[(size_t)v];
    }
    for (int v = 0; v < nv; ++v) {
        if (allowed[(size_t)v] == 0) return false;
    }

    // Prefer the physical register that a defining instruction already uses
    // as its accumulator/address register.  This avoids a copy immediately
    // after parameter entry, a direct memory load, or a return capture.
    std::vector<Reg> hint((size_t)nv, Reg::None);
    auto setHint = [&](int v, Reg r) {
        if (v >= 0 && v < nv && hint[(size_t)v] == Reg::None)
            hint[(size_t)v] = r;
    };
    // A byte loaded from a pointer and immediately consumed by a single byte
    // store is the canonical LD (ptr),A / STORE (ptr),A chain.  Prefer A for
    // the loaded value: the alternative colour (for example B) forces an
    // extra register move and often a callee-save push/pop around the loop,
    // even though the direct LD r,(HL) form itself is shorter.
    std::vector<int> byteUseCount((size_t)nv, 0);
    std::vector<char> byteUseIsStoreOrBranch((size_t)nv, 1);
    std::vector<int> byteDefOp((size_t)nv, -1);
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            for (int d : in.defs)
                if (d >= 0 && d < nv)
                    byteDefOp[(size_t)d] = (int)in.op;
            for (int u : in.uses) {
                if (u >= 0 && u < nv) {
                    byteUseCount[(size_t)u]++;
                    bool ok = in.op == Op::Store8Ptr ||
                              in.op == Op::Store8PtrPostInc ||
                              in.op == Op::Store8 ||
                              in.op == Op::CmpBranch8 ||
                              in.op == Op::CmpBranch8Imm ||
                              in.op == Op::TruthBranch8 ||
                              in.op == Op::SetArgA ||
                              in.op == Op::Return8;
                    if (!ok)
                        byteUseIsStoreOrBranch[(size_t)u] = 0;
                }
            }
        }
    }
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            if ((in.op != Op::Load8Ptr &&
                 in.op != Op::Load8PtrPostInc) ||
                in.defs.size() != 1)
                continue;
            int d = in.defs[0];
            if (d < 0 || d >= nv || byteUseCount[(size_t)d] == 0 ||
                !byteUseIsStoreOrBranch[(size_t)d])
                continue;
            setHint(d, Reg::A);
        }
    }
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            if (in.op != Op::Move8 || in.defs.size() != 1 ||
                in.uses.size() != 1)
                continue;
            int d = in.defs[0], s = in.uses[0];
            if (d < 0 || d >= nv || s < 0 || s >= nv ||
                byteUseCount[(size_t)d] == 0 ||
                !byteUseIsStoreOrBranch[(size_t)d])
                continue;
            Op srcOp = (Op)byteDefOp[(size_t)s];
            if (srcOp == Op::Load8 || srcOp == Op::Load8Ptr ||
                srcOp == Op::Load8PtrPostInc)
                setHint(d, Reg::A);
        }
    }
    std::vector<char> incrementedInPlace((size_t)nv, 0);
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            if ((in.op == Op::Inc16 || in.op == Op::Dec16) &&
                in.uses.size() == 1 && in.defs.size() == 1 &&
                in.uses[0] == in.defs[0]) {
                int v = in.uses[0];
                if (v >= 0 && v < nv) incrementedInPlace[(size_t)v] = 1;
            }
        }
    }
    // Values returned from a function, or passed as the first argument, should
    // prefer the ABI register.  This is more important than a defining
    // instruction's scratch-register preference (for example, an Add16 that
    // otherwise tends to land in DE).
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            if (in.uses.empty()) continue;
            if (in.op == Op::Return16)
                setHint(in.uses[0], Reg::HL);
            else if (in.op == Op::Return8)
                setHint(in.uses[0], Reg::A);
            else if (in.op == Op::SetArgHL)
                setHint(in.uses[0], Reg::HL);
            else if (in.op == Op::SetArgA)
                setHint(in.uses[0], Reg::A);
        }
    }
    for (const Block& b : function.blocks) {
        for (const Inst& in : b.insts) {
            auto defHint = [&](Reg r) {
                for (int v : in.defs) setHint(v, r);
            };
            switch (in.op) {
                case Op::Init16FromHL:
                case Op::Capture16Return:
                    defHint(Reg::HL);
                    break;
                case Op::Init16Operand:
                    // Direct-address loads normally prefer HL.  A parameter
                    // that is incremented in place is usually a loop cursor;
                    // keep it in DE (the normal wide preference) instead, so
                    // HL stays free for the rest of the function.
                    if (!in.operand.empty() && in.operand[0] == '(' &&
                        !(in.defs.size() == 1 &&
                          function.vregs[(size_t)in.defs[0]].parameter &&
                          incrementedInPlace[(size_t)in.defs[0]]))
                        defHint(Reg::HL);
                    break;
                case Op::Load16Ptr:
                    defHint(Reg::DE);
                    break;
                case Op::Add16HighImm:
                    if (in.uses.size() >= 1)
                        setHint(in.uses[0], Reg::HL);
                    defHint(Reg::HL);
                    break;
                case Op::Add16Imm:
                case Op::Sub16Imm:
                    // Immediate 16-bit arithmetic reads and writes the pair
                    // in place.  Prefer HL for it, just like Add16: HL is the
                    // natural 16-bit accumulator, and the byte-wise fallback
                    // still keeps DE available when it is live.
                    if (in.uses.size() >= 1)
                        setHint(in.uses[0], Reg::HL);
                    defHint(Reg::HL);
                    break;
                case Op::Shl16Pair:
                case Op::Add16Pair:
                case Op::Sub16Pair:
                    // These byte-wise helpers are typically temporaries of an
                    // index/address calculation.  Keep the chain in BC so DE
                    // remains free as the constant scratch for a hot pointer
                    // living in HL.  They do not clobber HL.
                    if (in.uses.size() >= 1)
                        setHint(in.uses[0], Reg::BC);
                    defHint(Reg::BC);
                    break;
                case Op::IncDecBranch8:
                    // Keep A free for the accumulator that this fused branch
                    // no longer clobbers.  C is the natural loop-counter
                    // register when B is already holding an inner DJNZ.
                    if (in.uses.size() >= 1)
                        setHint(in.uses[0], Reg::C);
                    break;
                case Op::Add8:
                case Op::And8:
                case Op::Or8:
                case Op::Xor8:
                    if (in.uses.size() >= 1) setHint(in.uses[0], Reg::A);
                    if (in.uses.size() >= 2) setHint(in.uses[1], Reg::B);
                    defHint(Reg::A);
                    break;
                case Op::Mul8:
                    if (in.uses.size() >= 1) setHint(in.uses[0], Reg::A);
                    if (in.uses.size() >= 2) setHint(in.uses[1], Reg::E);
                    defHint(Reg::A);
                    break;
                case Op::Shl16:
                    if (optimize) {
                        // add hl,hl is both the shortest shift and the natural
                        // accumulator form.  Keeping the input and result in
                        // HL avoids materialising a separate DE copy.
                        if (in.uses.size() >= 1)
                            setHint(in.uses[0], Reg::HL);
                        defHint(Reg::HL);
                    }
                    break;
                case Op::Add16:
                case Op::Sub16:
                    // add/sbc hl,rr accepts BC or DE.  Prefer DE for the
                    // right operand in optimized code: the wide result
                    // normally stays in HL and DE is the ordinary scratch
                    // pair.  Keeping the right side out of BC can leave BC
                    // free for byte values.  Unoptimized code keeps the
                    // smaller BC preference, since it has no IR/peephole
                    // pass to remove the extra copies afterwards.
                    if (in.uses.size() >= 1) setHint(in.uses[0], Reg::HL);
                    if (in.uses.size() >= 2)
                        setHint(in.uses[1],
                                optimize ? Reg::DE : Reg::BC);
                    defHint(Reg::HL);
                    break;
                case Op::Inc16:
                case Op::Dec16:
                    // Out-of-place inc/dec from constant folding uses the
                    // usual word accumulator layout.  In-place updates keep
                    // their own register (often DE for a loop pointer).
                    if (in.uses.size() >= 1 && in.defs.size() >= 1 &&
                        in.uses[0] != in.defs[0]) {
                        setHint(in.uses[0], Reg::HL);
                        defHint(Reg::HL);
                    }
                    break;
                case Op::And16:
                case Op::Or16:
                case Op::Xor16:
                case Op::Mul16:
                    // The word templates load the left operand into HL, use
                    // the right operand through DE (or a pair moved to DE),
                    // and leave the result in HL.  Prefer that layout so the
                    // allocator does not have to move the result afterwards.
                    if (in.uses.size() >= 1) setHint(in.uses[0], Reg::HL);
                    if (in.uses.size() >= 2) setHint(in.uses[1], Reg::DE);
                    defHint(Reg::HL);
                    break;
                default:
                    break;
            }
        }
    }

    std::vector<Reg> regs((size_t)nv, Reg::None);
    std::vector<uint8_t> assigned((size_t)nv, 0);

    auto candidateList = [&](int v, std::vector<Reg>& out) {
        out.clear();
        Reg hintReg = hint[(size_t)v];
        if (hintReg != Reg::None &&
            (allowed[(size_t)v] & (1u << (int)hintReg)))
            out.push_back(hintReg);
        int orderCount = 0;
        const Reg* order = preferenceOrder(function.vregs[(size_t)v].width,
                                           orderCount);
        for (int i = 0; i < orderCount; ++i) {
            Reg r = order[i];
            if (r == hintReg) continue;
            if (allowed[(size_t)v] & (1u << (int)r)) out.push_back(r);
        }
    };

    // Backtracking graph coloring with MRV selection.  We also verify the
    // physical bit masks, so a word in BC conflicts with a byte in B/C.
    int solveSteps = 0;
    bool solveAborted = false;
    const int solveBudget = 2000;
    auto solve = [&](auto&& self) -> bool {
        if (solveAborted) return false;
        if (++solveSteps > solveBudget) {
            solveAborted = true;
            return false;
        }
        int best = -1;
        std::vector<Reg> bestCands;
        size_t bestCount = (size_t)-1;
        for (int v = 0; v < nv; ++v) {
            if (assigned[(size_t)v]) continue;
            std::vector<Reg> cands;
            candidateList(v, cands);
            std::vector<Reg> ok;
            for (Reg r : cands) {
                uint32_t mask = physMask(r);
                bool conflict = false;
                for (int w = 0; w < nv; ++w) {
                    if (!assigned[(size_t)w]) continue;
                    if (!adj[(size_t)v][(size_t)w]) continue;
                    if (physMask(regs[(size_t)w]) & mask) {
                        conflict = true;
                        break;
                    }
                }
                if (!conflict) ok.push_back(r);
            }
            if (ok.empty()) return false;
            if (ok.size() < bestCount) {
                best = v;
                bestCands = ok;
                bestCount = ok.size();
            }
        }
        if (best < 0) return true;

        for (Reg r : bestCands) {
            regs[(size_t)best] = r;
            assigned[(size_t)best] = 1;
            if (self(self)) return true;
            if (solveAborted) return false;
            assigned[(size_t)best] = 0;
            regs[(size_t)best] = Reg::None;
        }
        return false;
    };

    if (nv <= 28) {
        if (!solve(solve)) return false;
    } else {
        while (true) {
            int best = -1;
            std::vector<Reg> bestCands;
            size_t bestCount = (size_t)-1;
            for (int v = 0; v < nv; ++v) {
                if (assigned[(size_t)v]) continue;
                std::vector<Reg> cands;
                candidateList(v, cands);
                std::vector<Reg> ok;
                for (Reg r : cands) {
                    uint32_t mask = physMask(r);
                    bool conflict = false;
                    for (int w = 0; w < nv; ++w) {
                        if (!assigned[(size_t)w]) continue;
                        if (!adj[(size_t)v][(size_t)w]) continue;
                        if (physMask(regs[(size_t)w]) & mask) {
                            conflict = true;
                            break;
                        }
                    }
                    if (!conflict) ok.push_back(r);
                }
                if (ok.empty()) return false;
                if (ok.size() < bestCount) {
                    best = v;
                    bestCands = ok;
                    bestCount = ok.size();
                }
            }
            if (best < 0) break;
            regs[(size_t)best] = bestCands[0];
            assigned[(size_t)best] = 1;
        }
    }
    for (int v = 0; v < nv; ++v) {
        if (regs[(size_t)v] == Reg::None) return false;
    }
    assignment = regs;
    return true;
}

}  // namespace ir
}  // namespace c8
