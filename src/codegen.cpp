#include "codegen.h"
#include <algorithm>
#include <cctype>
#include <functional>

namespace c8 {
namespace {

// Tokenized Spectrum BASIC number: ASCII digits, 0x0E marker, then the
// 5-byte integral form (0, sign, low, high, 0).  Values are 0..65535.
void appendBasicNumber(std::vector<uint8_t>& out, int value) {
    std::string digits = std::to_string(value);
    for (char c : digits) out.push_back((uint8_t)c);
    out.push_back(0x0E);
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back((uint8_t)(value & 0xFF));
    out.push_back((uint8_t)((value >> 8) & 0xFF));
    out.push_back(0x00);
}

// One-line BASIC loader for the TAP:
//   10 CLEAR <origin-1>: LOAD ""CODE: RANDOMIZE USR <origin>
// Emitted as bytes in the .asm and saved by the SAVETAP directive.
std::vector<uint8_t> buildBasicLoader(int origin) {
    if (origin <= 0 || origin > 65535) return {};

    // 48K ROM tokens: CLEAR 0xFD, LOAD 0xEF, CODE 0xAF, RANDOMIZE 0xF9,
    // USR 0xC0.
    std::vector<uint8_t> body;
    body.push_back(0xFD);
    appendBasicNumber(body, origin - 1);
    body.push_back(':');
    body.push_back(0xEF);
    body.push_back('"');
    body.push_back('"');
    body.push_back(0xAF);
    body.push_back(':');
    body.push_back(0xF9);
    body.push_back(0xC0);
    appendBasicNumber(body, origin);

    std::vector<uint8_t> program;
    program.push_back(0x00);  // line number 10, big-endian
    program.push_back(0x0A);
    uint16_t length = (uint16_t)(body.size() + 1);  // text + ENTER
    program.push_back((uint8_t)(length & 0xFF));
    program.push_back((uint8_t)(length >> 8));
    program.insert(program.end(), body.begin(), body.end());
    program.push_back(0x0D);
    return program;
}

// A parameter loaded from its incoming slot is usually live from function
// entry to its use.  When it is read once in the entry block, move the load
// next to that use so it does not keep a register busy across an unrelated
// call or computation.  Only non-address-taken, non-volatile parameters are
// represented by such vregs.  Calls cannot modify these private parameter
// slots (recursive/reentrant calls are outside the supported model), so a
// load may cross them; inline asm and indirect memory writes stay barriers.
void sinkSingleUseParamLoads(ir::Function& function,
                             const std::vector<int>& paramVregs) {
    for (int v : paramVregs) {
        if (v < 0 || v >= (int)function.vregs.size()) continue;
        int defBlock = -1, defIdx = -1;
        int useBlock = -1, useIdx = -1;
        int defs = 0, uses = 0;
        for (int b = 0; b < (int)function.blocks.size(); ++b) {
            const auto& insts = function.blocks[(size_t)b].insts;
            for (int i = 0; i < (int)insts.size(); ++i) {
                for (int d : insts[(size_t)i].defs) {
                    if (d != v) continue;
                    ++defs;
                    defBlock = b;
                    defIdx = i;
                }
                for (int u : insts[(size_t)i].uses) {
                    if (u != v) continue;
                    ++uses;
                    useBlock = b;
                    useIdx = i;
                }
            }
        }
        if (defs != 1 || uses != 1 || defBlock != useBlock ||
            defIdx >= useIdx)
            continue;

        auto& insts = function.blocks[(size_t)defBlock].insts;
        const ir::Inst& def = insts[(size_t)defIdx];
        if (def.op != ir::Op::Init8Operand &&
            def.op != ir::Op::Init16Operand)
            continue;
        const std::string slot = def.operand;
        if (slot.empty()) continue;

        bool safe = true;
        for (int i = defIdx + 1; i < useIdx; ++i) {
            const ir::Inst& in = insts[(size_t)i];
            switch (in.op) {
                case ir::Op::AsmBlock:
                case ir::Op::In8:
                case ir::Op::Out8:
                case ir::Op::Di:
                case ir::Op::Ei:
                case ir::Op::Halt:
                case ir::Op::And8PtrPostInc:
                case ir::Op::Or8PtrPostInc:
                case ir::Op::Xor8PtrPostInc:
                case ir::Op::And8Ptr:
                case ir::Op::Or8Ptr:
                case ir::Op::Xor8Ptr:
                case ir::Op::AddPairByReg8:
                case ir::Op::Store8:
                case ir::Op::Store8Ptr:
                case ir::Op::Store16Ptr:
                case ir::Op::CopyBlock:
                case ir::Op::CopyBlockAddr:
                case ir::Op::FillBlockZero:
                    safe = false;
                    break;
                default:
                    break;
            }
            if (!safe) break;
            if (in.operand == slot &&
                (in.op == ir::Op::Store8Operand ||
                 in.op == ir::Op::Store16Operand ||
                 in.op == ir::Op::Store8OperandImm ||
                 in.op == ir::Op::Store16OperandImm)) {
                safe = false;
                break;
            }
        }
        if (!safe) continue;

        ir::Inst moved = std::move(insts[(size_t)defIdx]);
        insts.erase(insts.begin() + defIdx);
        insts.insert(insts.begin() + (useIdx - 1), std::move(moved));
    }
}

} // namespace


// ---------------------------------------------------------------------------
// Small type helpers
// ---------------------------------------------------------------------------

static bool isSignedType(Type* t) {
    return t && t->isInt() && t->isSigned;
}

// ---------------------------------------------------------------------------
// Construction / entry point
// ---------------------------------------------------------------------------

CodeGen::CodeGen(Sema& sema, Diagnostics& diag, Options opts)
    : sema_(sema), diag_(diag), opts_(std::move(opts)) {}

void CodeGen::ins(const std::string& s) {
    AsmLine line{"        " + s, true};
    if (s.rfind("call ", 0) == 0) {
        std::string target = s.substr(5);
        while (!target.empty() && target.front() == ' ')
            target.erase(target.begin());
        for (const auto& kv : sema_.globals()) {
            Symbol* sym = kv.second;
            if (!sym || sym->kind != SymKind::Func || !sym->sig ||
                sym->label != target)
                continue;
            uint32_t use = 0;
            uint32_t def = 0;
            if (!sym->sig->params.empty() && sym->sig->params[0]) {
                Type* pt = sym->sig->params[0];
                if (pt->size() == 1)
                    use |= 1u << 0;  // A
                else if (pt->size() == 2)
                    use |= (1u << 5) | (1u << 6);  // HL
            }
            Type* rt = sym->sig->ret;
            if (rt && !rt->isVoid()) {
                if (rt->size() == 1)
                    def |= 1u << 0;  // A
                else if (rt->size() == 2)
                    def |= (1u << 5) | (1u << 6);  // HL
            }
            line.callKnown = true;
            line.callUse = use;
            line.callDef = def;
            break;
        }
    }
    out_.push_back(std::move(line));
}

bool CodeGen::emit(const std::vector<TopDecl*>& tops, const std::string& asmPath) {
    asmPath_ = asmPath;
    size_t slash = asmPath_.find_last_of("/\\");
    size_t dot = asmPath_.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        binName_ = asmPath_.substr(0, dot) + ".bin";
    } else {
        binName_ = asmPath_ + ".bin";
    }
    for (char& c : binName_) {
        if (c == '\\') c = '/';
    }
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        tapName_ = asmPath_.substr(0, dot) + ".tap";
    } else {
        tapName_ = asmPath_ + ".tap";
    }
    for (char& c : tapName_) {
        if (c == '\\') c = '/';
    }

    out_.clear();
    emitHeader();
    std::vector<AsmLine> header = out_;
    out_.clear();

    if (opts_.dropUnused) reachable_ = sema_.reachableFunctions();

    for (TopDecl* td : tops) {
        if (td->kind != TopKind::Func) continue;
        for (Declarator* d : td->decls) {
            if (!d->symbol || !d->symbol->defined || !td->body) continue;
            if (opts_.dropUnused && !reachable_.count(d->symbol)) continue;
            emitFunction(td, d);
        }
    }
    if (diag_.errors() != 0) return false;

    std::vector<AsmLine> code = out_;
    if (opts_.dropUnused) computeKeptLabels(code);
    out_ = header;
    emitEntry();
    out_.insert(out_.end(), code.begin(), code.end());
    emitRuntime();
    emitData();
    emitBss();

    blank();
    raw("    savebin \"" + binName_ + "\", " + num((int64_t)opts_.origin) +
        ", __c8_image_end - " + num((int64_t)opts_.origin));
    blank();
    raw("    EMPTYTAP \"" + tapName_ + "\"");
    raw("    SAVETAP \"" + tapName_ +
        "\",BASIC,\"C8\",__c8_basic_loader,"
        "(__c8_basic_loader_end-__c8_basic_loader),10");
    raw("    SAVETAP \"" + tapName_ + "\",CODE,\"C8CODE\"," +
        num((int64_t)opts_.origin) + ",(__c8_image_end-" +
        num((int64_t)opts_.origin) + ")," + num((int64_t)opts_.origin));

    if (opts_.optimize)
        out_ = optimizeAssembly(std::move(out_), optStats_,
                                sema_.droppableStoreSlots(),
                                sema_.foldableStoreSlots());

    coalesceOptimizedTemps();
    return writeOutput(asmPath_);
}

// Slot coalescing runs after the assembly optimizer so that sharing a BSS
// address cannot change which peepholes see a slot as unique.  Only the
// generated instructions and the BSS definitions are touched.
void CodeGen::coalesceOptimizedTemps() {
    if (temps_.size() < 2) return;
    std::vector<TempSlotInfo> infos;
    infos.reserve(temps_.size());
    for (const Temp& t : temps_)
        infos.push_back({t.label, t.owner, t.size});
    const size_t before = infos.size();
    coalesceTempSlots(out_, infos);
    if (infos.size() == before) return;

    temps_.clear();
    temps_.reserve(infos.size());
    for (const TempSlotInfo& t : infos)
        temps_.push_back({t.label, t.size, t.owner});

    auto trimmed = [](const std::string& s) {
        size_t b = 0, e = s.size();
        while (b < e && std::isspace((unsigned char)s[b])) ++b;
        while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
        return s.substr(b, e - b);
    };

    size_t bssStart = out_.size(), bssEnd = out_.size();
    for (size_t i = 0; i < out_.size(); ++i) {
        std::string t = trimmed(out_[i].text);
        if (t == "__c8_bss_start:") bssStart = i;
        if (t == "__c8_bss_end:") {
            bssEnd = i;
            break;
        }
    }
    if (bssStart == out_.size() || bssEnd == out_.size()) return;

    // Coalescing renamed the BSS definitions too.  The first definition of a
    // representative now owns the storage; drop the later blocks whose label
    // was folded into it.
    std::unordered_set<std::string> seenTemp;
    std::vector<AsmLine> filtered;
    filtered.reserve(out_.size());
    size_t removedBytes = 0;
    bool removedAny = false;
    for (size_t i = 0; i < out_.size();) {
        if (i > bssStart && i < bssEnd) {
            std::string t = trimmed(out_[i].text);
            if (t.size() >= 2 && t.back() == ':') {
                std::string name = t.substr(0, t.size() - 1);
                if (name.rfind("__c8_t_", 0) == 0) {
                    if (seenTemp.count(name)) {
                        removedAny = true;
                        ++i;
                        while (i < bssEnd) {
                            std::string b = trimmed(out_[i].text);
                            if (b.size() >= 2 && b.back() == ':') break;
                            if (b.rfind("ds", 0) == 0) {
                                size_t p = 2;
                                while (p < b.size() &&
                                       !std::isdigit((unsigned char)b[p]))
                                    ++p;
                                unsigned long v = 0;
                                while (p < b.size() &&
                                       std::isdigit((unsigned char)b[p])) {
                                    v = v * 10 +
                                        (unsigned long)(b[p] - '0');
                                    ++p;
                                }
                                removedBytes += (size_t)v;
                            }
                            ++i;
                        }
                        continue;
                    }
                    seenTemp.insert(name);
                }
            }
        }
        filtered.push_back(out_[i]);
        ++i;
    }
    if (!removedAny || removedBytes == 0) return;
    out_.swap(filtered);

    // Keep the BSS clear loop matched to the now-smaller temporary area.
    bool inStart = false;
    for (size_t i = 0; i < out_.size(); ++i) {
        std::string t = trimmed(out_[i].text);
        if (t == "__c8_start:") {
            inStart = true;
            continue;
        }
        if (!inStart) continue;
        if (t.rfind("ld bc,", 0) == 0) {
            size_t p = 6;
            while (p < t.size() &&
                   !std::isdigit((unsigned char)t[p]))
                ++p;
            size_t q = p;
            unsigned long v = 0;
            while (q < t.size() && std::isdigit((unsigned char)t[q])) {
                v = v * 10 + (unsigned long)(t[q] - '0');
                ++q;
            }
            if (q > p && v > removedBytes) {
                out_[i].text =
                    "        ld bc, " +
                    std::to_string(v - (unsigned long)removedBytes);
                break;
            }
        }
        if (t.rfind("call ", 0) == 0 || t == "ret") break;
    }
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

void CodeGen::emitHeader() {
    raw("; generated by c8c");
    blank();
    raw("        DEVICE ZXSPECTRUM48");
    raw("        org " + num((int64_t)opts_.origin));
    blank();
}

size_t CodeGen::bssSize() const {
    size_t n = 2; // __c8_exit_sp
    for (const auto& o : sema_.objects()) {
        if (o->isBss && keepObject(o.get())) n += o->size;
    }
    for (const Temp& t : temps_) {
        if (keepLabel(t.label)) n += t.size;
    }
    n += 4; // runtime temporaries (mul/div)
    return n;
}

bool CodeGen::keepObject(const Object* o) const {
    return !opts_.dropUnused || keptLabels_.count(o->label) != 0;
}

bool CodeGen::keepLabel(const std::string& label) const {
    return !opts_.dropUnused || keptLabels_.count(label) != 0;
}

// -D: find the labels mentioned by the code that survived the function
// filtering, then follow relocations of initialised data so that objects
// referenced only from other data (addresses, string pointers) are kept too.
void CodeGen::computeKeptLabels(const std::vector<AsmLine>& code) {
    keptLabels_.clear();

    std::vector<std::string> candidates;
    for (const auto& o : sema_.objects()) candidates.push_back(o->label);
    for (const StringLit& s : sema_.strings()) candidates.push_back(s.label);
    for (const Temp& t : temps_) candidates.push_back(t.label);

    auto mentioned = [](const std::string& text, const std::string& label) {
        size_t pos = 0;
        while ((pos = text.find(label, pos)) != std::string::npos) {
            size_t end = pos + label.size();
            bool leftOk = pos == 0 ||
                !(std::isalnum((unsigned char)text[pos - 1]) ||
                  text[pos - 1] == '_');
            bool rightOk = end >= text.size() ||
                !(std::isalnum((unsigned char)text[end]) || text[end] == '_');
            if (leftOk && rightOk) return true;
            pos = end;
        }
        return false;
    };

    for (const AsmLine& line : code) {
        for (const std::string& lab : candidates) {
            if (mentioned(line.text, lab)) keptLabels_.insert(lab);
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& o : sema_.objects()) {
            if (o->isBss || !keptLabels_.count(o->label)) continue;
            for (const DataReloc& r : o->relocs) {
                if (keptLabels_.insert(r.label).second) changed = true;
            }
        }
    }
}

void CodeGen::emitEntry() {
    size_t size = bssSize();
    label("__c8_start");
    ins("; clear BSS");
    if (size == 0) {
        // Cannot happen: __c8_exit_sp always belongs to BSS.
    } else if (size == 1) {
        ins("xor a");
        ins("ld (__c8_bss_start), a");
    } else {
        ins("ld hl, __c8_bss_start");
        ins("ld de, __c8_bss_start + 1");
        ins("ld bc, " + num((int64_t)size - 1));
        ins("ld (hl), 0");
        ins("ldir");
    }
    ins("ld (__c8_exit_sp), sp");
    ins("ld sp, $FF00");
    // BASIC reserves the lower two screen lines as its own input area:
    // DF_SZ ($5C6B, 23659) is normally 2.  C8 programs may print on all 24
    // rows through RST $10, so disable the lower screen for the duration of
    // main and restore the original value before returning to BASIC.
    ins("ld a, ($5C6B)");
    ins("push af");
    ins("xor a");
    ins("ld ($5C6B), a");
    ins("call " + (sema_.mainSymbol() ? sema_.mainSymbol()->label
                                      : std::string("__c8_f_main")));
    ins("pop af");
    ins("ld ($5C6B), a");
    ins("ld sp, (__c8_exit_sp)");
    ins("ret");
    blank();
}

// ---------------------------------------------------------------------------
// Symbol/use counting
// ---------------------------------------------------------------------------
//
// Counts direct uses of symbols in expressions and statements.  emitFunction
// uses it to recognize a body that only returns its first parameter; the IR
// counted-copy/fill backends use the expression walker to check that locals
// are referenced only where the optimized lowering expects.

void CodeGen::collectSymbolInfoExpr(Expr* e,
                                    std::unordered_map<Symbol*, int>& counts,
                                    std::unordered_set<Symbol*>& taken) {
    if (!e) return;
    if (e->kind == ExprKind::Ident && e->sym) ++counts[e->sym];
    // "p++"/"p--" both reads and writes p, so it is worth caching it.
    if ((e->kind == ExprKind::PostInc || e->kind == ExprKind::PostDec) &&
        e->a && e->a->kind == ExprKind::Ident && e->a->sym) {
        ++counts[e->a->sym];
    }
    if (e->kind == ExprKind::Unary &&
        (e->op == Tok::PlusPlus || e->op == Tok::MinusMinus) && e->a &&
        e->a->kind == ExprKind::Ident && e->a->sym) {
        ++counts[e->a->sym];
    }
    if (e->kind == ExprKind::Unary && e->op == Tok::Amp && e->a &&
        e->a->kind == ExprKind::Ident && e->a->sym) {
        taken.insert(e->a->sym);
    }
    collectSymbolInfoExpr(e->a, counts, taken);
    collectSymbolInfoExpr(e->b, counts, taken);
    collectSymbolInfoExpr(e->c, counts, taken);
    for (Expr* arg : e->args) collectSymbolInfoExpr(arg, counts, taken);
}

void CodeGen::collectSymbolInfo(Stmt* s,
                                std::unordered_map<Symbol*, int>& counts,
                                std::unordered_set<Symbol*>& taken,
                                std::vector<Symbol*>& locals,
                                std::unordered_set<Symbol*>& seenLocals) {
    if (!s) return;
    switch (s->kind) {
        case StmtKind::Decl:
            for (Declarator* d : s->decls) {
                if (d->symbol && seenLocals.insert(d->symbol).second)
                    locals.push_back(d->symbol);
                collectSymbolInfoExpr(d->init, counts, taken);
            }
            break;
        case StmtKind::Expr:
            collectSymbolInfoExpr(s->expr, counts, taken);
            break;
        case StmtKind::Block:
            for (Stmt* st : s->stmts)
                collectSymbolInfo(st, counts, taken, locals, seenLocals);
            break;
        case StmtKind::If:
            collectSymbolInfoExpr(s->cond, counts, taken);
            collectSymbolInfo(s->then, counts, taken, locals, seenLocals);
            collectSymbolInfo(s->els, counts, taken, locals, seenLocals);
            break;
        case StmtKind::While:
            collectSymbolInfoExpr(s->cond, counts, taken);
            collectSymbolInfo(s->body, counts, taken, locals, seenLocals);
            break;
        case StmtKind::Do:
            collectSymbolInfo(s->body, counts, taken, locals, seenLocals);
            collectSymbolInfoExpr(s->cond, counts, taken);
            break;
        case StmtKind::For:
            collectSymbolInfo(s->init, counts, taken, locals, seenLocals);
            collectSymbolInfoExpr(s->cond, counts, taken);
            collectSymbolInfoExpr(s->step, counts, taken);
            collectSymbolInfo(s->body, counts, taken, locals, seenLocals);
            break;
        case StmtKind::Return:
            collectSymbolInfoExpr(s->expr, counts, taken);
            break;
        case StmtKind::Switch:
            collectSymbolInfoExpr(s->expr, counts, taken);
            collectSymbolInfo(s->body, counts, taken, locals, seenLocals);
            break;
        case StmtKind::Case:
        case StmtKind::Default:
            collectSymbolInfoExpr(s->expr, counts, taken);
            break;
        default:
            break;
    }
}


// ---------------------------------------------------------------------------
// Functions
// ---------------------------------------------------------------------------

static bool returnsOnlyParam(Stmt* body, Symbol* p) {
    if (!body) return false;
    Stmt* ret = nullptr;
    if (body->kind == StmtKind::Return) {
        ret = body;
    } else if (body->kind == StmtKind::Block && body->stmts.size() == 1 &&
               body->stmts[0]->kind == StmtKind::Return) {
        ret = body->stmts[0];
    }
    if (!ret || !ret->expr) return false;
    return ret->expr->kind == ExprKind::Ident && ret->expr->sym == p;
}

static bool stmtContainsKind(Stmt* s, StmtKind kind) {
    if (!s) return false;
    if (s->kind == kind) return true;
    if (stmtContainsKind(s->init, kind) ||
        stmtContainsKind(s->then, kind) ||
        stmtContainsKind(s->els, kind) ||
        stmtContainsKind(s->body, kind))
        return true;
    for (Stmt* child : s->stmts)
        if (stmtContainsKind(child, kind)) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Conservative side-effect analysis used by the IR backends.
// ---------------------------------------------------------------------------

static bool exprHasSideEffect(Expr* e) {
    if (!e) return false;
    switch (e->kind) {
        case ExprKind::Call:
        case ExprKind::Assign:
        case ExprKind::PostInc:
        case ExprKind::PostDec:
            return true;
        case ExprKind::Unary:
            if (e->op == Tok::PlusPlus || e->op == Tok::MinusMinus)
                return true;
            return exprHasSideEffect(e->a);
        case ExprKind::Binary:
            return exprHasSideEffect(e->a) || exprHasSideEffect(e->b);
        case ExprKind::Cast:
        case ExprKind::Member:
            return exprHasSideEffect(e->a);
        case ExprKind::Index:
            return exprHasSideEffect(e->a) || exprHasSideEffect(e->b);
        case ExprKind::Cond:
            return exprHasSideEffect(e->a) || exprHasSideEffect(e->b) ||
                   exprHasSideEffect(e->c);
        case ExprKind::SizeofExpr:
            return false;
        default:
            return false;
    }
}

static Expr* unwrapCast(Expr* e) {
    while (e && e->kind == ExprKind::Cast && e->a) e = e->a;
    return e;
}

static bool isZeroConstantExpr(Expr* e) {
    e = unwrapCast(e);
    return e && e->isConst && !e->isAddrConst && e->constVal == 0;
}


void CodeGen::emitFunction(TopDecl* td, Declarator* d) {
    Symbol* fn = d->symbol;
    if (!fn) return;

    currentFunc_ = fn->name;
    tempCounter_ = 0;
    returnParamOnly_ = false;
    usesIX_ = false;

    // The first parameter always arrives in A (1 byte) or HL (2 bytes); any
    // remaining parameters use their slots.  Detect a body that only returns
    // the first parameter so the IR backend can use its compact ReturnParamA/HL
    // path.
    if (!fn->params.empty()) {
        Symbol* p = fn->params[0];
        Type* pt = p->type;
        if (pt && (pt->size() == 1 || pt->size() == 2)) {
            std::unordered_map<Symbol*, int> counts;
            std::unordered_set<Symbol*> taken;
            std::vector<Symbol*> locals;
            std::unordered_set<Symbol*> seen;
            collectSymbolInfo(td->body, counts, taken, locals, seen);
            bool used = (counts.count(p) && counts[p] > 0) ||
                        p->addressTaken;
            bool retOnly = returnsOnlyParam(td->body, p) && fn->sig &&
                           fn->sig->ret && !fn->sig->ret->isVoid() &&
                           fn->sig->ret->size() == pt->size();
            if (used && retOnly) {
                returnParamOnly_ = true;
            }
        }
    }
    asmSymbols_.clear();
    for (const auto& kv : sema_.globals()) asmSymbols_[kv.first] = kv.second;
    for (Symbol* p : fn->params) asmSymbols_[p->name] = p;
    for (ParamAst& p : d->params) {
        if (p.symbol) asmSymbols_[p.name] = p.symbol;
    }
    collectAsmSymbols(td->body, asmSymbols_);

    blank();
    raw("; ---------------------------------------------------------------");
    raw("; " + fn->name);
    raw("; ---------------------------------------------------------------");
    label(fn->label);
    size_t fnStart = out_.size();

    if (fn->isNaked) {
        // Naked asm function: emit only the function label and the literal
        // asm body.  No prologue, epilogue, callee-save wrapper, register
        // cache accesses or compiler-generated RET.
        Stmt* body = td->body;
        if (body && body->kind == StmtKind::Asm) {
            for (const std::string& line : body->asmLines)
                raw(asmSubstitute(line));
        }
        return;
    }

    if (tryEmitCountedCopyFunction(td, fn)) {
        ins("ret");
    } else if (tryEmitCountedFillFunction(td, fn)) {
        ins("ret");
    } else if (tryEmitByteFunction(td, fn)) {
        // Return8 instructions already emit their own RET.
    } else if (tryEmitWordFunction(td, fn)) {
        // Return16 instructions already emit their own RET.
    } else {
        diag_.error(fn->loc,
                    "internal error: function '" + fn->name +
                        "' was not lowered by the IR backend");
    }

    size_t fnEnd = out_.size();
    if (opts_.optimize && !fn->hasAsm) {
        // Optimize the body before choosing the callee-save wrapper.  This
        // lets dead register writes and save/reload pairs disappear before
        // deciding whether DE/BC must be saved.  Tail calls and jp->jr
        // shortening are deferred until after the wrapper has been inserted.
        std::vector<AsmLine> body(out_.begin() + fnStart,
                                  out_.begin() + fnEnd);
        OptimizeStats tmpStats;
        body = optimizeAssembly(std::move(body), tmpStats, {}, {}, true);
        out_.erase(out_.begin() + fnStart, out_.begin() + fnEnd);
        out_.insert(out_.begin() + fnStart, body.begin(), body.end());
        fnEnd = fnStart + body.size();
        foldStackTemporaries(out_, fnStart, fnEnd, fn->name != "main");
    }
    auto trimmed = [](const std::string& s) {
        size_t b = 0, e = s.size();
        while (b < e && std::isspace((unsigned char)s[b])) ++b;
        while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
        return s.substr(b, e - b);
    };
    auto lower = [](std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    auto writeMask = [&](std::string t) {
        t = lower(trimmed(t));
        auto starts = [&](const char* p) { return t.rfind(p, 0) == 0; };
        int m = 0;
        if (starts("ld b,") || starts("ld c,") || starts("ld bc,") ||
            starts("inc b") || starts("inc c") || starts("inc bc") ||
            starts("dec b") || starts("dec c") || starts("dec bc") ||
            starts("pop bc") || starts("djnz") || starts("in b") ||
            starts("in c") || starts("cpir") || starts("cpdr") ||
            starts("inir") || starts("otir") || starts("ini") ||
            starts("ind"))
            m |= 1;
        if (starts("ld d,") || starts("ld e,") || starts("ld de,") ||
            starts("inc d") || starts("inc e") || starts("inc de") ||
            starts("dec d") || starts("dec e") || starts("dec de") ||
            starts("pop de") || starts("in d") || starts("in e") ||
            starts("ex de"))
            m |= 2;
        const char* shifts[] = {"sla ", "srl ", "sra ", "sll ",
                                "rl ",  "rr ",  "rlc ", "rrc "};
        for (const char* sh : shifts) {
            if (!starts(sh)) continue;
            char r = t[std::string(sh).size()];
            if (r == 'b' || r == 'c') m |= 1;
            if (r == 'd' || r == 'e') m |= 2;
        }
        if (starts("exx") || starts("rst") || starts("ldi") ||
            starts("ldd"))
            m |= 3;
        if (starts("call ")) {
            std::string op = lower(trimmed(t.substr(5)));
            // User functions preserve BC/DE by this convention; runtime
            // helpers and unknown targets may clobber them.  main is the
            // entry point and is not wrapped.
            if (op.rfind("__c8_f_", 0) != 0 || op == "__c8_f_main")
                m |= 3;
        }
        return m;
    };
    auto isRetLine = [&](const AsmLine& l) {
        std::string t = lower(trimmed(l.text));
        if (t.empty() || t[0] == ';') return false;
        return t == "ret" || t.rfind("ret ", 0) == 0;
    };

    int saveMask = 0;
    bool saveA = false;
    bool saveHL = false;
    bool contractIX = false;
    if (fn->name != "main") {
        Type* ret = fn->sig ? fn->sig->ret : nullptr;
        bool retA = ret && ret->size() == 1;
        bool retHL = ret && ret->size() == 2;

        auto startsWith = [](const std::string& s, const char* p) {
            return s.rfind(p, 0) == 0;
        };
        std::unordered_map<std::string, int> retSizes;
        for (const auto& kv : sema_.globals()) {
            Symbol* s = kv.second;
            if (s && s->kind == SymKind::Func && s->sig && s->sig->ret &&
                !s->label.empty())
                retSizes[s->label] = (int)s->sig->ret->size();
        }
        auto callRetSize = [&](const std::string& t, int& size) {
            if (!startsWith(t, "call ")) return false;
            std::string op = lower(trimmed(t.substr(5)));
            auto it = retSizes.find(op);
            if (it == retSizes.end()) return false;
            size = it->second;
            return true;
        };
        auto writesA = [&](std::string t) {
            t = lower(trimmed(t));
            int rs = -1;
            if (startsWith(t, "call ")) {
                if (callRetSize(t, rs)) return rs == 1;
                return true;
            }
            if (startsWith(t, "rst ")) return true;
            if (startsWith(t, "ld a,") || startsWith(t, "in a") ||
                startsWith(t, "pop af") || startsWith(t, "xor a") ||
                startsWith(t, "add a,") || startsWith(t, "adc a,") ||
                startsWith(t, "sub ") || startsWith(t, "sbc a,") ||
                startsWith(t, "and ") || startsWith(t, "or ") ||
                startsWith(t, "cp ") || startsWith(t, "inc a") ||
                startsWith(t, "dec a") || startsWith(t, "neg") ||
                startsWith(t, "cpl") || startsWith(t, "ex af") ||
                startsWith(t, "rl a") || startsWith(t, "rr a") ||
                startsWith(t, "rlc a") || startsWith(t, "rrc a") ||
                startsWith(t, "sla a") || startsWith(t, "sra a") ||
                startsWith(t, "srl a"))
                return true;
            return false;
        };
        auto writesHL = [&](std::string t) {
            t = lower(trimmed(t));
            int rs = -1;
            if (startsWith(t, "call ")) {
                if (callRetSize(t, rs)) return rs == 2;
                return true;
            }
            if (startsWith(t, "rst ")) return true;
            if (startsWith(t, "ld hl,") || startsWith(t, "ld h,") ||
                startsWith(t, "ld l,") || startsWith(t, "pop hl") ||
                startsWith(t, "inc hl") || startsWith(t, "dec hl") ||
                startsWith(t, "inc h") || startsWith(t, "inc l") ||
                startsWith(t, "dec h") || startsWith(t, "dec l") ||
                startsWith(t, "add hl,") || startsWith(t, "adc hl,") ||
                startsWith(t, "sbc hl,") || startsWith(t, "ex de,hl") ||
                startsWith(t, "ex (sp),hl") || startsWith(t, "exx") ||
                startsWith(t, "ldi") || startsWith(t, "ldd"))
                return true;
            const char* shifts[] = {"sla ", "srl ", "sra ", "sll ",
                                    "rl ",  "rr ",  "rlc ", "rrc "};
            for (const char* sh : shifts) {
                if (!startsWith(t, sh)) continue;
                char r = t[std::string(sh).size()];
                if (r == 'h' || r == 'l') return true;
            }
            if (startsWith(t, "set ") || startsWith(t, "res ")) {
                size_t comma = t.find(',');
                if (comma != std::string::npos) {
                    std::string reg = trimmed(t.substr(comma + 1));
                    if (reg == "h" || reg == "l") return true;
                }
            }
            return false;
        };
        bool bodyA = false;
        bool bodyHL = false;
        int analyzedSaveMask = 0;
        for (size_t i = fnStart; i < fnEnd; ++i) {
            if (out_[i].asmContract) {
                // Explicit contract: trust the declared register set instead
                // of the conservative text scanner.  The generated operand
                // moves around the block are analysed normally above/below.
                uint32_t def = out_[i].asmDef;
                if (def & (1u << (int)ir::Reg::A)) bodyA = true;
                if (def & ((1u << (int)ir::Reg::H) |
                           (1u << (int)ir::Reg::L) |
                           (1u << (int)ir::Reg::HL)))
                    bodyHL = true;
                if (def & ((1u << (int)ir::Reg::B) |
                           (1u << (int)ir::Reg::C) |
                           (1u << (int)ir::Reg::BC)))
                    analyzedSaveMask |= 1;
                if (def & ((1u << (int)ir::Reg::D) |
                           (1u << (int)ir::Reg::E) |
                           (1u << (int)ir::Reg::DE)))
                    analyzedSaveMask |= 2;
                if (def & (1u << (int)ir::Reg::IX))
                    contractIX = true;
                continue;
            }
            if (out_[i].instruction) {
                if (writesA(out_[i].text)) bodyA = true;
                if (writesHL(out_[i].text)) bodyHL = true;
                analyzedSaveMask |= writeMask(out_[i].text);
                continue;
            }
            if (!fn->hasAsm) continue;
            std::string t = trimmed(out_[i].text);
            bool isLabel = !t.empty() && t.back() == ':' &&
                           t.find_first_of(" \t") == std::string::npos;
            if (t.empty() || t[0] == ';' || isLabel)
                continue;
            uint32_t use = 0;
            uint32_t def = 0;
            if (!instructionRegisterEffects(t, use, def)) {
                // Inline assembly is opaque: an unknown instruction, ROM
                // call or directive may touch any register.
                bodyA = true;
                bodyHL = true;
                analyzedSaveMask = 3;
                break;
            }
            if (def & 0x01u) bodyA = true;
            if (def & ((1u << 5) | (1u << 6))) bodyHL = true;
            if (def & ((1u << 1) | (1u << 2))) analyzedSaveMask |= 1;
            if (def & ((1u << 3) | (1u << 4))) analyzedSaveMask |= 2;
        }
        saveA = !retA && bodyA;
        saveHL = !retHL && bodyHL;
        if (fn->name != "main") saveMask = analyzedSaveMask;
    }
    bool saveBC = (saveMask & 1) != 0;
    bool saveDE = (saveMask & 2) != 0;
    bool saveIX = usesIX_ || contractIX;
    std::vector<std::string> pushes, pops;
    if (saveA) { pushes.push_back("        push af"); pops.push_back("        pop af"); }
    if (saveHL) { pushes.push_back("        push hl"); pops.push_back("        pop hl"); }
    if (saveDE) { pushes.push_back("        push de"); pops.push_back("        pop de"); }
    if (saveBC) { pushes.push_back("        push bc"); pops.push_back("        pop bc"); }
    if (saveIX) { pushes.push_back("        push ix"); pops.push_back("        pop ix"); }
    std::reverse(pops.begin(), pops.end());
    if (!pushes.empty()) {
        for (size_t k = 0; k < pushes.size(); ++k)
            out_.insert(out_.begin() + fnStart + k, {pushes[k], true});
        int saves = (int)pushes.size();
        fnEnd += saves;
        size_t scanFrom = fnStart + saves;
        for (size_t i = scanFrom; i < fnEnd;) {
            if (!isRetLine(out_[i])) { ++i; continue; }
            size_t at = i;
            for (const std::string& p : pops) {
                out_.insert(out_.begin() + at, {p, true});
                ++at;
            }
            i += saves + 1;
            fnEnd += saves;
        }
    }



}

void CodeGen::collectAsmSymbols(Stmt* s,
                                std::unordered_map<std::string, Symbol*>& out) {
    if (!s) return;
    switch (s->kind) {
        case StmtKind::Decl:
            for (Declarator* d : s->decls) {
                if (d->symbol && !d->name.empty()) out[d->name] = d->symbol;
            }
            break;
        case StmtKind::Block:
            for (Stmt* st : s->stmts) collectAsmSymbols(st, out);
            break;
        case StmtKind::If:
            collectAsmSymbols(s->then, out);
            collectAsmSymbols(s->els, out);
            break;
        case StmtKind::While:
        case StmtKind::Do:
        case StmtKind::Switch:
            collectAsmSymbols(s->body, out);
            break;
        case StmtKind::For:
            collectAsmSymbols(s->init, out);
            collectAsmSymbols(s->body, out);
            break;
        default:
            break;
    }
}

// Recognise the common fixed-length byte-copy loop:
//
//   for (i = 0; i < N; i++) {
//       *dst = *src;
//       dst++;
//       src++;
//   }
//
// The matcher is independent of register placement; the IR callers decide
// how the pointers and counter are materialized.
bool CodeGen::matchCountedLoopHeader(Stmt* loop, Symbol*& counter,
                                     int64_t& count,
                                     std::vector<Stmt*>& bodyStmts,
                                     bool allowWide) const {
    if (!loop || loop->kind != StmtKind::For) return false;
    auto unwrap = [](Expr* e) {
        while (e && e->kind == ExprKind::Cast && e->a) e = e->a;
        return e;
    };
    auto identSym = [&](Expr* e) -> Symbol* {
        e = unwrap(e);
        return (e && e->kind == ExprKind::Ident) ? e->sym : nullptr;
    };

    Stmt* init = loop->init;
    if (!init || init->kind != StmtKind::Expr || !init->expr) return false;
    Expr* ie = init->expr;
    if (ie->kind != ExprKind::Assign || ie->op != Tok::Assign) return false;
    counter = identSym(ie->a);
    Expr* start = unwrap(ie->b);
    if (!counter || !start || !start->isConst || start->isAddrConst ||
        start->constVal != 0) {
        return false;
    }
    int counterWidth = counter->type ? (int)counter->type->size() : 0;
    if (!counter->type ||
        (counterWidth != 1 && !(allowWide && counterWidth == 2)) ||
        counter->type->isSigned || counter->isVolatile ||
        counter->addressTaken || counter->kind != SymKind::Local ||
        counter->label.empty()) {
        return false;
    }

    Expr* cond = loop->cond;
    if (!cond || cond->kind != ExprKind::Binary || cond->op != Tok::Lt ||
        identSym(cond->a) != counter) {
        return false;
    }
    Expr* limit = unwrap(cond->b);
    int64_t maxCount =
        allowWide && counterWidth == 2 ? 65535 : 255;
    if (!limit || !limit->isConst || limit->isAddrConst ||
        limit->constVal <= 0 || limit->constVal > maxCount) {
        return false;
    }

    Expr* step = loop->step;
    if (!step) return false;
    Symbol* stepSym = nullptr;
    if (step->kind == ExprKind::PostInc) stepSym = identSym(step->a);
    else if (step->kind == ExprKind::Unary && step->op == Tok::PlusPlus)
        stepSym = identSym(step->a);
    if (stepSym != counter) return false;

    Stmt* body = loop->body;
    if (!body) return false;
    if (body->kind == StmtKind::Block) bodyStmts = body->stmts;
    else bodyStmts.push_back(body);
    count = limit->constVal;
    return true;
}

bool CodeGen::matchCountedCopyLoop(Stmt* loop, CountedCopyLoop& out) const {
    if (!loop) return false;
    auto unwrap = [](Expr* e) {
        while (e && e->kind == ExprKind::Cast && e->a) e = e->a;
        return e;
    };
    auto identSym = [&](Expr* e) -> Symbol* {
        e = unwrap(e);
        return (e && e->kind == ExprKind::Ident) ? e->sym : nullptr;
    };
    auto incSym = [&](Stmt* st) -> Symbol* {
        if (!st || st->kind != StmtKind::Expr || !st->expr) return nullptr;
        Expr* e = st->expr;
        Expr* lv = nullptr;
        if (e->kind == ExprKind::PostInc) lv = e->a;
        else if (e->kind == ExprKind::Unary && e->op == Tok::PlusPlus)
            lv = e->a;
        else return nullptr;
        return identSym(lv);
    };

    Symbol* counter = nullptr;
    int64_t countValue = 0;
    std::vector<Stmt*> stmts;
    if (!matchCountedLoopHeader(loop, counter, countValue, stmts))
        return false;
    if (stmts.size() != 3) return false;

    if (!stmts[0] || stmts[0]->kind != StmtKind::Expr || !stmts[0]->expr)
        return false;
    Expr* copy = stmts[0]->expr;
    if (copy->kind != ExprKind::Assign || copy->op != Tok::Assign) return false;
    Expr* lhs = unwrap(copy->a);
    Expr* rhs = unwrap(copy->b);
    if (!lhs || !rhs || lhs->kind != ExprKind::Unary ||
        lhs->op != Tok::Star || rhs->kind != ExprKind::Unary ||
        rhs->op != Tok::Star) {
        return false;
    }
    Symbol* dstSym = identSym(lhs->a);
    Symbol* srcSym = identSym(rhs->a);
    if (!dstSym || !srcSym || dstSym == srcSym) return false;
    if (!dstSym->type || !dstSym->type->isPtr() || !dstSym->type->base ||
        dstSym->type->base->size() != 1 ||
        !srcSym->type || !srcSym->type->isPtr() || !srcSym->type->base ||
        srcSym->type->base->size() != 1) {
        return false;
    }
    Type* lt = naturalType(lhs);
    Type* rt = naturalType(rhs);
    if (!lt || !rt || lt->size() != 1 || rt->size() != 1) return false;

    Symbol* inc1 = incSym(stmts[1]);
    Symbol* inc2 = incSym(stmts[2]);
    if (!((inc1 == dstSym && inc2 == srcSym) ||
          (inc1 == srcSym && inc2 == dstSym))) {
        return false;
    }

    if ((dstSym->kind != SymKind::Local &&
         dstSym->kind != SymKind::Param) ||
        (srcSym->kind != SymKind::Local &&
         srcSym->kind != SymKind::Param)) {
        return false;
    }
    if (dstSym->isVolatile || srcSym->isVolatile ||
        dstSym->addressTaken || srcSym->addressTaken) {
        return false;
    }
    if (dstSym->label.empty() || srcSym->label.empty()) return false;

    out.dst = dstSym;
    out.src = srcSym;
    out.counter = counter;
    out.count = countValue;
    return true;
}

// Emit the first IR backend subset.  The allocator has already assigned
// physical registers; this method only validates that the selected
// instruction templates are representable and expands them.
bool CodeGen::emitIRFunction(const ir::Function& function,
                             const std::vector<ir::Reg>& assignment) {
    if (assignment.size() != function.vregs.size()) return false;
    for (ir::Reg r : assignment) {
        if (r == ir::Reg::None || r == ir::Reg::IY) return false;
    }
    auto pairName = [&](ir::Reg r, std::string& name) {
        if (r == ir::Reg::BC) name = "bc";
        else if (r == ir::Reg::DE) name = "de";
        else if (r == ir::Reg::HL) name = "hl";
        else if (r == ir::Reg::IX) name = "ix";
        else return false;
        return true;
    };
    auto pairBytes = [&](ir::Reg r, std::string& hi, std::string& lo) {
        if (r == ir::Reg::BC) {
            hi = "b";
            lo = "c";
        } else if (r == ir::Reg::DE) {
            hi = "d";
            lo = "e";
        } else if (r == ir::Reg::HL) {
            hi = "h";
            lo = "l";
        } else {
            return false;
        }
        return true;
    };
    auto byteReg = [&](ir::Reg r) {
        return r == ir::Reg::A || r == ir::Reg::B || r == ir::Reg::C ||
               r == ir::Reg::D || r == ir::Reg::E || r == ir::Reg::H ||
               r == ir::Reg::L;
    };
    auto byteNoA = [&](ir::Reg r) {
        return byteReg(r) && r != ir::Reg::A;
    };
    auto pairNoHL = [&](ir::Reg r) {
        return r == ir::Reg::BC || r == ir::Reg::DE ||
               r == ir::Reg::IX;
    };

    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            if (in.op != ir::Op::Jump && in.op != ir::Op::Call &&
                in.op != ir::Op::ReturnVoid && in.op != ir::Op::CopyBlock &&
                in.op != ir::Op::ReturnParamA &&
                in.op != ir::Op::ReturnParamHL &&
                in.op != ir::Op::AsmBlock &&
                in.op != ir::Op::In8 &&
                in.op != ir::Op::Out8 &&
                in.op != ir::Op::Di &&
                in.op != ir::Op::Ei &&
                in.op != ir::Op::Halt &&
                in.op != ir::Op::Store8OperandImm &&
                in.op != ir::Op::Store16OperandImm &&
                in.op != ir::Op::SetArgAImm &&
                in.op != ir::Op::SetArgHLImm &&
                in.op != ir::Op::Return8Imm &&
                in.op != ir::Op::Return16Imm &&
                in.defs.empty() && in.uses.empty())
                return false;
            switch (in.op) {
                case ir::Op::Init16FromHL: {
                    if (in.defs.size() != 1) return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.defs[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Init16Operand: {
                    if (in.defs.size() != 1 || in.operand.empty()) return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.defs[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Init16Const: {
                    if (in.defs.size() != 1) return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.defs[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Init8FromParamA: {
                    if (in.defs.size() != 1 ||
                        !byteReg(assignment[(size_t)in.defs[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Init8Operand: {
                    if (in.defs.size() != 1 || in.operand.empty() ||
                        !byteReg(assignment[(size_t)in.defs[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Init8Const: {
                    if (in.defs.size() != 1 ||
                        !byteReg(assignment[(size_t)in.defs[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Load8: {
                    if (in.uses.size() != 1 || in.defs.size() != 1 ||
                        assignment[(size_t)in.defs[0]] != ir::Reg::A) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Store8: {
                    if (in.uses.size() != 2 ||
                        assignment[(size_t)in.uses[1]] != ir::Reg::A) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Load8Ptr: {
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.defs[0]])) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Store8Ptr: {
                    if (in.uses.size() != 2 ||
                        !byteReg(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Load8PtrPostInc: {
                    if (in.defs.size() != 2 || in.uses.size() != 1 ||
                        (in.imm != 1 && in.imm != -1) ||
                        in.defs[1] != in.uses[0] ||
                        !byteReg(assignment[(size_t)in.defs[0]])) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Store8PtrPostInc: {
                    if (in.defs.size() != 1 || in.uses.size() != 2 ||
                        (in.imm != 1 && in.imm != -1) ||
                        in.defs[0] != in.uses[0] ||
                        !byteReg(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Load16PtrPostInc: {
                    if (in.defs.size() != 2 || in.uses.size() != 1 ||
                        in.imm != 2 || in.defs[1] != in.uses[0])
                        return false;
                    std::string hi, lo, name;
                    if (!pairBytes(assignment[(size_t)in.defs[0]], hi, lo))
                        return false;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    if (assignment[(size_t)in.defs[0]] ==
                        assignment[(size_t)in.uses[0]])
                        return false;
                    break;
                }
                case ir::Op::Store16PtrPostInc: {
                    if (in.defs.size() != 1 || in.uses.size() != 2 ||
                        in.imm != 2 || in.defs[0] != in.uses[0])
                        return false;
                    std::string hi, lo, name;
                    if (!pairBytes(assignment[(size_t)in.uses[1]], hi, lo))
                        return false;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    if (assignment[(size_t)in.uses[0]] ==
                        assignment[(size_t)in.uses[1]])
                        return false;
                    break;
                }
                case ir::Op::Load16Ptr: {
                    std::string name;
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        !pairName(assignment[(size_t)in.defs[0]], name) ||
                        !pairName(assignment[(size_t)in.uses[0]], name)) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Store16Ptr: {
                    std::string name;
                    if (in.uses.size() != 2 ||
                        !pairName(assignment[(size_t)in.uses[0]], name) ||
                        !pairNoHL(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::CopyBlock: {
                    if (!in.defs.empty() || !in.uses.empty() ||
                        in.operand.empty() || in.operand2.empty() ||
                        in.imm <= 0) {
                        return false;
                    }
                    break;
                }
                case ir::Op::CopyBlockAddr: {
                    if (!in.defs.empty() || in.uses.size() != 2 ||
                        in.imm <= 0) {
                        return false;
                    }
                    for (int v : in.uses) {
                        if (v < 0 ||
                            v >= (int)function.vregs.size() ||
                            function.vregs[(size_t)v].width != 2) {
                            return false;
                        }
                        if (!pairNoHL(assignment[(size_t)v]))
                            return false;
                    }
                    break;
                }
                case ir::Op::FillBlockZero: {
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        in.imm < 2)
                        return false;
                    for (int v : in.defs) {
                        if (v < 0 ||
                            v >= (int)function.vregs.size() ||
                            function.vregs[(size_t)v].width != 2)
                            return false;
                        std::string name;
                        if (!pairName(assignment[(size_t)v], name))
                            return false;
                    }
                    for (int v : in.uses) {
                        if (v < 0 ||
                            v >= (int)function.vregs.size() ||
                            function.vregs[(size_t)v].width != 2)
                            return false;
                        std::string name;
                        if (!pairName(assignment[(size_t)v], name))
                            return false;
                    }
                    break;
                }
                case ir::Op::And8PtrPostInc:
                case ir::Op::Or8PtrPostInc:
                case ir::Op::Xor8PtrPostInc: {
                    if (in.uses.size() != 2 || in.defs.size() != 2)
                        return false;
                    int acc = in.uses[0], ptr = in.uses[1];
                    if (acc != in.defs[0] || ptr != in.defs[1] ||
                        acc < 0 || ptr < 0 ||
                        acc >= (int)function.vregs.size() ||
                        ptr >= (int)function.vregs.size() ||
                        function.vregs[(size_t)acc].width != 1 ||
                        function.vregs[(size_t)ptr].width != 2 ||
                        assignment[(size_t)acc] != ir::Reg::A ||
                        assignment[(size_t)ptr] != ir::Reg::HL)
                        return false;
                    break;
                }
                case ir::Op::And8Ptr:
                case ir::Op::Or8Ptr:
                case ir::Op::Xor8Ptr: {
                    if (in.uses.size() != 2 || in.defs.size() != 1)
                        return false;
                    int acc = in.uses[0], ptr = in.uses[1];
                    if (acc != in.defs[0] || acc < 0 || ptr < 0 ||
                        acc >= (int)function.vregs.size() ||
                        ptr >= (int)function.vregs.size() ||
                        function.vregs[(size_t)acc].width != 1 ||
                        function.vregs[(size_t)ptr].width != 2 ||
                        assignment[(size_t)acc] != ir::Reg::A ||
                        assignment[(size_t)ptr] != ir::Reg::HL)
                        return false;
                    break;
                }
                case ir::Op::AddPairByReg8: {
                    if (in.uses.size() != 2 || in.defs.size() != 1)
                        return false;
                    int ptr = in.uses[0], delta = in.uses[1];
                    if (ptr != in.defs[0] || ptr < 0 || delta < 0 ||
                        ptr >= (int)function.vregs.size() ||
                        delta >= (int)function.vregs.size() ||
                        function.vregs[(size_t)ptr].width != 2 ||
                        function.vregs[(size_t)delta].width != 1)
                        return false;
                    ir::Reg pr = assignment[(size_t)ptr];
                    ir::Reg dr = assignment[(size_t)delta];
                    if (pr != ir::Reg::BC && pr != ir::Reg::DE &&
                        pr != ir::Reg::HL)
                        return false;
                    if (dr != ir::Reg::B && dr != ir::Reg::C &&
                        dr != ir::Reg::D && dr != ir::Reg::E)
                        return false;
                    if ((pr == ir::Reg::BC &&
                         (dr == ir::Reg::B || dr == ir::Reg::C)) ||
                        (pr == ir::Reg::DE &&
                         (dr == ir::Reg::D || dr == ir::Reg::E)))
                        return false;
                    break;
                }
                case ir::Op::In8: {
                    if (in.uses.size() != 1 || in.defs.size() != 1)
                        return false;
                    int u = in.uses[0], d = in.defs[0];
                    if (u < 0 || d < 0 ||
                        u >= (int)function.vregs.size() ||
                        d >= (int)function.vregs.size() ||
                        function.vregs[(size_t)u].width != 2 ||
                        function.vregs[(size_t)d].width != 1 ||
                        assignment[(size_t)u] != ir::Reg::BC ||
                        assignment[(size_t)d] != ir::Reg::A)
                        return false;
                    break;
                }
                case ir::Op::Out8: {
                    if (!in.defs.empty() || in.uses.size() != 2)
                        return false;
                    int p = in.uses[0], v = in.uses[1];
                    if (p < 0 || v < 0 ||
                        p >= (int)function.vregs.size() ||
                        v >= (int)function.vregs.size() ||
                        function.vregs[(size_t)p].width != 2 ||
                        function.vregs[(size_t)v].width != 1 ||
                        assignment[(size_t)p] != ir::Reg::BC ||
                        assignment[(size_t)v] != ir::Reg::A)
                        return false;
                    break;
                }
                case ir::Op::Di:
                case ir::Op::Ei:
                case ir::Op::Halt:
                    if (!in.uses.empty() || !in.defs.empty() ||
                        !in.forced.empty())
                        return false;
                    break;
                case ir::Op::AsmBlock: {
                    if (in.asmFullClobber &&
                        (!in.defs.empty() || !in.uses.empty()))
                        return false;
                    for (int v : in.defs)
                        if (v < 0 || v >=
                                         (int)function.vregs.size())
                            return false;
                    for (int v : in.uses)
                        if (v < 0 || v >=
                                         (int)function.vregs.size())
                            return false;
                    break;
                }
                case ir::Op::Store8Operand: {
                    if (in.uses.size() != 1 || in.operand.empty() ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Store16Operand: {
                    if (in.uses.size() != 1 || in.operand.empty()) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Call: {
                    if (!in.defs.empty() || !in.uses.empty() ||
                        in.operand.empty()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Store8OperandImm:
                case ir::Op::Store16OperandImm: {
                    if (!in.uses.empty() || !in.defs.empty() ||
                        in.operand.empty()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::CallIndirectBC: {
                    if (!in.defs.empty() || in.uses.size() != 1)
                        return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::SetArgA: {
                    if (in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::SetArgHL: {
                    if (in.uses.size() != 1) return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Capture8Return: {
                    if (in.defs.size() != 1 ||
                        !byteReg(assignment[(size_t)in.defs[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::SetArgAImm:
                case ir::Op::SetArgHLImm: {
                    if (!in.uses.empty() || !in.defs.empty())
                        return false;
                    break;
                }
                case ir::Op::Capture16Return: {
                    if (in.defs.size() != 1) return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.defs[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Inc16: {
                    if (in.uses.size() != 1 || in.defs.size() != 1) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name) ||
                        !pairName(assignment[(size_t)in.defs[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Dec16: {
                    if (in.uses.size() != 1 || in.defs.size() != 1) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name) ||
                        !pairName(assignment[(size_t)in.defs[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Inc8:
                case ir::Op::Dec8: {
                    if (in.uses.size() != 1 || in.defs.size() != 1 ||
                        !byteReg(assignment[(size_t)in.uses[0]]) ||
                        !byteReg(assignment[(size_t)in.defs[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::IncDecBranch8: {
                    if (in.uses.size() != 1 || in.defs.size() != 1 ||
                        in.uses[0] != in.defs[0] ||
                        (in.imm != 1 && in.imm != -1) ||
                        !byteReg(assignment[(size_t)in.uses[0]]) ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size() ||
                        in.altBlock < 0 ||
                        in.altBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::PushBC: {
                    if (in.uses.size() != 2 || !in.defs.empty() ||
                        assignment[(size_t)in.uses[0]] != ir::Reg::B ||
                        assignment[(size_t)in.uses[1]] != ir::Reg::C)
                        return false;
                    break;
                }
                case ir::Op::PopBCDjnz: {
                    if (in.uses.size() != 0 || in.defs.size() != 2 ||
                        assignment[(size_t)in.defs[0]] != ir::Reg::B ||
                        assignment[(size_t)in.defs[1]] != ir::Reg::C ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size())
                        return false;
                    break;
                }
                case ir::Op::Djnz: {
                    if (in.uses.size() != 1 ||
                        assignment[(size_t)in.uses[0]] != ir::Reg::B ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Move8: {
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.defs[0]]) ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Add8:
                case ir::Op::Sub8:
                case ir::Op::And8:
                case ir::Op::Or8:
                case ir::Op::Xor8: {
                    if (in.defs.size() != 1 || in.uses.size() != 2 ||
                        !byteReg(assignment[(size_t)in.defs[0]]) ||
                        !byteReg(assignment[(size_t)in.uses[0]]) ||
                        !byteNoA(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Add8Imm:
                case ir::Op::Sub8Imm:
                case ir::Op::And8Imm:
                case ir::Op::Or8Imm:
                case ir::Op::Xor8Imm: {
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.defs[0]]) ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Shl8:
                case ir::Op::Shr8:
                case ir::Op::Sar8: {
                    if (in.defs.size() != 1 ||
                        (in.uses.size() != 1 && in.uses.size() != 2) ||
                        !byteReg(assignment[(size_t)in.defs[0]]) ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    if (in.uses.size() == 2 &&
                        !byteNoA(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Mul8:
                case ir::Op::DivU8:
                case ir::Op::DivS8:
                case ir::Op::ModU8:
                case ir::Op::ModS8: {
                    if (in.defs.size() != 1 || in.uses.size() != 2 ||
                        !byteReg(assignment[(size_t)in.defs[0]]) ||
                        !byteReg(assignment[(size_t)in.uses[0]]) ||
                        !byteNoA(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Neg8:
                case ir::Op::Not8: {
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.defs[0]]) ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Return8: {
                    if (in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Return8Imm: {
                    if (!in.uses.empty() || !in.defs.empty())
                        return false;
                    break;
                }
                case ir::Op::ReturnVoid: {
                    if (!in.uses.empty() || !in.defs.empty())
                        return false;
                    break;
                }
                case ir::Op::ReturnParamA:
                case ir::Op::ReturnParamHL: {
                    if (!in.uses.empty() || !in.defs.empty())
                        return false;
                    break;
                }
                case ir::Op::ZeroExtend8:
                case ir::Op::SignExtend8: {
                    if (in.defs.size() != 1 || in.uses.size() != 1) {
                        return false;
                    }
                    std::string name;
                    if (!pairName(assignment[(size_t)in.defs[0]], name) ||
                        !byteReg(assignment[(size_t)in.uses[0]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Truncate16To8:
                case ir::Op::HighByte16To8: {
                    if (in.defs.size() != 1 || in.uses.size() != 1) {
                        return false;
                    }
                    std::string name;
                    if (!byteReg(assignment[(size_t)in.defs[0]]) ||
                        !pairName(assignment[(size_t)in.uses[0]], name)) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Move16: {
                    if (in.defs.size() != 1 || in.uses.size() != 1)
                        return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.defs[0]], name) ||
                        !pairName(assignment[(size_t)in.uses[0]], name)) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Exchange16: {
                    if (in.defs.size() != 1 || in.uses.size() != 1)
                        return false;
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    bool ok = (src == ir::Reg::HL && dst == ir::Reg::DE) ||
                              (src == ir::Reg::DE && dst == ir::Reg::HL);
                    if (!ok) return false;
                    break;
                }
                case ir::Op::Add16HighImm: {
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        in.imm == 0 || in.imm < -4 || in.imm > 4)
                        return false;
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    auto normalPair = [](ir::Reg r) {
                        return r == ir::Reg::BC || r == ir::Reg::DE ||
                               r == ir::Reg::HL;
                    };
                    if (!normalPair(src) || !normalPair(dst))
                        return false;
                    break;
                }
                case ir::Op::Add16Imm:
                case ir::Op::Sub16Imm: {
                    if (in.defs.size() != 1 || in.uses.size() != 1)
                        return false;
                    std::string dn, sn;
                    if (!pairName(assignment[(size_t)in.defs[0]], dn) ||
                        !pairName(assignment[(size_t)in.uses[0]], sn))
                        return false;
                    ir::Reg d = assignment[(size_t)in.defs[0]];
                    ir::Reg s = assignment[(size_t)in.uses[0]];
                    if (d == ir::Reg::IX || d == ir::Reg::IY ||
                        s == ir::Reg::IX || s == ir::Reg::IY)
                        return false;
                    break;
                }
                case ir::Op::Add16Pair:
                case ir::Op::Sub16Pair: {
                    if (in.defs.size() != 1 || in.uses.size() != 2)
                        return false;
                    auto ordinaryPair = [&](ir::Reg r) {
                        return r == ir::Reg::BC || r == ir::Reg::DE ||
                               r == ir::Reg::HL;
                    };
                    if (!ordinaryPair(assignment[(size_t)in.defs[0]]) ||
                        !ordinaryPair(assignment[(size_t)in.uses[0]]) ||
                        !ordinaryPair(assignment[(size_t)in.uses[1]]))
                        return false;
                    break;
                }
                case ir::Op::Shl16Pair: {
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        in.imm <= 0 || in.imm > 16)
                        return false;
                    auto ordinaryPair = [&](ir::Reg r) {
                        return r == ir::Reg::BC || r == ir::Reg::DE ||
                               r == ir::Reg::HL;
                    };
                    if (!ordinaryPair(assignment[(size_t)in.defs[0]]) ||
                        !ordinaryPair(assignment[(size_t)in.uses[0]]))
                        return false;
                    break;
                }
                case ir::Op::Add16:
                case ir::Op::Sub16:
                case ir::Op::And16:
                case ir::Op::Or16:
                case ir::Op::Xor16: {
                    std::string name;
                    if (in.defs.size() != 1 || in.uses.size() != 2 ||
                        !pairName(assignment[(size_t)in.defs[0]], name) ||
                        !pairName(assignment[(size_t)in.uses[0]], name) ||
                        !pairNoHL(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Shl16:
                case ir::Op::Shr16:
                case ir::Op::Sar16: {
                    std::string name;
                    if (in.defs.size() != 1 ||
                        (in.uses.size() != 1 && in.uses.size() != 2) ||
                        !pairName(assignment[(size_t)in.defs[0]], name) ||
                        !pairName(assignment[(size_t)in.uses[0]], name)) {
                        return false;
                    }
                    if (in.uses.size() == 2 &&
                        !byteReg(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Mul16:
                case ir::Op::DivU16:
                case ir::Op::DivS16:
                case ir::Op::ModU16:
                case ir::Op::ModS16: {
                    std::string name;
                    if (in.defs.size() != 1 || in.uses.size() != 2 ||
                        !pairName(assignment[(size_t)in.defs[0]], name) ||
                        !pairName(assignment[(size_t)in.uses[0]], name) ||
                        !pairNoHL(assignment[(size_t)in.uses[1]])) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Neg16:
                case ir::Op::Not16: {
                    std::string name;
                    if (in.defs.size() != 1 || in.uses.size() != 1 ||
                        !pairName(assignment[(size_t)in.defs[0]], name) ||
                        !pairName(assignment[(size_t)in.uses[0]], name)) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Return16: {
                    if (in.uses.size() != 1) return false;
                    std::string name;
                    if (!pairName(assignment[(size_t)in.uses[0]], name))
                        return false;
                    break;
                }
                case ir::Op::Jump: {
                    if (in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::Return16Imm: {
                    if (!in.uses.empty() || !in.defs.empty())
                        return false;
                    break;
                }
                case ir::Op::CmpBranch8: {
                    if (in.uses.size() != 2 ||
                        !byteReg(assignment[(size_t)in.uses[0]]) ||
                        !byteNoA(assignment[(size_t)in.uses[1]]) ||
                        in.cond == ir::Cond::Truth ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size() ||
                        in.altBlock < 0 ||
                        in.altBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::CmpBranch8Imm: {
                    if (in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.uses[0]]) ||
                        in.cond == ir::Cond::Truth ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size() ||
                        in.altBlock < 0 ||
                        in.altBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::TruthBranch8: {
                    if (in.uses.size() != 1 ||
                        !byteReg(assignment[(size_t)in.uses[0]]) ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size() ||
                        in.altBlock < 0 ||
                        in.altBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::CmpBranch16: {
                    std::string name;
                    if (in.uses.size() != 2 ||
                        !pairName(assignment[(size_t)in.uses[0]], name) ||
                        !pairNoHL(assignment[(size_t)in.uses[1]]) ||
                        in.cond == ir::Cond::Truth ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size() ||
                        in.altBlock < 0 ||
                        in.altBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::SignBranch16: {
                    std::string hi, lo;
                    if (in.uses.size() != 1 ||
                        !pairBytes(assignment[(size_t)in.uses[0]], hi, lo) ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size() ||
                        in.altBlock < 0 ||
                        in.altBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
                case ir::Op::TruthBranch16: {
                    std::string hi, lo;
                    if (in.uses.size() != 1 ||
                        !pairBytes(assignment[(size_t)in.uses[0]], hi, lo) ||
                        in.targetBlock < 0 ||
                        in.targetBlock >= (int)function.blocks.size() ||
                        in.altBlock < 0 ||
                        in.altBlock >= (int)function.blocks.size()) {
                        return false;
                    }
                    break;
                }
            }
        }
    }

    for (ir::Reg r : assignment)
        if (r == ir::Reg::IX) usesIX_ = true;

    std::vector<std::string> labels;
    labels.reserve(function.blocks.size());
    for (size_t b = 0; b < function.blocks.size(); ++b)
        labels.push_back(newLabel("ir"));

    // Put a true successor that was created after its false successor (the
    // continuation of a short-circuit condition) immediately after the
    // testing block.  This lets the assembler peephole invert the branch and
    // drop the extra jump without reordering unrelated if/else blocks.
    std::vector<size_t> order(function.blocks.size());
    for (size_t b = 0; b < order.size(); ++b) order[b] = b;
    if (opts_.optimize) {
        for (size_t pos = 0; pos < order.size(); ++pos) {
            size_t b = order[pos];
            const auto& succ = function.blocks[b].succ;
            if (succ.size() < 2) continue;
            int t = succ[0], f = succ[1];
            if (t < 0 || f < 0 || t >= (int)order.size() ||
                f >= (int)order.size())
                continue;
            if (t <= f) continue;
            auto it = std::find(order.begin(), order.end(), (size_t)t);
            if (it == order.end()) continue;
            size_t tpos = (size_t)(it - order.begin());
            if (tpos <= pos + 1) continue;
            order.erase(it);
            order.insert(order.begin() + (pos + 1), (size_t)t);
        }
    }

    auto memOperand = [&](ir::Reg r) -> std::string {
        if (r == ir::Reg::BC) return "(bc)";
        if (r == ir::Reg::DE) return "(de)";
        if (r == ir::Reg::HL) return "(hl)";
        if (r == ir::Reg::IX) return "(ix+0)";
        return "";
    };
    auto loadPairToHL = [&](ir::Reg src) {
        if (src == ir::Reg::HL) return;
        if (src == ir::Reg::BC) {
            ins("ld h, b");
            ins("ld l, c");
        } else if (src == ir::Reg::DE) {
            ins("ld h, d");
            ins("ld l, e");
        } else if (src == ir::Reg::IX) {
            ins("push ix");
            ins("pop hl");
        }
    };
    auto storeHLToPair = [&](ir::Reg dst) {
        if (dst == ir::Reg::HL) return;
        if (dst == ir::Reg::BC) {
            ins("ld b, h");
            ins("ld c, l");
        } else if (dst == ir::Reg::DE) {
            ins("ld d, h");
            ins("ld e, l");
        } else if (dst == ir::Reg::IX) {
            ins("push hl");
            ins("pop ix");
        }
    };
    auto movePair = [&](ir::Reg dst, ir::Reg src) {
        if (dst == src) return;
        if (dst == ir::Reg::HL) {
            loadPairToHL(src);
            return;
        }
        if (src == ir::Reg::HL) {
            storeHLToPair(dst);
            return;
        }
        if (dst == ir::Reg::BC && src == ir::Reg::DE) {
            ins("ld b, d");
            ins("ld c, e");
            return;
        }
        if (dst == ir::Reg::DE && src == ir::Reg::BC) {
            ins("ld d, b");
            ins("ld e, c");
            return;
        }
        std::string dn, sn;
        if (pairName(dst, dn) && pairName(src, sn)) {
            ins("push " + sn);
            ins("pop " + dn);
        }
    };
    auto lowByteToReg = [&](ir::Reg dst, ir::Reg pair) {
        std::string dstName = ir::regName(dst);
        if (pair == ir::Reg::BC) {
            if (dst != ir::Reg::C) ins("ld " + dstName + ", c");
        } else if (pair == ir::Reg::DE) {
            if (dst != ir::Reg::E) ins("ld " + dstName + ", e");
        } else if (pair == ir::Reg::HL) {
            if (dst != ir::Reg::L) ins("ld " + dstName + ", l");
        } else if (pair == ir::Reg::IX) {
            // Read the low byte of IX directly.  Some byte vregs may live in
            // H/L, so do not bounce the value through HL.  For an H/L
            // destination, push/pop BC keeps A free for a live vreg.
            if (dst == ir::Reg::H || dst == ir::Reg::L) {
                ins("push bc");
                ins("push ix");
                ins("pop bc");
                ins("ld " + dstName + ", c");
                ins("pop bc");
            } else {
                ins("ld " + dstName + ", ixl");
            }
        }
    };
    auto highByteToReg = [&](ir::Reg dst, ir::Reg pair) {
        std::string dstName = ir::regName(dst);
        if (pair == ir::Reg::BC) {
            if (dst != ir::Reg::B) ins("ld " + dstName + ", b");
        } else if (pair == ir::Reg::DE) {
            if (dst != ir::Reg::D) ins("ld " + dstName + ", d");
        } else if (pair == ir::Reg::HL) {
            if (dst != ir::Reg::H) ins("ld " + dstName + ", h");
        } else if (pair == ir::Reg::IX) {
            // IX has no documented byte registers.  Copy its high byte
            // through a scratch pair, choosing a pair that does not hold the
            // destination, and restore that scratch pair from the stack.
            bool dstInBC = dst == ir::Reg::B || dst == ir::Reg::C;
            std::string scratch = dstInBC ? "de" : "bc";
            std::string hi = dstInBC ? "d" : "b";
            ins("push " + scratch);
            ins("push ix");
            ins("pop " + scratch);
            ins("ld " + dstName + ", " + hi);
            ins("pop " + scratch);
        }
    };
    auto emitConditionBranch = [&](ir::Cond cond, bool signedCmp,
                                   const std::string& yes,
                                   const std::string& no) -> bool {
        if (cond == ir::Cond::Eq) {
            ins("jp z, " + yes);
            ins("jp " + no);
            return true;
        }
        if (cond == ir::Cond::Ne) {
            ins("jp nz, " + yes);
            ins("jp " + no);
            return true;
        }
        if (!signedCmp) {
            switch (cond) {
                case ir::Cond::Lt:
                    ins("jp c, " + yes);
                    ins("jp " + no);
                    return true;
                case ir::Cond::Ge:
                    ins("jp nc, " + yes);
                    ins("jp " + no);
                    return true;
                case ir::Cond::Le:
                    ins("jp c, " + yes);
                    ins("jp z, " + yes);
                    ins("jp " + no);
                    return true;
                case ir::Cond::Gt:
                    ins("jp c, " + no);
                    ins("jp z, " + no);
                    ins("jp " + yes);
                    return true;
                default:
                    return false;
            }
        }
        // Signed compare: S != V for less-than.  The conditional jumps
        // preserve the flags produced by the comparison.
        std::string signSet = newLabel("sgn");
        switch (cond) {
            case ir::Cond::Lt:
                ins("jp m, " + signSet);
                ins("jp pe, " + yes);
                ins("jp " + no);
                label(signSet);
                ins("jp po, " + yes);
                ins("jp " + no);
                return true;
            case ir::Cond::Le:
                ins("jp z, " + yes);
                ins("jp m, " + signSet);
                ins("jp pe, " + yes);
                ins("jp " + no);
                label(signSet);
                ins("jp po, " + yes);
                ins("jp " + no);
                return true;
            case ir::Cond::Gt:
                ins("jp z, " + no);
                ins("jp m, " + signSet);
                ins("jp po, " + yes);
                ins("jp " + no);
                label(signSet);
                ins("jp pe, " + yes);
                ins("jp " + no);
                return true;
            case ir::Cond::Ge:
                ins("jp m, " + signSet);
                ins("jp po, " + yes);
                ins("jp " + no);
                label(signSet);
                ins("jp pe, " + yes);
                ins("jp " + no);
                return true;
            default:
                return false;
        }
    };

    // A byte load into A followed by a zero extension into a pair can load
    // directly into the low byte of that pair when the pointer is HL/IX.
    // This removes the intermediate A value and the move into the pair.
    struct FusedZeroExtend {
        bool active = false;
        bool lowFirst = false;
        std::string highName;
        std::string lowName;
        std::string mem;
    };
    std::vector<std::vector<char>> skipLoad(function.blocks.size());
    std::vector<std::vector<FusedZeroExtend>> fusedZE(function.blocks.size());
    {
        const size_t nv = function.vregs.size();
        std::vector<int> useCount(nv, 0);
        std::vector<int> defCount(nv, 0);
        for (const ir::Block& b : function.blocks) {
            for (const ir::Inst& in : b.insts) {
                for (int u : in.uses)
                    if (u >= 0 && (size_t)u < nv) ++useCount[(size_t)u];
                for (int d : in.defs)
                    if (d >= 0 && (size_t)d < nv) ++defCount[(size_t)d];
            }
        }
        for (size_t b = 0; b < function.blocks.size(); ++b) {
            const auto& insts = function.blocks[b].insts;
            skipLoad[b].assign(insts.size(), 0);
            fusedZE[b].resize(insts.size());
            for (size_t i = 1; i < insts.size(); ++i) {
                const ir::Inst& prev = insts[i - 1];
                const ir::Inst& ze = insts[i];
                if (ze.op != ir::Op::ZeroExtend8) continue;
                if (prev.op != ir::Op::Load8 &&
                    prev.op != ir::Op::Load8Ptr)
                    continue;
                if (prev.defs.size() != 1 || prev.uses.size() != 1 ||
                    ze.defs.size() != 1 || ze.uses.size() != 1)
                    continue;
                int v = prev.defs[0];
                if (v < 0 || (size_t)v >= nv || v != ze.uses[0] ||
                    defCount[(size_t)v] != 1 ||
                    useCount[(size_t)v] != 1)
                    continue;
                ir::Reg ptr = assignment[(size_t)prev.uses[0]];
                ir::Reg dst = assignment[(size_t)ze.defs[0]];
                if (ptr != ir::Reg::HL && ptr != ir::Reg::IX) continue;
                std::string dhi, dlo;
                if (!pairBytes(dst, dhi, dlo)) continue;
                std::string mem = memOperand(ptr);
                if (mem.empty()) continue;
                fusedZE[b][i].active = true;
                fusedZE[b][i].lowFirst =
                    ptr == ir::Reg::HL && dst == ir::Reg::HL;
                fusedZE[b][i].highName = dhi;
                fusedZE[b][i].lowName = dlo;
                fusedZE[b][i].mem = mem;
                skipLoad[b][i - 1] = 1;
            }
        }
    }

    for (size_t bi : order) {
        label(labels[bi]);
        const ir::Block& block = function.blocks[bi];
        for (size_t ii = 0; ii < block.insts.size(); ++ii) {
            const ir::Inst& in = block.insts[ii];
            if (skipLoad[bi][ii]) continue;
            switch (in.op) {
                case ir::Op::Init16FromHL:
                    movePair(assignment[(size_t)in.defs[0]],
                             ir::Reg::HL);
                    break;
                case ir::Op::Init16Operand: {
                    std::string name;
                    pairName(assignment[(size_t)in.defs[0]], name);
                    ins("ld " + name + ", " + in.operand);
                    break;
                }
                case ir::Op::Init16Const: {
                    std::string name;
                    pairName(assignment[(size_t)in.defs[0]], name);
                    ins("ld " + name + ", " + u16num(in.imm));
                    break;
                }
                case ir::Op::Init8FromParamA:
                    if (assignment[(size_t)in.defs[0]] != ir::Reg::A)
                        ins("ld " +
                            ir::regName(assignment[(size_t)in.defs[0]]) +
                            ", a");
                    break;
                case ir::Op::Init8Operand: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    // Only A can read a direct address on the Z80; load via A
                    // for every other byte register.
                    ins("ld a, " + in.operand);
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::Init8Const: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (dst == ir::Reg::A && (in.imm & 0xFF) == 0)
                        ins("xor a");
                    else
                        ins("ld " + ir::regName(dst) + ", " +
                            u8num(in.imm));
                    break;
                }
                case ir::Op::Load8: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ins("ld a, " + memOperand(ptr));
                    break;
                }
                case ir::Op::Store8: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ins("ld " + memOperand(ptr) + ", a");
                    break;
                }
                case ir::Op::Load8Ptr: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    bool direct = ptr == ir::Reg::HL ||
                                  ptr == ir::Reg::IX ||
                                  ptr == ir::Reg::IY;
                    if (direct) {
                        std::string mem = ptr == ir::Reg::IY
                                              ? "(iy+0)"
                                              : memOperand(ptr);
                        ins("ld " + ir::regName(dst) + ", " + mem);
                    } else {
                        ins("ld a, " + memOperand(ptr));
                        if (dst != ir::Reg::A)
                            ins("ld " + ir::regName(dst) + ", a");
                    }
                    break;
                }
                case ir::Op::Add8Imm:
                case ir::Op::Sub8Imm:
                case ir::Op::And8Imm:
                case ir::Op::Or8Imm:
                case ir::Op::Xor8Imm: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (left != ir::Reg::A)
                        ins("ld a, " + ir::regName(left));
                    if (in.op == ir::Op::Add8Imm)
                        ins("add a, " + u8num(in.imm));
                    else if (in.op == ir::Op::Sub8Imm)
                        ins("sub " + u8num(in.imm));
                    else if (in.op == ir::Op::And8Imm)
                        ins("and " + u8num(in.imm));
                    else if (in.op == ir::Op::Or8Imm)
                        ins("or " + u8num(in.imm));
                    else
                        ins("xor " + u8num(in.imm));
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::Store8Ptr: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg src = assignment[(size_t)in.uses[1]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    ins("ld " + memOperand(ptr) + ", a");
                    break;
                }
                case ir::Op::Load8PtrPostInc: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    bool direct = ptr == ir::Reg::HL ||
                                  ptr == ir::Reg::IX ||
                                  ptr == ir::Reg::IY;
                    // With HL as the post-incremented pointer, loading H or L
                    // directly would overwrite the pointer before INC HL.
                    if (ptr == ir::Reg::HL &&
                        (dst == ir::Reg::H || dst == ir::Reg::L))
                        direct = false;
                    if (direct) {
                        std::string mem = ptr == ir::Reg::IY
                                              ? "(iy+0)"
                                              : memOperand(ptr);
                        ins("ld " + ir::regName(dst) + ", " + mem);
                        ins((in.imm == 1 ? "inc " : "dec ") +
                            ir::regName(ptr));
                    } else {
                        ins("ld a, " + memOperand(ptr));
                        ins((in.imm == 1 ? "inc " : "dec ") +
                            ir::regName(ptr));
                        if (dst != ir::Reg::A)
                            ins("ld " + ir::regName(dst) + ", a");
                    }
                    break;
                }
                case ir::Op::Store8PtrPostInc: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg src = assignment[(size_t)in.uses[1]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    ins("ld " + memOperand(ptr) + ", a");
                    ins((in.imm == 1 ? "inc " : "dec ") +
                        ir::regName(ptr));
                    break;
                }
                case ir::Op::Load16PtrPostInc: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    std::string dhi, dlo;
                    pairBytes(dst, dhi, dlo);
                    if (ptr == ir::Reg::HL) {
                        ins("ld " + dlo + ", (hl)");
                        ins("inc hl");
                        ins("ld " + dhi + ", (hl)");
                        ins("inc hl");
                    } else {
                        ins("ld a, " + memOperand(ptr));
                        ins("inc " + ir::regName(ptr));
                        ins("ld " + dlo + ", a");
                        ins("ld a, " + memOperand(ptr));
                        ins("inc " + ir::regName(ptr));
                        ins("ld " + dhi + ", a");
                    }
                    break;
                }
                case ir::Op::Store16PtrPostInc: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg src = assignment[(size_t)in.uses[1]];
                    std::string shi, slo;
                    pairBytes(src, shi, slo);
                    if (ptr == ir::Reg::HL) {
                        ins("ld (hl), " + slo);
                        ins("inc hl");
                        ins("ld (hl), " + shi);
                        ins("inc hl");
                    } else {
                        ins("ld a, " + slo);
                        ins("ld " + memOperand(ptr) + ", a");
                        ins("inc " + ir::regName(ptr));
                        ins("ld a, " + shi);
                        ins("ld " + memOperand(ptr) + ", a");
                        ins("inc " + ir::regName(ptr));
                    }
                    break;
                }
                case ir::Op::Load16Ptr: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    std::string phi, plo, dhi, dlo;
                    bool pPair = pairBytes(ptr, phi, plo);
                    bool dPair = pairBytes(dst, dhi, dlo);
                    if (pPair && dPair) {
                        if (ptr != ir::Reg::HL) loadPairToHL(ptr);
                        if (dst == ir::Reg::HL) {
                            ins("ld a, (hl)");
                            ins("inc hl");
                            ins("ld h, (hl)");
                            ins("ld l, a");
                        } else {
                            ins("ld " + dlo + ", (hl)");
                            ins("inc hl");
                            ins("ld " + dhi + ", (hl)");
                        }
                    } else {
                        loadPairToHL(ptr);
                        bool saveDe = dst != ir::Reg::DE;
                        if (saveDe) ins("push de");
                        ins("ld e, (hl)");
                        ins("inc hl");
                        ins("ld d, (hl)");
                        if (dst != ir::Reg::DE) {
                            movePair(dst, ir::Reg::DE);
                            ins("pop de");
                        }
                    }
                    break;
                }
                case ir::Op::Store16Ptr: {
                    ir::Reg ptr = assignment[(size_t)in.uses[0]];
                    ir::Reg src = assignment[(size_t)in.uses[1]];
                    std::string phi, plo, shi, slo;
                    bool pPair = pairBytes(ptr, phi, plo);
                    bool sPair = pairBytes(src, shi, slo);
                    if (pPair && sPair && src != ir::Reg::HL) {
                        if (ptr != ir::Reg::HL) loadPairToHL(ptr);
                        ins("ld (hl), " + slo);
                        ins("inc hl");
                        ins("ld (hl), " + shi);
                    } else {
                        loadPairToHL(ptr);
                        bool saveDe = src != ir::Reg::DE;
                        if (saveDe) ins("push de");
                        if (src != ir::Reg::DE)
                            movePair(ir::Reg::DE, src);
                        ins("ld (hl), e");
                        ins("inc hl");
                        ins("ld (hl), d");
                        if (saveDe) ins("pop de");
                    }
                    break;
                }
                case ir::Op::CopyBlock: {
                    ins("push bc");
                    ins("push de");
                    ins("ld hl, " + in.operand);
                    ins("ld de, " + in.operand2);
                    ins("ld bc, " + num(in.imm));
                    ins("ldir");
                    ins("pop de");
                    ins("pop bc");
                    break;
                }
                case ir::Op::CopyBlockAddr: {
                    ir::Reg dreg = assignment[(size_t)in.uses[0]];
                    ir::Reg sreg = assignment[(size_t)in.uses[1]];
                    ins("push bc");
                    ins("push de");
                    // LDIR copies from (HL) to (DE): load the source into HL
                    // and the destination into DE.
                    if (sreg == ir::Reg::BC) {
                        ins("ld h, b");
                        ins("ld l, c");
                    } else if (sreg == ir::Reg::DE) {
                        ins("ld h, d");
                        ins("ld l, e");
                    } else if (sreg == ir::Reg::IX) {
                        ins("push ix");
                        ins("pop hl");
                    } else {
                        return false;
                    }
                    if (dreg == ir::Reg::BC) {
                        ins("ld d, b");
                        ins("ld e, c");
                    } else if (dreg == ir::Reg::DE) {
                        // The destination address is already in DE.
                    } else if (dreg == ir::Reg::IX) {
                        ins("push ix");
                        ins("pop de");
                    } else {
                        return false;
                    }
                    ins("ld bc, " + num(in.imm));
                    ins("ldir");
                    ins("pop de");
                    ins("pop bc");
                    break;
                }
                case ir::Op::FillBlockZero: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    loadPairToHL(src);
                    ins("push bc");
                    ins("push de");
                    ins("ld (hl), 0");
                    ins("ld d, h");
                    ins("ld e, l");
                    ins("inc de");
                    ins("ld bc, " + num(in.imm - 1));
                    ins("ldir");
                    // LDIR advances the source in HL to end-1 and the
                    // destination in DE to end.  The loop's post-incremented
                    // pointer must be the latter.
                    ins("ex de, hl");
                    ins("pop de");
                    ins("pop bc");
                    if (dst != ir::Reg::HL) storeHLToPair(dst);
                    break;
                }
                case ir::Op::And8PtrPostInc:
                case ir::Op::Or8PtrPostInc:
                case ir::Op::Xor8PtrPostInc: {
                    const char* mn = in.op == ir::Op::And8PtrPostInc ? "and"
                                   : in.op == ir::Op::Xor8PtrPostInc ? "xor"
                                                                    : "or";
                    ins(std::string(mn) + " (hl)");
                    ins("inc hl");
                    break;
                }
                case ir::Op::And8Ptr:
                case ir::Op::Or8Ptr:
                case ir::Op::Xor8Ptr: {
                    const char* mn = in.op == ir::Op::And8Ptr ? "and"
                                   : in.op == ir::Op::Xor8Ptr ? "xor"
                                                              : "or";
                    ins(std::string(mn) + " (hl)");
                    break;
                }
                case ir::Op::AddPairByReg8: {
                    ir::Reg pr = assignment[(size_t)in.uses[0]];
                    ir::Reg dr = assignment[(size_t)in.uses[1]];
                    std::string hi = "h", lo = "l";
                    if (pr == ir::Reg::BC) { hi = "b"; lo = "c"; }
                    else if (pr == ir::Reg::DE) { hi = "d"; lo = "e"; }
                    ins("ld a, " + lo);
                    ins("add a, " + ir::regName(dr));
                    ins("ld " + lo + ", a");
                    ins("ld a, " + hi);
                    ins("adc a, 0");
                    ins("ld " + hi + ", a");
                    break;
                }
                case ir::Op::In8:
                    ins("in a, (c)");
                    break;
                case ir::Op::Out8:
                    ins("out (c), a");
                    break;
                case ir::Op::Di:
                    ins("di");
                    break;
                case ir::Op::Ei:
                    ins("ei");
                    break;
                case ir::Op::Halt:
                    ins("halt");
                    break;
                case ir::Op::AsmBlock: {
                    std::string text = in.operand;
                    size_t pos = 0;
                    while (true) {
                        size_t nl = text.find('\n', pos);
                        std::string line = text.substr(
                            pos, nl == std::string::npos
                                     ? std::string::npos
                                     : nl - pos);
                        if (!line.empty() && line.back() == '\r')
                            line.pop_back();
                        if (!in.asmFullClobber && in.asmContract) {
                            AsmLine al;
                            al.text = line;
                            al.asmContract = true;
                            al.asmDef = in.asmClobbers;
                            out_.push_back(std::move(al));
                        } else {
                            raw(line);
                        }
                        if (nl == std::string::npos) break;
                        pos = nl + 1;
                    }
                    break;
                }
                case ir::Op::Store8Operand: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    ins("ld " + in.operand + ", a");
                    break;
                }
                case ir::Op::Store16Operand: {
                    std::string name;
                    pairName(assignment[(size_t)in.uses[0]], name);
                    ins("ld " + in.operand + ", " + name);
                    break;
                }
                case ir::Op::Store8OperandImm: {
                    if ((in.imm & 0xFF) == 0)
                        ins("xor a");
                    else
                        ins("ld a, " + u8num(in.imm));
                    ins("ld " + in.operand + ", a");
                    break;
                }
                case ir::Op::Store16OperandImm: {
                    ins("ld hl, " + u16num(in.imm));
                    ins("ld " + in.operand + ", hl");
                    break;
                }
                case ir::Op::Call:
                    ins("call " + in.operand);
                    break;
                case ir::Op::CallIndirectBC: {
                    ir::Reg target = assignment[(size_t)in.uses[0]];
                    ins("push bc");
                    movePair(ir::Reg::BC, target);
                    ins("call __c8_call_bc");
                    ins("pop bc");
                    break;
                }
                case ir::Op::SetArgA: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    break;
                }
                case ir::Op::SetArgHL: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    movePair(ir::Reg::HL, src);
                    break;
                }
                case ir::Op::SetArgAImm: {
                    if ((in.imm & 0xFF) == 0)
                        ins("xor a");
                    else
                        ins("ld a, " + u8num(in.imm));
                    break;
                }
                case ir::Op::SetArgHLImm: {
                    ins("ld hl, " + u16num(in.imm));
                    break;
                }
                case ir::Op::Capture8Return: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::Capture16Return: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    movePair(dst, ir::Reg::HL);
                    break;
                }
                case ir::Op::Inc16:
                case ir::Op::Dec16: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    movePair(dst, src);
                    std::string name;
                    pairName(dst, name);
                    ins((in.op == ir::Op::Inc16 ? "inc " : "dec ") + name);
                    break;
                }
                case ir::Op::Inc8:
                case ir::Op::Dec8: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (dst != src)
                        ins("ld " + ir::regName(dst) + ", " +
                            ir::regName(src));
                    ins(std::string(in.op == ir::Op::Inc8 ? "inc " : "dec ") +
                        ir::regName(dst));
                    break;
                }
                case ir::Op::IncDecBranch8: {
                    ir::Reg r = assignment[(size_t)in.uses[0]];
                    ins(std::string(in.imm > 0 ? "inc " : "dec ") +
                        ir::regName(r));
                    ins("jp nz, " + labels[(size_t)in.targetBlock]);
                    ins("jp " + labels[(size_t)in.altBlock]);
                    break;
                }
                case ir::Op::PushBC:
                    ins("push bc");
                    break;
                case ir::Op::PopBCDjnz:
                    ins("pop bc");
                    ins("djnz " + labels[(size_t)in.targetBlock]);
                    break;
                case ir::Op::Djnz:
                    ins("djnz " + labels[(size_t)in.targetBlock]);
                    break;
                case ir::Op::Move8: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    if (dst != src)
                        ins("ld " + ir::regName(dst) + ", " +
                            ir::regName(src));
                    break;
                }
                case ir::Op::Add8:
                case ir::Op::Sub8:
                case ir::Op::And8:
                case ir::Op::Or8:
                case ir::Op::Xor8: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (left != ir::Reg::A)
                        ins("ld a, " + ir::regName(left));
                    if (in.op == ir::Op::Add8)
                        ins("add a, " + ir::regName(right));
                    else if (in.op == ir::Op::Sub8)
                        ins("sub " + ir::regName(right));
                    else if (in.op == ir::Op::And8)
                        ins("and " + ir::regName(right));
                    else if (in.op == ir::Op::Or8)
                        ins("or " + ir::regName(right));
                    else
                        ins("xor " + ir::regName(right));
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::Shl8:
                case ir::Op::Shr8:
                case ir::Op::Sar8: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    auto shiftOne = [&]() {
                        if (in.op == ir::Op::Shl8) ins("add a, a");
                        else if (in.op == ir::Op::Shr8) ins("srl a");
                        else ins("sra a");
                    };
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    if (in.uses.size() == 1) {
                        int64_t n = in.imm;
                        if (n > 0) {
                            if (n >= 8) {
                                if (in.op == ir::Op::Sar8) {
                                    ins("rlca");
                                    ins("sbc a, a");
                                } else {
                                    ins("xor a");
                                }
                            } else {
                                for (int64_t i = 0; i < n; ++i) shiftOne();
                            }
                        }
                    } else {
                        ir::Reg count = assignment[(size_t)in.uses[1]];
                        ins("push bc");
                        if (count != ir::Reg::B)
                            ins("ld b, " + ir::regName(count));
                        std::string loop = newLabel("shl");
                        std::string check = newLabel("shlc");
                        ins("inc b");
                        ins("jr " + check);
                        label(loop);
                        shiftOne();
                        label(check);
                        ins("djnz " + loop);
                        ins("pop bc");
                    }
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::Mul8: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    // The helper clobbers D/E (the multiplier) but no longer
                    // touches BC; only the DE pair needs saving.
                    ins("push de");
                    if (left != ir::Reg::A)
                        ins("ld a, " + ir::regName(left));
                    if (right != ir::Reg::E)
                        ins("ld e, " + ir::regName(right));
                    ins("call __c8_mul8");
                    ins("pop de");
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::DivU8:
                case ir::Op::DivS8:
                case ir::Op::ModU8:
                case ir::Op::ModS8: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    const char* helper = "__c8_divu8";
                    if (in.op == ir::Op::DivU8) helper = "__c8_divu8";
                    else if (in.op == ir::Op::DivS8) helper = "__c8_divs8";
                    else if (in.op == ir::Op::ModU8) helper = "__c8_modu8";
                    else if (in.op == ir::Op::ModS8) helper = "__c8_mods8";
                    ins("push bc");
                    ins("push de");
                    if (left != ir::Reg::A)
                        ins("ld a, " + ir::regName(left));
                    if (right != ir::Reg::E)
                        ins("ld e, " + ir::regName(right));
                    ins(std::string("call ") + helper);
                    ins("pop de");
                    ins("pop bc");
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::Neg8:
                case ir::Op::Not8: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    ins(in.op == ir::Op::Neg8 ? "neg" : "cpl");
                    if (dst != ir::Reg::A)
                        ins("ld " + ir::regName(dst) + ", a");
                    break;
                }
                case ir::Op::Return8: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    ins("ret");
                    break;
                }
                case ir::Op::Return8Imm: {
                    if ((in.imm & 0xFF) == 0)
                        ins("xor a");
                    else
                        ins("ld a, " + u8num(in.imm));
                    ins("ret");
                    break;
                }
                case ir::Op::ReturnVoid:
                    ins("ret");
                    break;
                case ir::Op::ReturnParamA:
                case ir::Op::ReturnParamHL:
                    ins("ret");
                    break;
                case ir::Op::ZeroExtend8: {
                    const FusedZeroExtend& fused = fusedZE[bi][ii];
                    if (fused.active) {
                        if (fused.lowFirst) {
                            ins("ld " + fused.lowName + ", " + fused.mem);
                            ins("ld " + fused.highName + ", 0");
                        } else {
                            ins("ld " + fused.highName + ", 0");
                            ins("ld " + fused.lowName + ", " + fused.mem);
                        }
                        break;
                    }
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (dst == ir::Reg::IX) {
                        // IX has no documented byte registers.  Build the
                        // zero-extended value in a scratch pair and restore
                        // that pair from the stack, leaving HL untouched.
                        bool srcInBC =
                            src == ir::Reg::B || src == ir::Reg::C;
                        std::string scratch = srcInBC ? "de" : "bc";
                        std::string hi = srcInBC ? "d" : "b";
                        std::string lo = srcInBC ? "e" : "c";
                        ins("push " + scratch);
                        ins("ld " + hi + ", 0");
                        ins("ld " + lo + ", " + ir::regName(src));
                        ins("push " + scratch);
                        ins("pop ix");
                        ins("pop " + scratch);
                        break;
                    }
                    std::string dhi, dlo;
                    if (!pairBytes(dst, dhi, dlo)) return false;
                    std::string sname = ir::regName(src);
                    if (sname == dhi) {
                        ins("ld " + dlo + ", " + dhi);
                        ins("ld " + dhi + ", 0");
                    } else if (sname == dlo) {
                        ins("ld " + dhi + ", 0");
                    } else {
                        ins("ld " + dhi + ", 0");
                        ins("ld " + dlo + ", " + sname);
                    }
                    break;
                }
                case ir::Op::SignExtend8: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    ins("ld l, a");
                    ins("rlca");
                    ins("sbc a, a");
                    ins("ld h, a");
                    storeHLToPair(dst);
                    break;
                }
                case ir::Op::Truncate16To8: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    lowByteToReg(dst, src);
                    break;
                }
                case ir::Op::HighByte16To8: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    highByteToReg(dst, src);
                    break;
                }
                case ir::Op::Move16: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    movePair(dst, src);
                    break;
                }
                case ir::Op::Exchange16:
                    ins("ex de, hl");
                    break;
                case ir::Op::Add16HighImm: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    if (dst != src) movePair(dst, src);
                    std::string hi = dst == ir::Reg::BC
                                         ? "b"
                                         : dst == ir::Reg::DE ? "d" : "h";
                    int n = (int)in.imm;
                    int count = n < 0 ? -n : n;
                    for (int k = 0; k < count; ++k)
                        ins(std::string(n > 0 ? "inc " : "dec ") + hi);
                    break;
                }
                case ir::Op::Add16Imm:
                case ir::Op::Sub16Imm: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    unsigned v = (unsigned)in.imm & 0xFFFFu;
                    bool add = in.op == ir::Op::Add16Imm;
                    if (in.pairScratch && src == ir::Reg::HL &&
                        dst == ir::Reg::HL) {
                        ins("ld de, " + u16num((int)v));
                        if (add) {
                            ins("add hl, de");
                        } else {
                            ins("or a");
                            ins("sbc hl, de");
                        }
                        break;
                    }
                    if (dst != src) movePair(dst, src);
                    std::string hi, lo;
                    if (!pairBytes(dst, hi, lo)) return false;
                    ins("ld a, " + lo);
                    ins(std::string(add ? "add a, " : "sub ") +
                        u8num((int)(v & 0xFFu)));
                    ins("ld " + lo + ", a");
                    ins("ld a, " + hi);
                    ins(std::string(add ? "adc a, " : "sbc a, ") +
                        u8num((int)((v >> 8) & 0xFFu)));
                    ins("ld " + hi + ", a");
                    break;
                }
                case ir::Op::Add16Pair:
                case ir::Op::Sub16Pair: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    std::string dhi, dlo, lhi, llo, rhi, rlo;
                    if (!pairBytes(dst, dhi, dlo) ||
                        !pairBytes(left, lhi, llo) ||
                        !pairBytes(right, rhi, rlo))
                        return false;
                    bool add = in.op == ir::Op::Add16Pair;
                    ins("ld a, " + llo);
                    ins(std::string(add ? "add a, " : "sub ") + rlo);
                    ins("ld " + dlo + ", a");
                    ins("ld a, " + lhi);
                    ins(std::string(add ? "adc a, " : "sbc a, ") + rhi);
                    ins("ld " + dhi + ", a");
                    break;
                }
                case ir::Op::Shl16Pair: {
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    std::string dhi, dlo, shi, slo;
                    if (!pairBytes(dst, dhi, dlo) ||
                        !pairBytes(src, shi, slo))
                        return false;
                    if (dst != src) {
                        ins("ld " + dlo + ", " + slo);
                        ins("ld " + dhi + ", " + shi);
                    }
                    for (int64_t k = 0; k < in.imm; ++k) {
                        ins("sla " + dlo);
                        ins("rl " + dhi);
                    }
                    break;
                }
                case ir::Op::Add16:
                case ir::Op::Sub16: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    loadPairToHL(left);
                    bool saveDe = false;
                    if (right == ir::Reg::IX) {
                        saveDe = dst != ir::Reg::DE;
                        if (saveDe) ins("push de");
                        ins("push ix");
                        ins("pop de");
                    }
                    if (in.op == ir::Op::Add16) {
                        if (right == ir::Reg::IX)
                            ins("add hl, de");
                        else {
                            std::string rn;
                            pairName(right, rn);
                            ins("add hl, " + rn);
                        }
                    } else {
                        ins("or a");
                        if (right == ir::Reg::IX)
                            ins("sbc hl, de");
                        else {
                            std::string rn;
                            pairName(right, rn);
                            ins("sbc hl, " + rn);
                        }
                    }
                    if (saveDe) ins("pop de");
                    storeHLToPair(dst);
                    break;
                }
                case ir::Op::Shl16:
                case ir::Op::Shr16:
                case ir::Op::Sar16: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    auto shiftOne = [&]() {
                        if (in.op == ir::Op::Shl16) {
                            ins("add hl, hl");
                        } else {
                            ins(in.op == ir::Op::Shr16 ? "srl h" : "sra h");
                            ins("rr l");
                        }
                    };
                    loadPairToHL(src);
                    if (in.uses.size() == 1) {
                        int64_t n = in.imm;
                        if (n > 0) {
                            if (n >= 16) {
                                if (in.op == ir::Op::Sar16) {
                                    ins("ld a, h");
                                    ins("rlca");
                                    ins("sbc a, a");
                                    ins("ld h, a");
                                    ins("ld l, a");
                                } else {
                                    ins("xor a");
                                    ins("ld h, a");
                                    ins("ld l, a");
                                }
                            } else if (n >= 8 && in.op != ir::Op::Sar16) {
                                if (in.op == ir::Op::Shl16) {
                                    ins("ld h, l");
                                    ins("ld l, 0");
                                    for (int64_t i = 8; i < n; ++i)
                                        ins("add hl, hl");
                                } else {
                                    ins("ld l, h");
                                    ins("ld h, 0");
                                    for (int64_t i = 8; i < n; ++i)
                                        ins("srl l");
                                }
                            } else {
                                for (int64_t i = 0; i < n; ++i) shiftOne();
                            }
                        }
                    } else {
                        ir::Reg count = assignment[(size_t)in.uses[1]];
                        ins("push bc");
                        if (count != ir::Reg::B)
                            ins("ld b, " + ir::regName(count));
                        std::string loop = newLabel("shl");
                        std::string check = newLabel("shlc");
                        ins("inc b");
                        ins("jr " + check);
                        label(loop);
                        shiftOne();
                        label(check);
                        ins("djnz " + loop);
                        ins("pop bc");
                    }
                    storeHLToPair(dst);
                    break;
                }
                case ir::Op::Mul16:
                case ir::Op::DivU16:
                case ir::Op::DivS16:
                case ir::Op::ModU16:
                case ir::Op::ModS16: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    const char* helper = "__c8_mul16";
                    if (in.op == ir::Op::DivU16) helper = "__c8_divu16";
                    else if (in.op == ir::Op::DivS16) helper = "__c8_divs16";
                    else if (in.op == ir::Op::ModU16) helper = "__c8_modu16";
                    else if (in.op == ir::Op::ModS16) helper = "__c8_mods16";
                    ins("push bc");
                    ins("push de");
                    loadPairToHL(left);
                    if (right == ir::Reg::BC) {
                        ins("ld d, b");
                        ins("ld e, c");
                    } else if (right == ir::Reg::IX) {
                        ins("push ix");
                        ins("pop de");
                    }
                    ins(std::string("call ") + helper);
                    ins("pop de");
                    ins("pop bc");
                    storeHLToPair(dst);
                    break;
                }
                case ir::Op::And16:
                case ir::Op::Or16:
                case ir::Op::Xor16: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    loadPairToHL(left);
                    bool saveDe = false;
                    if (right != ir::Reg::DE) {
                        saveDe = dst != ir::Reg::DE;
                        if (saveDe) ins("push de");
                        if (right == ir::Reg::BC) {
                            ins("ld d, b");
                            ins("ld e, c");
                        } else if (right == ir::Reg::IX) {
                            ins("push ix");
                            ins("pop de");
                        }
                    }
                    const char* mnemonic = "and";
                    if (in.op == ir::Op::Or16) mnemonic = "or";
                    else if (in.op == ir::Op::Xor16) mnemonic = "xor";
                    ins("ld a, h");
                    ins(std::string(mnemonic) + " d");
                    ins("ld h, a");
                    ins("ld a, l");
                    ins(std::string(mnemonic) + " e");
                    ins("ld l, a");
                    if (saveDe) ins("pop de");
                    storeHLToPair(dst);
                    break;
                }
                case ir::Op::Neg16:
                case ir::Op::Not16: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    ir::Reg dst = assignment[(size_t)in.defs[0]];
                    std::string sh, sl, dh, dl;
                    if (pairBytes(src, sh, sl) && pairBytes(dst, dh, dl)) {
                        ins("ld a, " + sh);
                        ins("cpl");
                        ins("ld " + dh + ", a");
                        ins("ld a, " + sl);
                        ins("cpl");
                        ins("ld " + dl + ", a");
                        if (in.op == ir::Op::Neg16) {
                            std::string name;
                            pairName(dst, name);
                            ins("inc " + name);
                        }
                    } else {
                        loadPairToHL(src);
                        ins("ld a, h");
                        ins("cpl");
                        ins("ld h, a");
                        ins("ld a, l");
                        ins("cpl");
                        ins("ld l, a");
                        if (in.op == ir::Op::Neg16) ins("inc hl");
                        storeHLToPair(dst);
                    }
                    break;
                }
                case ir::Op::Return16: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    if (src == ir::Reg::DE)
                        ins("ex de, hl");
                    else
                        loadPairToHL(src);
                    ins("ret");
                    break;
                }
                case ir::Op::Return16Imm: {
                    ins("ld hl, " + u16num(in.imm));
                    ins("ret");
                    break;
                }
                case ir::Op::Jump:
                    ins("jp " + labels[(size_t)in.targetBlock]);
                    break;
                case ir::Op::CmpBranch8: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    std::string yes = labels[(size_t)in.targetBlock];
                    std::string no = labels[(size_t)in.altBlock];
                    if (left != ir::Reg::A)
                        ins("ld a, " + ir::regName(left));
                    ins("cp " + ir::regName(right));
                    if (!emitConditionBranch(in.cond, in.signedCmp, yes, no))
                        return false;
                    break;
                }
                case ir::Op::CmpBranch8Imm: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    std::string yes = labels[(size_t)in.targetBlock];
                    std::string no = labels[(size_t)in.altBlock];
                    ir::Cond cond = in.cond;
                    int imm = (int)(in.imm & 0xFF);
                    if (cond == ir::Cond::Le || cond == ir::Cond::Gt) {
                        int c = in.signedCmp
                                    ? (int)(int8_t)(imm & 0xFF)
                                    : imm;
                        int maxVal = in.signedCmp ? 127 : 255;
                        if (c == maxVal) {
                            ins("jp " +
                                (cond == ir::Cond::Le ? yes : no));
                            break;
                        }
                        imm = (imm + 1) & 0xFF;
                        cond = cond == ir::Cond::Le ? ir::Cond::Lt
                                                    : ir::Cond::Ge;
                    }
                    if (in.signedCmp && imm == 0 &&
                        (cond == ir::Cond::Lt || cond == ir::Cond::Ge)) {
                        ins("bit 7, " + ir::regName(left));
                        if (cond == ir::Cond::Lt) {
                            ins("jp nz, " + yes);
                            ins("jp " + no);
                        } else {
                            ins("jp z, " + yes);
                            ins("jp " + no);
                        }
                        break;
                    }
                    if (left != ir::Reg::A)
                        ins("ld a, " + ir::regName(left));
                    if ((cond == ir::Cond::Eq ||
                         cond == ir::Cond::Ne) &&
                        imm == 0)
                        ins("or a");
                    else
                        ins("cp " + u8num(imm));
                    if (in.signedCmp &&
                        (cond == ir::Cond::Lt || cond == ir::Cond::Ge)) {
                        int c = (int)(int8_t)(imm & 0xFF);
                        if (c > 0) {
                            if (cond == ir::Cond::Lt) {
                                ins("jp m, " + yes);
                                ins("jp pe, " + yes);
                                ins("jp " + no);
                            } else {
                                ins("jp m, " + no);
                                ins("jp pe, " + no);
                                ins("jp " + yes);
                            }
                        } else {
                            std::string signSet = newLabel("sgn");
                            if (cond == ir::Cond::Lt) {
                                ins("jp m, " + signSet);
                                ins("jp " + no);
                                label(signSet);
                                ins("jp po, " + yes);
                                ins("jp " + no);
                            } else {
                                ins("jp m, " + signSet);
                                ins("jp " + yes);
                                label(signSet);
                                ins("jp pe, " + yes);
                                ins("jp " + no);
                            }
                        }
                        break;
                    }
                    if (!emitConditionBranch(cond, in.signedCmp, yes, no))
                        return false;
                    break;
                }
                case ir::Op::TruthBranch8: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    if (src != ir::Reg::A)
                        ins("ld a, " + ir::regName(src));
                    ins("or a");
                    ins("jp nz, " + labels[(size_t)in.targetBlock]);
                    ins("jp " + labels[(size_t)in.altBlock]);
                    break;
                }
                case ir::Op::CmpBranch16: {
                    ir::Reg left = assignment[(size_t)in.uses[0]];
                    ir::Reg right = assignment[(size_t)in.uses[1]];
                    std::string yes = labels[(size_t)in.targetBlock];
                    std::string no = labels[(size_t)in.altBlock];
                    loadPairToHL(left);
                    if (right == ir::Reg::IX) {
                        ins("push de");
                        ins("push ix");
                        ins("pop de");
                        ins("or a");
                        ins("sbc hl, de");
                        ins("pop de");
                    } else {
                        std::string rn;
                        pairName(right, rn);
                        ins("or a");
                        ins("sbc hl, " + rn);
                    }
                    if (in.signedCmp && in.cmpConst &&
                        (in.cond == ir::Cond::Lt ||
                         in.cond == ir::Cond::Ge)) {
                        int c = (int)(int16_t)(in.imm & 0xFFFF);
                        if (c > 0) {
                            if (in.cond == ir::Cond::Lt) {
                                ins("jp m, " + yes);
                                ins("jp pe, " + yes);
                                ins("jp " + no);
                            } else {
                                ins("jp m, " + no);
                                ins("jp pe, " + no);
                                ins("jp " + yes);
                            }
                            break;
                        }
                        if (c < 0) {
                            std::string signSet = newLabel("sgn");
                            if (in.cond == ir::Cond::Lt) {
                                ins("jp m, " + signSet);
                                ins("jp " + no);
                                label(signSet);
                                ins("jp po, " + yes);
                                ins("jp " + no);
                            } else {
                                ins("jp m, " + signSet);
                                ins("jp " + yes);
                                label(signSet);
                                ins("jp pe, " + yes);
                                ins("jp " + no);
                            }
                            break;
                        }
                    }
                    if (!emitConditionBranch(in.cond, in.signedCmp, yes, no))
                        return false;
                    break;
                }
                case ir::Op::SignBranch16: {
                    ir::Reg value = assignment[(size_t)in.uses[0]];
                    std::string hi, lo;
                    if (!pairBytes(value, hi, lo)) return false;
                    ins("bit 7, " + hi);
                    ins("jp nz, " + labels[(size_t)in.targetBlock]);
                    ins("jp " + labels[(size_t)in.altBlock]);
                    break;
                }
                case ir::Op::TruthBranch16: {
                    ir::Reg src = assignment[(size_t)in.uses[0]];
                    std::string hi, lo;
                    if (pairBytes(src, hi, lo)) {
                        ins("ld a, " + hi);
                        ins("or " + lo);
                    } else {
                        loadPairToHL(src);
                        ins("ld a, h");
                        ins("or l");
                    }
                    ins("jp nz, " + labels[(size_t)in.targetBlock]);
                    ins("jp " + labels[(size_t)in.altBlock]);
                    break;
                }
            }
        }
    }
    return true;
}

bool CodeGen::spillLiveAroundAsm(ir::Function& function) {
    std::vector<ir::AsmPoint> points;
    if (!ir::liveVRegsAtAsm(function, points)) return false;
    if (points.empty()) return true;
    std::unordered_map<long long, std::vector<int>> liveMap;
    for (ir::AsmPoint& p : points) {
        long long key = ((long long)p.block << 32) |
                        (unsigned int)p.inst;
        liveMap[key] = std::move(p.vregs);
    }
    for (int b = 0; b < (int)function.blocks.size(); ++b) {
        std::vector<ir::Inst>& pre = function.blocks[(size_t)b].insts;
        std::vector<ir::Inst> out;
        out.reserve(pre.size() * 3);
        for (int i = 0; i < (int)pre.size(); ++i) {
            long long key = ((long long)b << 32) | (unsigned int)i;
            auto it = liveMap.find(key);
            if (it == liveMap.end()) {
                out.push_back(std::move(pre[(size_t)i]));
                continue;
            }
            std::vector<std::pair<int, std::string>> slots;
            slots.reserve(it->second.size());
            for (int v : it->second) {
                if (v < 0 || v >= (int)function.vregs.size())
                    return false;
                int width = function.vregs[(size_t)v].width;
                std::string label = allocTemp((size_t)width);
                slots.push_back({v, label});
                ir::Inst st;
                st.op = width == 1 ? ir::Op::Store8Operand
                                   : ir::Op::Store16Operand;
                st.uses.push_back(v);
                st.operand = "(" + label + ")";
                out.push_back(std::move(st));
            }
            out.push_back(std::move(pre[(size_t)i]));
            for (const auto& slot : slots) {
                int width = function.vregs[(size_t)slot.first].width;
                ir::Inst ld;
                ld.op = width == 1 ? ir::Op::Init8Operand
                                   : ir::Op::Init16Operand;
                ld.defs.push_back(slot.first);
                ld.operand = "(" + slot.second + ")";
                out.push_back(std::move(ld));
            }
        }
        function.blocks[(size_t)b].insts = std::move(out);
    }
    return true;
}

bool CodeGen::foldIRConstants(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return true;
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<int> byteUseCount((size_t)nv, 0);
    std::vector<char> forced((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int v : in.defs) {
                if (v >= 0 && v < nv) defCount[(size_t)v]++;
            }
            for (int v : in.uses) {
                if (v >= 0 && v < nv) byteUseCount[(size_t)v]++;
            }
            for (const auto& f : in.forced) {
                if (f.first >= 0 && f.first < nv)
                    forced[(size_t)f.first] = 1;
            }
        }
    }
    std::vector<char> isConst8((size_t)nv, 0);
    std::vector<char> isConst16((size_t)nv, 0);
    std::vector<int64_t> constVal((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            if (in.defs.size() != 1) continue;
            int v = in.defs[0];
            if (v < 0 || v >= nv) continue;
            if (forced[(size_t)v] || defCount[(size_t)v] != 1) continue;
            int width = function.vregs[(size_t)v].width;
            if (in.op == ir::Op::Init8Const && width == 1) {
                isConst8[(size_t)v] = 1;
                constVal[(size_t)v] = in.imm & 0xFF;
            } else if (in.op == ir::Op::Init16Const && width == 2) {
                isConst16[(size_t)v] = 1;
                constVal[(size_t)v] = in.imm & 0xFFFF;
            }
        }
    }
    // Direct-address constants.  An Init16Operand with a bare label/number
    // is the address value itself; a parenthesised operand is a memory load.
    // Remember the former so single-use pointer accesses can use the Z80
    // absolute-memory forms instead of first materialising the address in a
    // register pair.
    std::vector<char> isAddress16((size_t)nv, 0);
    std::vector<std::string> address16Operand((size_t)nv);
    auto isRegisterOperand = [](const std::string& s) {
        for (const char* r : {"a", "b", "c", "d", "e", "h", "l",
                              "af", "bc", "de", "hl", "ix", "iy", "sp"}) {
            if (s == r) return true;
        }
        return false;
    };
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            if (in.op != ir::Op::Init16Operand || in.defs.size() != 1 ||
                !in.uses.empty())
                continue;
            int v = in.defs[0];
            if (v < 0 || v >= nv || function.vregs[(size_t)v].width != 2 ||
                defCount[(size_t)v] != 1 ||
                byteUseCount[(size_t)v] != 1)
                continue;
            const std::string& op = in.operand;
            if (op.empty() || op.find('(') != std::string::npos ||
                op.find(')') != std::string::npos ||
                op.find(',') != std::string::npos || isRegisterOperand(op))
                continue;
            isAddress16[(size_t)v] = 1;
            address16Operand[(size_t)v] = op;
        }
    }
    std::vector<char> foldedAddress((size_t)nv, 0);
    std::vector<std::vector<std::string>> loadedByte((size_t)nv);
    std::vector<std::vector<std::string>> storedByte((size_t)nv);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            if (in.op == ir::Op::Init8Operand && in.defs.size() == 1) {
                int v = in.defs[0];
                if (v >= 0 && v < nv)
                    loadedByte[(size_t)v].push_back(in.operand);
            } else if (in.op == ir::Op::Store8Operand &&
                       in.uses.size() == 1) {
                int v = in.uses[0];
                if (v >= 0 && v < nv)
                    storedByte[(size_t)v].push_back(in.operand);
            }
        }
    }
    // A byte operation whose source is loaded from and whose result is stored
    // back to the same direct memory is left as Add8Imm/Sub8Imm so the
    // assembler peephole can turn the read-modify-write sequence into
    // inc/dec (hl).  This is only useful for a simple sequence: if the loaded
    // value is also needed as an old value (post-increment), a register
    // Inc8/Dec8 is better and the memory peephole could not preserve it.
    auto byteMemoryRoundTrip = [&](int src, int dst) {
        if (src < 0 || src >= nv || dst < 0 || dst >= nv)
            return false;
        for (const std::string& mem : loadedByte[(size_t)src]) {
            for (const std::string& stored : storedByte[(size_t)dst]) {
                if (mem == stored) return true;
            }
        }
        return false;
    };
    auto byteMemoryPeephole = [&](const ir::Block& blk,
                                  const ir::Inst& target, int src, int dst) {
        if (!byteMemoryRoundTrip(src, dst)) return false;
        // For an out-of-place increment the loaded value survives as the
        // result of the other uses.  The simple memory peephole cannot keep
        // that old value, so do not give up Inc8/Dec8 for it.
        if (src != dst && byteUseCount[(size_t)src] > 1) return false;
        const ir::Inst* lastDef = nullptr;
        for (const ir::Inst& x : blk.insts) {
            if (&x == &target) break;
            for (int d : x.defs)
                if (d == src) lastDef = &x;
        }
        if (!lastDef || lastDef->op != ir::Op::Init8Operand) return false;
        bool stored = false;
        for (const std::string& mem : storedByte[(size_t)dst])
            if (mem == lastDef->operand) stored = true;
        if (!stored) return false;
        bool afterDef = false;
        for (const ir::Inst& x : blk.insts) {
            if (&x == &target) break;
            if (&x == lastDef) {
                afterDef = true;
                continue;
            }
            if (!afterDef) continue;
            for (int u : x.uses)
                if (u == src) return false;
        }
        return true;
    };
    auto invert = [](ir::Cond c) {
        switch (c) {
            case ir::Cond::Eq: return ir::Cond::Eq;
            case ir::Cond::Ne: return ir::Cond::Ne;
            case ir::Cond::Lt: return ir::Cond::Gt;
            case ir::Cond::Le: return ir::Cond::Ge;
            case ir::Cond::Gt: return ir::Cond::Lt;
            case ir::Cond::Ge: return ir::Cond::Le;
            default: return c;
        }
    };
    auto widthOf = [&](int v) {
        return (v >= 0 && v < nv)
                   ? function.vregs[(size_t)v].width
                   : 0;
    };
    bool changed = false;
    for (ir::Block& b : function.blocks) {
        for (ir::Inst& in : b.insts) {
            if ((in.op == ir::Op::Add8Imm ||
                 in.op == ir::Op::Sub8Imm) &&
                in.imm == 1 && in.defs.size() == 1 &&
                in.uses.size() == 1 &&
                !byteMemoryPeephole(b, in, in.uses[0], in.defs[0]) &&
                widthOf(in.uses[0]) == 1 &&
                widthOf(in.defs[0]) == 1) {
                in.op = in.op == ir::Op::Add8Imm ? ir::Op::Inc8
                                                 : ir::Op::Dec8;
                in.imm = 0;
                changed = true;
                continue;
            }
            bool byteArith =
                in.op == ir::Op::Add8 || in.op == ir::Op::Sub8 ||
                in.op == ir::Op::And8 || in.op == ir::Op::Or8 ||
                in.op == ir::Op::Xor8;
            if (byteArith) {
                if (in.defs.size() != 1 || in.uses.size() != 2) continue;
                int left = in.uses[0];
                int right = in.uses[1];
                if (widthOf(left) != 1 || widthOf(right) != 1 ||
                    widthOf(in.defs[0]) != 1) {
                    continue;
                }
                bool leftConst = isConst8[(size_t)left] != 0;
                bool rightConst = isConst8[(size_t)right] != 0;
                if (in.op == ir::Op::Sub8 && leftConst && !rightConst &&
                    constVal[(size_t)left] == 0) {
                    in.op = ir::Op::Neg8;
                    in.uses = {right};
                    changed = true;
                    continue;
                }
                if (leftConst == rightConst) continue;
                if (leftConst && in.op == ir::Op::Sub8) continue;
                ir::Op immOp = in.op;
                if (in.op == ir::Op::Add8) immOp = ir::Op::Add8Imm;
                else if (in.op == ir::Op::Sub8)
                    immOp = ir::Op::Sub8Imm;
                else if (in.op == ir::Op::And8)
                    immOp = ir::Op::And8Imm;
                else if (in.op == ir::Op::Or8)
                    immOp = ir::Op::Or8Imm;
                else if (in.op == ir::Op::Xor8)
                    immOp = ir::Op::Xor8Imm;
                if (rightConst) {
                    in.op = immOp;
                    in.uses = {left};
                    in.imm = constVal[(size_t)right];
                } else {
                    in.op = immOp;
                    in.uses = {right};
                    in.imm = constVal[(size_t)left];
                }
                if ((in.op == ir::Op::Add8Imm ||
                     in.op == ir::Op::Sub8Imm) &&
                    (in.imm & 0xFF) == 1 &&
                    !byteMemoryPeephole(b, in, in.uses[0],
                                        in.defs[0])) {
                    in.op = in.op == ir::Op::Add8Imm ? ir::Op::Inc8
                                                     : ir::Op::Dec8;
                    in.imm = 0;
                }
                changed = true;
            } else if (in.op == ir::Op::Add16) {
                if (in.defs.size() != 1 || in.uses.size() != 2) continue;
                int left = in.uses[0];
                int right = in.uses[1];
                if (widthOf(left) != 2 || widthOf(right) != 2 ||
                    widthOf(in.defs[0]) != 2) {
                    continue;
                }
                int var = -1;
                int constant = -1;
                if (!isConst16[(size_t)left] &&
                    isConst16[(size_t)right]) {
                    var = left;
                    constant = right;
                } else if (isConst16[(size_t)left] &&
                           !isConst16[(size_t)right]) {
                    var = right;
                    constant = left;
                }
                if (var >= 0) {
                    unsigned cv =
                        (unsigned)constVal[(size_t)constant] & 0xFFFFu;
                    if (cv == 1) {
                        in.op = ir::Op::Inc16;
                        in.uses = {var};
                        changed = true;
                    } else if (cv != 0 && (cv & 0xFFu) == 0) {
                        unsigned hi = (cv >> 8) & 0xFFu;
                        int repeats = hi <= 128 ? (int)hi : 256 - (int)hi;
                        if (repeats >= 1 && repeats <= 4) {
                            in.op = ir::Op::Add16HighImm;
                            in.uses = {var};
                            in.imm = hi <= 128 ? repeats : -repeats;
                            changed = true;
                        }
                    }
                }
            } else if (in.op == ir::Op::Sub16) {
                if (in.defs.size() != 1 || in.uses.size() != 2) continue;
                int left = in.uses[0];
                int right = in.uses[1];
                if (widthOf(left) != 2 || widthOf(right) != 2 ||
                    widthOf(in.defs[0]) != 2) {
                    continue;
                }
                if (!isConst16[(size_t)left] && isConst16[(size_t)right] &&
                    constVal[(size_t)right] == 1) {
                    in.op = ir::Op::Dec16;
                    in.uses = {left};
                    changed = true;
                } else if (!isConst16[(size_t)left] ||
                    isConst16[(size_t)right] ||
                    constVal[(size_t)left] != 0) {
                    continue;
                } else {
                    in.op = ir::Op::Neg16;
                    in.uses = {right};
                    changed = true;
                }
            } else if (in.op == ir::Op::CmpBranch8) {
                if (in.uses.size() != 2 ||
                    in.cond == ir::Cond::Truth) {
                    continue;
                }
                int left = in.uses[0];
                int right = in.uses[1];
                if (widthOf(left) != 1 || widthOf(right) != 1)
                    continue;
                bool leftConst = isConst8[(size_t)left] != 0;
                bool rightConst = isConst8[(size_t)right] != 0;
                if (leftConst == rightConst) continue;
                in.op = ir::Op::CmpBranch8Imm;
                if (rightConst) {
                    in.uses = {left};
                    in.imm = constVal[(size_t)right];
                } else {
                    in.uses = {right};
                    in.imm = constVal[(size_t)left];
                    in.cond = invert(in.cond);
                }
                changed = true;
            } else if (in.op == ir::Op::Move8) {
                if (in.defs.size() != 1 || in.uses.size() != 1)
                    continue;
                int src = in.uses[0];
                if (widthOf(in.defs[0]) != 1 ||
                    widthOf(src) != 1 || !isConst8[(size_t)src]) {
                    continue;
                }
                in.op = ir::Op::Init8Const;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            } else if (in.op == ir::Op::Move16) {
                if (in.defs.size() != 1 || in.uses.size() != 1)
                    continue;
                int src = in.uses[0];
                if (widthOf(in.defs[0]) != 2 ||
                    widthOf(src) != 2 || !isConst16[(size_t)src]) {
                    continue;
                }
                in.op = ir::Op::Init16Const;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            } else if (in.op == ir::Op::SetArgA) {
                if (in.uses.size() != 1) continue;
                int src = in.uses[0];
                if (widthOf(src) != 1 || !isConst8[(size_t)src])
                    continue;
                in.op = ir::Op::SetArgAImm;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            } else if (in.op == ir::Op::SetArgHL) {
                if (in.uses.size() != 1) continue;
                int src = in.uses[0];
                if (widthOf(src) != 2 || !isConst16[(size_t)src])
                    continue;
                in.op = ir::Op::SetArgHLImm;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            } else if (in.op == ir::Op::Return8) {
                if (in.uses.size() != 1) continue;
                int src = in.uses[0];
                if (widthOf(src) != 1 || !isConst8[(size_t)src])
                    continue;
                in.op = ir::Op::Return8Imm;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            } else if (in.op == ir::Op::Return16) {
                if (in.uses.size() != 1) continue;
                int src = in.uses[0];
                if (widthOf(src) != 2 || !isConst16[(size_t)src])
                    continue;
                in.op = ir::Op::Return16Imm;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            } else if (in.op == ir::Op::Load8 ||
                       in.op == ir::Op::Load8Ptr ||
                       in.op == ir::Op::Load16Ptr) {
                if (in.uses.size() != 1) continue;
                int ptr = in.uses[0];
                if (ptr < 0 || ptr >= nv || !isAddress16[(size_t)ptr])
                    continue;
                in.op = in.op == ir::Op::Load16Ptr ? ir::Op::Init16Operand
                                                   : ir::Op::Init8Operand;
                in.operand = "(" + address16Operand[(size_t)ptr] + ")";
                in.uses.clear();
                foldedAddress[(size_t)ptr] = 1;
                changed = true;
            } else if (in.op == ir::Op::Store8 ||
                       in.op == ir::Op::Store8Ptr ||
                       in.op == ir::Op::Store16Ptr) {
                if (in.uses.size() != 2) continue;
                int ptr = in.uses[0];
                if (ptr < 0 || ptr >= nv || !isAddress16[(size_t)ptr])
                    continue;
                in.op = in.op == ir::Op::Store16Ptr ? ir::Op::Store16Operand
                                                    : ir::Op::Store8Operand;
                in.uses.erase(in.uses.begin());
                in.operand = "(" + address16Operand[(size_t)ptr] + ")";
                foldedAddress[(size_t)ptr] = 1;
                changed = true;
            } else if (in.op == ir::Op::Store8Operand) {
                if (in.uses.size() != 1) continue;
                int src = in.uses[0];
                if (widthOf(src) != 1 || !isConst8[(size_t)src])
                    continue;
                in.op = ir::Op::Store8OperandImm;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            } else if (in.op == ir::Op::Store16Operand) {
                if (in.uses.size() != 1) continue;
                int src = in.uses[0];
                if (widthOf(src) != 2 || !isConst16[(size_t)src])
                    continue;
                in.op = ir::Op::Store16OperandImm;
                in.uses.clear();
                in.imm = constVal[(size_t)src];
                changed = true;
            }
        }
    }
    (void)changed;
    std::vector<int> useCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int v : in.uses) {
                if (v >= 0 && v < nv) useCount[(size_t)v]++;
            }
        }
    }
    for (ir::Block& b : function.blocks) {
        std::vector<ir::Inst> out;
        out.reserve(b.insts.size());
        for (ir::Inst& in : b.insts) {
            if (in.defs.size() == 1) {
                int v = in.defs[0];
                bool deadConst = false;
                if (v >= 0 && v < nv &&
                    defCount[(size_t)v] == 1 &&
                    useCount[(size_t)v] == 0) {
                    if (in.op == ir::Op::Init8Const &&
                        isConst8[(size_t)v]) {
                        deadConst = true;
                    } else if (in.op == ir::Op::Init16Const &&
                               isConst16[(size_t)v]) {
                        deadConst = true;
                    } else if (in.op == ir::Op::Init16Operand &&
                               foldedAddress[(size_t)v]) {
                        deadConst = true;
                    }
                }
                if (deadConst) continue;
            }
            out.push_back(std::move(in));
        }
        b.insts = std::move(out);
    }
    return true;
}

// Eliminate redundant pure computations and pointer loads.  Availability is
// propagated through edges whose destination block has exactly one
// predecessor; blocks with several predecessors start from an empty set.
// That is deliberately conservative (it never claims a value is available at
// a join), but it catches the common "condition + body" pattern where the body
// recomputes the expression already loaded by the condition.
bool CodeGen::foldIRExpressions(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    if (nv == 0 || nb == 0) return true;

    int totalInsts = 0;
    for (const ir::Block& b : function.blocks)
        totalInsts += (int)b.insts.size();

    auto isCSEOp = [](ir::Op op) {
        switch (op) {
            case ir::Op::Add8:
            case ir::Op::Sub8:
            case ir::Op::And8:
            case ir::Op::Or8:
            case ir::Op::Xor8:
            case ir::Op::Shl8:
            case ir::Op::Shr8:
            case ir::Op::Sar8:
            case ir::Op::Mul8:
            case ir::Op::DivU8:
            case ir::Op::DivS8:
            case ir::Op::ModU8:
            case ir::Op::ModS8:
            case ir::Op::Neg8:
            case ir::Op::Not8:
            case ir::Op::Add8Imm:
            case ir::Op::Sub8Imm:
            case ir::Op::And8Imm:
            case ir::Op::Or8Imm:
            case ir::Op::Xor8Imm:
            case ir::Op::Inc8:
            case ir::Op::Dec8:
            case ir::Op::Inc16:
            case ir::Op::Dec16:
            case ir::Op::ZeroExtend8:
            case ir::Op::SignExtend8:
            case ir::Op::Truncate16To8:
            case ir::Op::HighByte16To8:
            case ir::Op::Add16HighImm:
            case ir::Op::Add16:
            case ir::Op::Sub16:
            case ir::Op::And16:
            case ir::Op::Or16:
            case ir::Op::Xor16:
            case ir::Op::Shl16:
            case ir::Op::Shr16:
            case ir::Op::Sar16:
            case ir::Op::Mul16:
            case ir::Op::DivU16:
            case ir::Op::DivS16:
            case ir::Op::ModU16:
            case ir::Op::ModS16:
            case ir::Op::Neg16:
            case ir::Op::Not16:
            case ir::Op::Load8Ptr:
            case ir::Op::Load16Ptr:
                return true;
            default:
                return false;
        }
    };

    auto isLoad = [](ir::Op op) {
        return op == ir::Op::Load8Ptr || op == ir::Op::Load16Ptr;
    };

    auto writesMemory = [](const ir::Inst& in) {
        switch (in.op) {
            case ir::Op::Store8:
            case ir::Op::Store8Ptr:
            case ir::Op::Store16Ptr:
            case ir::Op::Store8Operand:
            case ir::Op::Store16Operand:
            case ir::Op::Store8OperandImm:
            case ir::Op::Store16OperandImm:
            case ir::Op::CopyBlock:
            case ir::Op::CopyBlockAddr:
            case ir::Op::FillBlockZero:
            case ir::Op::Call:
            case ir::Op::CallIndirectBC:
                return true;
            case ir::Op::AsmBlock:
                return !in.asmPure;
            case ir::Op::In8:
            case ir::Op::Out8:
            case ir::Op::Di:
            case ir::Op::Ei:
            case ir::Op::Halt:
            case ir::Op::And8PtrPostInc:
            case ir::Op::Or8PtrPostInc:
            case ir::Op::Xor8PtrPostInc:
            case ir::Op::And8Ptr:
            case ir::Op::Or8Ptr:
            case ir::Op::Xor8Ptr:
            case ir::Op::AddPairByReg8:
                return true;
            default:
                return false;
        }
    };

    auto commutative = [](ir::Op op) {
        switch (op) {
            case ir::Op::Add8:
            case ir::Op::And8:
            case ir::Op::Or8:
            case ir::Op::Xor8:
            case ir::Op::Mul8:
            case ir::Op::Add16:
            case ir::Op::And16:
            case ir::Op::Or16:
            case ir::Op::Xor16:
            case ir::Op::Mul16:
                return true;
            default:
                return false;
        }
    };

    struct CandInfo {
        bool candidate = false;
        bool memory = false;
        int result = -1;
        std::string key;
        std::vector<int> operands;
    };

    for (int round = 0; round <= totalInsts; ++round) {
        std::vector<int> defCount((size_t)nv, 0);
        std::vector<char> forcedVReg((size_t)nv, 0);
        for (const ir::Block& b : function.blocks) {
            for (const ir::Inst& in : b.insts) {
                for (int d : in.defs)
                    if (d >= 0 && d < nv) defCount[(size_t)d]++;
                for (const auto& f : in.forced)
                    if (f.first >= 0 && f.first < nv)
                        forcedVReg[(size_t)f.first] = 1;
            }
        }

        std::vector<char> isConst((size_t)nv, 0);
        std::vector<int> constWidth((size_t)nv, 0);
        std::vector<int64_t> constVal((size_t)nv, 0);
        for (const ir::Block& b : function.blocks) {
            for (const ir::Inst& in : b.insts) {
                if (in.defs.size() != 1) continue;
                int v = in.defs[0];
                if (v < 0 || v >= nv || forcedVReg[(size_t)v] ||
                    defCount[(size_t)v] != 1)
                    continue;
                int width = function.vregs[(size_t)v].width;
                if (in.op == ir::Op::Init8Const && width == 1) {
                    isConst[(size_t)v] = 1;
                    constWidth[(size_t)v] = 1;
                    constVal[(size_t)v] = in.imm & 0xFF;
                } else if (in.op == ir::Op::Init16Const && width == 2) {
                    isConst[(size_t)v] = 1;
                    constWidth[(size_t)v] = 2;
                    constVal[(size_t)v] = in.imm & 0xFFFF;
                }
            }
        }

        auto token = [&](int v) {
            if (v >= 0 && v < nv && isConst[(size_t)v]) {
                return std::string("c") + std::to_string(constWidth[(size_t)v]) +
                       ":" + std::to_string(constVal[(size_t)v]);
            }
            return std::string("v") + std::to_string(v);
        };

        std::vector<std::vector<CandInfo>> infos((size_t)nb);
        std::vector<CandInfo> byVReg((size_t)nv);
        for (int b = 0; b < nb; ++b) {
            infos[(size_t)b].resize(function.blocks[(size_t)b].insts.size());
            for (size_t i = 0; i < function.blocks[(size_t)b].insts.size();
                 ++i) {
                const ir::Inst& in = function.blocks[(size_t)b].insts[i];
                CandInfo ci;
                if (in.defs.size() == 1 && isCSEOp(in.op)) {
                    int d = in.defs[0];
                    bool bad = d < 0 || d >= nv ||
                               defCount[(size_t)d] != 1 ||
                               forcedVReg[(size_t)d] || !in.forced.empty();
                    if (!bad) {
                        for (int u : in.uses) {
                            if (u == d || (u >= 0 && u < nv &&
                                           forcedVReg[(size_t)u])) {
                                bad = true;
                                break;
                            }
                        }
                    }
                    if (!bad) {
                        ci.candidate = true;
                        ci.memory = isLoad(in.op);
                        ci.result = d;
                        ci.operands = in.uses;
                        std::vector<std::string> toks;
                        for (int u : in.uses) toks.push_back(token(u));
                        if (commutative(in.op) && toks.size() == 2)
                            std::sort(toks.begin(), toks.end());
                        std::string key = std::to_string((int)in.op) + "|" +
                                          std::to_string(
                                              function.vregs[(size_t)d].width) +
                                          "|";
                        for (const std::string& t : toks) key += t + ",";
                        key += "|i" + std::to_string(in.imm);
                        key += "|o" + std::to_string(in.operand.size()) + ":" +
                               in.operand;
                        key += "|p" + std::to_string(in.operand2.size()) + ":" +
                               in.operand2;
                        key += "|c" + std::to_string((int)in.cond) +
                               (in.signedCmp ? "s1" : "s0");
                        ci.key = key;
                    }
                }
                infos[(size_t)b][i] = ci;
                if (ci.candidate) byVReg[(size_t)ci.result] = ci;
            }
        }

        std::vector<std::vector<int>> preds((size_t)nb);
        for (int b = 0; b < nb; ++b) {
            for (int s : function.blocks[(size_t)b].succ)
                if (s >= 0 && s < nb) preds[(size_t)s].push_back(b);
        }
        std::vector<char> reachable((size_t)nb, 0);
        {
            std::vector<int> stack;
            stack.push_back(0);
            reachable[0] = 1;
            while (!stack.empty()) {
                int b = stack.back();
                stack.pop_back();
                for (int s : function.blocks[(size_t)b].succ) {
                    if (s >= 0 && s < nb && !reachable[(size_t)s]) {
                        reachable[(size_t)s] = 1;
                        stack.push_back(s);
                    }
                }
            }
        }

        using Avail = std::unordered_map<std::string, int>;
        std::vector<Avail> in((size_t)nb), out((size_t)nb);
        std::vector<std::unordered_set<int>> blockUsed((size_t)nb);
        for (int b = 0; b < nb; ++b) {
            for (const ir::Inst& in : function.blocks[(size_t)b].insts)
                for (int u : in.uses)
                    if (u >= 0 && u < nv) blockUsed[(size_t)b].insert(u);
        }
        auto killVReg = [&](Avail& a, int v) {
            for (auto it = a.begin(); it != a.end();) {
                int r = it->second;
                bool kill = (r == v);
                if (!kill && r >= 0 && r < nv) {
                    const CandInfo& ci = byVReg[(size_t)r];
                    for (int u : ci.operands) {
                        if (u == v) {
                            kill = true;
                            break;
                        }
                    }
                }
                if (kill)
                    it = a.erase(it);
                else
                    ++it;
            }
        };
        auto killMemory = [&](Avail& a) {
            for (auto it = a.begin(); it != a.end();) {
                int r = it->second;
                if (r >= 0 && r < nv && byVReg[(size_t)r].memory)
                    it = a.erase(it);
                else
                    ++it;
            }
        };
        auto transfer = [&](const Avail& start, int b) {
            Avail a = start;
            for (size_t i = 0; i < function.blocks[(size_t)b].insts.size();
                 ++i) {
                const ir::Inst& in = function.blocks[(size_t)b].insts[i];
                for (int d : in.defs) killVReg(a, d);
                if (writesMemory(in)) killMemory(a);
                const CandInfo& ci = infos[(size_t)b][i];
                if (ci.candidate) a[ci.key] = ci.result;
            }
            // Carrying a loaded value through an intervening conditional
            // block that does not use it forces the allocator to preserve it
            // across the other branch (or to spill it).  Reloading in the
            // later block is cheaper for this pattern; keep the candidate
            // when the block itself uses it.
            if (function.blocks[(size_t)b].succ.size() > 1) {
                for (auto it = a.begin(); it != a.end();) {
                    int r = it->second;
                    auto old = start.find(it->first);
                    if (r >= 0 && r < nv &&
                        byVReg[(size_t)r].memory &&
                        old != start.end() && old->second == r &&
                        blockUsed[(size_t)b].count(r) == 0) {
                        it = a.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            return a;
        };

        for (int pass = 0; pass < nb + 2; ++pass) {
            bool changed = false;
            for (int b = 0; b < nb; ++b) {
                Avail nextIn;
                if (b != 0 && reachable[(size_t)b] &&
                    preds[(size_t)b].size() == 1) {
                    int p = preds[(size_t)b][0];
                    if (reachable[(size_t)p]) nextIn = out[(size_t)p];
                }
                Avail nextOut = transfer(nextIn, b);
                if (nextIn != in[(size_t)b] ||
                    nextOut != out[(size_t)b]) {
                    in[(size_t)b] = std::move(nextIn);
                    out[(size_t)b] = std::move(nextOut);
                    changed = true;
                }
            }
            if (!changed) break;
        }

        bool found = false;
        int matchBlock = -1, matchInst = -1, matchDef = -1, matchValue = -1;
        for (int b = 0; b < nb && !found; ++b) {
            if (!reachable[(size_t)b]) continue;
            Avail avail = in[(size_t)b];
            for (size_t i = 0; i < function.blocks[(size_t)b].insts.size();
                 ++i) {
                const ir::Inst& in = function.blocks[(size_t)b].insts[i];
                for (int d : in.defs) killVReg(avail, d);
                if (writesMemory(in)) killMemory(avail);
                const CandInfo& ci = infos[(size_t)b][i];
                if (!ci.candidate) continue;
                auto it = avail.find(ci.key);
                if (it != avail.end() && it->second != ci.result) {
                    int v = it->second;
                    if (v >= 0 && v < nv && defCount[(size_t)v] == 1 &&
                        byVReg[(size_t)v].candidate &&
                        function.vregs[(size_t)v].width ==
                            function.vregs[(size_t)ci.result].width) {
                        found = true;
                        matchBlock = b;
                        matchInst = (int)i;
                        matchDef = ci.result;
                        matchValue = v;
                        break;
                    }
                }
                avail[ci.key] = ci.result;
            }
        }
        if (!found) return true;

        for (ir::Block& b : function.blocks) {
            for (ir::Inst& in : b.insts) {
                for (int& u : in.uses)
                    if (u == matchDef) u = matchValue;
            }
        }
        auto& list = function.blocks[(size_t)matchBlock].insts;
        if (matchInst < 0 || matchInst >= (int)list.size() ||
            list[(size_t)matchInst].defs.size() != 1 ||
            list[(size_t)matchInst].defs[0] != matchDef) {
            return true;
        }
        list.erase(list.begin() + matchInst);
    }
    return true;
}

// The byte/word arithmetic templates load the left operand into the
// accumulator (A or HL) and leave the result there; the right operand is
// forbidden in that register.  If the right operand is defined by an
// instruction that clobbers the accumulator, the left operand is also
// forced out of it, so neither operand can use the accumulator.  For a
// commutative operation, swap the operands in that case.
bool CodeGen::foldIRCommutative(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return true;
    // For a 16x16 multiply the multiplier (the DE input) controls how many
    // bits the runtime loop has to scan.  Put a zero-extended byte operand
    // there when possible: the helper can then take its eight-iteration
    // byte-multiplier fast path even if the other operand is truly 16-bit.
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<ir::Op> singleDefOp((size_t)nv, ir::Op::Store8);
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts)
            for (int d : in.defs)
                if (d >= 0 && d < nv) {
                    defCount[(size_t)d]++;
                    singleDefOp[(size_t)d] = in.op;
                }
    auto knownNarrow = [&](int v) {
        return v >= 0 && v < nv && defCount[(size_t)v] == 1 &&
               singleDefOp[(size_t)v] == ir::Op::ZeroExtend8;
    };
    auto commutative = [](ir::Op op) {
        switch (op) {
            case ir::Op::Add8:
            case ir::Op::And8:
            case ir::Op::Or8:
            case ir::Op::Xor8:
            case ir::Op::Mul8:
            case ir::Op::Add16:
            case ir::Op::And16:
            case ir::Op::Or16:
            case ir::Op::Xor16:
            case ir::Op::Mul16:
                return true;
            default:
                return false;
        }
    };
    for (ir::Block& b : function.blocks) {
        const int n = (int)b.insts.size();
        // The latest definition before the current instruction is what matters
        // here.  A variable can be assigned several times in the same block;
        // the earlier implementation skipped every such operand, even though
        // the definition that reaches this operation is known.
        std::vector<int> lastDef((size_t)nv, -1);
        for (int i = 0; i < n; ++i) {
            ir::Inst& in = b.insts[(size_t)i];
            int left = -1, right = -1;
            if (commutative(in.op) && in.uses.size() == 2) {
                left = in.uses[0];
                right = in.uses[1];
            }
            int width = 0;
            bool swap = false;
            if (left != right && left >= 0 && right >= 0 && left < nv &&
                right < nv) {
                width = function.vregs[(size_t)left].width;
                if ((width == 1 || width == 2) &&
                    function.vregs[(size_t)right].width == width) {
                    bool definesOperand = false;
                    for (int d : in.defs) {
                        if (d == left || d == right) {
                            definesOperand = true;
                            break;
                        }
                    }
                    int leftDef = lastDef[(size_t)left];
                    int rightDef = lastDef[(size_t)right];
                    bool rightLater = rightDef >= 0 &&
                                      (leftDef < 0 || rightDef > leftDef);
                    if (!definesOperand && rightLater) {
                        const ir::Inst& defIn = b.insts[(size_t)rightDef];
                        if (width == 2 ? ir::clobbersHL(defIn)
                                       : ir::clobbersA(defIn)) {
                            swap = true;
                        }
                    }
                }
                if (in.op == ir::Op::Mul16) {
                    bool ln = knownNarrow(left);
                    bool rn = knownNarrow(right);
                    if (ln && !rn) swap = true;
                    else if (rn && !ln) swap = false;
                }
            }
            if (swap) std::swap(in.uses[0], in.uses[1]);
            for (int d : in.defs) {
                if (d >= 0 && d < nv) lastDef[(size_t)d] = i;
            }
        }
    }
    return true;
}

// A local copy of a still-available vreg is usually an artifact of assignment
// lowering.  When the destination has no uses outside this block, replace the
// uses that see this copy with the source and delete the Move.  Unlike a
// defCount==1 copy fold this also handles mutable locals whose earlier value
// was used before this assignment.
bool CodeGen::foldIRMoves(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return true;
    auto contains = [](const std::vector<int>& v, int x) {
        for (int u : v)
            if (u == x) return true;
        return false;
    };
    std::vector<char> forcedVReg((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (const auto& f : in.forced)
                if (f.first >= 0 && f.first < nv)
                    forcedVReg[(size_t)f.first] = 1;
        }
    }
    const int nb = (int)function.blocks.size();
    std::vector<char> cyclic((size_t)nb, 0);
    for (int b = 0; b < nb; ++b) {
        std::vector<int> stack;
        for (int s : function.blocks[(size_t)b].succ)
            if (s >= 0 && s < nb) stack.push_back(s);
        std::vector<char> seen((size_t)nb, 0);
        seen[(size_t)b] = 1;
        while (!stack.empty()) {
            int s = stack.back();
            stack.pop_back();
            if (s == b) {
                cyclic[(size_t)b] = 1;
                break;
            }
            if (s < 0 || s >= nb || seen[(size_t)s]) continue;
            seen[(size_t)s] = 1;
            for (int nxt : function.blocks[(size_t)s].succ)
                if (nxt >= 0 && nxt < nb) stack.push_back(nxt);
        }
    }

    for (;;) {
        bool removed = false;
        for (int bi = 0;
             bi < (int)function.blocks.size() && !removed; ++bi) {
            auto& insts = function.blocks[(size_t)bi].insts;
            for (int i = 0; i < (int)insts.size() && !removed; ++i) {
                const ir::Inst& mv = insts[(size_t)i];
                if ((mv.op != ir::Op::Move8 && mv.op != ir::Op::Move16) ||
                    mv.defs.size() != 1 || mv.uses.size() != 1 ||
                    !mv.forced.empty())
                    continue;
                int t = mv.defs[0];
                int s = mv.uses[0];
                if (t < 0 || t >= nv || s < 0 || s >= nv || t == s)
                    continue;
                int width = function.vregs[(size_t)t].width;
                if ((width != 1 && width != 2) ||
                    function.vregs[(size_t)s].width != width)
                    continue;
                if (forcedVReg[(size_t)t] || forcedVReg[(size_t)s])
                    continue;

                // A use earlier in the same block can be reached again via
                // the loop back-edge.  Replacing this Move with its source
                // would leave that use reading the previous iteration's
                // value, so treat such a Move as loop-carried and keep it.
                bool usedEarlierHere = false;
                for (int j = 0; j < i; ++j) {
                    if (contains(insts[(size_t)j].uses, t)) {
                        usedEarlierHere = true;
                        break;
                    }
                }
                if (usedEarlierHere && cyclic[(size_t)bi]) continue;

                bool usedElsewhere = false;
                for (int b2 = 0;
                     b2 < (int)function.blocks.size() && !usedElsewhere;
                     ++b2) {
                    if (b2 == bi) continue;
                    for (const ir::Inst& in :
                         function.blocks[(size_t)b2].insts) {
                        if (contains(in.uses, t)) {
                            usedElsewhere = true;
                            break;
                        }
                    }
                }
                if (usedElsewhere) continue;

                struct UseSite { int inst; int use; };
                std::vector<UseSite> sites;
                bool ok = true;
                for (int j = i + 1; j < (int)insts.size(); ++j) {
                    const ir::Inst& in = insts[(size_t)j];
                    if (contains(in.defs, s)) {
                        ok = false;
                        break;
                    }
                    if (contains(in.defs, t)) {
                        if (contains(in.uses, t)) ok = false;
                        break;
                    }
                    for (int ui = 0; ui < (int)in.uses.size(); ++ui) {
                        if (in.uses[(size_t)ui] == t)
                            sites.push_back({j, ui});
                    }
                }
                if (!ok) continue;

                for (const UseSite& site : sites)
                    insts[(size_t)site.inst].uses[(size_t)site.use] = s;
                insts.erase(insts.begin() + i);
                removed = true;
            }
        }
        if (!removed) break;
    }
    return true;
}

// Move an in-place pointer update after the uses of the copy that was made
// for a post-increment expression.  For
//
//     t = p; p++; ... load/store through t ...
//
// the load/store can use p directly before the increment, so t disappears.
// This is what lets a loop such as *dst++ = *src++ keep both pointers, the
// count and the byte in HL/DE/BC/A without spilling.
bool CodeGen::foldPostIncrements(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return true;
    int totalInsts = 0;
    for (const ir::Block& b : function.blocks)
        totalInsts += (int)b.insts.size();

    auto contains = [](const std::vector<int>& v, int x) {
        for (int y : v)
            if (y == x) return true;
        return false;
    };

    for (int round = 0; round <= totalInsts; ++round) {
        std::vector<int> defCount((size_t)nv, 0);
        std::vector<char> forcedVReg((size_t)nv, 0);
        for (const ir::Block& b : function.blocks) {
            for (const ir::Inst& in : b.insts) {
                for (int d : in.defs)
                    if (d >= 0 && d < nv) defCount[(size_t)d]++;
                for (const auto& f : in.forced)
                    if (f.first >= 0 && f.first < nv)
                        forcedVReg[(size_t)f.first] = 1;
            }
        }

        bool changed = false;
        for (int bi = 0; bi < (int)function.blocks.size() && !changed; ++bi) {
            auto& insts = function.blocks[(size_t)bi].insts;
            for (int i = 0; i < (int)insts.size() && !changed; ++i) {
                const ir::Inst& mv = insts[(size_t)i];
                if (mv.op != ir::Op::Move16 || mv.defs.size() != 1 ||
                    mv.uses.size() != 1 || !mv.forced.empty())
                    continue;
                int t = mv.defs[0];
                int p = mv.uses[0];
                if (t < 0 || t >= nv || p < 0 || p >= nv || t == p)
                    continue;
                if (defCount[(size_t)t] != 1 || forcedVReg[(size_t)t] ||
                    forcedVReg[(size_t)p])
                    continue;
                if (function.vregs[(size_t)t].width != 2 ||
                    function.vregs[(size_t)p].width != 2)
                    continue;

                // The dead-after-value copy must only be used in this block.
                int lastT = -1;
                bool allUsesHere = true;
                for (int b2 = 0;
                     b2 < (int)function.blocks.size() && allUsesHere; ++b2) {
                    const auto& other = function.blocks[(size_t)b2].insts;
                    for (int k = 0; k < (int)other.size(); ++k) {
                        if (!contains(other[(size_t)k].uses, t)) continue;
                        if (b2 != bi) {
                            allUsesHere = false;
                            break;
                        }
                        if (k > lastT) lastT = k;
                    }
                }
                if (!allUsesHere || lastT < 0) continue;
                // A terminator cannot be crossed.  The last instruction of a
                // valid block is its terminator.
                if (lastT >= (int)insts.size() - 1) continue;

                int j = -1;
                for (int k = i + 1; k < (int)insts.size(); ++k) {
                    if (contains(insts[(size_t)k].defs, p)) {
                        j = k;
                        break;
                    }
                }
                if (j < 0) continue;
                const ir::Inst& upd = insts[(size_t)j];
                if (upd.defs.size() != 1 || upd.uses.size() != 1 ||
                    upd.defs[0] != p || upd.uses[0] != p ||
                    !upd.forced.empty())
                    continue;
                if (upd.op != ir::Op::Inc16 && upd.op != ir::Op::Dec16)
                    continue;

                if (lastT > j) {
                    bool conflict = false;
                    for (int k = j + 1; k <= lastT; ++k) {
                        if (contains(insts[(size_t)k].uses, p) ||
                            contains(insts[(size_t)k].defs, p)) {
                            conflict = true;
                            break;
                        }
                    }
                    if (conflict) continue;
                    ir::Inst moved = std::move(insts[(size_t)j]);
                    insts.erase(insts.begin() + j);
                    insts.insert(insts.begin() + lastT, std::move(moved));
                }

                for (ir::Block& b2 : function.blocks) {
                    for (ir::Inst& in2 : b2.insts) {
                        for (int& u : in2.uses)
                            if (u == t) u = p;
                    }
                }
                insts.erase(insts.begin() + i);
                changed = true;
            }
        }
        if (!changed) return true;
    }
    return true;
}

// Reduce constant integer multiplication to shifts and additions, and drop
// Add16/Add8 operands whose value is a known zero constant.  The old runtime
// call also had to save/restore its operands around every use; the inline
// shift/add sequence needs neither BC nor DE as a call-clobbered scratch.
bool CodeGen::foldIRStrengthReduce(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return true;
    std::vector<int> defCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int d : in.defs)
                if (d >= 0 && d < nv) defCount[(size_t)d]++;
        }
    }
    std::vector<char> isConst((size_t)nv, 0);
    std::vector<int64_t> constValue((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            if (in.defs.size() != 1 || in.defs[0] < 0 ||
                in.defs[0] >= nv || defCount[(size_t)in.defs[0]] != 1)
                continue;
            int d = in.defs[0];
            if (in.op == ir::Op::Init8Const &&
                function.vregs[(size_t)d].width == 1) {
                isConst[(size_t)d] = 1;
                constValue[(size_t)d] = in.imm & 0xFF;
            } else if (in.op == ir::Op::Init16Const &&
                       function.vregs[(size_t)d].width == 2) {
                isConst[(size_t)d] = 1;
                constValue[(size_t)d] = in.imm & 0xFFFF;
            }
        }
    }

    auto addVReg = [&](int width) {
        int id = (int)function.vregs.size();
        ir::VReg v;
        v.width = width;
        function.vregs.push_back(v);
        return id;
    };
    auto makeMove = [](int dst, int src, int width) {
        ir::Inst in;
        in.op = width == 1 ? ir::Op::Move8 : ir::Op::Move16;
        in.defs.push_back(dst);
        in.uses.push_back(src);
        return in;
    };
    auto makeConst = [](int dst, int width) {
        ir::Inst in;
        in.op = width == 1 ? ir::Op::Init8Const : ir::Op::Init16Const;
        in.defs.push_back(dst);
        in.imm = 0;
        return in;
    };
    auto makeShl = [](int dst, int src, int count, int width) {
        ir::Inst in;
        in.op = width == 1 ? ir::Op::Shl8 : ir::Op::Shl16;
        in.defs.push_back(dst);
        in.uses.push_back(src);
        in.imm = count;
        return in;
    };
    auto makeAdd = [](int dst, int left, int right, int width) {
        ir::Inst in;
        in.op = width == 1 ? ir::Op::Add8 : ir::Op::Add16;
        in.defs.push_back(dst);
        in.uses.push_back(left);
        in.uses.push_back(right);
        return in;
    };

    bool changed = false;
    for (ir::Block& block : function.blocks) {
        std::vector<ir::Inst> out;
        out.reserve(block.insts.size());
        for (ir::Inst& in : block.insts) {
            const bool mul8 = in.op == ir::Op::Mul8;
            const bool mul16 = in.op == ir::Op::Mul16;
            const bool add8 = in.op == ir::Op::Add8;
            const bool add16 = in.op == ir::Op::Add16;
            if ((!mul8 && !mul16 && !add8 && !add16) ||
                in.defs.size() != 1 || in.uses.size() != 2) {
                out.push_back(std::move(in));
                continue;
            }
            const int width = (mul8 || add8) ? 1 : 2;
            const int dst = in.defs[0];
            const int left = in.uses[0];
            const int right = in.uses[1];
            if (add8 || add16) {
                // x + x is a one-bit left shift.  For the 16-bit case this
                // exposes the native `add hl,hl` and, more importantly, stops
                // the allocator from materialising a second copy of x just to
                // feed the add.  This is an algebraic IR fold, not a late
                // instruction-text pattern.
                if (add16 && left == right) {
                    ir::Inst sh;
                    sh.op = ir::Op::Shl16;
                    sh.defs.push_back(dst);
                    sh.uses.push_back(left);
                    sh.imm = 1;
                    out.push_back(std::move(sh));
                    changed = true;
                    continue;
                }
                int other = -1;
                if (left >= 0 && left < nv && isConst[(size_t)left] &&
                    constValue[(size_t)left] == 0) {
                    other = right;
                } else if (right >= 0 && right < nv &&
                           isConst[(size_t)right] &&
                           constValue[(size_t)right] == 0) {
                    other = left;
                }
                if (other >= 0 && other < (int)function.vregs.size() &&
                    function.vregs[(size_t)other].width == width) {
                    if (dst != other)
                        out.push_back(makeMove(dst, other, width));
                    changed = true;
                    continue;
                }
                out.push_back(std::move(in));
                continue;
            }

            int var = -1;
            unsigned value = 0;
            if (right >= 0 && right < nv && isConst[(size_t)right] &&
                function.vregs[(size_t)right].width == width) {
                var = left;
                value = (unsigned)constValue[(size_t)right];
            } else if (left >= 0 && left < nv && isConst[(size_t)left] &&
                       function.vregs[(size_t)left].width == width) {
                var = right;
                value = (unsigned)constValue[(size_t)left];
            }
            if (var < 0 || var >= (int)function.vregs.size() ||
                function.vregs[(size_t)var].width != width) {
                out.push_back(std::move(in));
                continue;
            }
            value &= width == 1 ? 0xFFu : 0xFFFFu;
            const size_t savedVRegs = function.vregs.size();
            std::vector<ir::Inst> seq;
            std::function<int(int, unsigned, int)> build =
                [&](int src, unsigned c, int want) -> int {
                    if (c == 0) {
                        int d = want >= 0 ? want : addVReg(width);
                        seq.push_back(makeConst(d, width));
                        return d;
                    }
                    if (c == 1) {
                        if (want >= 0 && want != src)
                            seq.push_back(makeMove(want, src, width));
                        return want >= 0 ? want : src;
                    }
                    if ((c & (c - 1)) == 0) {
                        int shift = 0;
                        while ((1u << shift) < c) ++shift;
                        int d = want >= 0 ? want : addVReg(width);
                        seq.push_back(makeShl(d, src, shift, width));
                        return d;
                    }
                    if ((c & 1u) == 0) {
                        int t = build(src, c / 2, -1);
                        int d = want >= 0 ? want : addVReg(width);
                        seq.push_back(makeShl(d, t, 1, width));
                        return d;
                    }
                    int t = build(src, c - 1, -1);
                    int d = want >= 0 ? want : addVReg(width);
                    seq.push_back(makeAdd(d, t, src, width));
                    return d;
                };
            int result = build(var, value, dst);
            if (result == dst && seq.size() <= 12) {
                for (ir::Inst& ni : seq) out.push_back(std::move(ni));
                changed = true;
            } else {
                function.vregs.resize(savedVRegs);
                out.push_back(std::move(in));
            }
        }
        block.insts.swap(out);
    }
    (void)changed;
    return true;
}

// (u8)(x >> 8) is just the high byte of x.  The ordinary shift template
// builds the result in HL and then extracts its low byte, producing a long
// chain of byte copies.  Lower the pattern to a direct high-byte extraction
// when the shift has a constant count and its result has no other users.
bool CodeGen::foldIRByteExtracts(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return true;
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<int> useCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int v : in.defs)
                if (v >= 0 && v < nv) defCount[(size_t)v]++;
            for (int v : in.uses)
                if (v >= 0 && v < nv) useCount[(size_t)v]++;
        }
    }
    for (;;) {
        bool changed = false;
        for (ir::Block& b : function.blocks) {
            auto& insts = b.insts;
            for (size_t i = 0; i < insts.size(); ++i) {
                ir::Inst& tr = insts[i];
                if (tr.op != ir::Op::Truncate16To8 || tr.defs.size() != 1 ||
                    tr.uses.size() != 1)
                    continue;
                int d = tr.defs[0];
                int s = tr.uses[0];
                if (d < 0 || d >= nv || s < 0 || s >= nv) continue;
                if (function.vregs[(size_t)d].width != 1 ||
                    function.vregs[(size_t)s].width != 2)
                    continue;
                if (defCount[(size_t)s] != 1 || useCount[(size_t)s] != 1)
                    continue;
                int defIdx = -1;
                for (size_t j = 0; j < i; ++j) {
                    if (insts[j].defs.size() == 1 &&
                        insts[j].defs[0] == s) {
                        defIdx = (int)j;
                        break;
                    }
                }
                if (defIdx < 0) continue;
                const ir::Inst& sh = insts[(size_t)defIdx];
                if (sh.op != ir::Op::Shr16 || sh.defs.size() != 1 ||
                    sh.uses.size() != 1 || sh.imm != 8)
                    continue;
                int x = sh.uses[0];
                if (x < 0 || x >= nv || x == s ||
                    function.vregs[(size_t)x].width != 2)
                    continue;
                bool forcedS = false;
                for (const auto& f : sh.forced)
                    if (f.first == s) forcedS = true;
                if (forcedS) continue;
                bool xRedefined = false;
                for (size_t j = (size_t)defIdx + 1; j < i; ++j) {
                    for (int dv : insts[j].defs)
                        if (dv == x) xRedefined = true;
                }
                if (xRedefined) continue;
                tr.op = ir::Op::HighByte16To8;
                tr.uses[0] = x;
                tr.imm = 0;
                insts.erase(insts.begin() + defIdx);
                defCount[(size_t)s] = 0;
                useCount[(size_t)s] = 0;
                changed = true;
                break;
            }
            if (changed) break;
        }
        if (!changed) break;
    }
    return true;
}

// Fuse *p / *p = x with the following pointer post-update.  For byte pointers
// that is Inc16/Dec16 on the pointer vreg; for u16 pointers it is the Add16
// by two emitted for p++.  Keeping the update as a separate IR op loses the
// old pointer after the load/store and forces the pointer temp slot to be
// loaded a second time.  The fused ops access through the old pointer and
// advance the same pointer vreg in place.
bool CodeGen::foldPointerPostIncrement(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return true;
    std::vector<int> useCount((size_t)nv, 0), defCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int u : in.uses)
                if (u >= 0 && u < nv) useCount[(size_t)u]++;
            for (int d : in.defs)
                if (d >= 0 && d < nv) defCount[(size_t)d]++;
        }
    }
    std::vector<char> constTwo((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            if (in.op != ir::Op::Init16Const || in.defs.size() != 1)
                continue;
            int d = in.defs[0];
            if (d >= 0 && d < nv && defCount[(size_t)d] == 1 &&
                function.vregs[(size_t)d].width == 2 && in.imm == 2)
                constTwo[(size_t)d] = 1;
        }
    }
    auto has = [](const std::vector<int>& v, int x) {
        for (int y : v)
            if (y == x) return true;
        return false;
    };
    for (ir::Block& block : function.blocks) {
        auto& insts = block.insts;
        for (size_t i = 0; i < insts.size(); ++i) {
            const ir::Inst mem = insts[i];
            bool is16 = mem.op == ir::Op::Load16Ptr ||
                        mem.op == ir::Op::Store16Ptr;
            bool isLoad = mem.op == ir::Op::Load8Ptr ||
                          mem.op == ir::Op::Load16Ptr;
            bool isStore = mem.op == ir::Op::Store8Ptr ||
                           mem.op == ir::Op::Store16Ptr;
            if (!isLoad && !isStore) continue;
            if (mem.uses.empty() || !mem.forced.empty()) continue;
            int ptr = mem.uses[0];
            if (ptr < 0 || ptr >= nv ||
                function.vregs[(size_t)ptr].width != 2)
                continue;
            if (isLoad && mem.defs.size() != 1) continue;
            if (isStore && (mem.defs.size() != 0 || mem.uses.size() != 2))
                continue;
            std::vector<size_t> deadMoves;
            bool found = false;
            ir::Inst update;
            size_t j = i + 1;
            for (; j < insts.size(); ++j) {
                const ir::Inst& in = insts[j];
                if (in.defs.size() == 1 && in.defs[0] == ptr &&
                    in.forced.empty()) {
                    bool isUpdate = false;
                    if (!is16 && in.uses.size() == 1 &&
                        in.uses[0] == ptr &&
                        (in.op == ir::Op::Inc16 ||
                         in.op == ir::Op::Dec16)) {
                        isUpdate = true;
                    } else if (is16 && in.op == ir::Op::Add16 &&
                               in.uses.size() == 2) {
                        int other = -1;
                        if (in.uses[0] == ptr) other = in.uses[1];
                        else if (in.uses[1] == ptr) other = in.uses[0];
                        if (other >= 0 && other < nv &&
                            constTwo[(size_t)other])
                            isUpdate = true;
                    }
                    if (isUpdate) {
                        found = true;
                        update = in;
                        break;
                    }
                }
                if (in.targetBlock >= 0 || in.altBlock >= 0 ||
                    in.op == ir::Op::Jump || in.op == ir::Op::Call ||
                    in.op == ir::Op::CallIndirectBC ||
                    in.op == ir::Op::AsmBlock || in.op == ir::Op::In8 ||
                    in.op == ir::Op::Out8 || in.op == ir::Op::Di ||
                    in.op == ir::Op::Ei || in.op == ir::Op::Halt || in.op == ir::Op::And8PtrPostInc || in.op == ir::Op::Or8PtrPostInc || in.op == ir::Op::Xor8PtrPostInc || in.op == ir::Op::And8Ptr || in.op == ir::Op::Or8Ptr || in.op == ir::Op::Xor8Ptr || in.op == ir::Op::AddPairByReg8)
                    break;
                if (!has(in.uses, ptr) && !has(in.defs, ptr)) continue;
                // A PostInc statement can leave the dead "old value" copy
                // just before the Inc16.  It reads the old pointer, but it is
                // dead and disappears with the increment.
                bool deadMove =
                    in.op == ir::Op::Move16 && in.defs.size() == 1 &&
                    in.uses.size() == 1 && in.uses[0] == ptr &&
                    in.defs[0] != ptr && in.forced.empty() &&
                    in.defs[0] >= 0 && in.defs[0] < nv &&
                    useCount[(size_t)in.defs[0]] == 0 &&
                    defCount[(size_t)in.defs[0]] == 1 &&
                    function.vregs[(size_t)in.defs[0]].width == 2;
                if (deadMove) {
                    deadMoves.push_back(j);
                    continue;
                }
                break;
            }
            if (!found) continue;
            int delta = is16
                            ? 2
                            : (update.op == ir::Op::Inc16 ? 1 : -1);
            ir::Inst fused = mem;
            if (isLoad) {
                fused.op = is16 ? ir::Op::Load16PtrPostInc
                                : ir::Op::Load8PtrPostInc;
                fused.defs = {mem.defs[0], ptr};
                fused.uses = {ptr};
            } else {
                fused.op = is16 ? ir::Op::Store16PtrPostInc
                                : ir::Op::Store8PtrPostInc;
                fused.defs = {ptr};
                fused.uses = mem.uses;
            }
            fused.imm = delta;
            insts[i] = std::move(fused);
            deadMoves.push_back(j);
            for (auto it = deadMoves.rbegin(); it != deadMoves.rend(); ++it)
                insts.erase(insts.begin() + (long long)*it);
        }
    }
    return true;
}

// Drop vregs that no longer appear in any instruction after a late IR rewrite
// (for example constant rematerialisation).  Keeping a dead vreg in the
// assignment would make it count as an IX user and could add an unnecessary
// wrapper save even though it emits no instructions.
static void compactUnusedVRegs(ir::Function& function,
                               std::vector<ir::Reg>& assignment) {
    const int oldCount = (int)function.vregs.size();
    if ((int)assignment.size() != oldCount) return;
    std::vector<char> used((size_t)oldCount, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int v : in.uses)
                if (v >= 0 && v < oldCount) used[(size_t)v] = 1;
            for (int v : in.defs)
                if (v >= 0 && v < oldCount) used[(size_t)v] = 1;
            for (const auto& f : in.forced)
                if (f.first >= 0 && f.first < oldCount)
                    used[(size_t)f.first] = 1;
        }
    }
    std::vector<int> remap((size_t)oldCount, -1);
    std::vector<ir::VReg> newVRegs;
    std::vector<ir::Reg> newAssignment;
    for (int v = 0; v < oldCount; ++v) {
        if (!used[(size_t)v]) continue;
        remap[(size_t)v] = (int)newVRegs.size();
        newVRegs.push_back(function.vregs[(size_t)v]);
        newAssignment.push_back(assignment[(size_t)v]);
    }
    if ((int)newVRegs.size() == oldCount) return;
    for (ir::Block& b : function.blocks) {
        for (ir::Inst& in : b.insts) {
            for (int& v : in.uses)
                if (v >= 0 && v < oldCount) v = remap[(size_t)v];
            for (int& v : in.defs)
                if (v >= 0 && v < oldCount) v = remap[(size_t)v];
            for (auto& f : in.forced)
                if (f.first >= 0 && f.first < oldCount)
                    f.first = remap[(size_t)f.first];
        }
    }
    function.vregs = std::move(newVRegs);
    assignment = std::move(newAssignment);
}

static bool privateTempOperand(const std::string& operand, std::string& slot) {
    if (operand.size() < 4 || operand.front() != '(' ||
        operand.back() != ')')
        return false;
    slot = operand.substr(1, operand.size() - 2);
    return slot.rfind("__c8_t_", 0) == 0 &&
           slot.find('+') == std::string::npos;
}

static int pairIndexForReg(ir::Reg r) {
    if (r == ir::Reg::BC) return 0;
    if (r == ir::Reg::DE) return 1;
    if (r == ir::Reg::HL) return 2;
    return -1;
}

static uint32_t physicalRegMask(ir::Reg r) {
    auto bit = [](ir::Reg x) { return 1u << (int)x; };
    switch (r) {
        case ir::Reg::BC: return bit(r) | bit(ir::Reg::B) | bit(ir::Reg::C);
        case ir::Reg::DE: return bit(r) | bit(ir::Reg::D) | bit(ir::Reg::E);
        case ir::Reg::HL: return bit(r) | bit(ir::Reg::H) | bit(ir::Reg::L);
        case ir::Reg::B: case ir::Reg::C: return bit(r) | bit(ir::Reg::BC);
        case ir::Reg::D: case ir::Reg::E: return bit(r) | bit(ir::Reg::DE);
        case ir::Reg::H: case ir::Reg::L: return bit(r) | bit(ir::Reg::HL);
        default: return bit(r);
    }
}

static bool asmIrRegName(const std::string& name, ir::Reg& out) {
    if (name == "A") out = ir::Reg::A;
    else if (name == "B") out = ir::Reg::B;
    else if (name == "C") out = ir::Reg::C;
    else if (name == "D") out = ir::Reg::D;
    else if (name == "E") out = ir::Reg::E;
    else if (name == "H") out = ir::Reg::H;
    else if (name == "L") out = ir::Reg::L;
    else if (name == "BC") out = ir::Reg::BC;
    else if (name == "DE") out = ir::Reg::DE;
    else if (name == "HL") out = ir::Reg::HL;
    else if (name == "IX") out = ir::Reg::IX;
    else return false;
    return true;
}

// True when two allocated registers share a physical storage unit.  The
// physicalRegMask bit for B and C both contains the BC-pair bit to keep pair
// values from overlapping byte values, but B and C are distinct byte
// registers and may be live simultaneously.
static bool allocatedRegsOverlap(ir::Reg a, ir::Reg b) {
    if (a == ir::Reg::None || b == ir::Reg::None) return false;
    if (a == b) return true;
    auto byteReg = [](ir::Reg r) {
        return r == ir::Reg::A || r == ir::Reg::B || r == ir::Reg::C ||
               r == ir::Reg::D || r == ir::Reg::E || r == ir::Reg::H ||
               r == ir::Reg::L;
    };
    if (byteReg(a) && byteReg(b)) return false;
    return (physicalRegMask(a) & physicalRegMask(b)) != 0;
}

// IR-level equivalent of the retained-spill-pair and redundant-temp-reload
// peepholes.  After instruction selection assigns physical registers we know
// which pair holds a private temporary; a later reload of the same slot can
// reuse that value instead of loading it again.  Removing the load is done by
// substituting the original owner vreg, which has the same physical assignment
// and remains live until the pair is overwritten.
static bool foldAssignedTempReloads(ir::Function& function,
                                    const std::vector<ir::Reg>& assignment) {
    const int nv = (int)function.vregs.size();
    if ((int)assignment.size() != nv) return false;
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<char> forcedRef((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int v : in.defs)
                if (v >= 0 && v < nv) defCount[(size_t)v]++;
            for (const auto& f : in.forced)
                if (f.first >= 0 && f.first < nv)
                    forcedRef[(size_t)f.first] = 1;
        }
    }
    auto isBarrier = [](const ir::Inst& in) {
        switch (in.op) {
            case ir::Op::Call:
            case ir::Op::CallIndirectBC:
            case ir::Op::AsmBlock:
            case ir::Op::In8:
            case ir::Op::Out8:
            case ir::Op::Di:
            case ir::Op::Ei:
            case ir::Op::Halt:
            case ir::Op::And8PtrPostInc:
            case ir::Op::Or8PtrPostInc:
            case ir::Op::Xor8PtrPostInc:
            case ir::Op::And8Ptr:
            case ir::Op::Or8Ptr:
            case ir::Op::Xor8Ptr:
            case ir::Op::AddPairByReg8:
            case ir::Op::Jump:
            case ir::Op::CmpBranch8:
            case ir::Op::CmpBranch8Imm:
            case ir::Op::TruthBranch8:
            case ir::Op::CmpBranch16:
            case ir::Op::TruthBranch16:
            case ir::Op::SignBranch16:
            case ir::Op::IncDecBranch8:
            case ir::Op::Djnz:
            case ir::Op::PopBCDjnz:
            case ir::Op::Return8:
            case ir::Op::Return8Imm:
            case ir::Op::ReturnVoid:
            case ir::Op::ReturnParamA:
            case ir::Op::ReturnParamHL:
            case ir::Op::Return16:
            case ir::Op::Return16Imm:
                return true;
            default:
                return false;
        }
    };
    auto writesOf = [&](const ir::Inst& in) {
        uint32_t mask = ir::clobberMask(in);
        for (int v : in.defs)
            if (v >= 0 && v < nv)
                mask |= physicalRegMask(assignment[(size_t)v]);
        return mask;
    };
    std::vector<std::pair<int, int>> aliases;

    struct Held {
        std::string slot;
        int owner = -1;
    };
    bool changed = false;
    for (ir::Block& block : function.blocks) {
        Held held[3];
        auto clearAll = [&]() {
            for (int p = 0; p < 3; ++p) held[p] = Held{};
        };
        auto clearWritten = [&](uint32_t mask) {
            for (int p = 0; p < 3; ++p) {
                ir::Reg r = p == 0 ? ir::Reg::BC
                                   : p == 1 ? ir::Reg::DE : ir::Reg::HL;
                if (mask & (1u << (int)r)) held[p] = Held{};
            }
        };
        std::vector<ir::Inst> out;
        out.reserve(block.insts.size());
        for (ir::Inst& in : block.insts) {
            if (in.op == ir::Op::Init16Operand &&
                in.defs.size() == 1 && in.uses.empty()) {
                int d = in.defs[0];
                std::string slot;
                if (d >= 0 && d < nv &&
                    privateTempOperand(in.operand, slot)) {
                    ir::Reg dst = assignment[(size_t)d];
                    int pi = pairIndexForReg(dst);
                    if (pi >= 0 && held[pi].slot == slot &&
                        held[pi].owner >= 0 &&
                        !forcedRef[(size_t)d]) {
                        if (defCount[(size_t)d] == 1)
                            aliases.push_back({d, held[pi].owner});
                        changed = true;
                        continue;
                    }
                    clearWritten(writesOf(in));
                    if (pi >= 0)
                        held[pi] = Held{slot, d};
                    out.push_back(std::move(in));
                    continue;
                }
            }
            if (in.op == ir::Op::Store16Operand &&
                in.uses.size() == 1 && in.defs.empty()) {
                std::string slot;
                if (privateTempOperand(in.operand, slot)) {
                    for (int p = 0; p < 3; ++p)
                        if (held[p].slot == slot) held[p] = Held{};
                    int src = in.uses[0];
                    if (src >= 0 && src < nv) {
                        int pi = pairIndexForReg(assignment[(size_t)src]);
                        if (pi >= 0) held[pi] = Held{slot, src};
                    }
                    out.push_back(std::move(in));
                    continue;
                }
            }
            if (in.op == ir::Op::Store8Operand ||
                in.op == ir::Op::Store8OperandImm ||
                in.op == ir::Op::Store16OperandImm) {
                std::string slot;
                if (privateTempOperand(in.operand, slot))
                    for (int p = 0; p < 3; ++p)
                        if (held[p].slot == slot) held[p] = Held{};
            }
            uint32_t writes = writesOf(in);
            clearWritten(writes);
            if (isBarrier(in)) clearAll();
            out.push_back(std::move(in));
        }
        block.insts = std::move(out);
    }

    if (!aliases.empty()) {
        std::unordered_map<int, int> aliasMap;
        for (const auto& a : aliases) aliasMap[a.first] = a.second;
        auto resolve = [&](int v) {
            for (size_t guard = 0; guard <= aliases.size(); ++guard) {
                auto it = aliasMap.find(v);
                if (it == aliasMap.end()) break;
                v = it->second;
            }
            return v;
        };
        for (ir::Block& b : function.blocks)
            for (ir::Inst& in : b.insts)
                for (int& v : in.uses) v = resolve(v);
    }

    // A store to a private slot that is no longer read anywhere is dead.
    auto slotRead = [&](const std::string& slot) {
        for (const ir::Block& b : function.blocks) {
            for (const ir::Inst& in : b.insts) {
                if (in.op == ir::Op::Store8Operand ||
                    in.op == ir::Op::Store16Operand ||
                    in.op == ir::Op::Store8OperandImm ||
                    in.op == ir::Op::Store16OperandImm)
                    continue;
                if (in.operand.find(slot) != std::string::npos ||
                    in.operand2.find(slot) != std::string::npos)
                    return true;
            }
        }
        return false;
    };
    for (ir::Block& block : function.blocks) {
        auto& insts = block.insts;
        for (size_t i = 0; i < insts.size();) {
            ir::Inst& in = insts[i];
            bool store = in.op == ir::Op::Store8Operand ||
                         in.op == ir::Op::Store16Operand ||
                         in.op == ir::Op::Store8OperandImm ||
                         in.op == ir::Op::Store16OperandImm;
            std::string slot;
            if (store && privateTempOperand(in.operand, slot) &&
                !slotRead(slot)) {
                insts.erase(insts.begin() + (long long)i);
                changed = true;
                continue;
            }
            ++i;
        }
    }
    return changed;
}

// Private __c8_t_* slots cannot alias C pointers, so a store to such a slot
// that is overwritten before any read is dead.  This is the local memory-SSA
// cleanup for spill/reload traffic: two consecutive Load8/16PtrPostInc uses
// of a spilled pointer update the slot after each byte, and the first of the
// two store instructions is unobservable.
static bool foldDeadTempStores(ir::Function& function) {
    bool changed = false;
    while (true) {
        const int nb = (int)function.blocks.size();
        std::unordered_map<std::string, int> slotId;
        auto addIfSlot = [&](const std::string& operand) {
            std::string slot;
            if (!privateTempOperand(operand, slot)) return -1;
            auto it = slotId.find(slot);
            if (it != slotId.end()) return it->second;
            int id = (int)slotId.size();
            slotId.emplace(slot, id);
            return id;
        };
        for (const ir::Block& b : function.blocks)
            for (const ir::Inst& in : b.insts) {
                addIfSlot(in.operand);
                addIfSlot(in.operand2);
            }
        const int ns = (int)slotId.size();
        if (ns == 0) return changed;
        struct SlotAccess {
            int id = -1;
            bool load = false;
            bool store = false;
        };
        auto accessOf = [&](const ir::Inst& in) {
            SlotAccess a;
            std::string slot;
            if (privateTempOperand(in.operand, slot)) {
                auto it = slotId.find(slot);
                if (it != slotId.end()) {
                    a.id = it->second;
                    if (in.op == ir::Op::Init8Operand ||
                        in.op == ir::Op::Init16Operand)
                        a.load = true;
                    else if (in.op == ir::Op::Store8Operand ||
                             in.op == ir::Op::Store16Operand ||
                             in.op == ir::Op::Store8OperandImm ||
                             in.op == ir::Op::Store16OperandImm)
                        a.store = true;
                    else
                        a.load = true;  // conservative unknown read
                }
            }
            if (!a.load && !a.store &&
                privateTempOperand(in.operand2, slot)) {
                auto it = slotId.find(slot);
                if (it != slotId.end()) {
                    a.load = true;      // conservative unknown read
                    if (a.id < 0) a.id = it->second;
                }
            }
            return a;
        };
        std::vector<std::vector<char>> uses((size_t)nb,
                                             std::vector<char>((size_t)ns, 0));
        std::vector<std::vector<char>> defs((size_t)nb,
                                             std::vector<char>((size_t)ns, 0));
        for (int bi = 0; bi < nb; ++bi) {
            for (const ir::Inst& in :
                 function.blocks[(size_t)bi].insts) {
                SlotAccess a = accessOf(in);
                if (a.id < 0) continue;
                if (a.store)
                    defs[(size_t)bi][(size_t)a.id] = 1;
                if ((!a.store || a.load) &&
                    !defs[(size_t)bi][(size_t)a.id])
                    uses[(size_t)bi][(size_t)a.id] = 1;
            }
        }
        std::vector<std::vector<char>> liveIn(
            (size_t)nb, std::vector<char>((size_t)ns, 0));
        std::vector<std::vector<char>> liveOut(
            (size_t)nb, std::vector<char>((size_t)ns, 0));
        bool adjust = true;
        while (adjust) {
            adjust = false;
            for (int bi = nb - 1; bi >= 0; --bi) {
                std::vector<char> out((size_t)ns, 0);
                for (int s : function.blocks[(size_t)bi].succ) {
                    if (s < 0 || s >= nb) continue;
                    for (int k = 0; k < ns; ++k)
                        if (liveIn[(size_t)s][(size_t)k])
                            out[(size_t)k] = 1;
                }
                std::vector<char> in((size_t)ns, 0);
                for (int k = 0; k < ns; ++k) {
                    if (uses[(size_t)bi][(size_t)k] ||
                        (out[(size_t)k] &&
                         !defs[(size_t)bi][(size_t)k]))
                        in[(size_t)k] = 1;
                }
                if (out != liveOut[(size_t)bi] ||
                    in != liveIn[(size_t)bi]) {
                    liveOut[(size_t)bi] = std::move(out);
                    liveIn[(size_t)bi] = std::move(in);
                    adjust = true;
                }
            }
        }
        bool removed = false;
        for (int bi = 0; bi < nb; ++bi) {
            auto& list = function.blocks[(size_t)bi].insts;
            std::vector<char> erase(list.size(), 0);
            std::vector<char> live = liveOut[(size_t)bi];
            for (int i = (int)list.size() - 1; i >= 0; --i) {
                SlotAccess a = accessOf(list[(size_t)i]);
                if (a.id < 0) continue;
                if (a.store && !live[(size_t)a.id]) {
                    erase[(size_t)i] = 1;
                    removed = true;
                }
                if (a.store) live[(size_t)a.id] = 0;
                if (a.load) live[(size_t)a.id] = 1;
            }
            if (!removed) continue;
            std::vector<ir::Inst> out;
            out.reserve(list.size());
            for (size_t i = 0; i < list.size(); ++i) {
                if (erase[i]) continue;
                out.push_back(std::move(list[i]));
            }
            list = std::move(out);
        }
        if (!removed) return changed;
        changed = true;
    }
}

static void computeVRegLiveness(
    const ir::Function& function,
    std::vector<std::vector<char>>& liveIn,
    std::vector<std::vector<char>>& liveOut);

// Block-local live-range splitting for spilled pointer values.  If a private
// slot is loaded several times in one straight-line block, no store writes it
// in that block, and a whole physical pair is dead throughout the block, keep
// the slot's value in that pair for the block.  The repeated 16-bit memory
// loads become register-to-register copies.  This is deliberately a local
// recolouring pass: it does not change global interference, it only uses
// registers that are provably unused for the lifetime of this block.
static bool promoteSpilledPairsInBlocks(
    ir::Function& function, std::vector<ir::Reg>& assignment) {
    const int nv = (int)function.vregs.size();
    if ((int)assignment.size() != nv || nv == 0) return false;
    std::vector<std::vector<char>> liveIn, liveOut;
    computeVRegLiveness(function, liveIn, liveOut);
    const ir::Reg pairs[3] = {ir::Reg::BC, ir::Reg::DE, ir::Reg::HL};
    auto writesOf = [&](const ir::Inst& in) {
        uint32_t mask = ir::clobberMask(in);
        for (int v : in.defs)
            if (v >= 0 && v < nv)
                mask |= physicalRegMask(assignment[(size_t)v]);
        return mask;
    };
    const uint32_t allOrdMask =
        physicalRegMask(ir::Reg::BC) | physicalRegMask(ir::Reg::DE) |
        physicalRegMask(ir::Reg::HL) | (1u << (int)ir::Reg::A);
    auto writesForRange = [&](const ir::Inst& in) {
        uint32_t mask = writesOf(in);
        // A compare/truth branch often has its source already in A and then
        // emits CP/OR A without changing A.  The generic clobber mask is
        // conservative; for the local range model this value is observable
        // after the branch, so undo that clobber when the operand is A.
        if ((in.op == ir::Op::CmpBranch8 ||
             in.op == ir::Op::CmpBranch8Imm ||
             in.op == ir::Op::TruthBranch8) &&
            in.uses.size() >= 1 && in.uses[0] >= 0 &&
            in.uses[0] < nv &&
            assignment[(size_t)in.uses[0]] == ir::Reg::A)
            mask &= ~(1u << (int)ir::Reg::A);
        return mask;
    };
    bool changed = false;
    for (int bi = 0; bi < (int)function.blocks.size(); ++bi) {
        ir::Block& block = function.blocks[(size_t)bi];
        const int n = (int)block.insts.size();
        if (n == 0) continue;
        // Live set before every instruction, so a promoted pair is also proven
        // dead across the two ends of the sub-range, not just untouched in its
        // body.
        std::vector<std::vector<char>> liveBefore(
            (size_t)n + 1, std::vector<char>((size_t)nv, 0));
        std::vector<char> live = liveOut[(size_t)bi];
        liveBefore[(size_t)n] = live;
        for (int i = n - 1; i >= 0; --i) {
            const ir::Inst& in = block.insts[(size_t)i];
            for (int v : in.defs)
                if (v >= 0 && v < nv) live[(size_t)v] = 0;
            for (int v : in.uses)
                if (v >= 0 && v < nv) live[(size_t)v] = 1;
            liveBefore[(size_t)i] = live;
        }
        struct LoadRun { int first = -1; int last = -1; int count = 0; };
        std::unordered_map<std::string, LoadRun> runs;
        for (int i = 0; i < n; ++i) {
            const ir::Inst& in = block.insts[(size_t)i];
            std::string slot;
            if (in.op == ir::Op::Init16Operand &&
                in.defs.size() == 1 && in.uses.empty() &&
                privateTempOperand(in.operand, slot)) {
                auto& run = runs[slot];
                if (run.first < 0) run.first = i;
                run.last = i;
                run.count++;
            }
        }
        std::vector<std::pair<int, std::string>> order;
        for (const auto& kv : runs)
            if (kv.second.count >= 3)
                order.push_back({kv.second.count, kv.first});
        std::sort(order.begin(), order.end(),
                  [](const auto& a, const auto& b) {
                      if (a.first != b.first) return a.first > b.first;
                      return a.second < b.second;
                  });
        bool promotedHere = false;
        for (const auto& ord : order) {
            const std::string& slot = ord.second;
            const LoadRun run = runs[slot];
            const int startIdx = run.first;
            const int endIdx = run.last;
            bool rangeOk = true;
            uint32_t rangeWrites = 0;
            uint32_t rangeUses = 0;
            for (int i = startIdx; i <= endIdx && rangeOk; ++i) {
                const ir::Inst& in = block.insts[(size_t)i];
                std::string mentioned;
                bool isLoad = in.op == ir::Op::Init16Operand &&
                              in.defs.size() == 1 && in.uses.empty() &&
                              privateTempOperand(in.operand, mentioned) &&
                              mentioned == slot;
                if (isLoad) {
                    rangeWrites |= writesOf(in);
                    continue;
                }
                bool mentionsSlot = false;
                if (privateTempOperand(in.operand, mentioned) &&
                    mentioned == slot)
                    mentionsSlot = true;
                if (privateTempOperand(in.operand2, mentioned) &&
                    mentioned == slot)
                    mentionsSlot = true;
                if (mentionsSlot) {
                    rangeOk = false;
                    break;
                }
                rangeWrites |= writesForRange(in);
                if (in.op == ir::Op::CallIndirectBC ||
                    in.op == ir::Op::AsmBlock || in.op == ir::Op::In8 ||
                    in.op == ir::Op::Out8 || in.op == ir::Op::Di ||
                    in.op == ir::Op::Ei || in.op == ir::Op::Halt || in.op == ir::Op::And8PtrPostInc || in.op == ir::Op::Or8PtrPostInc || in.op == ir::Op::Xor8PtrPostInc || in.op == ir::Op::And8Ptr || in.op == ir::Op::Or8Ptr || in.op == ir::Op::Xor8Ptr || in.op == ir::Op::AddPairByReg8)
                    rangeWrites |= allOrdMask;
                for (int v : in.uses)
                    if (v >= 0 && v < nv)
                        rangeUses |= physicalRegMask(assignment[(size_t)v]);
            }
            if (!rangeOk) continue;
            uint32_t boundary = 0;
            for (int v = 0; v < nv; ++v)
                if (liveBefore[(size_t)startIdx][(size_t)v] ||
                    liveBefore[(size_t)endIdx + 1][(size_t)v])
                    boundary |= physicalRegMask(assignment[(size_t)v]);
            ir::Reg chosen = ir::Reg::None;
            for (ir::Reg r : pairs) {
                uint32_t mask = physicalRegMask(r);
                if ((rangeWrites & mask) == 0 &&
                    (rangeUses & mask) == 0 &&
                    (boundary & mask) == 0) {
                    chosen = r;
                    break;
                }
            }
            if (chosen == ir::Reg::None) continue;
            const int promoted = (int)function.vregs.size();
            ir::VReg pv;
            pv.width = 2;
            function.vregs.push_back(pv);
            assignment.push_back(chosen);
            std::vector<ir::Inst> out;
            out.reserve(block.insts.size() + 1);
            for (int i = 0; i < n; ++i) {
                ir::Inst& in = block.insts[(size_t)i];
                if (i == startIdx) {
                    ir::Inst initial;
                    initial.op = ir::Op::Init16Operand;
                    initial.defs.push_back(promoted);
                    initial.operand = "(" + slot + ")";
                    initial.forced.push_back({promoted, chosen});
                    out.push_back(std::move(initial));
                }
                if (i >= startIdx && i <= endIdx &&
                    in.op == ir::Op::Init16Operand &&
                    in.defs.size() == 1 && in.uses.empty()) {
                    std::string s;
                    if (privateTempOperand(in.operand, s) && s == slot) {
                        ir::Inst mv;
                        mv.op = ir::Op::Move16;
                        mv.uses.push_back(promoted);
                        mv.defs.push_back(in.defs[0]);
                        out.push_back(std::move(mv));
                        continue;
                    }
                }
                out.push_back(std::move(in));
            }
            block.insts = std::move(out);
            changed = true;
            promotedHere = true;
            break;
        }
        if (!promotedHere) {
            std::unordered_map<std::string, LoadRun> byteRuns;
            for (int i = 0; i < n; ++i) {
                const ir::Inst& in = block.insts[(size_t)i];
                std::string slot;
                if (in.op == ir::Op::Init8Operand &&
                    in.defs.size() == 1 && in.uses.empty() &&
                    privateTempOperand(in.operand, slot)) {
                    auto& run = byteRuns[slot];
                    if (run.first < 0) run.first = i;
                    run.last = i;
                    run.count++;
                }
            }
            std::vector<std::pair<int, std::string>> byteOrder;
            for (const auto& kv : byteRuns)
                if (kv.second.count >= 3)
                    byteOrder.push_back({kv.second.count, kv.first});
            std::sort(byteOrder.begin(), byteOrder.end(),
                      [](const auto& a, const auto& b) {
                          if (a.first != b.first) return a.first > b.first;
                          return a.second < b.second;
                      });
            for (const auto& ord : byteOrder) {
                const std::string& slot = ord.second;
                const LoadRun run = byteRuns[slot];
                const int startIdx = run.first;
                const int endIdx = run.last;
                int firstDef = block.insts[(size_t)startIdx].defs[0];
                if (firstDef < 0 || firstDef >= nv) continue;
                ir::Reg common = assignment[(size_t)firstDef];
                if (common != ir::Reg::A && common != ir::Reg::B &&
                    common != ir::Reg::C && common != ir::Reg::D &&
                    common != ir::Reg::E && common != ir::Reg::H &&
                    common != ir::Reg::L)
                    continue;
                bool rangeOk = true;
                uint32_t rangeWrites = 0;
                for (int i = startIdx; i <= endIdx && rangeOk; ++i) {
                    const ir::Inst& in = block.insts[(size_t)i];
                    std::string mentioned;
                    bool isLoad = false;
                    if (in.op == ir::Op::Init8Operand &&
                        in.defs.size() == 1 && in.uses.empty() &&
                        privateTempOperand(in.operand, mentioned) &&
                        mentioned == slot) {
                        isLoad = true;
                        if (in.defs[0] < 0 || in.defs[0] >= nv ||
                            assignment[(size_t)in.defs[0]] != common)
                            rangeOk = false;
                    }
                    if (isLoad) continue;
                    bool mentionsSlot = false;
                    if (privateTempOperand(in.operand, mentioned) &&
                        mentioned == slot)
                        mentionsSlot = true;
                    if (privateTempOperand(in.operand2, mentioned) &&
                        mentioned == slot)
                        mentionsSlot = true;
                    if (mentionsSlot) {
                        rangeOk = false;
                        break;
                    }
                    rangeWrites |= writesForRange(in);
                    if (in.op == ir::Op::CallIndirectBC ||
                        in.op == ir::Op::AsmBlock || in.op == ir::Op::In8 ||
                        in.op == ir::Op::Out8 || in.op == ir::Op::Di ||
                        in.op == ir::Op::Ei || in.op == ir::Op::Halt || in.op == ir::Op::And8PtrPostInc || in.op == ir::Op::Or8PtrPostInc || in.op == ir::Op::Xor8PtrPostInc || in.op == ir::Op::And8Ptr || in.op == ir::Op::Or8Ptr || in.op == ir::Op::Xor8Ptr || in.op == ir::Op::AddPairByReg8)
                        rangeWrites |= allOrdMask;
                }
                if (!rangeOk) continue;
                uint32_t startBoundary = 0;
                for (int v = 0; v < nv; ++v)
                    if (liveBefore[(size_t)startIdx][(size_t)v])
                        startBoundary |=
                            physicalRegMask(assignment[(size_t)v]);
                if ((startBoundary & physicalRegMask(common)) != 0)
                    continue;
                if (common != ir::Reg::A &&
                    (startBoundary & (1u << (int)ir::Reg::A)) != 0)
                    continue;
                if ((rangeWrites & physicalRegMask(common)) != 0)
                    continue;
                const int promoted = (int)function.vregs.size();
                ir::VReg pv;
                pv.width = 1;
                function.vregs.push_back(pv);
                assignment.push_back(common);
                std::vector<ir::Inst> out;
                out.reserve(block.insts.size() + 1);
                for (int i = 0; i < n; ++i) {
                    ir::Inst& in = block.insts[(size_t)i];
                    if (i == startIdx) {
                        ir::Inst initial;
                        initial.op = ir::Op::Init8Operand;
                        initial.defs.push_back(promoted);
                        initial.operand = "(" + slot + ")";
                        initial.forced.push_back({promoted, common});
                        out.push_back(std::move(initial));
                    }
                    if (i >= startIdx && i <= endIdx &&
                        in.op == ir::Op::Init8Operand &&
                        in.defs.size() == 1 && in.uses.empty()) {
                        std::string s;
                        if (privateTempOperand(in.operand, s) &&
                            s == slot &&
                            in.defs[0] >= 0 && in.defs[0] < nv &&
                            assignment[(size_t)in.defs[0]] == common) {
                            ir::Inst mv;
                            mv.op = ir::Op::Move8;
                            mv.uses.push_back(promoted);
                            mv.defs.push_back(in.defs[0]);
                            out.push_back(std::move(mv));
                            continue;
                        }
                    }
                    out.push_back(std::move(in));
                }
                block.insts = std::move(out);
                changed = true;
                promotedHere = true;
                break;
            }
        }
        (void)promotedHere;
    }
    return changed;
}

// CFG-aware availability of spilled slot values in physical registers.  The
// block-local reload pass stops at labels, so a value loaded at the end of a
// compare block is loaded again at the start of its fallthrough successor.
// This pass carries (slot -> owning vreg) through a register across CFG edges
// and removes the successor reload by forwarding its uses to the owner.
static bool foldAssignedEdgeReloads(
    ir::Function& function, const std::vector<ir::Reg>& assignment) {
    struct SlotVal {
        std::string slot;
        int owner = -1;
    };
    const int nv = (int)function.vregs.size();
    if ((int)assignment.size() != nv || nv == 0) return false;
    const int NR = (int)ir::Reg::None;
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<char> forcedRef((size_t)nv, 0);
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts) {
            for (int d : in.defs)
                if (d >= 0 && d < nv) defCount[(size_t)d]++;
            for (const auto& f : in.forced)
                if (f.first >= 0 && f.first < nv)
                    forcedRef[(size_t)f.first] = 1;
        }
    auto writesOf = [&](const ir::Inst& in) {
        uint32_t mask = ir::clobberMask(in);
        for (int d : in.defs)
            if (d >= 0 && d < nv)
                mask |= physicalRegMask(assignment[(size_t)d]);
        // A compare/truth branch with its operand already in A emits CP/OR A
        // and does not actually change A.
        if ((in.op == ir::Op::CmpBranch8 ||
             in.op == ir::Op::CmpBranch8Imm ||
             in.op == ir::Op::TruthBranch8) &&
            in.uses.size() >= 1 && in.uses[0] >= 0 &&
            in.uses[0] < nv &&
            assignment[(size_t)in.uses[0]] == ir::Reg::A)
            mask &= ~(1u << (int)ir::Reg::A);
        return mask;
    };
    auto kill = [&](std::vector<SlotVal>& st, uint32_t mask) {
        for (int r = 0; r < NR; ++r)
            if (mask & physicalRegMask((ir::Reg)r))
                st[(size_t)r] = SlotVal{};
    };
    auto sameState = [&](const std::vector<SlotVal>& a,
                         const std::vector<SlotVal>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (a[i].slot != b[i].slot || a[i].owner != b[i].owner)
                return false;
        return true;
    };
    auto applyOne = [&](ir::Inst& in, std::vector<SlotVal>& st,
                        bool checkRemoval, int bi, int ii,
                        std::vector<std::pair<int, int>>* aliases,
                        bool* converted) {
        std::string slot;
        bool isLoad8 = in.op == ir::Op::Init8Operand;
        bool isLoad16 = in.op == ir::Op::Init16Operand;
        bool isLoad = isLoad8 || isLoad16;
        bool isStore8 = in.op == ir::Op::Store8Operand ||
                        in.op == ir::Op::Store8OperandImm;
        bool isStore16 = in.op == ir::Op::Store16Operand ||
                         in.op == ir::Op::Store16OperandImm;
        bool isStore = false;
        std::string storeSlot;
        int storeSrc = -1;
        int storeSrcReg = -1;
        if ((isStore8 || isStore16) &&
            privateTempOperand(in.operand, storeSlot)) {
            isStore = true;
            if ((in.op == ir::Op::Store8Operand ||
                 in.op == ir::Op::Store16Operand) &&
                in.uses.size() == 1 && in.uses[0] >= 0 &&
                in.uses[0] < nv) {
                storeSrc = in.uses[0];
                int sr = (int)assignment[(size_t)storeSrc];
                if (sr >= 0 && sr < NR) storeSrcReg = sr;
            }
        }
        int def = -1;
        int dstReg = -1;
        SlotVal prior;
        if (isLoad && in.defs.size() == 1 &&
            in.defs[0] >= 0 && in.defs[0] < nv &&
            (isLoad8 || isLoad16) &&
            privateTempOperand(in.operand, slot)) {
            def = in.defs[0];
            int r = (int)assignment[(size_t)def];
            if (r >= 0 && r < NR) {
                dstReg = r;
                prior = st[(size_t)r];
            }
        }
        if (checkRemoval && isLoad && dstReg >= 0 &&
            prior.slot == slot && prior.owner >= 0 &&
            prior.owner != def && defCount[(size_t)def] == 1 &&
            !forcedRef[(size_t)def] &&
            prior.owner >= 0 && prior.owner < nv &&
            assignment[(size_t)prior.owner] == assignment[(size_t)def]) {
            if (aliases) aliases->push_back({def, prior.owner});
            return true;
        }
        // The slot value may be available in another register pair after a
        // call (for example a callee-preserved BC/DE pair).  Reloading the
        // same memory slot into A/HL can then become a register move.  Do not
        // alias uses across different registers: the allocator may reuse the
        // source register after this point.  A Move into the original
        // destination keeps the existing live range intact.
        if (checkRemoval && isLoad && dstReg >= 0 && defCount[(size_t)def] == 1 &&
            !forcedRef[(size_t)def]) {
            int altReg = -1;
            SlotVal alt;
            for (int r = 0; r < NR; ++r) {
                if (r == dstReg) continue;
                if (st[(size_t)r].slot == slot &&
                    st[(size_t)r].owner >= 0 &&
                    st[(size_t)r].owner < nv &&
                    (int)assignment[(size_t)st[(size_t)r].owner] == r) {
                    altReg = r;
                    alt = st[(size_t)r];
                    break;
                }
            }
            if (altReg >= 0) {
                in.op = isLoad8 ? ir::Op::Move8 : ir::Op::Move16;
                in.uses = {alt.owner};
                in.operand.clear();
                in.imm = 0;
                if (converted) *converted = true;
            }
        }
        SlotVal srcVal;
        bool isMove = false;
        int moveDst = -1;
        if ((in.op == ir::Op::Move8 || in.op == ir::Op::Move16) &&
            in.defs.size() == 1 && in.uses.size() == 1 &&
            in.defs[0] >= 0 && in.defs[0] < nv &&
            in.uses[0] >= 0 && in.uses[0] < nv) {
            int sr = (int)assignment[(size_t)in.uses[0]];
            int dr = (int)assignment[(size_t)in.defs[0]];
            if (sr >= 0 && sr < NR) {
                srcVal = st[(size_t)sr];
                isMove = true;
                moveDst = dr;
            }
        }
        uint32_t w = writesOf(in);
        kill(st, w);
        if (isStore) {
            // Storing to a private temp changes its memory value.  Every
            // register that mirrored the old slot value is now stale; the
            // source register itself becomes the mirror of the new value.
            for (int r = 0; r < NR; ++r)
                if (st[(size_t)r].slot == storeSlot)
                    st[(size_t)r] = SlotVal{};
            if (storeSrcReg >= 0)
                st[(size_t)storeSrcReg] = SlotVal{storeSlot, storeSrc};
        }
        if (isLoad && dstReg >= 0)
            st[(size_t)dstReg] = SlotVal{slot, def};
        else if (isMove && moveDst >= 0 && moveDst < NR &&
                 srcVal.owner >= 0)
            st[(size_t)moveDst] =
                SlotVal{srcVal.slot, in.defs[0]};
        (void)bi;
        (void)ii;
        return false;
    };
    const int nb = (int)function.blocks.size();
    std::vector<std::vector<int>> preds((size_t)nb);
    for (int bi = 0; bi < nb; ++bi)
        for (int s : function.blocks[(size_t)bi].succ)
            if (s >= 0 && s < nb) preds[(size_t)s].push_back(bi);
    std::vector<std::vector<SlotVal>> in(
        (size_t)nb, std::vector<SlotVal>((size_t)NR));
    std::vector<std::vector<SlotVal>> out(
        (size_t)nb, std::vector<SlotVal>((size_t)NR));
    // Available-value analysis is a greatest fixed point.  Treat the output
    // of an unvisited predecessor as unknown instead of as "nothing
    // available": otherwise a loop backedge, visited before its header, kills
    // the state entering the header and no loop-carried register value can
    // ever be discovered.  Once all predecessors are known, the normal meet
    // may only drop entries, so this still converges monotonically.
    std::vector<char> outKnown((size_t)nb, 0);
    bool adjust = true;
    while (adjust) {
        adjust = false;
        for (int bi = 0; bi < nb; ++bi) {
            std::vector<SlotVal> cur((size_t)NR);
            bool anyKnown = preds[(size_t)bi].empty();
            bool first = true;
            for (int p : preds[(size_t)bi]) {
                if (!outKnown[(size_t)p]) continue;
                const auto& other = out[(size_t)p];
                if (first) {
                    cur = other;
                    first = false;
                } else {
                    for (size_t r = 0; r < (size_t)NR; ++r)
                        if (cur[r].slot != other[r].slot ||
                            cur[r].owner != other[r].owner)
                            cur[r] = SlotVal{};
                }
                anyKnown = true;
            }
            if (!anyKnown) continue;
            std::vector<SlotVal> next = cur;
            for (ir::Inst& inInst :
                 function.blocks[(size_t)bi].insts)
                applyOne(inInst, next, false, bi, 0, nullptr, nullptr);
            if (!outKnown[(size_t)bi] ||
                !sameState(cur, in[(size_t)bi]) ||
                !sameState(next, out[(size_t)bi])) {
                in[(size_t)bi] = std::move(cur);
                out[(size_t)bi] = std::move(next);
                outKnown[(size_t)bi] = 1;
                adjust = true;
            }
        }
    }
    std::vector<std::pair<int, int>> aliases;
    bool changed = false;
    for (int bi = 0; bi < nb; ++bi) {
        auto& list = function.blocks[(size_t)bi].insts;
        std::vector<SlotVal> st = in[(size_t)bi];
        std::vector<char> erase(list.size(), 0);
        for (size_t ii = 0; ii < list.size(); ++ii) {
            bool converted = false;
            if (applyOne(list[ii], st, true, bi, (int)ii, &aliases,
                         &converted)) {
                erase[ii] = 1;
                changed = true;
            }
            if (converted) changed = true;
        }
        if (!changed) continue;
        std::vector<ir::Inst> outList;
        outList.reserve(list.size());
        for (size_t i = 0; i < list.size(); ++i) {
            if (erase[i]) continue;
            outList.push_back(std::move(list[i]));
        }
        list = std::move(outList);
    }
    if (!aliases.empty()) {
        std::unordered_map<int, int> aliasMap;
        for (const auto& a : aliases) aliasMap[a.first] = a.second;
        auto resolve = [&](int v) {
            for (size_t guard = 0; guard <= aliases.size(); ++guard) {
                auto it = aliasMap.find(v);
                if (it == aliasMap.end()) break;
                v = it->second;
            }
            return v;
        };
        for (ir::Block& b : function.blocks)
            for (ir::Inst& inInst : b.insts)
                for (int& v : inInst.uses) v = resolve(v);
    }
    return changed;
}

// Promote a spilled 16-bit value that is loaded at the top of a self-loop
// and stored at its end into a loop-carried register.  The load moves to the
// unique preheader and the store to every loop exit; inside the loop the
// value stays live through the backedge.  This is the IR counterpart of a
// loop-carried stack/register slot and removes all per-iteration temp traffic
// for the slot.
static bool promoteLoopCarriedSlots(
    ir::Function& function, const std::vector<ir::Reg>& assignment) {
    const int nv = (int)function.vregs.size();
    if ((int)assignment.size() != nv || nv == 0) return false;
    bool changed = false;
    for (int step = 0; step < 16; ++step) {
        const int nb = (int)function.blocks.size();
        std::vector<std::vector<char>> liveIn, liveOut;
        computeVRegLiveness(function, liveIn, liveOut);
        std::vector<std::vector<int>> preds((size_t)nb);
        for (int bi = 0; bi < nb; ++bi)
            for (int sx : function.blocks[(size_t)bi].succ)
                if (sx >= 0 && sx < nb) preds[(size_t)sx].push_back(bi);
        auto isTerm = [](const ir::Inst& in) {
            return in.targetBlock >= 0 || in.altBlock >= 0 ||
                   in.op == ir::Op::Jump || in.op == ir::Op::Djnz ||
                   in.op == ir::Op::Return8 ||
                   in.op == ir::Op::Return8Imm ||
                   in.op == ir::Op::ReturnVoid ||
                   in.op == ir::Op::ReturnParamA ||
                   in.op == ir::Op::ReturnParamHL ||
                   in.op == ir::Op::Return16 ||
                   in.op == ir::Op::Return16Imm;
        };
        auto overlap = [&](ir::Reg a, ir::Reg b) {
            return allocatedRegsOverlap(a, b);
        };
        bool promoted = false;
        for (int hi = 0; hi < nb && !promoted; ++hi) {
            ir::Block& header = function.blocks[(size_t)hi];
            // Reachability from the header identifies its natural-loop
            // backedges.  Structured for/while loops have one backedge;
            // self-loops are just the special case T == H.
            std::vector<char> reach((size_t)nb, 0);
            std::vector<int> work{hi};
            while (!work.empty()) {
                int b = work.back();
                work.pop_back();
                if (b < 0 || b >= nb || reach[(size_t)b]) continue;
                reach[(size_t)b] = 1;
                for (int sx : function.blocks[(size_t)b].succ)
                    if (sx >= 0 && sx < nb && !reach[(size_t)sx])
                        work.push_back(sx);
            }
            std::vector<int> latches;
            for (int p : preds[(size_t)hi])
                if (p == hi || (p >= 0 && p < nb && reach[(size_t)p]))
                    latches.push_back(p);
            if (latches.empty()) continue;
            for (int latch : latches) {
                std::vector<char> inLoop((size_t)nb, 0);
                std::vector<int> rev{latches[0] == latch ? latch : latch};
                inLoop[(size_t)hi] = 1;
                while (!rev.empty()) {
                    int b = rev.back();
                    rev.pop_back();
                    if (b < 0 || b >= nb || inLoop[(size_t)b]) continue;
                    inLoop[(size_t)b] = 1;
                    for (int p : preds[(size_t)b])
                        if (p >= 0 && p < nb && !inLoop[(size_t)p])
                            rev.push_back(p);
                }
                inLoop[(size_t)hi] = 1;
                std::vector<int> loopNodes;
                for (int b = 0; b < nb; ++b)
                    if (inLoop[(size_t)b]) loopNodes.push_back(b);
                // Unique preheader.
                std::vector<int> outsidePreds;
                for (int p : preds[(size_t)hi])
                    if (!inLoop[(size_t)p]) outsidePreds.push_back(p);
                if (outsidePreds.size() != 1) continue;
                const int pi = outsidePreds[0];
                // No other entry into the loop.
                bool entriesOk = true;
                for (int b : loopNodes) {
                    if (b == hi) continue;
                    for (int p : preds[(size_t)b])
                        if (p < 0 || p >= nb || !inLoop[(size_t)p])
                            entriesOk = false;
                }
                if (!entriesOk) continue;
                std::vector<int> exitBlocks;
                for (int b : loopNodes)
                    for (int sx : function.blocks[(size_t)b].succ)
                        if (sx >= 0 && sx < nb && !inLoop[(size_t)sx] &&
                            std::find(exitBlocks.begin(), exitBlocks.end(),
                                      sx) == exitBlocks.end())
                            exitBlocks.push_back(sx);
                if (exitBlocks.empty()) continue;
                bool exitsOk = true;
                for (int e : exitBlocks) {
                    for (int p : preds[(size_t)e])
                        if (p < 0 || p >= nb || !inLoop[(size_t)p])
                            exitsOk = false;
                }
                if (!exitsOk) continue;
                struct LoopSlot {
                    int load = -1;
                    int store = -1;
                    int def = -1;
                    bool blocked = false;
                };
                std::unordered_map<std::string, LoopSlot> slots;
                for (int ii = 0; ii < (int)header.insts.size(); ++ii) {
                    const ir::Inst& in = header.insts[(size_t)ii];
                    std::string slot;
                    if (in.op == ir::Op::Init16Operand &&
                        in.defs.size() == 1 && in.uses.empty() &&
                        privateTempOperand(in.operand, slot)) {
                        auto& ls = slots[slot];
                        if (ls.load >= 0) ls.blocked = true;
                        if (!ls.blocked) {
                            ls.load = ii;
                            ls.def = in.defs[0];
                        }
                        continue;
                    }
                    if (in.op == ir::Op::Store16Operand &&
                        in.uses.size() == 1 && in.defs.empty() &&
                        privateTempOperand(in.operand, slot)) {
                        auto& ls = slots[slot];
                        if (ls.store >= 0) ls.blocked = true;
                        if (!ls.blocked) ls.store = ii;
                        continue;
                    }
                    if (privateTempOperand(in.operand, slot))
                        slots[slot].blocked = true;
                    if (privateTempOperand(in.operand2, slot))
                        slots[slot].blocked = true;
                }
                for (auto& kv : slots) {
                    LoopSlot& ls = kv.second;
                    const std::string& slot = kv.first;
                    if (ls.blocked || ls.load < 0 || ls.store < 0 ||
                        ls.def < 0 || ls.def >= nv ||
                        ls.store <= ls.load)
                        continue;
                    const ir::Inst& load = header.insts[(size_t)ls.load];
                    const ir::Inst& store = header.insts[(size_t)ls.store];
                    if (store.uses[0] != ls.def) continue;
                    ir::Reg R = assignment[(size_t)ls.def];
                    if (R != ir::Reg::BC && R != ir::Reg::DE &&
                        R != ir::Reg::HL && R != ir::Reg::IX &&
                        R != ir::Reg::IY)
                        continue;
                    bool conflict = false;
                    // The promoted register must be free throughout every
                    // block of the loop and at both loop boundaries.
                    for (int b : loopNodes) {
                        for (int v = 0; v < nv && !conflict; ++v) {
                            if (v == ls.def) continue;
                            if (overlap(assignment[(size_t)v], R) &&
                                (liveIn[(size_t)b][(size_t)v] ||
                                 liveOut[(size_t)b][(size_t)v]))
                                conflict = true;
                        }
                        for (const ir::Inst& in :
                             function.blocks[(size_t)b].insts) {
                            if (ir::clobberMask(in) & physicalRegMask(R))
                                conflict = true;
                            for (int v : in.uses)
                                if (v != ls.def && v >= 0 && v < nv &&
                                    overlap(assignment[(size_t)v], R))
                                    conflict = true;
                            for (int v : in.defs) {
                                if (v == ls.def) continue;
                                if (v >= 0 && v < nv &&
                                    overlap(assignment[(size_t)v], R))
                                    conflict = true;
                            }
                            std::string other;
                            if (privateTempOperand(in.operand, other) &&
                                other == slot && &in != &load && &in != &store)
                                conflict = true;
                            if (privateTempOperand(in.operand2, other) &&
                                other == slot)
                                conflict = true;
                            if (b != hi &&
                                std::find(in.defs.begin(), in.defs.end(),
                                          ls.def) != in.defs.end())
                                conflict = true;
                            if (conflict) break;
                        }
                        if (conflict) break;
                    }
                    if (conflict) continue;
                    for (int v = 0; v < nv && !conflict; ++v) {
                        if (v == ls.def) continue;
                        if (overlap(assignment[(size_t)v], R) &&
                            liveOut[(size_t)pi][(size_t)v])
                            conflict = true;
                    }
                    for (int e : exitBlocks) {
                        for (int v = 0; v < nv && !conflict; ++v)
                            if (v != ls.def &&
                                overlap(assignment[(size_t)v], R) &&
                                liveIn[(size_t)e][(size_t)v])
                                conflict = true;
                    }
                    // No new definition of the carried vreg after the in-loop
                    // store in the header (otherwise the exit store would see
                    // a later value than the original store).
                    for (int ii = ls.store + 1;
                         ii < (int)header.insts.size() && !conflict; ++ii)
                        if (std::find(header.insts[(size_t)ii].defs.begin(),
                                      header.insts[(size_t)ii].defs.end(),
                                      ls.def) !=
                            header.insts[(size_t)ii].defs.end())
                            conflict = true;
                    if (conflict) continue;
                    ir::Block& pre = function.blocks[(size_t)pi];
                    int prePos = (int)pre.insts.size();
                    while (prePos > 0 &&
                           isTerm(pre.insts[(size_t)prePos - 1]))
                        --prePos;
                    ir::Inst init = load;
                    init.uses.clear();
                    init.defs = {ls.def};
                    pre.insts.insert(pre.insts.begin() + (long long)prePos,
                                     std::move(init));
                    for (int e : exitBlocks) {
                        ir::Inst st = store;
                        st.uses = {ls.def};
                        st.defs.clear();
                        function.blocks[(size_t)e].insts.insert(
                            function.blocks[(size_t)e].insts.begin(),
                            std::move(st));
                    }
                    std::vector<ir::Inst> out;
                    out.reserve(header.insts.size());
                    for (int ii = 0; ii < (int)header.insts.size(); ++ii) {
                        if (ii == ls.load || ii == ls.store) continue;
                        out.push_back(std::move(header.insts[(size_t)ii]));
                    }
                    header.insts = std::move(out);
                    changed = true;
                    promoted = true;
                    break;
                }
                if (promoted) break;
            }
        }
        if (!promoted) break;
    }
    return changed;
}

// Recognize the clipped row-multiply pattern in a structured byte loop:
//
//   sy = max(row*8 - top, 0);       offset = sy * stride;
//
// When row increments by one and stride/top are loop-invariant, maintain the
// low byte of sy*stride as a recurrence instead.  The preheader computes
//   prod = -(top & 7) * stride
// and every iteration adds stride*8.  On paths where row*8 < top, sy is
// still written as zero, but prod keeps its negative correction until the
// first row that crosses top.  This is an IR-level scalar-evolution fold, not
// a post-emission peephole, and it removes the Mul8 helper call from the row
// loop entirely.
static bool foldLoopMulInduction(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    if (nv == 0 || nb == 0) return false;
    std::unordered_map<int, std::vector<std::pair<int, int>>> defs;
    for (int b = 0; b < nb; ++b) {
        const auto& list = function.blocks[(size_t)b].insts;
        for (int i = 0; i < (int)list.size(); ++i)
            for (int d : list[(size_t)i].defs)
                if (d >= 0 && d < nv) defs[d].push_back({b, i});
    }
    auto defsOf = [&](int v) -> const std::vector<std::pair<int, int>>& {
        static const std::vector<std::pair<int, int>> empty;
        auto it = defs.find(v);
        return it == defs.end() ? empty : it->second;
    };
    auto countUses = [&](int v) {
        int n = 0;
        for (const ir::Block& bb : function.blocks)
            for (const ir::Inst& in : bb.insts)
                for (int u : in.uses)
                    if (u == v) ++n;
        return n;
    };
    auto isTerm = [](const ir::Inst& in) {
        return in.targetBlock >= 0 || in.altBlock >= 0 ||
               in.op == ir::Op::Jump || in.op == ir::Op::Djnz ||
               in.op == ir::Op::Return8 || in.op == ir::Op::Return8Imm ||
               in.op == ir::Op::ReturnVoid ||
               in.op == ir::Op::ReturnParamA ||
               in.op == ir::Op::ReturnParamHL ||
               in.op == ir::Op::Return16 || in.op == ir::Op::Return16Imm;
    };
    auto addVReg = [&]() {
        ir::VReg v;
        v.width = 1;
        function.vregs.push_back(v);
        return (int)function.vregs.size() - 1;
    };
    for (int loadBlock = 0; loadBlock < nb; ++loadBlock) {
        auto& loadList = function.blocks[(size_t)loadBlock].insts;
        for (int mi = 0; mi < (int)loadList.size(); ++mi) {
            if (loadList[(size_t)mi].op != ir::Op::Mul8 ||
                loadList[(size_t)mi].uses.size() != 2 ||
                loadList[(size_t)mi].defs.size() != 1)
                continue;
            const int mulDef = loadList[(size_t)mi].defs[0];
            const int mulUse0 = loadList[(size_t)mi].uses[0];
            const int mulUse1 = loadList[(size_t)mi].uses[1];
            for (int side = 0; side < 2; ++side) {
                int sy = side == 0 ? mulUse0 : mulUse1;
                int stride = side == 0 ? mulUse1 : mulUse0;
                if (sy == stride) continue;
                const auto& sdefs = defsOf(sy);
                if (sdefs.size() != 2) continue;
                int subB = -1, subI = -1, syMoveB = -1, syMoveI = -1;
                int y0 = -1, top = -1;
                int zeroDefs = 0, subDefs = 0;
                bool ok = true;
                for (auto [db, di] : sdefs) {
                    const ir::Inst& in =
                        function.blocks[(size_t)db].insts[(size_t)di];
                    bool defsSy = false;
                    for (int d : in.defs) if (d == sy) defsSy = true;
                    if (!defsSy) { ok = false; continue; }
                    if (in.op == ir::Op::Init8Const && in.imm == 0) {
                        zeroDefs++;
                    } else if (in.op == ir::Op::Move8 &&
                               in.uses.size() == 1 &&
                               in.defs.size() == 1 &&
                               in.uses[0] >= 0 && in.uses[0] < nv) {
                        int src = in.uses[0];
                        const auto& srcDefs = defsOf(src);
                        if (srcDefs.size() != 1 || countUses(src) != 1) {
                            ok = false;
                            continue;
                        }
                        const ir::Inst& srcIn =
                            function.blocks[(size_t)srcDefs[0].first]
                                .insts[(size_t)srcDefs[0].second];
                        if (srcIn.op == ir::Op::Sub8 &&
                            srcIn.uses.size() == 2) {
                            subDefs++;
                            subB = srcDefs[0].first;
                            subI = srcDefs[0].second;
                            syMoveB = db;
                            syMoveI = di;
                            y0 = srcIn.uses[0];
                            top = srcIn.uses[1];
                        } else {
                            ok = false;
                        }
                    } else if (in.op == ir::Op::Sub8 &&
                               in.uses.size() == 2) {
                        subDefs++;
                        subB = db;
                        subI = di;
                        syMoveB = db;
                        syMoveI = di;
                        y0 = in.uses[0];
                        top = in.uses[1];
                    } else {
                        ok = false;
                    }
                }
                if (!ok || zeroDefs != 1 || subDefs != 1 ||
                    subB < 0 || syMoveB < 0 || y0 < 0 || top < 0)
                    continue;
                const auto& topDefs = defsOf(top);
                const auto& strideDefs = defsOf(stride);
                if (topDefs.size() != 1 || strideDefs.size() != 1)
                    continue;
                int preB = topDefs[0].first;
                if (strideDefs[0].first != preB) continue;
                // Resolve y0 through its Move8 back to the shift of row.
                const auto& y0Defs = defsOf(y0);
                if (y0Defs.size() != 1) continue;
                int y0B = y0Defs[0].first, y0I = y0Defs[0].second;
                const ir::Inst& y0In =
                    function.blocks[(size_t)y0B].insts[(size_t)y0I];
                int shlB = -1, shlI = -1;
                if (y0In.op == ir::Op::Shl8 && y0In.imm == 3 &&
                    y0In.uses.size() == 1 && y0In.defs.size() == 1 &&
                    y0In.defs[0] == y0) {
                    shlB = y0B;
                    shlI = y0I;
                } else if (y0In.op == ir::Op::Move8 &&
                           y0In.uses.size() == 1 &&
                           y0In.defs.size() == 1 &&
                           y0In.defs[0] == y0 &&
                           y0In.uses[0] >= 0 && y0In.uses[0] < nv) {
                    int ys = y0In.uses[0];
                    const auto& ysDefs = defsOf(ys);
                    if (ysDefs.size() != 1 || countUses(ys) != 1)
                        continue;
                    shlB = ysDefs[0].first;
                    shlI = ysDefs[0].second;
                } else {
                    continue;
                }
                const ir::Inst& sh =
                    function.blocks[(size_t)shlB].insts[(size_t)shlI];
                if (sh.op != ir::Op::Shl8 || sh.imm != 3 ||
                    sh.uses.size() != 1 || sh.defs.size() != 1)
                    continue;
                int row = sh.uses[0];
                const auto& rowDefs = defsOf(row);
                if (rowDefs.size() != 2) continue;
                int incRowB = -1, incRowI = -1, initialRowB = -1;
                bool rowOk = true;
                for (auto [db, di] : rowDefs) {
                    const ir::Inst& in =
                        function.blocks[(size_t)db].insts[(size_t)di];
                    bool defsRow = false;
                    for (int d : in.defs) if (d == row) defsRow = true;
                    if (!defsRow) { rowOk = false; continue; }
                    if (in.op == ir::Op::Inc8 && in.uses.size() == 1 &&
                        in.uses[0] == row) {
                        incRowB = db;
                        incRowI = di;
                    } else if (initialRowB < 0) {
                        initialRowB = db;
                    } else {
                        rowOk = false;
                    }
                }
                if (!rowOk || incRowB < 0 || incRowB == preB ||
                    initialRowB != preB)
                    continue;
                // Preheader defines top, stride and the initial row once per
                // actor view: compute prod = -(top & 7) * stride there.
                int mask = addVReg(), zero = addVReg(), neg = addVReg();
                int stride8 = addVReg(), initProd = addVReg(), prod = addVReg();
                ir::Block& pre = function.blocks[(size_t)preB];
                int prePos = (int)pre.insts.size();
                while (prePos > 0 &&
                       isTerm(pre.insts[(size_t)prePos - 1]))
                    --prePos;
                auto make1 = [&](ir::Op op, std::vector<int> uses,
                                  std::vector<int> defs, int64_t imm) {
                    ir::Inst in;
                    in.op = op;
                    in.uses = std::move(uses);
                    in.defs = std::move(defs);
                    in.imm = imm;
                    return in;
                };
                std::vector<ir::Inst> initSeq;
                initSeq.push_back(make1(ir::Op::And8Imm, {top}, {mask}, 7));
                initSeq.push_back(make1(ir::Op::Init8Const, {}, {zero}, 0));
                initSeq.push_back(make1(ir::Op::Sub8, {zero, mask}, {neg}, 0));
                initSeq.push_back(make1(ir::Op::Shl8, {stride}, {stride8}, 3));
                initSeq.push_back(make1(ir::Op::Mul8, {neg, stride}, {initProd}, 0));
                initSeq.push_back(make1(ir::Op::Move8, {initProd}, {prod}, 0));
                pre.insts.insert(
                    pre.insts.begin() + (long long)prePos,
                    std::make_move_iterator(initSeq.begin()),
                    std::make_move_iterator(initSeq.end()));
                // The subtraction is only used by the Move8 to sy.  Erase it
                // and turn that Move8 into sy = prod.  The y0 shift/comparison
                // stays because y0 is also the branch condition.
                auto& moveInst =
                    function.blocks[(size_t)syMoveB].insts[(size_t)syMoveI];
                moveInst.op = ir::Op::Move8;
                moveInst.uses = {prod};
                moveInst.defs = {sy};
                moveInst.imm = 0;
                if (subB != syMoveB || subI != syMoveI) {
                    function.blocks[(size_t)subB].insts.erase(
                        function.blocks[(size_t)subB].insts.begin() +
                        (long long)subI);
                    if (subB == loadBlock && subI < mi) --mi;
                    if (subB == incRowB && subI < incRowI) --incRowI;
                }
                ir::Inst& mulInst = function.blocks[(size_t)loadBlock]
                                        .insts[(size_t)mi];
                mulInst.op = ir::Op::Move8;
                mulInst.uses = {sy};
                mulInst.defs = {mulDef};
                mulInst.imm = 0;
                function.blocks[(size_t)incRowB].insts.insert(
                    function.blocks[(size_t)incRowB].insts.begin() +
                        (long long)incRowI,
                    make1(ir::Op::Add8, {prod, stride8}, {prod}, 0));
                return true;
            }
        }
    }
    return false;
}

// Hoist a private-slot load that is loop-invariant into the register that was
// assigned to its result.  This is the register-allocation-side counterpart
// of LICM: after spills are introduced, a value used in a compact loop may
// exist only as `ld r,(slot)` inside the body.  If the slot is not written in
// the loop and the register is free across the loop, move that load to the
// preheader instead of reloading the same memory on every iteration.
static bool hoistLoopInvariantSlotLoads(
    ir::Function& function, const std::vector<ir::Reg>& assignment) {
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    if ((int)assignment.size() != nv || nv == 0) return false;
    auto overlap = [&](ir::Reg a, ir::Reg b) {
        return allocatedRegsOverlap(a, b);
    };
    auto isTerm = [](const ir::Inst& in) {
        return in.targetBlock >= 0 || in.altBlock >= 0 ||
               in.op == ir::Op::Jump || in.op == ir::Op::Djnz ||
               in.op == ir::Op::Return8 || in.op == ir::Op::Return8Imm ||
               in.op == ir::Op::ReturnVoid ||
               in.op == ir::Op::ReturnParamA ||
               in.op == ir::Op::ReturnParamHL ||
               in.op == ir::Op::Return16 || in.op == ir::Op::Return16Imm;
    };
    for (int step = 0; step < 16; ++step) {
        std::vector<std::vector<char>> liveIn, liveOut;
        computeVRegLiveness(function, liveIn, liveOut);
        std::vector<std::vector<int>> preds((size_t)nb);
        for (int b = 0; b < nb; ++b)
            for (int sx : function.blocks[(size_t)b].succ)
                if (sx >= 0 && sx < nb) preds[(size_t)sx].push_back(b);
        bool changed = false;
        for (int bi = 0; bi < nb && !changed; ++bi) {
            ir::Block& block = function.blocks[(size_t)bi];
            bool self = false;
            for (int sx : block.succ)
                if (sx == bi) self = true;
            if (!self) continue;
            std::vector<int> outside;
            for (int p : preds[(size_t)bi])
                if (p != bi) outside.push_back(p);
            if (outside.size() != 1) continue;
            const int pi = outside[0];
            ir::Block& pre = function.blocks[(size_t)pi];
            bool hasBarrier = false;
            for (const ir::Inst& in : block.insts)
                if (in.op == ir::Op::AsmBlock ||
                    in.op == ir::Op::CallIndirectBC)
                    hasBarrier = true;
            if (hasBarrier) continue;
            // Collect private-slot loads/stores in the loop body.
            std::unordered_map<std::string, int> loadCount;
            std::unordered_map<std::string, int> storeCount;
            for (const ir::Inst& in : block.insts) {
                std::string slot;
                if ((in.op == ir::Op::Init8Operand ||
                     in.op == ir::Op::Init16Operand) &&
                    in.uses.empty() && in.defs.size() == 1 &&
                    privateTempOperand(in.operand, slot)) {
                    loadCount[slot]++;
                } else if (privateTempOperand(in.operand, slot) &&
                           (in.op == ir::Op::Store8Operand ||
                            in.op == ir::Op::Store16Operand ||
                            in.op == ir::Op::Store8OperandImm ||
                            in.op == ir::Op::Store16OperandImm)) {
                    storeCount[slot]++;
                } else if (privateTempOperand(in.operand, slot) &&
                           in.op != ir::Op::Init8Operand &&
                           in.op != ir::Op::Init16Operand) {
                    // Unknown use of the private slot.
                    storeCount[slot]++;
                }
            }
            for (size_t ii = 0; ii < block.insts.size() && !changed; ++ii) {
                const ir::Inst& load = block.insts[ii];
                std::string slot;
                if ((load.op != ir::Op::Init8Operand &&
                     load.op != ir::Op::Init16Operand) ||
                    !load.uses.empty() || load.defs.size() != 1 ||
                    !privateTempOperand(load.operand, slot))
                    continue;
                if (loadCount[slot] != 1 || storeCount.count(slot)) continue;
                int v = load.defs[0];
                if (v < 0 || v >= nv) continue;
                int width = load.op == ir::Op::Init8Operand ? 1 : 2;
                if (function.vregs[(size_t)v].width != width) continue;
                ir::Reg R = assignment[(size_t)v];
                if (R == ir::Reg::None) continue;
                bool conflict = false;
                for (int v2 = 0; v2 < nv && !conflict; ++v2) {
                    if (v2 == v) continue;
                    if (!overlap(assignment[(size_t)v2], R)) continue;
                    if (liveIn[(size_t)bi][(size_t)v2] ||
                        liveOut[(size_t)bi][(size_t)v2] ||
                        liveOut[(size_t)pi][(size_t)v2])
                        conflict = true;
                    for (const ir::Inst& in : block.insts) {
                        for (int u : in.uses)
                            if (u == v2) conflict = true;
                        for (int d : in.defs)
                            if (d == v2) conflict = true;
                    }
                }
                if (conflict) continue;
                for (const ir::Inst& in : block.insts)
                    if (ir::clobberMask(in) & physicalRegMask(R)) {
                        bool definesV = false;
                        for (int d : in.defs)
                            if (d == v) definesV = true;
                        // The original load itself defines v; ignore its
                        // own A-clobber.  Other clobbers of R are conflicts.
                        if (!definesV) conflict = true;
                    }
                if (ir::clobberMask(pre.insts.back()) &
                    physicalRegMask(R))
                    conflict = true;
                if (conflict) continue;
                int prePos = (int)pre.insts.size();
                while (prePos > 0 &&
                       isTerm(pre.insts[(size_t)prePos - 1]))
                    --prePos;
                ir::Inst moved = std::move(block.insts[ii]);
                block.insts.erase(block.insts.begin() + (long long)ii);
                pre.insts.insert(pre.insts.begin() + (long long)prePos,
                                 std::move(moved));
                changed = true;
            }
        }
        if (!changed) break;
    }
    return false;
}

// The loop-counter PUSH/POP transform is speculative: it only pays off when
// the allocator actually uses B or C for some non-counter value inside the
// loop.  After colouring we know that answer.  If the body uses neither byte
// (and contains no calls/inline asm that could clobber BC), replace the
// save/restore pair with the original DJNZ and remove the otherwise useless
// stack traffic.
static bool pruneUnusedCounterSaves(
    ir::Function& function, const std::vector<ir::Reg>& assignment) {
    const int nb = (int)function.blocks.size();
    const int nv = (int)function.vregs.size();
    if ((int)assignment.size() != nv) return false;
    const uint32_t bcBits =
        (1u << (int)ir::Reg::B) | (1u << (int)ir::Reg::C);
    bool changed = false;
    for (int bi = 0; bi < nb; ++bi) {
        auto& insts = function.blocks[(size_t)bi].insts;
        if (insts.empty() || insts.front().op != ir::Op::PushBC ||
            insts.front().uses.size() != 2)
            continue;
        int vb = insts.front().uses[0];
        int vc = insts.front().uses[1];
        if (vb < 0 || vb >= nv || vc < 0 || vc >= nv)
            continue;
        if (assignment[(size_t)vb] != ir::Reg::B ||
            assignment[(size_t)vc] != ir::Reg::C)
            continue;
        int popBlock = -1;
        int popIndex = -1;
        int popCount = 0;
        for (int b = 0; b < nb; ++b) {
            auto& list = function.blocks[(size_t)b].insts;
            for (size_t i = 0; i < list.size(); ++i) {
                if (list[i].op == ir::Op::PopBCDjnz &&
                    list[i].targetBlock == bi) {
                    popBlock = b;
                    popIndex = (int)i;
                    ++popCount;
                }
            }
        }
        if (popCount != 1) continue;
        std::vector<int> work{bi};
        std::vector<char> seen((size_t)nb, 0);
        bool usesBC = false;
        bool unsafe = false;
        while (!work.empty() && !usesBC && !unsafe) {
            int b = work.back();
            work.pop_back();
            if (b < 0 || b >= nb || seen[(size_t)b]) continue;
            seen[(size_t)b] = 1;
            auto& list = function.blocks[(size_t)b].insts;
            bool isStep = false;
            for (const ir::Inst& in : list)
                if (in.op == ir::Op::PopBCDjnz) isStep = true;
            if (isStep) continue;
            for (const ir::Inst& in : list) {
                if (in.op == ir::Op::PushBC ||
                    in.op == ir::Op::PopBCDjnz)
                    continue;
                if (in.op == ir::Op::Call ||
                    in.op == ir::Op::CallIndirectBC ||
                    in.op == ir::Op::AsmBlock || in.op == ir::Op::In8 ||
                    in.op == ir::Op::Out8 || in.op == ir::Op::Di ||
                    in.op == ir::Op::Ei || in.op == ir::Op::Halt || in.op == ir::Op::And8PtrPostInc || in.op == ir::Op::Or8PtrPostInc || in.op == ir::Op::Xor8PtrPostInc || in.op == ir::Op::And8Ptr || in.op == ir::Op::Or8Ptr || in.op == ir::Op::Xor8Ptr || in.op == ir::Op::AddPairByReg8) {
                    unsafe = true;
                    break;
                }
                for (int v : in.uses)
                    if (v >= 0 && v < nv &&
                        (physicalRegMask(assignment[(size_t)v]) & bcBits)) {
                        usesBC = true;
                        break;
                    }
                if (usesBC) break;
                for (int v : in.defs)
                    if (v >= 0 && v < nv &&
                        (physicalRegMask(assignment[(size_t)v]) & bcBits)) {
                        usesBC = true;
                        break;
                    }
                if (usesBC) break;
            }
            if (isStep || usesBC || unsafe) continue;
            for (int s : function.blocks[(size_t)b].succ)
                work.push_back(s);
        }
        if (usesBC || unsafe) continue;
        ir::Inst dj;
        dj.op = ir::Op::Djnz;
        dj.uses = {vb};
        dj.targetBlock = bi;
        if (popBlock < 0 || popIndex < 0) continue;
        function.blocks[(size_t)popBlock].insts[(size_t)popIndex] =
            std::move(dj);
        insts.erase(insts.begin());
        changed = true;
    }
    return changed;
}

// Once physical registers are assigned, a pair copy from HL to DE (or DE to HL)
// can be emitted as EX DE,HL instead of two byte loads.  This is only valid
// when the source pair is dead after the copy; EX leaves the old destination in
// the source register.  The same transformation used to run as an assembly
// peephole with textual liveness; here it sees the IR values and the final
// colouring directly.
static bool foldAssignedPairExchanges(
    ir::Function& function, const std::vector<ir::Reg>& assignment) {
    const int nv = (int)function.vregs.size();
    if ((int)assignment.size() != nv) return false;
    bool hasMove = false;
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts)
            if (in.op == ir::Op::Move16) hasMove = true;
    if (!hasMove) return false;
    // EX changes both DE and HL.  If the source pair was not written by the
    // function before, the body wrapper would newly have to save it; that
    // extra push/pop can outweigh the one-byte EX saving.  Leave such copies
    // to the late assembly rule, which runs after wrapper analysis.
    uint32_t functionWrites = 0;
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            functionWrites |= ir::clobberMask(in);
            for (int v : in.defs)
                if (v >= 0 && v < nv)
                    functionWrites |= physicalRegMask(assignment[(size_t)v]);
            if (in.op == ir::Op::Call ||
                in.op == ir::Op::CallIndirectBC ||
                in.op == ir::Op::AsmBlock)
                functionWrites |= physicalRegMask(ir::Reg::DE) |
                                  physicalRegMask(ir::Reg::HL);
        }
    }
    const int nb = (int)function.blocks.size();
    std::vector<std::vector<char>> use((size_t)nb,
                                       std::vector<char>((size_t)nv, 0));
    std::vector<std::vector<char>> def((size_t)nb,
                                       std::vector<char>((size_t)nv, 0));
    for (int bi = 0; bi < nb; ++bi) {
        std::vector<char> seen((size_t)nv, 0);
        for (const ir::Inst& in : function.blocks[(size_t)bi].insts) {
            for (int v : in.uses)
                if (v >= 0 && v < nv && !seen[(size_t)v])
                    use[(size_t)bi][(size_t)v] = 1;
            for (int v : in.uses)
                if (v >= 0 && v < nv) seen[(size_t)v] = 1;
            for (int v : in.defs)
                if (v >= 0 && v < nv) {
                    def[(size_t)bi][(size_t)v] = 1;
                    seen[(size_t)v] = 1;
                }
        }
    }
    // Use the standard liveness definition: use-before-def is live-in even if
    // the same value is overwritten later in the block.
    std::vector<std::vector<char>> liveIn(
        (size_t)nb, std::vector<char>((size_t)nv, 0));
    std::vector<std::vector<char>> liveOut(
        (size_t)nb, std::vector<char>((size_t)nv, 0));
    bool progress = true;
    while (progress) {
        progress = false;
        for (int bi = nb - 1; bi >= 0; --bi) {
            std::vector<char> out((size_t)nv, 0);
            for (int s : function.blocks[(size_t)bi].succ)
                if (s >= 0 && s < nb)
                    for (int v = 0; v < nv; ++v)
                        if (liveIn[(size_t)s][(size_t)v])
                            out[(size_t)v] = 1;
            std::vector<char> in((size_t)nv, 0);
            for (int v = 0; v < nv; ++v)
                in[(size_t)v] =
                    use[(size_t)bi][(size_t)v] ||
                    (!def[(size_t)bi][(size_t)v] &&
                     out[(size_t)v]);
            if (in != liveIn[(size_t)bi] ||
                out != liveOut[(size_t)bi]) {
                liveIn[(size_t)bi] = std::move(in);
                liveOut[(size_t)bi] = std::move(out);
                progress = true;
            }
        }
    }
    bool changed = false;
    for (int bi = 0; bi < nb; ++bi) {
        std::vector<char> live = liveOut[(size_t)bi];
        auto& insts = function.blocks[(size_t)bi].insts;
        for (int ii = (int)insts.size() - 1; ii >= 0; --ii) {
            ir::Inst& in = insts[(size_t)ii];
            if (in.op == ir::Op::Move16 && in.uses.size() == 1 &&
                in.defs.size() == 1 && in.forced.empty()) {
                int src = in.uses[0];
                int dst = in.defs[0];
                if (src >= 0 && src < nv && dst >= 0 && dst < nv &&
                    src != dst) {
                    ir::Reg sr = assignment[(size_t)src];
                    ir::Reg dr = assignment[(size_t)dst];
                    bool opposite =
                        (sr == ir::Reg::HL && dr == ir::Reg::DE) ||
                        (sr == ir::Reg::DE && dr == ir::Reg::HL);
                    bool sourceLive = false;
                    if (opposite) {
                        uint32_t srcMask = physicalRegMask(sr);
                        for (int v = 0; v < nv; ++v)
                            if (live[(size_t)v] &&
                                (physicalRegMask(assignment[(size_t)v]) &
                                 srcMask)) {
                                sourceLive = true;
                                break;
                            }
                    }
                    bool sourceAlreadySaved =
                        opposite &&
                        (functionWrites & (1u << (int)sr)) != 0;
                    if (opposite && !sourceLive && sourceAlreadySaved) {
                        in.op = ir::Op::Exchange16;
                        changed = true;
                    }
                }
            }
            for (int v : in.defs)
                if (v >= 0 && v < nv) live[(size_t)v] = 0;
            for (int v : in.uses)
                if (v >= 0 && v < nv) live[(size_t)v] = 1;
        }
    }
    return changed;
}

// Fuse an in-place inc/dec byte followed immediately by a truth branch on the
// same vreg.  The inc/dec already sets Z; modeling the pair as one branch also
// tells the allocator that A is not clobbered, so a live accumulator can stay
// in A across the loop back-edge.
bool CodeGen::foldIncDecBranches(ir::Function& function) {
    for (ir::Block& block : function.blocks) {
        auto& insts = block.insts;
        for (size_t i = 0; i + 1 < insts.size(); ++i) {
            const ir::Inst& a = insts[i];
            if ((a.op != ir::Op::Inc8 && a.op != ir::Op::Dec8) ||
                a.uses.size() != 1 || a.defs.size() != 1 ||
                a.uses[0] != a.defs[0] || !a.forced.empty())
                continue;
            const ir::Inst& b = insts[i + 1];
            if (b.op != ir::Op::TruthBranch8 || b.uses.size() != 1 ||
                b.uses[0] != a.uses[0] || !b.forced.empty() ||
                b.targetBlock < 0 || b.altBlock < 0)
                continue;
            ir::Inst fused = a;
            fused.op = ir::Op::IncDecBranch8;
            fused.imm = a.op == ir::Op::Inc8 ? 1 : -1;
            fused.targetBlock = b.targetBlock;
            fused.altBlock = b.altBlock;
            fused.cond = b.cond;
            insts[i] = std::move(fused);
            insts.erase(insts.begin() + (long long)i + 1);
        }
    }
    return true;
}

static void computeVRegLiveness(
    const ir::Function& function,
    std::vector<std::vector<char>>& liveIn,
    std::vector<std::vector<char>>& liveOut) {
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    std::vector<std::vector<char>> use(
        (size_t)nb, std::vector<char>((size_t)nv, 0));
    std::vector<std::vector<char>> def(
        (size_t)nb, std::vector<char>((size_t)nv, 0));
    for (int bi = 0; bi < nb; ++bi) {
        std::vector<char> seen((size_t)nv, 0);
        for (const ir::Inst& in : function.blocks[(size_t)bi].insts) {
            for (int v : in.uses)
                if (v >= 0 && v < nv && !seen[(size_t)v])
                    use[(size_t)bi][(size_t)v] = 1;
            for (int v : in.uses)
                if (v >= 0 && v < nv) seen[(size_t)v] = 1;
            for (int v : in.defs)
                if (v >= 0 && v < nv) {
                    def[(size_t)bi][(size_t)v] = 1;
                    seen[(size_t)v] = 1;
                }
        }
    }
    liveIn.assign((size_t)nb, std::vector<char>((size_t)nv, 0));
    liveOut.assign((size_t)nb, std::vector<char>((size_t)nv, 0));
    bool progress = true;
    while (progress) {
        progress = false;
        for (int bi = nb - 1; bi >= 0; --bi) {
            std::vector<char> out((size_t)nv, 0);
            for (int s : function.blocks[(size_t)bi].succ)
                if (s >= 0 && s < nb)
                    for (int v = 0; v < nv; ++v)
                        if (liveIn[(size_t)s][(size_t)v])
                            out[(size_t)v] = 1;
            std::vector<char> in((size_t)nv, 0);
            for (int v = 0; v < nv; ++v)
                in[(size_t)v] =
                    use[(size_t)bi][(size_t)v] ||
                    (!def[(size_t)bi][(size_t)v] &&
                     out[(size_t)v]);
            if (in != liveIn[(size_t)bi] ||
                out != liveOut[(size_t)bi]) {
                liveIn[(size_t)bi] = std::move(in);
                liveOut[(size_t)bi] = std::move(out);
                progress = true;
            }
        }
    }
}

static void markImm16PairScratch(ir::Function& function,
                                 const std::vector<ir::Reg>& assignment) {
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    if ((int)assignment.size() != nv) return;
    std::vector<std::vector<char>> liveIn, liveOut;
    computeVRegLiveness(function, liveIn, liveOut);
    const uint32_t deMask = physicalRegMask(ir::Reg::DE);
    for (int bi = 0; bi < nb; ++bi) {
        auto& insts = function.blocks[(size_t)bi].insts;
        std::vector<char> live = liveOut[(size_t)bi];
        for (int ii = (int)insts.size() - 1; ii >= 0; --ii) {
            ir::Inst& in = insts[(size_t)ii];
            if (in.op == ir::Op::Add16Imm ||
                in.op == ir::Op::Sub16Imm) {
                in.pairScratch = false;
                if (in.uses.size() == 1 && in.defs.size() == 1) {
                    ir::Reg s = assignment[(size_t)in.uses[0]];
                    ir::Reg d = assignment[(size_t)in.defs[0]];
                    if (s == ir::Reg::HL && d == ir::Reg::HL) {
                        bool deLive = false;
                        for (int v = 0; v < nv; ++v)
                            if (live[(size_t)v] &&
                                (physicalRegMask(assignment[(size_t)v]) &
                                 deMask)) {
                                deLive = true;
                                break;
                            }
                        in.pairScratch = !deLive;
                    }
                }
            }
            for (int v : in.defs)
                if (v >= 0 && v < nv) live[(size_t)v] = 0;
            for (int v : in.uses)
                if (v >= 0 && v < nv) live[(size_t)v] = 1;
        }
    }
}

// A DJNZ loop keeps its count in B and the enclosing countdown in C for the
// whole body.  In a loop with heavy pointer traffic that blocks the BC pair
// for no good reason.  Save the pair with PUSH BC on loop entry and restore
// it with POP BC immediately before DJNZ.  The dedicated IR ops make the
// saved pair's live ranges explicit: both counters are defined at the
// POP/DJNZ and consumed at the PUSH, so inside the body BC is free for a
// short-lived pointer while loop-carried values stay in DE/HL.
bool CodeGen::foldDjnzCounterSave(ir::Function& function,
                                 bool* changedOut) {
    const int nv = (int)function.vregs.size();
    const int nb = (int)function.blocks.size();
    if (nv == 0 || nb == 0) return true;
    std::vector<uint32_t> forcedMask((size_t)nv, 0);
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts)
            for (const auto& f : in.forced)
                if (f.first >= 0 && f.first < nv)
                    forcedMask[(size_t)f.first] |= 1u << (int)f.second;
    std::vector<std::vector<char>> liveIn, liveOut;
    computeVRegLiveness(function, liveIn, liveOut);
    bool changed = false;
    for (int bi = 0; bi < nb; ++bi) {
        auto& insts = function.blocks[(size_t)bi].insts;
        for (size_t i = 0; i < insts.size(); ++i) {
            const ir::Inst& dj = insts[i];
            if (dj.op != ir::Op::Djnz || dj.uses.size() != 1)
                continue;
            int vb = dj.uses[0];
            int target = dj.targetBlock;
            if (vb < 0 || vb >= nv || target < 0 || target >= nb ||
                target == bi)
                continue;
            if (function.vregs[(size_t)vb].width != 1) continue;
            auto& body = function.blocks[(size_t)target].insts;
            if (!body.empty() && body.front().op == ir::Op::PushBC)
                continue;
            int vc = -1;
            int cCount = 0;
            for (int v = 0; v < nv; ++v) {
                if (function.vregs[(size_t)v].width != 1) continue;
                if (!(forcedMask[(size_t)v] &
                      (1u << (int)ir::Reg::C)))
                    continue;
                if (!liveIn[(size_t)target][(size_t)v]) continue;
                vc = v;
                ++cCount;
            }
            if (cCount != 1 || vc == vb) continue;
            // Is there actually pressure for more than DE/HL inside the
            // body?  Count simultaneously live 16-bit values while walking
            // the body backwards.
            int maxPairLive = 0;
            std::vector<char> live = liveOut[(size_t)target];
            for (int j = (int)body.size() - 1; j >= 0; --j) {
                const ir::Inst& in = body[(size_t)j];
                int livePairs = 0;
                for (int v = 0; v < nv; ++v) {
                    if (function.vregs[(size_t)v].width != 2) continue;
                    bool usedHere = false;
                    for (int u : in.uses)
                        if (u == v) usedHere = true;
                    for (int d : in.defs)
                        if (d == v) usedHere = true;
                    if (live[(size_t)v] || usedHere) ++livePairs;
                }
                if (livePairs > maxPairLive) maxPairLive = livePairs;
                for (int v : in.defs)
                    if (v >= 0 && v < nv) live[(size_t)v] = 0;
                for (int v : in.uses)
                    if (v >= 0 && v < nv) live[(size_t)v] = 1;
            }
            if (maxPairLive < 3) continue;
            ir::Inst push;
            push.op = ir::Op::PushBC;
            push.uses = {vb, vc};
            push.forced.push_back({vb, ir::Reg::B});
            push.forced.push_back({vc, ir::Reg::C});
            body.insert(body.begin(), std::move(push));
            ir::Inst pop;
            pop.op = ir::Op::PopBCDjnz;
            pop.defs = {vb, vc};
            pop.targetBlock = target;
            pop.forced.push_back({vb, ir::Reg::B});
            pop.forced.push_back({vc, ir::Reg::C});
            insts[i] = std::move(pop);
            changed = true;
            break;
        }
    }
    if (changedOut) *changedOut = changed;
    return true;
}

bool CodeGen::foldImm16Arithmetic(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<char> constCandidate((size_t)nv, 0);
    std::vector<unsigned> constVal((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int v : in.defs)
                if (v >= 0 && v < nv) defCount[(size_t)v]++;
            if (in.op == ir::Op::Init16Const && in.uses.empty() &&
                in.defs.size() == 1) {
                int d = in.defs[0];
                if (d >= 0 && d < nv) {
                    constCandidate[(size_t)d] = 1;
                    constVal[(size_t)d] =
                        (unsigned)in.imm & 0xFFFFu;
                }
            }
        }
    }
    for (int v = 0; v < nv; ++v)
        if (defCount[(size_t)v] != 1)
            constCandidate[(size_t)v] = 0;
    for (ir::Block& b : function.blocks) {
        for (ir::Inst& in : b.insts) {
            if ((in.op != ir::Op::Add16 &&
                 in.op != ir::Op::Sub16) ||
                in.uses.size() != 2 || in.defs.size() != 1)
                continue;
            int left = in.uses[0];
            int right = in.uses[1];
            if (left < 0 || left >= nv || right < 0 || right >= nv)
                continue;
            int var = -1;
            int constant = -1;
            if (!constCandidate[(size_t)left] &&
                constCandidate[(size_t)right]) {
                var = left;
                constant = right;
            } else if (in.op == ir::Op::Add16 &&
                       constCandidate[(size_t)left] &&
                       !constCandidate[(size_t)right]) {
                var = right;
                constant = left;
            }
            if (var < 0) continue;
            unsigned cv = constVal[(size_t)constant];
            if (cv == 0) continue;
            in.op = in.op == ir::Op::Add16 ? ir::Op::Add16Imm
                                           : ir::Op::Sub16Imm;
            in.uses = {var};
            in.imm = (int64_t)cv;
        }
    }
    return true;
}

// Add16Imm/Sub16Imm are emitted as in-place arithmetic on a pair.  When the
// original IR produced a temporary result followed by Move16 back to the
// updated pointer, update that pointer directly: this removes the Move and
// lets the immediate operation keep its address in whichever pair the
// colourer chooses.
bool CodeGen::foldImm16Moves(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    std::vector<int> useCount((size_t)nv, 0), defCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int v : in.uses)
                if (v >= 0 && v < nv) useCount[(size_t)v]++;
            for (int v : in.defs)
                if (v >= 0 && v < nv) defCount[(size_t)v]++;
        }
    }
    for (ir::Block& block : function.blocks) {
        auto& insts = block.insts;
        for (size_t i = 0; i + 1 < insts.size(); ++i) {
            ir::Inst& a = insts[i];
            bool immediate = a.op == ir::Op::Add16Imm ||
                             a.op == ir::Op::Sub16Imm ||
                             a.op == ir::Op::Shl16Pair;
            bool pairArith = a.op == ir::Op::Add16Pair ||
                             a.op == ir::Op::Sub16Pair;
            if ((!immediate && !pairArith) ||
                (immediate && a.uses.size() != 1) ||
                (pairArith && a.uses.size() != 2) ||
                a.defs.size() != 1 || !a.forced.empty())
                continue;
            ir::Inst& b = insts[i + 1];
            if (b.op != ir::Op::Move16 || b.uses.size() != 1 ||
                b.defs.size() != 1 || !b.forced.empty() ||
                b.uses[0] != a.defs[0])
                continue;
            int tmp = a.defs[0];
            int dst = b.defs[0];
            if (tmp != dst &&
                (tmp < 0 || tmp >= nv ||
                 useCount[(size_t)tmp] != 1 ||
                 defCount[(size_t)tmp] != 1))
                continue;
            a.defs[0] = dst;
            insts.erase(insts.begin() + (long long)i + 1);
        }
    }
    return true;
}

// A hot pointer that is repeatedly updated with Add16Imm/Sub16Imm belongs in
// HL (the 16-bit accumulator).  An index/address calculation inside the same
// loop uses HL as scratch, which would normally force the pointer to DE or a
// memory slot.  Split that pointer's live range around the clobbering region:
// EX DE,HL saves it in DE, HL becomes free for the calculation, and the
// matching EX restores it before the pointer is used again.  DE is free again
// afterwards, so the pointer's constant additions can use the short
// ld de,K; add/sbc hl,de forms.
bool CodeGen::foldHotPairClobberSave(ir::Function& function) {
    const int initialNv = (int)function.vregs.size();
    if (initialNv == 0 || function.blocks.empty()) return true;
    std::vector<int> hot((size_t)initialNv, 0);
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts)
            if (in.op == ir::Op::Add16Imm ||
                in.op == ir::Op::Sub16Imm) {
                for (int v : in.uses)
                    if (v >= 0 && v < initialNv) hot[(size_t)v]++;
                for (int v : in.defs)
                    if (v >= 0 && v < initialNv) hot[(size_t)v]++;
            }
    std::vector<int> candidates;
    for (int v = 0; v < initialNv; ++v)
        if (function.vregs[(size_t)v].width == 2 &&
            hot[(size_t)v] >= 2)
            candidates.push_back(v);
    std::sort(candidates.begin(), candidates.end(),
              [&](int a, int b) { return hot[(size_t)a] > hot[(size_t)b]; });
    if (candidates.empty()) return true;
    const uint32_t hlMask = physicalRegMask(ir::Reg::HL);
    auto boundary = [](const ir::Inst& in) {
        switch (in.op) {
            case ir::Op::PushBC:
            case ir::Op::PopBCDjnz:
            case ir::Op::Exchange16:
            case ir::Op::Call:
            case ir::Op::CallIndirectBC:
            case ir::Op::AsmBlock:
            case ir::Op::In8:
            case ir::Op::Out8:
            case ir::Op::Di:
            case ir::Op::Ei:
            case ir::Op::Halt:
            case ir::Op::And8PtrPostInc:
            case ir::Op::Or8PtrPostInc:
            case ir::Op::Xor8PtrPostInc:
            case ir::Op::And8Ptr:
            case ir::Op::Or8Ptr:
            case ir::Op::Xor8Ptr:
            case ir::Op::AddPairByReg8:
            case ir::Op::Jump:
            case ir::Op::CmpBranch8:
            case ir::Op::CmpBranch8Imm:
            case ir::Op::TruthBranch8:
            case ir::Op::CmpBranch16:
            case ir::Op::TruthBranch16:
            case ir::Op::SignBranch16:
            case ir::Op::IncDecBranch8:
            case ir::Op::Djnz:
            case ir::Op::Return8:
            case ir::Op::Return8Imm:
            case ir::Op::ReturnVoid:
            case ir::Op::ReturnParamA:
            case ir::Op::ReturnParamHL:
            case ir::Op::Return16:
            case ir::Op::Return16Imm:
                return true;
            default:
                return false;
        }
    };
    for (int vtop : candidates) {
        const int nv = (int)function.vregs.size();
        std::vector<std::vector<char>> liveIn, liveOut;
        computeVRegLiveness(function, liveIn, liveOut);
        // Two different hot vregs can both live in HL only if their live
        // ranges do not overlap.  Previous candidates already forced HL; if
        // such a value is live at the same point, leave this candidate to the
        // normal allocator.
        std::vector<int> forcedHL;
        for (const ir::Block& b : function.blocks)
            for (const ir::Inst& in : b.insts)
                for (const auto& f : in.forced)
                    if (f.second == ir::Reg::HL && f.first >= 0 &&
                        f.first < nv && f.first != vtop)
                        forcedHL.push_back(f.first);
        bool overlap = false;
        for (int p : forcedHL) {
            for (int bi = 0; bi < (int)function.blocks.size() && !overlap;
                 ++bi) {
                std::vector<char> live = liveOut[(size_t)bi];
                if (live[(size_t)vtop] && live[(size_t)p]) overlap = true;
                const auto& list = function.blocks[(size_t)bi].insts;
                for (int ii = (int)list.size() - 1; ii >= 0 && !overlap;
                     --ii) {
                    const ir::Inst& in = list[(size_t)ii];
                    for (int v : in.defs)
                        if (v >= 0 && v < nv) live[(size_t)v] = 0;
                    for (int v : in.uses)
                        if (v >= 0 && v < nv) live[(size_t)v] = 1;
                    if (live[(size_t)vtop] && live[(size_t)p])
                        overlap = true;
                }
            }
            if (overlap) break;
        }
        if (overlap) continue;
        for (int bi = 0; bi < (int)function.blocks.size(); ++bi) {
            ir::Block& block = function.blocks[(size_t)bi];
            std::vector<ir::Inst> orig = std::move(block.insts);
            if (orig.empty()) {
                block.insts.clear();
                continue;
            }
            std::vector<std::vector<char>> liveBefore(
                orig.size() + 1, std::vector<char>((size_t)nv, 0));
            std::vector<char> live = liveOut[(size_t)bi];
            liveBefore[orig.size()] = live;
            for (int i = (int)orig.size() - 1; i >= 0; --i) {
                const ir::Inst& in = orig[(size_t)i];
                for (int v : in.defs)
                    if (v >= 0 && v < nv) live[(size_t)v] = 0;
                for (int v : in.uses)
                    if (v >= 0 && v < nv) live[(size_t)v] = 1;
                liveBefore[(size_t)i] = live;
            }
            auto refsTop = [&](const ir::Inst& in) {
                for (int v : in.uses)
                    if (v == vtop) return true;
                for (int v : in.defs)
                    if (v == vtop) return true;
                return false;
            };
            std::vector<ir::Inst> out;
            size_t i = 0;
            while (i < orig.size()) {
                if (refsTop(orig[i]) || boundary(orig[i])) {
                    out.push_back(orig[i]);
                    ++i;
                    continue;
                }
                size_t j = i;
                bool clobbersHL = false;
                while (j < orig.size() && !refsTop(orig[j]) &&
                       !boundary(orig[j])) {
                    if (ir::clobberMask(orig[j]) & hlMask)
                        clobbersHL = true;
                    ++j;
                }
                bool liveAcross =
                    liveBefore[i][(size_t)vtop] &&
                    liveBefore[j][(size_t)vtop];
                if (!clobbersHL || !liveAcross ||
                    (j == orig.size() && i == 0)) {
                    for (size_t k = i; k < j; ++k)
                        out.push_back(std::move(orig[k]));
                    i = j;
                    continue;
                }
                ir::VReg sv;
                sv.width = 2;
                int saved = (int)function.vregs.size();
                function.vregs.push_back(sv);
                ir::Inst save;
                save.op = ir::Op::Exchange16;
                save.uses.push_back(vtop);
                save.defs.push_back(saved);
                save.forced.push_back({vtop, ir::Reg::HL});
                save.forced.push_back({saved, ir::Reg::DE});
                out.push_back(std::move(save));
                for (size_t k = i; k < j; ++k)
                    out.push_back(std::move(orig[k]));
                ir::Inst restore;
                restore.op = ir::Op::Exchange16;
                restore.uses.push_back(saved);
                restore.defs.push_back(vtop);
                restore.forced.push_back({saved, ir::Reg::DE});
                restore.forced.push_back({vtop, ir::Reg::HL});
                out.push_back(std::move(restore));
                i = j;
            }
            block.insts = std::move(out);
        }
    }
    return true;
}

// A pointer load whose byte result is only copied into another byte register
// can define that destination directly.  This exposes the destination-aware
// LD r,(HL) emitter and removes the intermediate Move8.
bool CodeGen::foldLoadResultMoves(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    if (nv == 0) return false;
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<int> useCount((size_t)nv, 0);
    std::vector<std::pair<int, int>> usePos((size_t)nv, {-1, -1});
    std::vector<char> forcedRef((size_t)nv, 0);
    for (int bi = 0; bi < (int)function.blocks.size(); ++bi) {
        const auto& list = function.blocks[(size_t)bi].insts;
        for (int ii = 0; ii < (int)list.size(); ++ii) {
            const ir::Inst& in = list[(size_t)ii];
            for (int d : in.defs)
                if (d >= 0 && d < nv) defCount[(size_t)d]++;
            for (int u : in.uses)
                if (u >= 0 && u < nv) {
                    useCount[(size_t)u]++;
                    usePos[(size_t)u] = {bi, ii};
                }
            for (const auto& f : in.forced)
                if (f.first >= 0 && f.first < nv)
                    forcedRef[(size_t)f.first] = 1;
        }
    }
    bool changed = false;
    for (int bi = 0; bi < (int)function.blocks.size(); ++bi) {
        auto& list = function.blocks[(size_t)bi].insts;
        std::vector<char> erase(list.size(), 0);
        for (int ii = 0; ii < (int)list.size(); ++ii) {
            ir::Inst& load = list[(size_t)ii];
            if (load.op != ir::Op::Load8Ptr &&
                load.op != ir::Op::Load8PtrPostInc)
                continue;
            if (load.defs.empty() || load.defs[0] < 0 ||
                load.defs[0] >= nv)
                continue;
            int d = load.defs[0];
            if (defCount[(size_t)d] != 1 ||
                useCount[(size_t)d] != 1 || forcedRef[(size_t)d])
                continue;
            auto up = usePos[(size_t)d];
            if (up.first != bi || up.second <= ii ||
                up.second >= (int)list.size())
                continue;
            ir::Inst& move = list[(size_t)up.second];
            if (move.op != ir::Op::Move8 || move.uses.size() != 1 ||
                move.uses[0] != d || move.defs.size() != 1)
                continue;
            int d2 = move.defs[0];
            if (d2 < 0 || d2 >= nv || d2 == d ||
                forcedRef[(size_t)d2])
                continue;
            bool safe = true;
            for (int k = ii + 1; k < up.second; ++k) {
                const ir::Inst& mid = list[(size_t)k];
                if (mid.targetBlock >= 0 || mid.altBlock >= 0 ||
                    mid.op == ir::Op::Jump ||
                    mid.op == ir::Op::Call ||
                    mid.op == ir::Op::CallIndirectBC ||
                    mid.op == ir::Op::AsmBlock || mid.op == ir::Op::In8 ||
                    mid.op == ir::Op::Out8 || mid.op == ir::Op::Di ||
                    mid.op == ir::Op::Ei || mid.op == ir::Op::Halt || mid.op == ir::Op::And8PtrPostInc || mid.op == ir::Op::Or8PtrPostInc || mid.op == ir::Op::Xor8PtrPostInc || mid.op == ir::Op::And8Ptr || mid.op == ir::Op::Or8Ptr || mid.op == ir::Op::Xor8Ptr || mid.op == ir::Op::AddPairByReg8) {
                    safe = false;
                    break;
                }
                for (int v : mid.uses)
                    if (v == d2) safe = false;
                for (int v : mid.defs)
                    if (v == d2) safe = false;
                if (!safe) break;
            }
            if (!safe) continue;
            load.defs[0] = d2;
            erase[(size_t)up.second] = 1;
            changed = true;
        }
        if (!changed) continue;
        bool any = false;
        for (char e : erase) any |= (e != 0);
        if (!any) continue;
        std::vector<ir::Inst> out;
        out.reserve(list.size());
        for (size_t i = 0; i < list.size(); ++i) {
            if (erase[i]) continue;
            out.push_back(std::move(list[i]));
        }
        list = std::move(out);
    }
    return changed;
}

// Parameter slots (__c8_p_*) are compiler-owned globals.  A callee never
// writes its own incoming parameter slots; nested calls may write the slots
// of other functions, so a direct call invalidates every parameter value
// except the callee's own argument slots.  This makes it possible to keep a
// small available-constant map per block across calls and drop a repeated
// store of the same constant.  show_help in mword repeats an attribute-slot
// store before each draw_str call and is the main beneficiary.
bool CodeGen::foldCallArgStores(ir::Function& function) {
    auto paramSlot = [](const std::string& operand, std::string& slot) {
        if (operand.size() < 4 || operand.front() != '(' ||
            operand.back() != ')')
            return false;
        std::string inner = operand.substr(1, operand.size() - 2);
        if (inner.rfind("__c8_p_", 0) != 0) return false;
        slot = std::move(inner);
        return true;
    };
    const int nv = (int)function.vregs.size();
    std::vector<int> defCount((size_t)nv, 0);
    std::vector<char> constWidth((size_t)nv, 0);
    std::vector<int64_t> constValue((size_t)nv, 0);
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (int d : in.defs)
                if (d >= 0 && d < nv) defCount[(size_t)d]++;
            if ((in.op == ir::Op::Init8Const ||
                 in.op == ir::Op::Init16Const) &&
                in.defs.size() == 1 && in.defs[0] >= 0 &&
                in.defs[0] < nv) {
                int d = in.defs[0];
                constWidth[(size_t)d] =
                    in.op == ir::Op::Init8Const ? 1 : 2;
                constValue[(size_t)d] = in.imm;
            }
        }
    }
    const uint64_t CONST_TAG = 1ULL << 63;
    const uint64_t VREG_TAG = 1ULL << 62;
    auto storeValue = [&](const ir::Inst& in, int width,
                          uint64_t& value) {
        if (in.op == ir::Op::Store8OperandImm ||
            in.op == ir::Op::Store16OperandImm) {
            value = CONST_TAG |
                    ((uint64_t)in.imm & 0xFFFFFFFFULL);
            return true;
        }
        if (in.uses.size() != 1) return false;
        int v = in.uses[0];
        if (v < 0 || v >= nv) return false;
        if (defCount[(size_t)v] == 1 &&
            constWidth[(size_t)v] == width) {
            int64_t c = constValue[(size_t)v];
            if (width == 1) c &= 0xFF;
            value = CONST_TAG | ((uint64_t)c & 0xFFFFFFFFULL);
        } else {
            // Non-constant value: track the vreg identity.  Its definition
            // invalidates all slots that held its old value.
            value = VREG_TAG | (uint64_t)(unsigned)v;
        }
        return true;
    };
    using State = std::unordered_map<std::string, uint64_t>;
    auto transfer = [&](int bi, const State& start, State* outState,
                        std::vector<char>* erase) {
        State cur = start;
        auto& list = function.blocks[(size_t)bi].insts;
        auto invalidateDefs = [&](const ir::Inst& in) {
            for (int d : in.defs) {
                if (d < 0 || d >= nv) continue;
                for (auto it = cur.begin(); it != cur.end();) {
                    if ((it->second & VREG_TAG) != 0 &&
                        (int)(it->second & 0x3FFFFFFFULL) == d)
                        it = cur.erase(it);
                    else
                        ++it;
                }
            }
        };
        for (size_t i = 0; i < list.size(); ++i) {
            const ir::Inst& in = list[i];
            std::string slot;
            bool isStore8 = in.op == ir::Op::Store8Operand ||
                            in.op == ir::Op::Store8OperandImm;
            bool isStore16 = in.op == ir::Op::Store16Operand ||
                             in.op == ir::Op::Store16OperandImm;
            if ((isStore8 || isStore16) &&
                paramSlot(in.operand, slot)) {
                int width = isStore16 ? 2 : 1;
                uint64_t value = 0;
                if (storeValue(in, width, value)) {
                    if (erase) {
                        auto it = cur.find(slot);
                        if (it != cur.end() && it->second == value)
                            (*erase)[i] = 1;
                    }
                    cur[slot] = value;
                } else {
                    cur.erase(slot);
                }
                invalidateDefs(in);
                continue;
            }
            if (in.op == ir::Op::Call) {
                std::string callee;
                if (in.operand.rfind("__c8_f_", 0) == 0)
                    callee = in.operand.substr(7);
                if (callee.empty()) {
                    cur.clear();
                } else {
                    const std::string prefix =
                        "__c8_p_" + callee + "_";
                    for (auto it = cur.begin(); it != cur.end();) {
                        if (it->first.rfind(prefix, 0) != 0)
                            it = cur.erase(it);
                        else
                            ++it;
                    }
                }
                invalidateDefs(in);
                continue;
            }
            if (in.op == ir::Op::CallIndirectBC ||
                in.op == ir::Op::AsmBlock || in.op == ir::Op::In8 ||
                in.op == ir::Op::Out8 || in.op == ir::Op::Di ||
                in.op == ir::Op::Ei || in.op == ir::Op::Halt || in.op == ir::Op::And8PtrPostInc || in.op == ir::Op::Or8PtrPostInc || in.op == ir::Op::Xor8PtrPostInc || in.op == ir::Op::And8Ptr || in.op == ir::Op::Or8Ptr || in.op == ir::Op::Xor8Ptr || in.op == ir::Op::AddPairByReg8) {
                cur.clear();
                invalidateDefs(in);
                continue;
            }
            // Any non-load use of a parameter slot in operand position
            // invalidates its known value conservatively.
            if (paramSlot(in.operand, slot) &&
                in.op != ir::Op::Init8Operand &&
                in.op != ir::Op::Init16Operand)
                cur.erase(slot);
            if (paramSlot(in.operand2, slot))
                cur.erase(slot);
            invalidateDefs(in);
        }
        if (outState) *outState = std::move(cur);
    };
    const int nb = (int)function.blocks.size();
    std::vector<std::vector<int>> preds((size_t)nb);
    for (int bi = 0; bi < nb; ++bi)
        for (int s : function.blocks[(size_t)bi].succ)
            if (s >= 0 && s < nb) preds[(size_t)s].push_back(bi);
    std::vector<State> in((size_t)nb), out((size_t)nb);
    bool adjust = true;
    while (adjust) {
        adjust = false;
        for (int bi = 0; bi < nb; ++bi) {
            State cur;
            if (!preds[(size_t)bi].empty()) {
                cur = out[(size_t)preds[(size_t)bi][0]];
                for (size_t k = 1; k < preds[(size_t)bi].size(); ++k) {
                    const State& other =
                        out[(size_t)preds[(size_t)bi][k]];
                    for (auto it = cur.begin(); it != cur.end();) {
                        auto ot = other.find(it->first);
                        if (ot == other.end() ||
                            ot->second != it->second)
                            it = cur.erase(it);
                        else
                            ++it;
                    }
                }
            }
            State next;
            transfer(bi, cur, &next, nullptr);
            if (cur != in[(size_t)bi] || next != out[(size_t)bi]) {
                in[(size_t)bi] = std::move(cur);
                out[(size_t)bi] = std::move(next);
                adjust = true;
            }
        }
    }
    bool changed = false;
    for (int bi = 0; bi < nb; ++bi) {
        auto& list = function.blocks[(size_t)bi].insts;
        std::vector<char> erase(list.size(), 0);
        transfer(bi, in[(size_t)bi], nullptr, &erase);
        bool any = false;
        for (char e : erase) any |= (e != 0);
        if (!any) continue;
        std::vector<ir::Inst> outList;
        outList.reserve(list.size());
        for (size_t i = 0; i < list.size(); ++i) {
            if (erase[i]) {
                changed = true;
                continue;
            }
            outList.push_back(std::move(list[i]));
        }
        list = std::move(outList);
    }
    return changed;
}

// A private compiler temporary used only by an adjacent store/load pair is a
// copy, not memory.  Forward it into Move8/Move16 before allocation so the
// colourer can coalesce the copy instead of preserving the temporary's
// address.  This replaces the assembly pair-transfer guard peephole.
bool CodeGen::foldTempCopyForward(ir::Function& function) {
    bool changed = false;
    for (ir::Block& block : function.blocks) {
        auto& insts = block.insts;
        for (size_t i = 0; i + 1 < insts.size(); ++i) {
            ir::Inst& st = insts[i];
            ir::Inst& ld = insts[i + 1];
            bool st16 = st.op == ir::Op::Store16Operand &&
                        st.uses.size() == 1 && st.defs.empty();
            bool ld16 = ld.op == ir::Op::Init16Operand &&
                        ld.defs.size() == 1 && ld.uses.empty();
            if (!(st16 && ld16)) continue;
            if (!st.forced.empty() || !ld.forced.empty()) continue;
            int width = 2;
            int src = st.uses[0];
            int dst = ld.defs[0];
            if (src < 0 || dst < 0 ||
                src >= (int)function.vregs.size() ||
                dst >= (int)function.vregs.size() ||
                function.vregs[(size_t)src].width != width ||
                function.vregs[(size_t)dst].width != width)
                continue;
            if (src == dst) continue;
            std::string slot;
            if (!privateTempOperand(st.operand, slot)) continue;
            std::string ldSlot;
            if (!privateTempOperand(ld.operand, ldSlot) ||
                ldSlot != slot)
                continue;
            const std::string target = "(" + slot + ")";
            int refs = 0;
            for (const ir::Block& b : function.blocks) {
                for (const ir::Inst& in : b.insts) {
                    if (in.operand == target) ++refs;
                    if (in.operand2 == target) ++refs;
                }
            }
            if (refs != 2) continue;
            ir::Inst mv;
            mv.op = width == 1 ? ir::Op::Move8 : ir::Op::Move16;
            mv.uses.push_back(src);
            mv.defs.push_back(dst);
            insts[i] = std::move(mv);
            insts.erase(insts.begin() + (long long)i + 1);
            changed = true;
        }
    }
    (void)changed;
    return true;
}

// Approximate T-state cost of one emitted Z80 instruction.  This is used only
// for compiler choices (which spill strategy / whether an IX variant is worth
// its prefix overhead), never for exact timing.  Branch cost uses the taken
// case; that is the common case in the tight loops this pass cares about.
static int z80CycleEstimate(const std::string& raw) {
    std::string s = raw;
    auto trim = [](std::string t) {
        size_t a = t.find_first_not_of(" \t");
        if (a == std::string::npos) return std::string();
        size_t b = t.find_last_not_of(" \t");
        return t.substr(a, b - a + 1);
    };
    s = trim(s);
    if (s.empty()) return 0;
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    size_t sp = s.find(' ');
    std::string mn = sp == std::string::npos ? s : s.substr(0, sp);
    std::string op = sp == std::string::npos ? std::string()
                                             : trim(s.substr(sp + 1));
    auto isPair = [](const std::string& x) {
        return x == "bc" || x == "de" || x == "hl" || x == "sp" ||
               x == "ix" || x == "iy" || x == "af";
    };
    auto isByteReg = [](const std::string& x) {
        return x == "a" || x == "b" || x == "c" || x == "d" ||
               x == "e" || x == "h" || x == "l";
    };
    auto isImm = [&](const std::string& x) {
        return !x.empty() && x[0] != '(' && x != "bc" && x != "de" &&
               x != "hl" && x != "sp" && x != "ix" && x != "iy" &&
               x != "af" && !isByteReg(x);
    };
    if (mn == "ld") {
        size_t comma = op.find(',');
        if (comma == std::string::npos) return 8;
        std::string dst = trim(op.substr(0, comma));
        std::string src = trim(op.substr(comma + 1));
        bool usesIX = op.find("ix") != std::string::npos ||
                      op.find("iy") != std::string::npos;
        bool dstMem = dst.find('(') != std::string::npos;
        bool srcMem = src.find('(') != std::string::npos;
        if (usesIX) {
            if (srcMem && src != "(ix)" && src != "(iy)") return 20;
            if (dstMem && (isPair(dst) || src == "sp" || src == "hl"))
                return 20;
            return 19;
        }
        if (srcMem) {
            if (src == "(hl)" || src == "(bc)" || src == "(de)")
                return isPair(dst) ? 20 : 7;
            if (isPair(dst)) return dst == "hl" ? 16 : 20;
            return 13;  // ld r,(nn)
        }
        if (dstMem) {
            if (dst == "(hl)" || dst == "(bc)" || dst == "(de)")
                return isByteReg(src) ? 7 : 10;
            if (isPair(src)) return src == "hl" ? 16 : 20;
            return 13;  // ld (nn),r
        }
        if (dst == "sp") {
            if (src == "hl" || src == "ix" || src == "iy") return 6;
            return 10;
        }
        if (dst == "ix" || dst == "iy" || dst == "bc" || dst == "de" ||
            dst == "hl")
            return isPair(src) ? 8 : 10;
        if (src == "ixh" || src == "ixl" || src == "iyh" ||
            src == "iyl" || dst == "ixh" || dst == "ixl" ||
            dst == "iyh" || dst == "iyl")
            return 8;
        if (isByteReg(dst) && isByteReg(src)) return 4;
        if (isByteReg(dst) && isImm(src)) return 7;
        return 8;
    }
    if (mn == "push")
        return (op == "ix" || op == "iy") ? 15 : 11;
    if (mn == "pop")
        return (op == "ix" || op == "iy") ? 14 : 10;
    if (mn == "call") return 17;
    if (mn == "ret") return op.empty() ? 10 : 11;
    if (mn == "jp") return 10;
    if (mn == "jr") return 12;
    if (mn == "djnz") return 13;
    if (mn == "ex")
        return (op == "(sp),hl" || op == "(sp),ix" || op == "(sp),iy")
                   ? 19
                   : 4;
    if (mn == "inc" || mn == "dec") {
        if (op.find("ix") != std::string::npos ||
            op.find("iy") != std::string::npos)
            return 23;
        if (op.find("(hl)") != std::string::npos) return 11;
        return isPair(op) ? 6 : 4;
    }
    if (mn == "add" || mn == "adc" || mn == "sbc" || mn == "sub" ||
        mn == "and" || mn == "xor" || mn == "or" || mn == "cp") {
        if (op.rfind("hl,", 0) == 0 || op.rfind("ix,", 0) == 0 ||
            op.rfind("iy,", 0) == 0) {
            if (op.rfind("ix,", 0) == 0 || op.rfind("iy,", 0) == 0)
                return 15;
            if (mn == "adc" || mn == "sbc") return 15;
            if (op == "hl,hl") return 11;
            return 11;
        }
        if (op.find("ix") != std::string::npos ||
            op.find("iy") != std::string::npos)
            return 19;
        if (op.find("(hl)") != std::string::npos) return 7;
        return isImm(op) && op != "a" ? 7 : 4;
    }
    if (mn == "neg") return 8;
    if (mn == "sla" || mn == "sra" || mn == "srl" || mn == "sll" ||
        mn == "swap" || mn == "rr" || mn == "rl" || mn == "rrc" ||
        mn == "rlc") {
        if (op.find("ix") != std::string::npos ||
            op.find("iy") != std::string::npos)
            return 23;
        if (op.find("(hl)") != std::string::npos) return 15;
        return 8;
    }
    if (mn == "bit" || mn == "res" || mn == "set") {
        if (op.find("ix") != std::string::npos ||
            op.find("iy") != std::string::npos)
            return 20;
        if (op.find("(hl)") != std::string::npos) return 12;
        return 8;
    }
    if (mn == "ldir" || mn == "lddr" || mn == "cpir" || mn == "cpdr" ||
        mn == "inir" || mn == "otir")
        return 21;
    if (mn == "ldi" || mn == "ldd" || mn == "cpi" || mn == "cpd")
        return 16;
    if (mn == "in" || mn == "out") return 11;
    if (mn == "rst") return 11;
    if (mn == "exx" || mn == "nop" || mn == "halt" || mn == "di" ||
        mn == "ei" || mn == "cpl" || mn == "ccf" || mn == "scf")
        return 4;
    if (mn == "rla" || mn == "rlca" || mn == "rra" || mn == "rrca")
        return 4;
    return 8;
}

// Turn a single-block while loop whose body ends with `k--;` into a guarded
// DJNZ loop.  This is the normal Z80 lowering for a bottom-tested decrement
// loop and does not depend on what the body computes.  The header remains as
// the one-time k != 0 guard; the body becomes a self-loop with DJNZ and falls
// through to the original exit block.
static bool foldDecrementLoopsToDjnz(ir::Function& function) {
    const int nb = (int)function.blocks.size();
    const int nv = (int)function.vregs.size();
    std::vector<std::vector<char>> liveIn, liveOut;
    computeVRegLiveness(function, liveIn, liveOut);
    for (int hi = 0; hi < nb; ++hi) {
        ir::Block& head = function.blocks[(size_t)hi];
        if (head.insts.empty()) continue;
        const ir::Inst& br = head.insts.back();
        if (br.op != ir::Op::TruthBranch8 || br.uses.size() != 1)
            continue;
        int k = br.uses[0];
        int bi = br.targetBlock, ei = br.altBlock;
        if (bi < 0 || ei < 0 || bi >= nb || ei >= nb || bi == hi ||
            ei != bi + 1)
            continue;
        if (head.succ.size() != 2 || head.succ[0] != bi ||
            head.succ[1] != ei)
            continue;
        int preds = 0;
        for (int b = 0; b < nb; ++b)
            for (int sx : function.blocks[(size_t)b].succ)
                if (sx == bi) ++preds;
        if (preds != 1) continue;
        ir::Block& body = function.blocks[(size_t)bi];
        if (body.insts.size() < 3 || body.succ.size() != 1 ||
            body.succ[0] != hi)
            continue;
        // DJNZ pins the counter to B for the whole body.  Do not turn a large
        // loop into a DJNZ loop only to lose B as an allocatable register
        // across dozens of instructions; the compact form pays off for small
        // hot bodies.
        if (body.insts.size() > 32) continue;
        const ir::Inst& last = body.insts.back();
        const ir::Inst& prev = body.insts[body.insts.size() - 2];
        if (last.op != ir::Op::Jump || last.targetBlock != hi)
            continue;
        if (prev.op != ir::Op::Dec8 || prev.uses.size() != 1 ||
            prev.defs.size() != 1 || prev.uses[0] != k ||
            prev.defs[0] != k)
            continue;
        if (k < 0 || k >= nv || function.vregs[(size_t)k].width != 1)
            continue;
        bool conflict = false;
        // k must not be defined anywhere else in the loop, and no live value
        // may already be pinned to B or to a pair overlapping BC.
        for (int bb : {hi, bi}) {
            for (const ir::Inst& in : function.blocks[(size_t)bb].insts) {
                for (int d : in.defs)
                    if (d == k && &in != &prev) conflict = true;
                if (ir::clobberMask(in) &
                    physicalRegMask(ir::Reg::B)) {
                    bool definesK = false;
                    for (int d : in.defs)
                        if (d == k) definesK = true;
                    if (!definesK) conflict = true;
                }
            }
        }
        for (int v = 0; v < nv && !conflict; ++v) {
            if (v == k) continue;
            bool touched = false;
            for (int bb : {hi, bi}) {
                if (liveIn[(size_t)bb][(size_t)v] ||
                    liveOut[(size_t)bb][(size_t)v])
                    touched = true;
                for (const ir::Inst& in :
                     function.blocks[(size_t)bb].insts) {
                    for (int u : in.uses)
                        if (u == v) touched = true;
                    for (int d : in.defs)
                        if (d == v) touched = true;
                }
            }
            if (!touched) continue;
            for (const ir::Block& b : function.blocks)
                for (const ir::Inst& in : b.insts)
                    for (const auto& f : in.forced)
                        if (f.first == v &&
                            (physicalRegMask(f.second) &
                             physicalRegMask(ir::Reg::B)) != 0)
                            conflict = true;
        }
        if (conflict) continue;
        for (const ir::Block& b : function.blocks)
            for (const ir::Inst& in : b.insts)
                for (const auto& f : in.forced)
                    if (f.first == k && f.second != ir::Reg::B)
                        conflict = true;
        if (conflict) continue;
        body.insts.pop_back(); // Jump hi
        body.insts.pop_back(); // Dec8 k
        ir::Inst dj;
        dj.op = ir::Op::Djnz;
        dj.uses = {k};
        dj.targetBlock = bi;
        dj.forced = {{k, ir::Reg::B}};
        body.insts.push_back(std::move(dj));
        body.succ = {bi, ei};
        return true;
    }
    return false;
}

// Fuse a byte load + bitwise memory-ALU expression:
//
//   mask = *p++; data = *p; old = *d;
//   *d = (old op1 mask) op2 data; d++;
//
// into the Z80 memory forms `old op1 (hl); inc hl; old op2 (hl)`.
// This is expression/instruction selection at IR level: the mask/data values
// disappear, and only A/HL remain live.  The pass is not loop-specific and
// applies to any adjacent expression of this shape in any basic block.
static bool foldByteMemoryAlus(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    std::vector<int> useCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts)
            for (int u : in.uses)
                if (u >= 0 && u < nv) useCount[(size_t)u]++;
    auto bitOp = [](ir::Op op) {
        return op == ir::Op::And8 || op == ir::Op::Or8 ||
               op == ir::Op::Xor8;
    };
    auto ptrOp = [](ir::Op op, bool postInc) {
        if (postInc) {
            if (op == ir::Op::And8) return ir::Op::And8PtrPostInc;
            if (op == ir::Op::Xor8) return ir::Op::Xor8PtrPostInc;
            return ir::Op::Or8PtrPostInc;
        }
        if (op == ir::Op::And8) return ir::Op::And8Ptr;
        if (op == ir::Op::Xor8) return ir::Op::Xor8Ptr;
        return ir::Op::Or8Ptr;
    };
    for (ir::Block& block : function.blocks) {
        auto& L = block.insts;
        for (size_t i = 0; i + 5 < L.size(); ++i) {
            const ir::Inst& ldMask = L[i];
            const ir::Inst& ldData = L[i + 1];
            const ir::Inst& ldOld = L[i + 2];
            const ir::Inst& op1 = L[i + 3];
            const ir::Inst& op2 = L[i + 4];
            const ir::Inst& st = L[i + 5];
            if (ldMask.op != ir::Op::Load8PtrPostInc ||
                ldMask.uses.size() != 1 || ldMask.defs.size() != 2 ||
                ldMask.defs[1] != ldMask.uses[0] || ldMask.imm != 1)
                continue;
            int p = ldMask.uses[0];
            int mask = ldMask.defs[0];
            if (ldData.op != ir::Op::Load8Ptr || ldData.uses.size() != 1 ||
                ldData.uses[0] != p || ldData.defs.size() != 1)
                continue;
            int data = ldData.defs[0];
            if (ldOld.op != ir::Op::Load8Ptr || ldOld.uses.size() != 1 ||
                ldOld.defs.size() != 1)
                continue;
            int d = ldOld.uses[0];
            int old = ldOld.defs[0];
            if (!bitOp(op1.op) || op1.uses.size() != 2 ||
                op1.defs.size() != 1)
                continue;
            int tmp = op1.defs[0];
            if (!((op1.uses[0] == old && op1.uses[1] == mask) ||
                  (op1.uses[0] == mask && op1.uses[1] == old)))
                continue;
            if (!bitOp(op2.op) || op2.uses.size() != 2 ||
                op2.defs.size() != 1)
                continue;
            if (!((op2.uses[0] == tmp && op2.uses[1] == data) ||
                  (op2.uses[0] == data && op2.uses[1] == tmp)))
                continue;
            int result = op2.defs[0];
            if (st.op != ir::Op::Store8PtrPostInc ||
                st.uses.size() != 2 || st.defs.size() != 1 ||
                st.uses[0] != d || st.uses[1] != result ||
                st.defs[0] != d || st.imm != 1)
                continue;
            if (p < 0 || d < 0 || old < 0 || mask < 0 || data < 0 ||
                tmp < 0 || result < 0 ||
                p >= nv || d >= nv || old >= nv || mask >= nv ||
                data >= nv || tmp >= nv || result >= nv)
                continue;
            if (function.vregs[(size_t)p].width != 2 ||
                function.vregs[(size_t)d].width != 2 ||
                function.vregs[(size_t)old].width != 1 ||
                function.vregs[(size_t)mask].width != 1 ||
                function.vregs[(size_t)data].width != 1 ||
                function.vregs[(size_t)tmp].width != 1 ||
                function.vregs[(size_t)result].width != 1)
                continue;
            if (useCount[(size_t)mask] != 1 ||
                useCount[(size_t)data] != 1 ||
                useCount[(size_t)old] != 1 ||
                useCount[(size_t)tmp] != 1 ||
                useCount[(size_t)result] != 1)
                continue;
            auto forceOk = [&](int v, ir::Reg want) {
                for (const ir::Block& b : function.blocks)
                    for (const ir::Inst& in : b.insts)
                        for (const auto& f : in.forced)
                            if (f.first == v && f.second != want)
                                return false;
                return true;
            };
            if (!forceOk(old, ir::Reg::A) ||
                !forceOk(p, ir::Reg::HL))
                continue;
            std::vector<ir::Inst> repl;
            repl.reserve(4);
            repl.push_back(std::move(L[i + 2]));
            ir::Inst m1;
            m1.op = ptrOp(op1.op, true);
            m1.uses = {old, p};
            m1.defs = {old, p};
            m1.forced = {{old, ir::Reg::A}, {p, ir::Reg::HL}};
            repl.push_back(std::move(m1));
            ir::Inst m2;
            m2.op = ptrOp(op2.op, false);
            m2.uses = {old, p};
            m2.defs = {old};
            m2.forced = {{old, ir::Reg::A}, {p, ir::Reg::HL}};
            repl.push_back(std::move(m2));
            ir::Inst store = std::move(L[i + 5]);
            store.uses[1] = old;
            repl.push_back(std::move(store));
            L.erase(L.begin() + (long long)i,
                    L.begin() + (long long)i + 6);
            L.insert(L.begin() + (long long)i,
                     std::make_move_iterator(repl.begin()),
                     std::make_move_iterator(repl.end()));
            return true;
        }
    }
    return false;
}

// Zero-extending a byte only to add it to a pointer is a common address
// calculation.  The Z80 can add the byte directly through A (a six-instruction
// HL update) instead of allocating a 16-bit pair for the temporary extend.
static bool foldByteAddToPointer(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    std::vector<int> useCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts)
            for (int u : in.uses)
                if (u >= 0 && u < nv) useCount[(size_t)u]++;
    for (ir::Block& block : function.blocks) {
        auto& L = block.insts;
        for (size_t i = 0; i + 2 < L.size(); ++i) {
            const ir::Inst& zext = L[i];
            const ir::Inst& add = L[i + 1];
            const ir::Inst& mv = L[i + 2];
            if (zext.op != ir::Op::ZeroExtend8 || zext.uses.size() != 1 ||
                zext.defs.size() != 1)
                continue;
            int step = zext.uses[0];
            int step16 = zext.defs[0];
            if (add.op != ir::Op::Add16 || add.uses.size() != 2 ||
                add.defs.size() != 1)
                continue;
            int p = -1;
            if (add.uses[0] == step16) p = add.uses[1];
            else if (add.uses[1] == step16) p = add.uses[0];
            if (p < 0) continue;
            int p2 = add.defs[0];
            if (mv.op != ir::Op::Move16 || mv.uses.size() != 1 ||
                mv.defs.size() != 1 || mv.uses[0] != p2 ||
                mv.defs[0] != p)
                continue;
            if (p < 0 || step < 0 || p >= nv || step >= nv ||
                step16 >= nv || p2 >= nv ||
                function.vregs[(size_t)p].width != 2 ||
                function.vregs[(size_t)step].width != 1 ||
                useCount[(size_t)step16] != 1 ||
                useCount[(size_t)p2] != 1)
                continue;
            ir::Inst addByte;
            addByte.op = ir::Op::AddPairByReg8;
            addByte.uses = {p, step};
            addByte.defs = {p};
            L.erase(L.begin() + (long long)i,
                    L.begin() + (long long)i + 3);
            L.insert(L.begin() + (long long)i, std::move(addByte));
            return true;
        }
    }
    return false;
}

// Struct field loads often appear as a run of independent
//     base + constant -> Load8Ptr
// computations for increasing constants.  Replace the series by one cursor
// pair that advances through the fields with Load8PtrPostInc/Load16PtrPostInc;
// skipped bytes advance it with Inc16 (small gaps) or Add16Imm (large gaps).
// This is a general address-mode optimization for any basic block, not tied to
// a particular struct or loop.
static bool foldSequentialFieldLoads(ir::Function& function) {
    const int nv = (int)function.vregs.size();
    std::vector<int> useCount((size_t)nv, 0);
    for (const ir::Block& b : function.blocks)
        for (const ir::Inst& in : b.insts)
            for (int u : in.uses)
                if (u >= 0 && u < nv) useCount[(size_t)u]++;
    struct Cand {
        int start, load, base, offset, width, result;
    };
    for (ir::Block& block : function.blocks) {
        auto& L = block.insts;
        std::vector<int> defIndex((size_t)nv, -1);
        for (int i = 0; i < (int)L.size(); ++i) {
            for (int d : L[(size_t)i].defs)
                if (d >= 0 && d < nv) {
                    if (defIndex[(size_t)d] != -1)
                        defIndex[(size_t)d] = -2;
                    else
                        defIndex[(size_t)d] = i;
                }
        }
        std::vector<Cand> cands;
        for (int j = 0; j < (int)L.size(); ++j) {
            const ir::Inst& ld = L[(size_t)j];
            if (ld.op != ir::Op::Load8Ptr &&
                ld.op != ir::Op::Load16Ptr)
                continue;
            if (ld.uses.size() != 1 || ld.defs.size() != 1)
                continue;
            int ptr = ld.uses[0], result = ld.defs[0];
            int width = ld.op == ir::Op::Load8Ptr ? 1 : 2;
            if (ptr < 0 || ptr >= nv || result < 0 || result >= nv ||
                function.vregs[(size_t)ptr].width != 2 ||
                function.vregs[(size_t)result].width != width)
                continue;
            int base = ptr, offset = 0, start = j;
            int di = defIndex[(size_t)ptr];
            if (di >= 0) {
                if (di >= j) continue;
                const ir::Inst& pd = L[(size_t)di];
                if (pd.op == ir::Op::Add16Imm &&
                    pd.uses.size() == 1 && pd.defs.size() == 1 &&
                    pd.defs[0] == ptr && pd.imm >= 0 &&
                    useCount[(size_t)ptr] == 1) {
                    base = pd.uses[0];
                    offset = (int)pd.imm;
                    start = di;
                } else if (pd.op == ir::Op::Add16 &&
                           pd.uses.size() == 2 && pd.defs.size() == 1 &&
                           pd.defs[0] == ptr && di >= 1 &&
                           useCount[(size_t)ptr] == 1) {
                    int constV = -1;
                    int constIdx = -1;
                    if (defIndex[(size_t)pd.uses[0]] == di - 1 &&
                        L[(size_t)(di - 1)].op == ir::Op::Init16Const &&
                        L[(size_t)(di - 1)].uses.empty() &&
                        L[(size_t)(di - 1)].defs.size() == 1 &&
                        L[(size_t)(di - 1)].defs[0] == pd.uses[0]) {
                        constV = pd.uses[0];
                        constIdx = di - 1;
                    } else if (defIndex[(size_t)pd.uses[1]] == di - 1 &&
                               L[(size_t)(di - 1)].op == ir::Op::Init16Const &&
                               L[(size_t)(di - 1)].uses.empty() &&
                               L[(size_t)(di - 1)].defs.size() == 1 &&
                               L[(size_t)(di - 1)].defs[0] == pd.uses[1]) {
                        constV = pd.uses[1];
                        constIdx = di - 1;
                    }
                    if (constV < 0 || constIdx < 0) continue;
                    int b = pd.uses[0] == constV ? pd.uses[1]
                                                 : pd.uses[0];
                    if (b < 0 || b >= nv || b == constV ||
                        function.vregs[(size_t)b].width != 2 ||
                        useCount[(size_t)constV] != 1 ||
                        L[(size_t)constIdx].imm < 0)
                        continue;
                    base = b;
                    offset = (int)L[(size_t)constIdx].imm;
                    start = constIdx;
                    // Require the classic adjacent const/add/load trio.
                    if (j != di + 1) continue;
                } else {
                    continue;
                }
            }
            if (base < 0 || base >= nv ||
                function.vregs[(size_t)base].width != 2 ||
                offset < 0)
                continue;
            cands.push_back({start, j, base, offset, width, result});
        }
        for (int a = 0; a < (int)cands.size();) {
            int b = a + 1;
            while (b < (int)cands.size() &&
                   cands[(size_t)b].base == cands[(size_t)a].base &&
                   cands[(size_t)b].offset >=
                       cands[(size_t)b - 1].offset +
                           cands[(size_t)b - 1].width)
                ++b;
            if (b - a < 2) {
                a = b;
                continue;
            }
            int base = cands[(size_t)a].base;
            bool bad = false;
            for (int i = cands[(size_t)a].start + 1;
                 i <= cands[(size_t)b - 1].load && !bad; ++i) {
                for (int d : L[(size_t)i].defs)
                    if (d == base) bad = true;
            }
            for (int k = a; k < b && !bad; ++k) {
                const Cand& c = cands[(size_t)k];
                for (const auto& f : L[(size_t)c.load].forced)
                    if (f.first == c.result &&
                        (f.second == ir::Reg::H ||
                         f.second == ir::Reg::L))
                        bad = true;
                for (int i = c.start; i <= c.load; ++i) {
                    const ir::Inst& in = L[(size_t)i];
                    if (in.op == ir::Op::Call ||
                        in.op == ir::Op::CallIndirectBC ||
                        in.op == ir::Op::AsmBlock)
                        bad = true;
                }
                if (k > a && cands[(size_t)k].start <=
                                 cands[(size_t)k - 1].load)
                    bad = true;
            }
            if (bad) {
                a = b;
                continue;
            }
            ir::VReg cv;
            cv.width = 2;
            function.vregs.push_back(cv);
            int cursor = (int)function.vregs.size() - 1;
            int cursorOffset = 0;
            std::vector<std::vector<ir::Inst>> atStart(
                (size_t)(cands[(size_t)b - 1].load + 1));
            for (int k = a; k < b; ++k) {
                const Cand& c = cands[(size_t)k];
                auto& seq = atStart[(size_t)c.start];
                int delta = c.offset - cursorOffset;
                if (delta < 0) { bad = true; break; }
                if (delta <= 3) {
                    for (int q = 0; q < delta; ++q) {
                        ir::Inst in;
                        in.op = ir::Op::Inc16;
                        in.uses = {cursor};
                        in.defs = {cursor};
                        seq.push_back(std::move(in));
                    }
                } else if (delta > 0) {
                    ir::Inst in;
                    in.op = ir::Op::Add16Imm;
                    in.uses = {cursor};
                    in.defs = {cursor};
                    in.imm = delta;
                    seq.push_back(std::move(in));
                }
                ir::Inst ld;
                ld.op = c.width == 1 ? ir::Op::Load8PtrPostInc
                                     : ir::Op::Load16PtrPostInc;
                ld.uses = {cursor};
                ld.defs = {c.result, cursor};
                ld.imm = c.width;
                ld.forced = L[(size_t)c.load].forced;
                seq.push_back(std::move(ld));
                cursorOffset = c.offset + c.width;
            }
            if (bad) continue;
            ir::Inst mv;
            mv.op = ir::Op::Move16;
            mv.uses = {base};
            mv.defs = {cursor};
            std::vector<ir::Inst> out;
            out.reserve(L.size() + 4);
            int nextCand = a;
            for (int i = 0; i < (int)L.size(); ++i) {
                if (i == cands[(size_t)a].start)
                    out.push_back(std::move(mv));
                if (nextCand < b && i == cands[(size_t)nextCand].start) {
                    for (ir::Inst& ri :
                         atStart[(size_t)cands[(size_t)nextCand].start])
                        out.push_back(std::move(ri));
                    ++nextCand;
                }
                bool skip = false;
                for (int k = a; k < b; ++k)
                    if (i >= cands[(size_t)k].start &&
                        i <= cands[(size_t)k].load)
                        skip = true;
                if (!skip) out.push_back(std::move(L[(size_t)i]));
            }
            block.insts = std::move(out);
            return true;
        }
    }
    return false;
}

bool CodeGen::allocateIRWithSpills(ir::Function& function,
                                   std::vector<ir::Reg>& assignment) {
    size_t tempsBefore = temps_.size();
    if (opts_.optimize) {
        if (!foldIRConstants(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldPostIncrements(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRExpressions(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRConstants(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRCommutative(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRMoves(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRStrengthReduce(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRConstants(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRByteExtracts(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldPointerPostIncrement(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldIRConstants(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (!foldTempCopyForward(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        foldLoadResultMoves(function);
        if (foldCallArgStores(function)) {
            if (!foldIRConstants(function)) {
                temps_.resize(tempsBefore);
                return false;
            }
        }
        if (!foldIncDecBranches(function)) {
            temps_.resize(tempsBefore);
            return false;
        }
        bool loopSaved = false;
        if (!foldDjnzCounterSave(function, &loopSaved)) {
            temps_.resize(tempsBefore);
            return false;
        }
        if (loopSaved) {
            if (!foldImm16Arithmetic(function)) {
                temps_.resize(tempsBefore);
                return false;
            }
            if (!foldImm16Moves(function)) {
                temps_.resize(tempsBefore);
                return false;
            }
            if (!foldIRConstants(function)) {
                temps_.resize(tempsBefore);
                return false;
            }
            if (!foldHotPairClobberSave(function)) {
                temps_.resize(tempsBefore);
                return false;
            }
        }
        foldLoopMulInduction(function);
        while (foldByteMemoryAlus(function)) {}
        while (foldByteAddToPointer(function)) {}
        while (foldDecrementLoopsToDjnz(function)) {}
        while (foldSequentialFieldLoads(function)) {}
    }
    if (!spillLiveAroundAsm(function)) {
        temps_.resize(tempsBefore);
        return false;
    }
    // IX is an extra register, not part of the normal -O allocation.  At -O2
    // try the ordinary pairs first and only allow IX if that cannot colour a
    // function.  This keeps -O2 output identical to -O unless the extra pair
    // is actually needed.
    const uint32_t ixBit = 1u << (int)ir::Reg::IX;
    bool ixWasReserved = (function.reserved & ixBit) != 0;
    bool tryWithoutIX = opts_.optimize2 && !ixWasReserved;
    if (tryWithoutIX) function.reserved |= ixBit;
    auto runLateCleanupAndRecolor =
        [&](ir::Function& fn, std::vector<ir::Reg>& assign) {
            for (int round = 0; round < 3; ++round) {
                bool changed = false;
                changed |= foldAssignedTempReloads(fn, assign);
                if (currentFunc_ == "main")
                    changed |= foldAssignedPairExchanges(fn, assign);
                changed |= pruneUnusedCounterSaves(fn, assign);
                changed |= foldDeadTempStores(fn);
                changed |= promoteSpilledPairsInBlocks(fn, assign);
                if (!changed || round == 2) break;
                // Late cleanup removed instructions and may have freed a
                // register or split a live range.  Re-run the colourer on the
                // simplified IR.  The promoted block-local values carry
                // forced hints, so this cannot undo the new local lifetimes.
                std::vector<ir::Reg> recolored;
                if (!ir::allocate(fn, recolored, opts_.optimize)) break;
                assign = std::move(recolored);
            }
            // Promotion can remove the last reader of a slot after the DSE
            // pass already ran in this round; run it once more after the
            // final recolouring.
            foldDeadTempStores(fn);
            promoteLoopCarriedSlots(fn, assign);
            hoistLoopInvariantSlotLoads(fn, assign);
            foldAssignedEdgeReloads(fn, assign);
            foldDeadTempStores(fn);
        };
    if (ir::allocate(function, assignment, opts_.optimize)) {
        if (opts_.optimize) {
            runLateCleanupAndRecolor(function, assignment);
            compactUnusedVRegs(function, assignment);
            markImm16PairScratch(function, assignment);
        }
        return true;
    }
    if (tryWithoutIX) {
        function.reserved &= ~ixBit;
        if (ir::allocate(function, assignment, opts_.optimize)) {
            if (opts_.optimize) {
                runLateCleanupAndRecolor(function, assignment);
                compactUnusedVRegs(function, assignment);
                markImm16PairScratch(function, assignment);
            }
            return true;
        }
    }
    std::unordered_set<int> forced;
    for (const ir::Block& b : function.blocks) {
        for (const ir::Inst& in : b.insts) {
            for (const auto& f : in.forced) forced.insert(f.first);
        }
    }
    // Estimate how often each block executes from loop nesting depth.  Spill
    // cost must reflect that: values used in an inner loop are much more
    // expensive to reload than cold setup code even when both have the same
    // number of textual uses.  The old heuristic ignored block frequency and
    // always sacrificed width-2 vregs before considering byte vregs.
    std::vector<int> blockWeight(function.blocks.size(), 1);
    {
        const int nb = (int)function.blocks.size();
        std::vector<int> color((size_t)nb, 0), parent((size_t)nb, -1);
        std::vector<int> loopDepth((size_t)nb, 0);
        std::function<void(int)> dfs = [&](int u) {
            color[(size_t)u] = 1;
            for (int s : function.blocks[(size_t)u].succ) {
                if (s < 0 || s >= nb) continue;
                if (color[(size_t)s] == 0) {
                    parent[(size_t)s] = u;
                    dfs(s);
                } else if (color[(size_t)s] == 1) {
                    for (int x = u; x >= 0 && x != s; x = parent[(size_t)x])
                        loopDepth[(size_t)x]++;
                    loopDepth[(size_t)s]++;
                }
            }
            color[(size_t)u] = 2;
        };
        for (int b = 0; b < nb; ++b)
            if (color[(size_t)b] == 0) dfs(b);
        for (int b = 0; b < nb; ++b) {
            int d = loopDepth[(size_t)b];
            if (d > 4) d = 4;
            blockWeight[(size_t)b] = 1 << d;
        }
    }
    // Approximate live-range length (in instructions) for a spill cost that
    // charges a value per instruction it occupies a register, not merely per
    // textual use.  This makes long-lived, cold-through-loop values the first
    // spill candidates and keeps short-lived hot loop operands in registers.
    const int initialVRegs = (int)function.vregs.size();
    const int blockCount = (int)function.blocks.size();
    std::vector<int> liveSpan((size_t)initialVRegs, 0);
    {
        std::vector<std::vector<char>> use((size_t)blockCount,
                                           std::vector<char>((size_t)initialVRegs, 0));
        std::vector<std::vector<char>> def((size_t)blockCount,
                                           std::vector<char>((size_t)initialVRegs, 0));
        std::vector<std::vector<char>> liveIn((size_t)blockCount,
                                              std::vector<char>((size_t)initialVRegs, 0));
        std::vector<std::vector<char>> liveOut((size_t)blockCount,
                                               std::vector<char>((size_t)initialVRegs, 0));
        for (int b = 0; b < blockCount; ++b) {
            for (const ir::Inst& in : function.blocks[(size_t)b].insts) {
                for (int u : in.uses)
                    if (u >= 0 && u < initialVRegs &&
                        !def[(size_t)b][(size_t)u])
                        use[(size_t)b][(size_t)u] = 1;
                for (int d : in.defs)
                    if (d >= 0 && d < initialVRegs)
                        def[(size_t)b][(size_t)d] = 1;
            }
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (int b = blockCount - 1; b >= 0; --b) {
                for (int v = 0; v < initialVRegs; ++v) {
                    char out = 0;
                    for (int s : function.blocks[(size_t)b].succ)
                        if (s >= 0 && s < blockCount)
                            out = (char)(out || liveIn[(size_t)s][(size_t)v]);
                    if (out != liveOut[(size_t)b][(size_t)v]) {
                        liveOut[(size_t)b][(size_t)v] = out;
                        changed = true;
                    }
                    char in = (char)(use[(size_t)b][(size_t)v] ||
                                     (out && !def[(size_t)b][(size_t)v]));
                    if (in != liveIn[(size_t)b][(size_t)v]) {
                        liveIn[(size_t)b][(size_t)v] = in;
                        changed = true;
                    }
                }
            }
        }
        for (int b = 0; b < blockCount; ++b) {
            std::vector<char> live = liveOut[(size_t)b];
            const auto& insts = function.blocks[(size_t)b].insts;
            for (int i = (int)insts.size() - 1; i >= 0; --i) {
                const ir::Inst& in = insts[(size_t)i];
                for (int v = 0; v < initialVRegs; ++v)
                    if (live[(size_t)v]) liveSpan[(size_t)v]++;
                for (int u : in.uses)
                    if (u >= 0 && u < initialVRegs &&
                        !live[(size_t)u]) {
                        liveSpan[(size_t)u]++;
                        live[(size_t)u] = 1;
                    }
                for (int d : in.defs)
                    if (d >= 0 && d < initialVRegs &&
                        !live[(size_t)d])
                        liveSpan[(size_t)d]++;
                for (int d : in.defs)
                    if (d >= 0 && d < initialVRegs)
                        live[(size_t)d] = 0;
                for (int u : in.uses)
                    if (u >= 0 && u < initialVRegs)
                        live[(size_t)u] = 1;
            }
        }
    }
    const ir::Function spillBase = function;
    size_t spillTempStart = temps_.size();
    int spillTempCounter = tempCounter_;
    auto runSpillStrategy = [&](ir::Function& fn,
                                std::vector<ir::Reg>& assign,
                                bool useWeighted) -> bool {
        std::unordered_set<int> spilled;
        std::unordered_set<int> spillTemps;
        std::unordered_set<int> noRemat;
    auto addVReg = [&](int width) {
        int id = (int)fn.vregs.size();
        ir::VReg v;
        v.width = width;
        fn.vregs.push_back(v);
        return id;
    };
    while (true) {
        if (ir::allocate(fn, assign, opts_.optimize)) {
            if (opts_.optimize)
                pruneUnusedCounterSaves(fn, assign);
            foldDeadTempStores(fn);
            if (opts_.optimize)
                promoteSpilledPairsInBlocks(fn, assign);
            compactUnusedVRegs(fn, assign);
            if (opts_.optimize)
                markImm16PairScratch(fn, assign);
            return true;
        }
        std::vector<int> score(fn.vregs.size(), 0);
        for (size_t bb = 0; bb < fn.blocks.size(); ++bb) {
            const ir::Block& b = fn.blocks[bb];
            int weight = blockWeight[bb];
            for (const ir::Inst& in : b.insts) {
                for (int v : in.uses) {
                    if (v < 0 || v >= (int)score.size()) continue;
                    if (spilled.count(v) || spillTemps.count(v) ||
                        forced.count(v)) {
                        continue;
                    }
                    score[(size_t)v] += useWeighted ? weight : 1;
                }
                for (int v : in.defs) {
                    if (v < 0 || v >= (int)score.size()) continue;
                    if (spilled.count(v) || spillTemps.count(v) ||
                        forced.count(v)) {
                        continue;
                    }
                    score[(size_t)v] += useWeighted ? weight : 1;
                }
            }
        }
        int best = -1;
        if (useWeighted) {
            double bestCost = 0.0;
            for (int v = 0; v < (int)fn.vregs.size(); ++v) {
                if (spilled.count(v) || spillTemps.count(v) ||
                    forced.count(v))
                    continue;
                if (score[(size_t)v] <= 0) continue;
                int span = v < (int)liveSpan.size()
                               ? std::max(1, liveSpan[(size_t)v])
                               : 1;
                double cost = (double)score[(size_t)v] / (double)span;
                if (best < 0 || cost < bestCost ||
                    (cost == bestCost &&
                     fn.vregs[(size_t)v].width >
                         fn.vregs[(size_t)best].width)) {
                    best = v;
                    bestCost = cost;
                }
            }
        } else {
            for (int passWidth = 2; passWidth >= 1 && best < 0;
                 --passWidth) {
                for (int v = 0; v < (int)fn.vregs.size(); ++v) {
                    if (fn.vregs[(size_t)v].width != passWidth) continue;
                    if (spilled.count(v) || spillTemps.count(v) ||
                        forced.count(v))
                        continue;
                    if (score[(size_t)v] <= 0) continue;
                    if (best < 0 ||
                        score[(size_t)v] > score[(size_t)best])
                        best = v;
                }
            }
        }
        if (best < 0) return false;
        int width = fn.vregs[(size_t)best].width;
        // A constant does not need a spill slot at all: materialise a fresh
        // copy at each use instead of storing it once and reloading it at
        // every use.  Loading an immediate/address is never larger than the
        // reload (and avoids the store), while the allocator never has to
        // reserve a register for the long-lived constant.
        ir::Inst constDef;
        int defCount = 0;
        for (const ir::Block& b : fn.blocks) {
            for (const ir::Inst& in : b.insts) {
                for (int v : in.defs) {
                    if (v != best) continue;
                    ++defCount;
                    constDef = in;
                }
            }
        }
        bool rematConst =
            !noRemat.count(best) && defCount == 1 &&
            constDef.uses.empty() &&
            (constDef.op == ir::Op::Init8Const ||
             constDef.op == ir::Op::Init16Const ||
             (constDef.op == ir::Op::Init16Operand &&
              !constDef.operand.empty() &&
              constDef.operand.find('(') == std::string::npos));
        if (rematConst) {
            spilled.insert(best);
            for (ir::Block& b : fn.blocks) {
                std::vector<ir::Inst> out;
                out.reserve(b.insts.size() + 4);
                for (ir::Inst& in : b.insts) {
                    bool isDef = false;
                    for (int v : in.defs)
                        if (v == best) isDef = true;
                    bool hasUse = false;
                    for (int v : in.uses)
                        if (v == best) hasUse = true;
                    if (hasUse) {
                        int fresh = addVReg(width);
                        noRemat.insert(fresh);
                        ir::Inst c = constDef;
                        c.defs.clear();
                        c.defs.push_back(fresh);
                        for (auto& f : c.forced)
                            if (f.first == best) f.first = fresh;
                        out.push_back(std::move(c));
                        for (int& v : in.uses)
                            if (v == best) v = fresh;
                    }
                    if (!isDef) out.push_back(std::move(in));
                }
                b.insts = std::move(out);
            }
            continue;
        }
        std::string label = allocTemp((size_t)width);
        spilled.insert(best);
        for (ir::Block& b : fn.blocks) {
            std::vector<ir::Inst> out;
            out.reserve(b.insts.size() * 3);
            for (ir::Inst& in : b.insts) {
                bool hasUse = false;
                bool hasDef = false;
                for (int v : in.uses)
                    if (v == best) hasUse = true;
                for (int v : in.defs)
                    if (v == best) hasDef = true;
                int temp = -1;
                if (hasUse || hasDef) {
                    temp = addVReg(width);
                    spillTemps.insert(temp);
                }
                if (hasUse) {
                    ir::Inst ld;
                    ld.op = width == 1 ? ir::Op::Init8Operand
                                       : ir::Op::Init16Operand;
                    ld.defs.push_back(temp);
                    ld.operand = "(" + label + ")";
                    // A 16-bit indirect call keeps its target in a virtual
                    // register until the call, after SetArgHL has placed the
                    // argument in HL.  If that target is reloaded directly
                    // before CallIndirectBC, the reload could use HL and
                    // destroy the argument.  Hoist the reload above the
                    // argument setup so the target is live across SetArgHL
                    // and the allocator's clobber rule keeps it out of HL.
                    bool beforeArgSetup = false;
                    if (in.op == ir::Op::CallIndirectBC && !out.empty() &&
                        (out.back().op == ir::Op::SetArgHL ||
                         out.back().op == ir::Op::SetArgHLImm)) {
                        beforeArgSetup = true;
                    }
                    if (beforeArgSetup) {
                        ir::Inst setup = std::move(out.back());
                        out.pop_back();
                        out.push_back(std::move(ld));
                        out.push_back(std::move(setup));
                    } else {
                        out.push_back(std::move(ld));
                    }
                }
                for (int& v : in.uses)
                    if (v == best) v = temp;
                for (int& v : in.defs)
                    if (v == best) v = temp;
                out.push_back(std::move(in));
                if (hasDef) {
                    ir::Inst st;
                    st.op = width == 1 ? ir::Op::Store8Operand
                                       : ir::Op::Store16Operand;
                    st.uses.push_back(temp);
                    st.operand = "(" + label + ")";
                    out.push_back(std::move(st));
                }
            }
            b.insts = std::move(out);
        }
    }
    };
    ir::Function oldFn = spillBase;
    ir::Function newFn = spillBase;
    std::vector<ir::Reg> oldAssign, newAssign;
    bool oldOk = runSpillStrategy(oldFn, oldAssign, false);
    size_t oldTempCounter = tempCounter_;
    std::vector<CodeGen::Temp> oldTemps(
        temps_.begin() + (long long)spillTempStart, temps_.end());
    temps_.resize(spillTempStart);
    tempCounter_ = spillTempCounter;
    bool newOk = runSpillStrategy(newFn, newAssign, true);
    size_t newTempCounter = tempCounter_;
    std::vector<CodeGen::Temp> newTemps(
        temps_.begin() + (long long)spillTempStart, temps_.end());
    temps_.resize(spillTempStart);
    tempCounter_ = spillTempCounter;
    if (!oldOk && !newOk) {
        temps_.resize(tempsBefore);
        return false;
    }
    bool chooseNew = !oldOk;
    if (oldOk && newOk) {
        auto optimizedBodyBytes =
            [&](const ir::Function& fn,
                const std::vector<ir::Reg>& assign)
                -> std::pair<long long, long long> {
                const size_t outStart = out_.size();
                const int labelStart = labelCounter_;
                const bool ixStart = usesIX_;
                bool ok = emitIRFunction(fn, assign);
                std::vector<AsmLine> probe(
                    out_.begin() + (long long)outStart, out_.end());
                out_.resize(outStart);
                labelCounter_ = labelStart;
                usesIX_ = ixStart;
                if (!ok)
                    return std::make_pair((long long)1 << 60,
                                          (long long)1 << 60);
                // Score the unpeepholed emitted body by block weight and
                // Z80 T-states.  Labels for IR blocks were allocated in block
                // order, so labelStart + block index maps them back to the
                // loop-depth weights computed above.  Peepholes are already
                // reflected in the byte score below; the cycle score has to
                // reflect allocation choices before those rewrites.
                long long cycles = 0;
                int currentWeight = 1;
                const std::string blockPrefix =
                    "__c8_L_" + currentFunc_ + "_ir_";
                for (const AsmLine& line : probe) {
                    std::string text = line.text;
                    size_t a = text.find_first_not_of(" \t");
                    if (a == std::string::npos) continue;
                    size_t b = text.find_last_not_of(" \t");
                    text = text.substr(a, b - a + 1);
                    if (!line.instruction) {
                        if (text.size() >= 2 && text.back() == ':' &&
                            text.rfind(blockPrefix, 0) == 0) {
                            std::string num = text.substr(
                                blockPrefix.size(),
                                text.size() - 1 - blockPrefix.size());
                            try {
                                int id = std::stoi(num) - labelStart;
                                if (id >= 0 &&
                                    id < (int)blockWeight.size())
                                    currentWeight =
                                        blockWeight[(size_t)id];
                            } catch (...) {
                            }
                        }
                    } else {
                        cycles += (long long)currentWeight *
                                  z80CycleEstimate(text);
                    }
                }
                if (opts_.optimize) {
                    OptimizeStats probeStats;
                    probe = optimizeAssembly(std::move(probe), probeStats,
                                             {}, {}, true);
                    size_t probeEnd = probe.size();
                    foldStackTemporaries(probe, 0, probeEnd,
                                         currentFunc_ != "main");
                    probe.resize(probeEnd);
                }
                long long bytes = 0;
                for (const AsmLine& line : probe)
                    if (line.instruction)
                        bytes += instructionSizeBytes(line.text);
                if (currentFunc_ != "main") {
                    for (ir::Reg r : assign)
                        if (r == ir::Reg::IX) {
                            bytes += 4;  // push/pop ix in the wrapper
                            cycles += 29;
                            break;
                        }
                }
                return std::make_pair(cycles, bytes);
            };
        const std::pair<long long, long long> oldScore =
            optimizedBodyBytes(oldFn, oldAssign);
        const std::pair<long long, long long> newScore =
            optimizedBodyBytes(newFn, newAssign);
        if (newScore.first != oldScore.first)
            chooseNew = newScore.first < oldScore.first;
        else
            chooseNew = newScore.second < oldScore.second;
    }
    if (chooseNew) {
        temps_.insert(temps_.end(), newTemps.begin(), newTemps.end());
        tempCounter_ = newTempCounter;
        function = std::move(newFn);
        assignment = std::move(newAssign);
    } else {
        temps_.insert(temps_.end(), oldTemps.begin(), oldTemps.end());
        tempCounter_ = oldTempCounter;
        function = std::move(oldFn);
        assignment = std::move(oldAssign);
    }
    if (opts_.optimize) {
        runLateCleanupAndRecolor(function, assignment);
        compactUnusedVRegs(function, assignment);
        markImm16PairScratch(function, assignment);
    }
    return true;
}

// Recognize the common "copy N bytes" helper and lower it to a dedicated IR
// loop: block 0 initializes the two pointers and the counter, block 1 copies
// and loops with DJNZ, and block 2 is the exit the caller closes with RET.
// If the pattern does not match or the IR cannot be coloured/emitted, return
// false and let the general IR backend handle the function.
bool CodeGen::tryEmitCountedCopyFunction(TopDecl* td, Symbol* fn) {
    if (!opts_.optimize || !td || !td->body || !fn || fn->name == "main" ||
        fn->hasAsm || !fn->sig || !fn->sig->ret ||
        !fn->sig->ret->isVoid()) {
        return false;
    }

    std::vector<Stmt*> stmts;
    if (td->body->kind == StmtKind::Block) stmts = td->body->stmts;
    else stmts.push_back(td->body);

    auto unwrap = [](Expr* e) {
        while (e && e->kind == ExprKind::Cast && e->a) e = e->a;
        return e;
    };
    auto identSym = [&](Expr* e) -> Symbol* {
        e = unwrap(e);
        return (e && e->kind == ExprKind::Ident) ? e->sym : nullptr;
    };

    Stmt* loopStmt = nullptr;
    CountedCopyLoop info;
    std::vector<Stmt*> preAssigns;
    bool sawReturn = false;
    for (Stmt* st : stmts) {
        if (!st) continue;
        if (st->kind == StmtKind::Decl) {
            for (Declarator* d : st->decls) {
                if (!d) continue;
                if (d->init || (d->symbol && d->symbol->hasInit)) return false;
            }
            continue;
        }
        if (loopStmt) {
            if (st->kind == StmtKind::Return && !st->expr && !sawReturn) {
                sawReturn = true;
                continue;
            }
            return false;
        }
        if (st->kind == StmtKind::For) {
            if (!matchCountedCopyLoop(st, info)) return false;
            loopStmt = st;
            continue;
        }
        if (st->kind == StmtKind::Expr) {
            preAssigns.push_back(st);
            continue;
        }
        return false;
    }
    if (!loopStmt) return false;

    struct PtrSource {
        Symbol* param = nullptr;
        int paramIdx = -1;
        std::string simple;
    };
    Symbol* pointers[2] = { info.dst, info.src };
    PtrSource sources[2];
    bool haveInit[2] = { false, false };

    auto referencesLocal = [&](Expr* e) -> bool {
        std::unordered_map<Symbol*, int> counts;
        std::unordered_set<Symbol*> taken;
        collectSymbolInfoExpr(e, counts, taken);
        for (const auto& kv : counts)
            if (kv.first && kv.first->kind == SymKind::Local) return true;
        for (Symbol* sym : taken)
            if (sym && sym->kind == SymKind::Local) return true;
        return false;
    };
    auto addressOperand = [&](Expr* expr, std::string& op) -> bool {
        Expr* e = unwrap(expr);
        if (!e) return false;
        if (e->isAddrConst && !e->constLabel.empty()) {
            op = reloc(e->constLabel, e->constVal);
            return true;
        }
        Type* t = e->type;
        if ((!t || !t->isArray()) && e->sym) t = e->sym->type;
        std::string lbl;
        int64_t off = 0;
        if (t && t->isArray() && lvalueAddrConst(e, lbl, off)) {
            op = reloc(lbl, off);
            return true;
        }
        if (e->kind == ExprKind::Unary && e->op == Tok::Amp) {
            Expr* base = unwrap(e->a);
            if (base && lvalueAddrConst(base, lbl, off)) {
                op = reloc(lbl, off);
                return true;
            }
        }
        return false;
    };

    for (Stmt* st : preAssigns) {
        if (!st || st->kind != StmtKind::Expr || !st->expr) return false;
        Expr* e = st->expr;
        if (e->kind != ExprKind::Assign || e->op != Tok::Assign) return false;
        Symbol* lhs = identSym(e->a);
        if (!lhs) return false;
        int idx = -1;
        if (lhs == pointers[0]) idx = 0;
        else if (lhs == pointers[1]) idx = 1;
        else return false;
        if (lhs->kind != SymKind::Local || haveInit[idx]) return false;
        Symbol* rhsParam = identSym(e->b);
        if (rhsParam && rhsParam->kind == SymKind::Param) {
            sources[idx].param = rhsParam;
        } else {
            if (referencesLocal(e->b)) return false;
            std::string op;
            if (!addressOperand(e->b, op)) {
                op = simple16(e->b);
                if (op.empty()) {
                    Expr* ur = unwrap(e->b);
                    if (ur != e->b) op = simple16(ur);
                }
            }
            if (op.empty()) return false;
            sources[idx].simple = op;
        }
        haveInit[idx] = true;
    }

    for (int i = 0; i < 2; ++i) {
        if (!pointers[i]) return false;
        if (pointers[i]->kind == SymKind::Param) {
            sources[i].param = pointers[i];
        } else if (pointers[i]->kind == SymKind::Local) {
            if (pointers[i]->isStatic || pointers[i]->isVolatile ||
                pointers[i]->addressTaken || !haveInit[i]) {
                return false;
            }
        } else {
            return false;
        }
        if (sources[i].param) {
            if (!sources[i].param->type ||
                sources[i].param->type->size() != 2) {
                return false;
            }
        } else if (sources[i].simple.empty()) {
            return false;
        }
    }

    Symbol* counter = info.counter;
    if (!counter || counter->kind != SymKind::Local || counter->isStatic ||
        counter->isVolatile || counter->addressTaken) {
        return false;
    }

    auto paramIndex = [&](Symbol* p) -> int {
        for (size_t i = 0; i < fn->params.size(); ++i)
            if (fn->params[i] == p) return (int)i;
        return -1;
    };
    for (int i = 0; i < 2; ++i) {
        if (!sources[i].param) continue;
        sources[i].paramIdx = paramIndex(sources[i].param);
        if (sources[i].paramIdx < 0) return false;
        if (sources[i].paramIdx > 0 && sources[i].param->label.empty())
            return false;
    }

    bool dstFromHL = sources[0].paramIdx == 0;
    bool srcFromHL = sources[1].paramIdx == 0;
    if (dstFromHL && srcFromHL) return false;
    bool dstInHL = dstFromHL || !srcFromHL;
    if ((dstFromHL && !dstInHL) || (srcFromHL && dstInHL)) return false;

    // Build the loop as IR and let the graph allocator place the virtual
    // registers.  If this subset cannot be coloured, the general IR backends
    // handle the function.
    {
        ir::Function function;
        function.vregs.resize(4);
        function.vregs[0].width = 2;  // destination pointer
        function.vregs[1].width = 2;  // source pointer
        function.vregs[2].width = 1;  // byte counter
        function.vregs[3].width = 1;  // copied byte
        function.blocks.resize(3);

        auto addInit = [&](int v, const PtrSource& s) {
            ir::Inst in;
            in.defs.push_back(v);
            if (s.param && s.paramIdx == 0) {
                in.op = ir::Op::Init16FromHL;
                in.forced.push_back({v, ir::Reg::HL});
            } else {
                in.op = ir::Op::Init16Operand;
                in.operand =
                    s.param ? ("(" + s.param->label + ")") : s.simple;
            }
            function.blocks[0].insts.push_back(in);
        };
        addInit(0, sources[0]);
        addInit(1, sources[1]);
        {
            ir::Inst in;
            in.op = ir::Op::Init8Const;
            in.defs.push_back(2);
            in.imm = info.count;
            function.blocks[0].insts.push_back(in);
        }
        {
            ir::Inst in;
            in.op = ir::Op::Load8;
            in.defs.push_back(3);
            in.uses.push_back(1);
            in.forced.push_back({3, ir::Reg::A});
            function.blocks[1].insts.push_back(in);
        }
        {
            ir::Inst in;
            in.op = ir::Op::Store8;
            in.uses.push_back(0);
            in.uses.push_back(3);
            in.forced.push_back({3, ir::Reg::A});
            function.blocks[1].insts.push_back(in);
        }
        for (int i = 0; i < 2; ++i) {
            ir::Inst in;
            in.op = ir::Op::Inc16;
            in.uses.push_back(i);
            in.defs.push_back(i);
            function.blocks[1].insts.push_back(in);
        }
        {
            ir::Inst in;
            in.op = ir::Op::Djnz;
            in.uses.push_back(2);
            in.forced.push_back({2, ir::Reg::B});
            in.targetBlock = 1;
            function.blocks[1].insts.push_back(in);
        }
        function.blocks[0].succ = {1};
        function.blocks[1].succ = {1, 2};

        std::vector<ir::Reg> regs;
        if (ir::allocate(function, regs, opts_.optimize) &&
            emitIRFunction(function, regs)) {
            return true;
        }
    }

    // The specialized IR path above is the only direct lowering for this
    // kernel.  If it cannot be coloured or emitted, the caller falls back to
    // the general IR path for the same function.
    return false;
}

// Second migrated loop kernel: fill N bytes with one constant or direct byte
// parameter.  The pointer may be a parameter or a local initialised before the
// loop; the loop variable is a local byte counter.
bool CodeGen::tryEmitCountedFillFunction(TopDecl* td, Symbol* fn) {
    if (!opts_.optimize || !td || !td->body || !fn || fn->name == "main" ||
        fn->hasAsm || !fn->sig || !fn->sig->ret ||
        !fn->sig->ret->isVoid()) {
        return false;
    }

    std::vector<Stmt*> stmts;
    if (td->body->kind == StmtKind::Block) stmts = td->body->stmts;
    else stmts.push_back(td->body);

    auto unwrap = [](Expr* e) {
        while (e && e->kind == ExprKind::Cast && e->a) e = e->a;
        return e;
    };
    auto identSym = [&](Expr* e) -> Symbol* {
        e = unwrap(e);
        return (e && e->kind == ExprKind::Ident) ? e->sym : nullptr;
    };
    auto incSym = [&](Stmt* st) -> Symbol* {
        if (!st || st->kind != StmtKind::Expr || !st->expr) return nullptr;
        Expr* e = st->expr;
        Expr* lv = nullptr;
        if (e->kind == ExprKind::PostInc) lv = e->a;
        else if (e->kind == ExprKind::Unary && e->op == Tok::PlusPlus)
            lv = e->a;
        else return nullptr;
        return identSym(lv);
    };
    auto referencesLocal = [&](Expr* e) -> bool {
        std::unordered_map<Symbol*, int> counts;
        std::unordered_set<Symbol*> taken;
        collectSymbolInfoExpr(e, counts, taken);
        for (const auto& kv : counts)
            if (kv.first && kv.first->kind == SymKind::Local) return true;
        for (Symbol* sym : taken)
            if (sym && sym->kind == SymKind::Local) return true;
        return false;
    };
    auto addressOperand = [&](Expr* expr, std::string& op) -> bool {
        Expr* e = unwrap(expr);
        if (!e) return false;
        if (e->isAddrConst && !e->constLabel.empty()) {
            op = reloc(e->constLabel, e->constVal);
            return true;
        }
        Type* t = e->type;
        if ((!t || !t->isArray()) && e->sym) t = e->sym->type;
        std::string lbl;
        int64_t off = 0;
        if (t && t->isArray() && lvalueAddrConst(e, lbl, off)) {
            op = reloc(lbl, off);
            return true;
        }
        if (e->kind == ExprKind::Unary && e->op == Tok::Amp) {
            Expr* base = unwrap(e->a);
            if (base && lvalueAddrConst(base, lbl, off)) {
                op = reloc(lbl, off);
                return true;
            }
        }
        return false;
    };

    Stmt* loopStmt = nullptr;
    std::vector<Stmt*> preAssigns;
    bool sawReturn = false;
    for (Stmt* st : stmts) {
        if (!st) continue;
        if (st->kind == StmtKind::Decl) {
            for (Declarator* d : st->decls) {
                if (!d) continue;
                if (d->init || (d->symbol && d->symbol->hasInit)) return false;
            }
            continue;
        }
        if (loopStmt) {
            if (st->kind == StmtKind::Return && !st->expr && !sawReturn) {
                sawReturn = true;
                continue;
            }
            return false;
        }
        if (st->kind == StmtKind::For) {
            if (loopStmt) return false;
            loopStmt = st;
            continue;
        }
        if (st->kind == StmtKind::Expr) {
            preAssigns.push_back(st);
            continue;
        }
        return false;
    }
    if (!loopStmt) return false;

    Symbol* counter = nullptr;
    int64_t count = 0;
    std::vector<Stmt*> bodyStmts;
    if (!matchCountedLoopHeader(loopStmt, counter, count, bodyStmts))
        return false;
    if (bodyStmts.size() != 2) return false;
    if (!bodyStmts[0] || bodyStmts[0]->kind != StmtKind::Expr ||
        !bodyStmts[0]->expr) {
        return false;
    }
    Expr* store = bodyStmts[0]->expr;
    if (store->kind != ExprKind::Assign || store->op != Tok::Assign)
        return false;
    Expr* lhs = unwrap(store->a);
    if (!lhs || lhs->kind != ExprKind::Unary || lhs->op != Tok::Star)
        return false;
    Symbol* ptrSym = identSym(lhs->a);
    if (!ptrSym || !ptrSym->type || !ptrSym->type->isPtr() ||
        !ptrSym->type->base || ptrSym->type->base->size() != 1) {
        return false;
    }
    if (ptrSym->isVolatile || ptrSym->addressTaken) return false;
    Type* storeType = naturalType(lhs);
    if (!storeType || storeType->size() != 1) return false;
    if (incSym(bodyStmts[1]) != ptrSym) return false;

    Expr* valueExpr = unwrap(store->b);
    if (!valueExpr) return false;
    bool valueIsConst = false;
    int64_t valueConst = 0;
    Symbol* valueParam = nullptr;
    if (valueExpr->isConst && !valueExpr->isAddrConst) {
        valueIsConst = true;
        valueConst = valueExpr->constVal & 0xFF;
    } else {
        valueParam = identSym(store->b);
        if (!valueParam || valueParam->kind != SymKind::Param ||
            !valueParam->type || valueParam->type->size() != 1) {
            return false;
        }
        if (valueParam->isVolatile || valueParam->addressTaken) return false;
    }

    struct PtrSource {
        Symbol* param = nullptr;
        int paramIdx = -1;
        std::string simple;
    };
    PtrSource psrc;
    if (ptrSym->kind == SymKind::Local) {
        if (ptrSym->isStatic || ptrSym->isVolatile ||
            ptrSym->addressTaken) {
            return false;
        }
        if (preAssigns.size() != 1) return false;
        Stmt* initStmt = preAssigns[0];
        if (!initStmt || initStmt->kind != StmtKind::Expr ||
            !initStmt->expr) {
            return false;
        }
        Expr* e = initStmt->expr;
        if (e->kind != ExprKind::Assign || e->op != Tok::Assign) return false;
        Symbol* lhsSym = identSym(e->a);
        if (!lhsSym || lhsSym != ptrSym ||
            lhsSym->kind != SymKind::Local) {
            return false;
        }
        Symbol* rhsParam = identSym(e->b);
        if (rhsParam && rhsParam->kind == SymKind::Param) {
            psrc.param = rhsParam;
        } else {
            if (referencesLocal(e->b)) return false;
            std::string op;
            if (!addressOperand(e->b, op)) {
                op = simple16(e->b);
                if (op.empty()) {
                    Expr* ur = unwrap(e->b);
                    if (ur != e->b) op = simple16(ur);
                }
            }
            if (op.empty()) return false;
            psrc.simple = op;
        }
    } else if (ptrSym->kind == SymKind::Param) {
        if (!preAssigns.empty()) return false;
        psrc.param = ptrSym;
    } else {
        return false;
    }
    if (psrc.param) {
        if (!psrc.param->type || psrc.param->type->size() != 2) return false;
        if (psrc.param->isVolatile || psrc.param->addressTaken) return false;
    } else if (psrc.simple.empty()) {
        return false;
    }

    auto paramIndex = [&](Symbol* p) -> int {
        for (size_t i = 0; i < fn->params.size(); ++i)
            if (fn->params[i] == p) return (int)i;
        return -1;
    };
    if (psrc.param) {
        psrc.paramIdx = paramIndex(psrc.param);
        if (psrc.paramIdx < 0) return false;
        if (psrc.paramIdx > 0 && psrc.param->label.empty()) return false;
    }
    int valueParamIdx = -1;
    if (valueParam) {
        valueParamIdx = paramIndex(valueParam);
        if (valueParamIdx < 0) return false;
        if (valueParamIdx > 0 && valueParam->label.empty()) return false;
    }

    ir::Function function;
    function.vregs.resize(3);
    function.vregs[0].width = 2;
    function.vregs[1].width = 1;
    function.vregs[2].width = 1;
    function.blocks.resize(3);

    {
        ir::Inst in;
        in.defs.push_back(0);
        if (psrc.param && psrc.paramIdx == 0) {
            in.op = ir::Op::Init16FromHL;
            in.forced.push_back({0, ir::Reg::HL});
        } else {
            in.op = ir::Op::Init16Operand;
            in.operand = psrc.param ? ("(" + psrc.param->label + ")")
                                    : psrc.simple;
        }
        function.blocks[0].insts.push_back(in);
    }
    {
        ir::Inst in;
        in.op = ir::Op::Init8Const;
        in.defs.push_back(1);
        in.imm = count;
        function.blocks[0].insts.push_back(in);
    }
    {
        ir::Inst in;
        in.defs.push_back(2);
        if (valueIsConst) {
            in.op = ir::Op::Init8Const;
            in.imm = valueConst;
        } else if (valueParamIdx == 0) {
            in.op = ir::Op::Init8FromParamA;
            in.forced.push_back({2, ir::Reg::A});
        } else {
            in.op = ir::Op::Init8Operand;
            in.operand = "(" + valueParam->label + ")";
        }
        function.blocks[0].insts.push_back(in);
    }
    {
        ir::Inst in;
        in.op = ir::Op::Store8;
        in.uses.push_back(0);
        in.uses.push_back(2);
        in.forced.push_back({2, ir::Reg::A});
        function.blocks[1].insts.push_back(in);
    }
    {
        ir::Inst in;
        in.op = ir::Op::Inc16;
        in.uses.push_back(0);
        in.defs.push_back(0);
        function.blocks[1].insts.push_back(in);
    }
    {
        ir::Inst in;
        in.op = ir::Op::Djnz;
        in.uses.push_back(1);
        in.forced.push_back({1, ir::Reg::B});
        in.targetBlock = 1;
        function.blocks[1].insts.push_back(in);
    }
    function.blocks[0].succ = {1};
    function.blocks[1].succ = {1, 2};

    std::vector<ir::Reg> regs;
    if (!ir::allocate(function, regs, opts_.optimize)) return false;
    if (!emitIRFunction(function, regs)) return false;

    return true;
}

// Specialized IR backend for functions whose values are all bytes.  It may
// decline functions with features it does not model; tryEmitWordFunction
// handles the remaining 8/16-bit functions.
bool CodeGen::tryEmitByteFunction(TopDecl* td, Symbol* fn) {
    if (!td || !td->body || !fn || fn->hasAsm ||
        !fn->sig || !fn->sig->ret) {
        return false;
    }
    Type* retType = fn->sig->ret;
    if (!retType->isVoid() &&
        (!retType->isInt() || retType->size() != 1)) {
        return false;
    }
    if (td->body->kind != StmtKind::Block) return false;
    std::vector<Stmt*> stmts = td->body->stmts;
    if (stmts.empty() && !retType->isVoid()) return false;
    auto byteType = [](Type* t) {
        return t && t->isInt() && t->size() == 1;
    };
    for (Symbol* p : fn->params) {
        if (!p || !byteType(p->type) || p->isVolatile ||
            p->addressTaken) {
            return false;
        }
    }
    if (returnParamOnly_) {
        ir::Function function;
        function.blocks.resize(1);
        ir::Inst in;
        in.op = ir::Op::ReturnParamA;
        function.blocks[0].insts.push_back(std::move(in));
        function.reserved = 1u << (int)ir::Reg::A;
        std::vector<ir::Reg> regs;
        if (!allocateIRWithSpills(function, regs)) return false;
        if (!emitIRFunction(function, regs)) return false;
        return true;
    }

    ir::Function function;
    function.blocks.resize(1);
    int currentBlock = 0;
    std::vector<int> breakBlocks;
    std::vector<int> continueBlocks;
    std::vector<char> deadBlocks(1, 0);
    std::unordered_map<Symbol*, int> varVreg;
    std::unordered_map<Symbol*, int> funcSymbolCounts;
    {
        std::unordered_set<Symbol*> taken;
        std::vector<Symbol*> locals;
        std::unordered_set<Symbol*> seen;
        collectSymbolInfo(td->body, funcSymbolCounts, taken, locals, seen);
    }
    auto newVReg = [&](int width) {
        int id = (int)function.vregs.size();
        ir::VReg v;
        v.width = width;
        function.vregs.push_back(v);
        return id;
    };
    auto newBlock = [&]() {
        int b = (int)function.blocks.size();
        function.blocks.emplace_back();
        deadBlocks.push_back(0);
        return b;
    };
    auto markDead = [&](int block) {
        if (block >= 0 && block < (int)deadBlocks.size())
            deadBlocks[(size_t)block] = 1;
    };
    auto emit = [&](ir::Inst in) {
        function.blocks[(size_t)currentBlock].insts.push_back(std::move(in));
    };
    auto emitJump = [&](int target) {
        ir::Inst in;
        in.op = ir::Op::Jump;
        in.targetBlock = target;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(target);
    };
    auto emitCmpBranch = [&](int left, int right, ir::Cond cond, int t,
                             int f, bool signedCmp) {
        ir::Inst in;
        in.op = ir::Op::CmpBranch8;
        in.uses.push_back(left);
        in.uses.push_back(right);
        in.cond = cond;
        in.targetBlock = t;
        in.altBlock = f;
        in.signedCmp = signedCmp;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto emitCmpBranchImm = [&](int value, int64_t imm, ir::Cond cond, int t,
                                int f, bool signedCmp) {
        ir::Inst in;
        in.op = ir::Op::CmpBranch8Imm;
        in.uses.push_back(value);
        in.imm = imm;
        in.cond = cond;
        in.targetBlock = t;
        in.altBlock = f;
        in.signedCmp = signedCmp;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto blockTerminated = [&](int block) {
        if (block < 0 || block >= (int)function.blocks.size())
            return false;
        if (block < (int)deadBlocks.size() && deadBlocks[(size_t)block])
            return true;
        const auto& insts = function.blocks[(size_t)block].insts;
        if (insts.empty()) return false;
        ir::Op op = insts.back().op;
        return op == ir::Op::Jump || op == ir::Op::Djnz ||
               op == ir::Op::CmpBranch8 ||
               op == ir::Op::CmpBranch8Imm ||
               op == ir::Op::TruthBranch8 || op == ir::Op::Return8 ||
               op == ir::Op::Return8Imm || op == ir::Op::Return16Imm ||
               op == ir::Op::ReturnVoid ||
               op == ir::Op::ReturnParamA ||
               op == ir::Op::ReturnParamHL;
    };
    auto emitBinary = [&](ir::Op op, int dst, int left, int right) {
        ir::Inst in;
        in.op = op;
        in.defs.push_back(dst);
        in.uses.push_back(left);
        in.uses.push_back(right);
        emit(std::move(in));
    };
    auto emitUnary = [&](ir::Op op, int dst, int src) {
        ir::Inst in;
        in.op = op;
        in.defs.push_back(dst);
        in.uses.push_back(src);
        emit(std::move(in));
    };
    auto newConst = [&](int64_t value) {
        int v = newVReg(1);
        ir::Inst in;
        in.op = ir::Op::Init8Const;
        in.defs.push_back(v);
        in.imm = value & 0xFF;
        emit(std::move(in));
        return v;
    };
    auto memoryByte = [&](Symbol* sym) {
        if (!sym || sym->label.empty() || !byteType(sym->type))
            return false;
        return sym->kind == SymKind::Global ||
               (sym->kind == SymKind::Local && sym->isStatic);
    };
    auto loadGlobal = [&](Symbol* sym) {
        int v = newVReg(1);
        ir::Inst in;
        in.op = ir::Op::Init8Operand;
        in.defs.push_back(v);
        in.operand = "(" + sym->label + ")";
        emit(std::move(in));
        return v;
    };
    auto storeGlobal = [&](Symbol* sym, int value) {
        ir::Inst in;
        in.op = ir::Op::Store8Operand;
        in.uses.push_back(value);
        in.operand = "(" + sym->label + ")";
        emit(std::move(in));
    };
    auto lvalueSymbol = [&](Expr* e, int& localVReg, Symbol*& globalSym) {
        localVReg = -1;
        globalSym = nullptr;
        if (!e || e->kind != ExprKind::Ident || !e->sym) return false;
        Symbol* sym = e->sym;
        auto it = varVreg.find(sym);
        if (it != varVreg.end()) {
            localVReg = it->second;
            return true;
        }
        if (memoryByte(sym)) {
            globalSym = sym;
            return true;
        }
        return false;
    };
    auto binaryFor = [](Tok op, ir::Op& out) -> bool {
        switch (op) {
            case Tok::Plus: out = ir::Op::Add8; return true;
            case Tok::Minus: out = ir::Op::Sub8; return true;
            case Tok::Amp: out = ir::Op::And8; return true;
            case Tok::Pipe: out = ir::Op::Or8; return true;
            case Tok::Caret: out = ir::Op::Xor8; return true;
            default: return false;
        }
    };
    auto compoundFor = [](Tok op, ir::Op& out) -> bool {
        switch (op) {
            case Tok::PlusEq: out = ir::Op::Add8; return true;
            case Tok::MinusEq: out = ir::Op::Sub8; return true;
            case Tok::AmpEq: out = ir::Op::And8; return true;
            case Tok::PipeEq: out = ir::Op::Or8; return true;
            case Tok::CaretEq: out = ir::Op::Xor8; return true;
            default: return false;
        }
    };

    std::vector<int> paramVregs;
    for (size_t i = 0; i < fn->params.size(); ++i) {
        Symbol* p = fn->params[i];
        int v = newVReg(1);
        varVreg[p] = v;
        paramVregs.push_back(v);
        function.vregs[(size_t)v].parameter = true;
        ir::Inst in;
        in.defs.push_back(v);
        if (i == 0) {
            in.op = ir::Op::Init8FromParamA;
        } else {
            if (p->label.empty()) return false;
            in.op = ir::Op::Init8Operand;
            in.operand = "(" + p->label + ")";
        }
        emit(std::move(in));
    }

    std::function<bool(Expr*, int&)> lowerExpr;
    std::function<bool(Expr*)> lowerDiscard;
    std::function<bool(Expr*, int, int)> lowerCondition;
    std::function<bool(Expr*, bool, int&)> lowerCall;
    std::function<bool(Stmt*)> lowerStmt;

    auto lowerBoolValue = [&](Expr* e, int& out) -> bool {
        int v = newVReg(1);
        int trueBlock = newBlock();
        int falseBlock = newBlock();
        int endBlock = newBlock();
        if (!lowerCondition(e, trueBlock, falseBlock)) return false;
        currentBlock = trueBlock;
        ir::Inst one;
        one.op = ir::Op::Init8Const;
        one.defs.push_back(v);
        one.imm = 1;
        emit(std::move(one));
        emitJump(endBlock);
        currentBlock = falseBlock;
        ir::Inst zero;
        zero.op = ir::Op::Init8Const;
        zero.defs.push_back(v);
        zero.imm = 0;
        emit(std::move(zero));
        emitJump(endBlock);
        currentBlock = endBlock;
        out = v;
        return true;
    };

    lowerExpr = [&](Expr* e, int& out) -> bool {
        if (!e) return false;
        Type* et = naturalType(e);
        if (e->isConst && !e->isAddrConst) {
            if (!byteType(et)) return false;
            out = newConst(e->constVal);
            return true;
        }
        if (!byteType(et)) return false;
        switch (e->kind) {
            case ExprKind::Ident: {
                if (!e->sym) return false;
                auto it = varVreg.find(e->sym);
                if (it != varVreg.end()) {
                    out = it->second;
                    return true;
                }
                if (memoryByte(e->sym)) {
                    out = loadGlobal(e->sym);
                    return true;
                }
                return false;
            }
            case ExprKind::Cast: {
                if (!e->a || !byteType(naturalType(e->a))) return false;
                return lowerExpr(e->a, out);
            }
            case ExprKind::Unary: {
                if (!e->a) return false;
                switch (e->op) {
                    case Tok::Bang:
                        return lowerBoolValue(e, out);
                    case Tok::Plus:
                        return lowerExpr(e->a, out);
                    case Tok::Minus: {
                        int src;
                        if (!lowerExpr(e->a, src)) return false;
                        int v = newVReg(1);
                        emitUnary(ir::Op::Neg8, v, src);
                        out = v;
                        return true;
                    }
                    case Tok::Tilde: {
                        int src;
                        if (!lowerExpr(e->a, src)) return false;
                        int v = newVReg(1);
                        emitUnary(ir::Op::Not8, v, src);
                        out = v;
                        return true;
                    }
                    case Tok::PlusPlus:
                    case Tok::MinusMinus: {
                        if (e->a->kind != ExprKind::Ident || !e->a->sym)
                            return false;
                        int local = -1;
                        Symbol* global = nullptr;
                        if (!lvalueSymbol(e->a, local, global)) return false;
                        int one = newConst(1);
                        ir::Op op = e->op == Tok::PlusPlus ? ir::Op::Add8
                                                           : ir::Op::Sub8;
                        if (local >= 0) {
                            emitBinary(op, local, local, one);
                            out = local;
                        } else {
                            int v = loadGlobal(global);
                            emitBinary(op, v, v, one);
                            storeGlobal(global, v);
                            out = v;
                        }
                        return true;
                    }
                    default:
                        return false;
                }
            }
            case ExprKind::PostInc:
            case ExprKind::PostDec: {
                if (!e->a || e->a->kind != ExprKind::Ident ||
                    !e->a->sym) {
                    return false;
                }
                int local = -1;
                Symbol* global = nullptr;
                if (!lvalueSymbol(e->a, local, global)) return false;
                int one = newConst(1);
                ir::Op op = e->kind == ExprKind::PostInc ? ir::Op::Add8
                                                         : ir::Op::Sub8;
                if (local >= 0) {
                    int old = newVReg(1);
                    ir::Inst mv;
                    mv.op = ir::Op::Move8;
                    mv.defs.push_back(old);
                    mv.uses.push_back(local);
                    emit(std::move(mv));
                    emitBinary(op, local, local, one);
                    out = old;
                } else {
                    int old = loadGlobal(global);
                    int v = newVReg(1);
                    emitBinary(op, v, old, one);
                    storeGlobal(global, v);
                    out = old;
                }
                return true;
            }
            case ExprKind::Binary: {
                if (e->op == Tok::Eq || e->op == Tok::Ne ||
                    e->op == Tok::Lt || e->op == Tok::Le ||
                    e->op == Tok::Gt || e->op == Tok::Ge ||
                    e->op == Tok::AmpAmp || e->op == Tok::PipePipe) {
                    return lowerBoolValue(e, out);
                }
                ir::Op op;
                if (!binaryFor(e->op, op)) return false;
                if (e->op == Tok::Minus && isZeroConstantExpr(e->a)) {
                    int right;
                    if (!lowerExpr(e->b, right)) return false;
                    int v = newVReg(1);
                    emitUnary(ir::Op::Neg8, v, right);
                    out = v;
                    return true;
                }
                int left, right;
                if (!lowerExpr(e->a, left) || !lowerExpr(e->b, right))
                    return false;
                int v = newVReg(1);
                emitBinary(op, v, left, right);
                out = v;
                return true;
            }
            case ExprKind::Assign: {
                if (!e->a || e->a->kind != ExprKind::Ident ||
                    !e->a->sym) {
                    return false;
                }
                int local = -1;
                Symbol* global = nullptr;
                if (!lvalueSymbol(e->a, local, global)) return false;
                if (e->op == Tok::Assign) {
                    Expr* negExpr = unwrapCast(e->b);
                    bool negSelf = false;
                    if (e->a->kind == ExprKind::Ident && e->a->sym) {
                        if (negExpr && negExpr->kind == ExprKind::Unary &&
                            negExpr->op == Tok::Minus) {
                            Expr* opnd = negExpr->a;
                            negSelf = opnd &&
                                      opnd->kind == ExprKind::Ident &&
                                      opnd->sym == e->a->sym;
                        } else if (negExpr &&
                                   negExpr->kind == ExprKind::Binary &&
                                   negExpr->op == Tok::Minus &&
                                   isZeroConstantExpr(negExpr->a)) {
                            Expr* opnd = negExpr->b;
                            negSelf = opnd &&
                                      opnd->kind == ExprKind::Ident &&
                                      opnd->sym == e->a->sym;
                        }
                    }
                    if (negSelf && local >= 0 && e->a->sym->type &&
                        e->a->sym->type->isInt() &&
                        e->a->sym->type->size() == 1) {
                        ir::Inst in;
                        in.op = ir::Op::Neg8;
                        in.uses.push_back(local);
                        in.defs.push_back(local);
                        emit(std::move(in));
                        out = local;
                        return true;
                    }
                    int rhs;
                    if (!lowerExpr(e->b, rhs)) return false;
                    if (local >= 0) {
                        ir::Inst mv;
                        mv.op = ir::Op::Move8;
                        mv.defs.push_back(local);
                        mv.uses.push_back(rhs);
                        emit(std::move(mv));
                        out = local;
                    } else {
                        storeGlobal(global, rhs);
                        out = rhs;
                    }
                } else {
                    ir::Op op;
                    if (!compoundFor(e->op, op)) return false;
                    if (local >= 0) {
                        bool side = exprHasSideEffect(e->b);
                        int old = -1;
                        if (side) {
                            old = newVReg(1);
                            ir::Inst mv;
                            mv.op = ir::Op::Move8;
                            mv.defs.push_back(old);
                            mv.uses.push_back(local);
                            emit(std::move(mv));
                        }
                        int rhs;
                        if (!lowerExpr(e->b, rhs)) return false;
                        emitBinary(op, local, side ? old : local, rhs);
                        out = local;
                    } else {
                        int old = loadGlobal(global);
                        int rhs;
                        if (!lowerExpr(e->b, rhs)) return false;
                        int result = newVReg(1);
                        emitBinary(op, result, old, rhs);
                        storeGlobal(global, result);
                        out = result;
                    }
                }
                return true;
            }
            case ExprKind::Cond: {
                int result = newVReg(1);
                int trueBlock = newBlock();
                int falseBlock = newBlock();
                int endBlock = newBlock();
                if (!lowerCondition(e->a, trueBlock, falseBlock))
                    return false;
                currentBlock = trueBlock;
                int trueValue;
                if (!lowerExpr(e->b, trueValue)) return false;
                {
                    ir::Inst mv;
                    mv.op = ir::Op::Move8;
                    mv.defs.push_back(result);
                    mv.uses.push_back(trueValue);
                    emit(std::move(mv));
                }
                emitJump(endBlock);
                currentBlock = falseBlock;
                int falseValue;
                if (!lowerExpr(e->c, falseValue)) return false;
                {
                    ir::Inst mv;
                    mv.op = ir::Op::Move8;
                    mv.defs.push_back(result);
                    mv.uses.push_back(falseValue);
                    emit(std::move(mv));
                }
                emitJump(endBlock);
                currentBlock = endBlock;
                out = result;
                return true;
            }
            case ExprKind::Call: {
                return lowerCall(e, true, out);
            }
            default:
                return false;
        }
    };

    lowerCall = [&](Expr* e, bool wantValue, int& out) -> bool {
        if (!e || e->kind != ExprKind::Call) return false;
        Symbol* callee = nullptr;
        if (e->a && e->a->kind == ExprKind::Ident && e->a->sym &&
            e->a->sym->kind == SymKind::Func) {
            callee = e->a->sym;
        }
        if (!callee || !callee->defined || !callee->sig ||
            !callee->sig->ret || callee->label.empty()) {
            return false;
        }
        if (e->args.size() != callee->params.size()) return false;
        Type* ret = callee->sig->ret;
        bool retVoid = ret->isVoid();
        if (!retVoid && (!ret->isInt() || ret->size() != 1))
            return false;
        if (wantValue && retVoid) return false;
        for (Symbol* p : callee->params) {
            if (!p || !p->type || !p->type->isInt() ||
                p->type->size() != 1) {
                return false;
            }
        }

        for (size_t i = e->args.size(); i-- > 1;) {
            int value;
            if (!lowerExpr(e->args[i], value)) return false;
            Symbol* p = callee->params[i];
            if (p->label.empty()) return false;
            ir::Inst store;
            store.op = ir::Op::Store8Operand;
            store.uses.push_back(value);
            store.operand = "(" + p->label + ")";
            emit(std::move(store));
        }
        if (!e->args.empty()) {
            int value;
            if (!lowerExpr(e->args[0], value)) return false;
            ir::Inst set;
            set.op = ir::Op::SetArgA;
            set.uses.push_back(value);
            emit(std::move(set));
        }
        {
            ir::Inst call;
            call.op = ir::Op::Call;
            call.operand = callee->label;
            call.clobbersA = !retVoid && ret->size() == 1;
            emit(std::move(call));
        }
        if (retVoid) {
            out = -1;
            return true;
        }
        if (!wantValue) {
            out = -1;
            return true;
        }
        int result = newVReg(1);
        ir::Inst capture;
        capture.op = ir::Op::Capture8Return;
        capture.defs.push_back(result);
        emit(std::move(capture));
        out = result;
        return true;
    };

    lowerDiscard = [&](Expr* e) -> bool {
        if (!e) return false;
        if (e->kind == ExprKind::Call) {
            int unused;
            return lowerCall(e, false, unused);
        }
        if ((e->kind == ExprKind::PostInc ||
             e->kind == ExprKind::PostDec) &&
            e->a && e->a->kind == ExprKind::Ident && e->a->sym) {
            auto it = varVreg.find(e->a->sym);
            if (it != varVreg.end()) {
                int one = newConst(1);
                emitBinary(e->kind == ExprKind::PostInc ? ir::Op::Add8
                                                        : ir::Op::Sub8,
                           it->second, it->second, one);
                return true;
            }
        }
        int unused;
        return lowerExpr(e, unused);
    };

    lowerCondition = [&](Expr* e, int trueBlock, int falseBlock) -> bool {
        if (!e) return false;
        if (e->kind == ExprKind::Unary && e->op == Tok::Bang) {
            if (!e->a) return false;
            return lowerCondition(e->a, falseBlock, trueBlock);
        }
        if (e->kind == ExprKind::Binary && e->op == Tok::AmpAmp) {
            int mid = newBlock();
            if (!lowerCondition(e->a, mid, falseBlock)) return false;
            currentBlock = mid;
            return lowerCondition(e->b, trueBlock, falseBlock);
        }
        if (e->kind == ExprKind::Binary && e->op == Tok::PipePipe) {
            int mid = newBlock();
            if (!lowerCondition(e->a, trueBlock, mid)) return false;
            currentBlock = mid;
            return lowerCondition(e->b, trueBlock, falseBlock);
        }
        if (e->kind == ExprKind::Binary) {
            ir::Cond cond = ir::Cond::Truth;
            bool comparison = true;
            bool relational = false;
            switch (e->op) {
                case Tok::Eq: cond = ir::Cond::Eq; break;
                case Tok::Ne: cond = ir::Cond::Ne; break;
                case Tok::Lt: cond = ir::Cond::Lt; relational = true; break;
                case Tok::Le: cond = ir::Cond::Le; relational = true; break;
                case Tok::Gt: cond = ir::Cond::Gt; relational = true; break;
                case Tok::Ge: cond = ir::Cond::Ge; relational = true; break;
                default: comparison = false; break;
            }
            if (comparison) {
                Type* lt = naturalType(e->a);
                Type* rt = naturalType(e->b);
                if (!byteType(lt) || !byteType(rt)) return false;
                bool signedCmp = false;
                if (relational) {
                    bool lSigned = isSignedType(lt);
                    bool rSigned = isSignedType(rt);
                    if (lSigned != rSigned) return false;
                    signedCmp = lSigned;
                }
                if (cond == ir::Cond::Eq || cond == ir::Cond::Ne) {
                    bool leftZero = isZeroConstantExpr(e->a);
                    bool rightZero = isZeroConstantExpr(e->b);
                    if (leftZero != rightZero) {
                        Expr* valueExpr = rightZero ? e->a : e->b;
                        int value;
                        if (!lowerExpr(valueExpr, value)) return false;
                        ir::Inst in;
                        in.op = ir::Op::TruthBranch8;
                        in.uses.push_back(value);
                        if (cond == ir::Cond::Ne) {
                            in.targetBlock = trueBlock;
                            in.altBlock = falseBlock;
                        } else {
                            in.targetBlock = falseBlock;
                            in.altBlock = trueBlock;
                        }
                        emit(std::move(in));
                        function.blocks[(size_t)currentBlock].succ.push_back(
                            trueBlock);
                        function.blocks[(size_t)currentBlock].succ.push_back(
                            falseBlock);
                        return true;
                    }
                }
                bool lConst = e->a && e->a->isConst &&
                              !e->a->isAddrConst;
                bool rConst = e->b && e->b->isConst &&
                              !e->b->isAddrConst;
                if (lConst != rConst) {
                    bool cOnLeft = lConst;
                    Expr* cExpr = cOnLeft ? e->a : e->b;
                    Expr* vExpr = cOnLeft ? e->b : e->a;
                    uint64_t cBits =
                        (uint64_t)(cExpr->constVal & 0xFF);
                    int64_t cVal = signedCmp
                                       ? (int64_t)(int8_t)(cBits & 0xFF)
                                       : (int64_t)cBits;
                    ir::Cond nc = cond;
                    int64_t nVal = cVal;
                    bool alwaysTrue = false;
                    bool alwaysFalse = false;
                    if (relational) {
                        if (cOnLeft) {
                            switch (nc) {
                                case ir::Cond::Lt:
                                    nc = ir::Cond::Gt;
                                    break;
                                case ir::Cond::Le:
                                    nc = ir::Cond::Ge;
                                    break;
                                case ir::Cond::Gt:
                                    nc = ir::Cond::Lt;
                                    break;
                                case ir::Cond::Ge:
                                    nc = ir::Cond::Le;
                                    break;
                                default:
                                    break;
                            }
                        }
                        int64_t maxVal = signedCmp ? 127 : 255;
                        if (nc == ir::Cond::Le || nc == ir::Cond::Gt) {
                            if (cVal == maxVal) {
                                alwaysTrue = nc == ir::Cond::Le;
                                alwaysFalse = nc == ir::Cond::Gt;
                            } else {
                                nc = nc == ir::Cond::Le
                                         ? ir::Cond::Lt
                                         : ir::Cond::Ge;
                                nVal = cVal + 1;
                            }
                        }
                    }
                    int var;
                    if (!lowerExpr(vExpr, var)) return false;
                    if (alwaysTrue || alwaysFalse) {
                        emitJump(alwaysTrue ? trueBlock : falseBlock);
                        return true;
                    }
                    emitCmpBranchImm(var, (int64_t)(nVal & 0xFF), nc,
                                     trueBlock, falseBlock, signedCmp);
                    return true;
                }
                int left, right;
                if (!lowerExpr(e->a, left) ||
                    !lowerExpr(e->b, right)) {
                    return false;
                }
                emitCmpBranch(left, right, cond, trueBlock, falseBlock,
                              signedCmp);
                return true;
            }
        }
        int value;
        if (!lowerExpr(e, value)) return false;
        ir::Inst in;
        in.op = ir::Op::TruthBranch8;
        in.uses.push_back(value);
        in.targetBlock = trueBlock;
        in.altBlock = falseBlock;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(trueBlock);
        function.blocks[(size_t)currentBlock].succ.push_back(falseBlock);
        return true;
    };

    lowerStmt = [&](Stmt* s) -> bool {
        if (!s) return false;
        switch (s->kind) {
            case StmtKind::Empty:
                return true;
            case StmtKind::Block:
                for (Stmt* child : s->stmts) {
                    if (!lowerStmt(child)) return false;
                    if (blockTerminated(currentBlock)) break;
                }
                return true;
            case StmtKind::Decl: {
                for (Declarator* d : s->decls) {
                    if (!d || !d->symbol) return false;
                    Symbol* sym = d->symbol;
                    if (sym->kind != SymKind::Local ||
                        !byteType(sym->type) ||
                        !sym->initTemplate.empty()) {
                        return false;
                    }
                    if (sym->isStatic) {
                        // Static locals live in their data/BSS slot and
                        // are initialised at load time by sema's object.
                        if (sym->label.empty()) return false;
                        continue;
                    }
                    if (sym->isVolatile || sym->addressTaken) return false;
                    int v = newVReg(1);
                    varVreg[sym] = v;
                    if (d->init) {
                        int r;
                        if (!lowerExpr(d->init, r)) return false;
                        ir::Inst mv;
                        mv.op = ir::Op::Move8;
                        mv.defs.push_back(v);
                        mv.uses.push_back(r);
                        emit(std::move(mv));
                    } else if (sym->hasInit) {
                        return false;
                    }
                }
                return true;
            }
            case StmtKind::Expr: {
                if (!s->expr) return false;
                return lowerDiscard(s->expr);
            }
            case StmtKind::If: {
                int thenBlock = newBlock();
                int endBlock = newBlock();
                int elseBlock = s->els ? newBlock() : endBlock;
                if (!lowerCondition(s->cond, thenBlock, elseBlock))
                    return false;
                currentBlock = thenBlock;
                if (!lowerStmt(s->then)) return false;
                bool thenTerminated = blockTerminated(currentBlock);
                if (!thenTerminated) emitJump(endBlock);
                bool elseTerminated = false;
                if (s->els) {
                    currentBlock = elseBlock;
                    if (!lowerStmt(s->els)) return false;
                    elseTerminated = blockTerminated(currentBlock);
                    if (!elseTerminated) emitJump(endBlock);
                }
                if (s->els && thenTerminated && elseTerminated)
                    markDead(endBlock);
                currentBlock = endBlock;
                return true;
            }
            case StmtKind::While: {
                int condBlock = newBlock();
                int bodyBlock = newBlock();
                int exitBlock = newBlock();
                emitJump(condBlock);
                currentBlock = condBlock;
                if (!lowerCondition(s->cond, bodyBlock, exitBlock))
                    return false;
                currentBlock = bodyBlock;
                breakBlocks.push_back(exitBlock);
                continueBlocks.push_back(condBlock);
                bool ok = lowerStmt(s->body);
                breakBlocks.pop_back();
                continueBlocks.pop_back();
                if (!ok) return false;
                if (!blockTerminated(currentBlock)) emitJump(condBlock);
                currentBlock = exitBlock;
                return true;
            }
            case StmtKind::Do: {
                int bodyBlock = newBlock();
                int condBlock = newBlock();
                int exitBlock = newBlock();
                emitJump(bodyBlock);
                currentBlock = bodyBlock;
                breakBlocks.push_back(exitBlock);
                continueBlocks.push_back(condBlock);
                bool ok = lowerStmt(s->body);
                breakBlocks.pop_back();
                continueBlocks.pop_back();
                if (!ok) return false;
                if (!blockTerminated(currentBlock)) emitJump(condBlock);
                currentBlock = condBlock;
                if (!lowerCondition(s->cond, bodyBlock, exitBlock))
                    return false;
                currentBlock = exitBlock;
                return true;
            }
            case StmtKind::For: {
                if (opts_.optimize) {
                    Symbol* countedCounter = nullptr;
                    int64_t fixedCount = 0;
                    std::vector<Stmt*> countedBody;
                    if (matchCountedLoopHeader(s, countedCounter, fixedCount,
                                                countedBody) &&
                        countedCounter && fixedCount > 0) {
                        auto refCount = [&](Stmt* node) -> int {
                            if (!node) return 0;
                            std::unordered_map<Symbol*, int> c;
                            std::unordered_set<Symbol*> t;
                            std::vector<Symbol*> ls;
                            std::unordered_set<Symbol*> sn;
                            collectSymbolInfo(node, c, t, ls, sn);
                            auto it = c.find(countedCounter);
                            return it == c.end() ? 0 : it->second;
                        };
                        int bodyUses = refCount(s->body);
                        int loopUses = refCount(s);
                        auto tc = funcSymbolCounts.find(countedCounter);
                        int totalUses =
                            tc == funcSymbolCounts.end() ? 0 : tc->second;
                        int outsideUses = totalUses - loopUses;
                        auto cit = varVreg.find(countedCounter);
                        if (bodyUses == 0 && cit != varVreg.end() &&
                            !(outsideUses > 0 &&
                              stmtContainsKind(s->body, StmtKind::Break))) {
                            bool hasNestedFor = stmtContainsKind(
                                s->body, StmtKind::For);
                            bool useDjnz = fixedCount <= 255 &&
                                           !hasNestedFor;
                            int loopCounter = newVReg(1);
                            {
                                ir::Inst ci;
                                ci.op = ir::Op::Init8Const;
                                ci.defs.push_back(loopCounter);
                                ci.imm = fixedCount;
                                if (!useDjnz)
                                    ci.forced.push_back(
                                        {loopCounter, ir::Reg::C});
                                emit(std::move(ci));
                            }
                            int bodyBlock = newBlock();
                            int stepBlock = newBlock();
                            int exitBlock = newBlock();
                            emitJump(bodyBlock);
                            currentBlock = bodyBlock;
                            breakBlocks.push_back(exitBlock);
                            continueBlocks.push_back(stepBlock);
                            bool ok = lowerStmt(s->body);
                            breakBlocks.pop_back();
                            continueBlocks.pop_back();
                            if (!ok) return false;
                            if (!blockTerminated(currentBlock))
                                emitJump(stepBlock);
                            currentBlock = stepBlock;
                            if (useDjnz) {
                                ir::Inst dz;
                                dz.op = ir::Op::Djnz;
                                dz.uses.push_back(loopCounter);
                                dz.targetBlock = bodyBlock;
                                dz.forced.push_back(
                                    {loopCounter, ir::Reg::B});
                                emit(std::move(dz));
                            } else {
                                ir::Inst dec;
                                dec.op = ir::Op::Dec8;
                                dec.uses.push_back(loopCounter);
                                dec.defs.push_back(loopCounter);
                                emit(std::move(dec));
                                ir::Inst tb;
                                tb.op = ir::Op::TruthBranch8;
                                tb.uses.push_back(loopCounter);
                                tb.targetBlock = bodyBlock;
                                tb.altBlock = exitBlock;
                                emit(std::move(tb));
                            }
                            function.blocks[(size_t)stepBlock]
                                .succ.push_back(bodyBlock);
                            function.blocks[(size_t)stepBlock]
                                .succ.push_back(exitBlock);
                            currentBlock = exitBlock;
                            if (outsideUses > 0) {
                                ir::Inst rest;
                                rest.op = ir::Op::Init8Const;
                                rest.defs.push_back(cit->second);
                                rest.imm = fixedCount;
                                emit(std::move(rest));
                            }
                            return true;
                        }
                    }
                }
                if (s->init && !lowerStmt(s->init)) return false;
                if (blockTerminated(currentBlock)) return true;
                int condBlock = s->cond ? newBlock() : -1;
                int bodyBlock = newBlock();
                int stepBlock = newBlock();
                int exitBlock = newBlock();
                if (s->cond) {
                    emitJump(condBlock);
                    currentBlock = condBlock;
                    if (!lowerCondition(s->cond, bodyBlock, exitBlock))
                        return false;
                } else {
                    emitJump(bodyBlock);
                }
                currentBlock = bodyBlock;
                breakBlocks.push_back(exitBlock);
                continueBlocks.push_back(stepBlock);
                bool ok = lowerStmt(s->body);
                breakBlocks.pop_back();
                continueBlocks.pop_back();
                if (!ok) return false;
                if (!blockTerminated(currentBlock)) emitJump(stepBlock);
                currentBlock = stepBlock;
                if (s->step && !lowerDiscard(s->step)) return false;
                emitJump(s->cond ? condBlock : bodyBlock);
                currentBlock = exitBlock;
                return true;
            }
            case StmtKind::Return: {
                if (retType->isVoid()) {
                    if (s->expr) return false;
                    ir::Inst in;
                    in.op = ir::Op::ReturnVoid;
                    emit(std::move(in));
                    return true;
                }
                if (!s->expr) return false;
                int value;
                if (!lowerExpr(s->expr, value)) return false;
                ir::Inst ret;
                ret.op = ir::Op::Return8;
                ret.uses.push_back(value);
                emit(std::move(ret));
                return true;
            }
            case StmtKind::Break:
                if (breakBlocks.empty()) return false;
                emitJump(breakBlocks.back());
                return true;
            case StmtKind::Continue:
                if (continueBlocks.empty()) return false;
                emitJump(continueBlocks.back());
                return true;
            default:
                return false;
        }
    };

    for (Stmt* st : stmts) {
        if (!lowerStmt(st)) return false;
        if (blockTerminated(currentBlock)) break;
    }
    if (!blockTerminated(currentBlock)) {
        if (!retType->isVoid()) return false;
        ir::Inst in;
        in.op = ir::Op::ReturnVoid;
        emit(std::move(in));
    }

    if (opts_.optimize)
        sinkSingleUseParamLoads(function, paramVregs);
    std::vector<ir::Reg> regs;
    if (!allocateIRWithSpills(function, regs)) return false;
    if (!emitIRFunction(function, regs)) return false;

    return true;
}

// General IR backend for 8/16-bit functions.  A function with only byte
// values is usually handled by tryEmitByteFunction first; this backend handles
// word-only and mixed-width functions, including pointers, aggregates,
// shifts, calls and void returns.  The graph allocator chooses A/B/C/D/E for
// byte vregs and BC/DE/HL/IX for word vregs, subject to per-instruction
// clobber constraints.
bool CodeGen::tryEmitWordFunction(TopDecl* td, Symbol* fn) {
    if (!td || !td->body || !fn ||
        !fn->sig || !fn->sig->ret) {
        return false;
    }
    Type* retType = fn->sig->ret;
    auto valueType = [](Type* t) {
        return t && ((t->isInt() && (t->size() == 1 || t->size() == 2)) ||
                     t->isPtr());
    };
    if (!retType->isVoid() && !valueType(retType)) {
        return false;
    }
    if (td->body->kind != StmtKind::Block) return false;
    auto scalarType = [](Type* t) {
        return t && t->isInt() && (t->size() == 1 || t->size() == 2);
    };
    auto pointerElemSize = [](Type* t) -> int {
        if (!t || !t->isPtr() || !t->base) return 0;
        return (int)t->base->size();
    };
    auto isMemoryLocal = [&](Symbol* sym) {
        if (!sym || sym->kind != SymKind::Local) return false;
        if (sym->isStatic) return true;
        if (!valueType(sym->type)) return true;
        return sym->addressTaken || sym->isVolatile;
    };
    for (Symbol* p : fn->params) {
        if (!p || !valueType(p->type)) {
            return false;
        }
    }
    if (returnParamOnly_) {
        ir::Function function;
        function.blocks.resize(1);
        ir::Inst in;
        in.op = retType->size() == 1 ? ir::Op::ReturnParamA
                                    : ir::Op::ReturnParamHL;
        function.blocks[0].insts.push_back(std::move(in));
        function.reserved = (1u << (int)ir::Reg::A) |
                            (1u << (int)ir::Reg::H) |
                            (1u << (int)ir::Reg::L) |
                            (1u << (int)ir::Reg::HL);
        std::vector<ir::Reg> regs;
        if (!allocateIRWithSpills(function, regs)) return false;
        if (!emitIRFunction(function, regs)) return false;
        return true;
    }

    ir::Function function;
    function.blocks.resize(1);
    int currentBlock = 0;
    std::vector<int> breakBlocks;
    std::vector<int> continueBlocks;
    std::vector<char> deadBlocks(1, 0);
    std::unordered_map<Symbol*, int> varVreg;
    std::unordered_map<Symbol*, int> funcSymbolCounts;
    {
        std::unordered_set<Symbol*> taken;
        std::vector<Symbol*> locals;
        std::unordered_set<Symbol*> seen;
        collectSymbolInfo(td->body, funcSymbolCounts, taken, locals, seen);
    }
    std::unordered_map<std::string, int> labelBlocks;
    std::unordered_set<std::string> seenLabels;
    struct IRSwitch {
        std::unordered_map<Stmt*, int> blocks;
        int endBlock = -1;
        int defaultBlock = -1;
    };
    std::vector<IRSwitch> switchStack;

    // An unreachable statement list normally skips dead code, but a goto
    // label or a case/default block inside that dead code may still be a
    // control-flow target.  Collect all goto targets up front and let the
    // statement-list loops descend into dead statements that contain an
    // active target.
    std::unordered_set<std::string> gotoLabels;
    std::function<void(Stmt*)> collectGotos;
    collectGotos = [&](Stmt* st) {
        if (!st) return;
        switch (st->kind) {
            case StmtKind::Goto:
                gotoLabels.insert(st->name);
                break;
            case StmtKind::Block:
                for (Stmt* c : st->stmts) collectGotos(c);
                break;
            case StmtKind::If:
                collectGotos(st->then);
                collectGotos(st->els);
                break;
            case StmtKind::While:
            case StmtKind::Do:
            case StmtKind::For:
            case StmtKind::Switch:
                collectGotos(st->body);
                break;
            default:
                break;
        }
    };
    collectGotos(td->body);
    std::function<bool(Stmt*)> containsFlowTarget;
    containsFlowTarget = [&](Stmt* st) -> bool {
        if (!st) return false;
        if (st->kind == StmtKind::Label &&
            gotoLabels.count(st->name) != 0) {
            return true;
        }
        if ((st->kind == StmtKind::Case ||
             st->kind == StmtKind::Default) &&
            !switchStack.empty() &&
            switchStack.back().blocks.count(st) != 0) {
            return true;
        }
        switch (st->kind) {
            case StmtKind::Block:
                for (Stmt* c : st->stmts)
                    if (containsFlowTarget(c)) return true;
                return false;
            case StmtKind::If:
                return containsFlowTarget(st->then) ||
                       containsFlowTarget(st->els);
            case StmtKind::While:
            case StmtKind::Do:
            case StmtKind::For:
            case StmtKind::Switch:
                return containsFlowTarget(st->body);
            default:
                return false;
        }
    };

    auto newVReg = [&](int width) {
        int id = (int)function.vregs.size();
        ir::VReg v;
        v.width = width;
        function.vregs.push_back(v);
        return id;
    };
    auto emit = [&](ir::Inst in) {
        function.blocks[(size_t)currentBlock].insts.push_back(std::move(in));
    };
    auto emitBinary = [&](ir::Op op, int dst, int left, int right) {
        ir::Inst in;
        in.op = op;
        in.defs.push_back(dst);
        in.uses.push_back(left);
        in.uses.push_back(right);
        emit(std::move(in));
    };
    auto emitUnary = [&](ir::Op op, int dst, int src) {
        ir::Inst in;
        in.op = op;
        in.defs.push_back(dst);
        in.uses.push_back(src);
        emit(std::move(in));
    };
    auto emitIncDec = [&](int value, bool inc, int width) {
        ir::Inst in;
        if (width == 1)
            in.op = inc ? ir::Op::Inc8 : ir::Op::Dec8;
        else
            in.op = inc ? ir::Op::Inc16 : ir::Op::Dec16;
        in.uses.push_back(value);
        in.defs.push_back(value);
        emit(std::move(in));
    };
    auto newBlock = [&]() {
        int b = (int)function.blocks.size();
        function.blocks.emplace_back();
        deadBlocks.push_back(0);
        return b;
    };
    auto markDead = [&](int block) {
        if (block >= 0 && block < (int)deadBlocks.size())
            deadBlocks[(size_t)block] = 1;
    };
    auto emitJump = [&](int target) {
        ir::Inst in;
        in.op = ir::Op::Jump;
        in.targetBlock = target;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(target);
    };
    auto emitCmpBranch16 = [&](int left, int right, ir::Cond cond, int t,
                               int f, bool signedCmp,
                               bool cmpConst = false,
                               int64_t constVal = 0) {
        ir::Inst in;
        in.op = ir::Op::CmpBranch16;
        in.uses.push_back(left);
        in.uses.push_back(right);
        in.cond = cond;
        in.targetBlock = t;
        in.altBlock = f;
        in.signedCmp = signedCmp;
        in.cmpConst = cmpConst;
        in.imm = constVal;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto emitSignBranch16 = [&](int value, bool negTrue, int t, int f) {
        ir::Inst in;
        in.op = ir::Op::SignBranch16;
        in.uses.push_back(value);
        in.targetBlock = negTrue ? t : f;
        in.altBlock = negTrue ? f : t;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto emitTruthBranch16 = [&](int value, int t, int f) {
        ir::Inst in;
        in.op = ir::Op::TruthBranch16;
        in.uses.push_back(value);
        in.targetBlock = t;
        in.altBlock = f;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto emitCmpBranch8 = [&](int left, int right, ir::Cond cond, int t,
                              int f, bool signedCmp) {
        ir::Inst in;
        in.op = ir::Op::CmpBranch8;
        in.uses.push_back(left);
        in.uses.push_back(right);
        in.cond = cond;
        in.targetBlock = t;
        in.altBlock = f;
        in.signedCmp = signedCmp;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto emitCmpBranch8Imm = [&](int value, int64_t imm, ir::Cond cond, int t,
                                 int f, bool signedCmp) {
        ir::Inst in;
        in.op = ir::Op::CmpBranch8Imm;
        in.uses.push_back(value);
        in.imm = imm;
        in.cond = cond;
        in.targetBlock = t;
        in.altBlock = f;
        in.signedCmp = signedCmp;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto emitTruthBranch8 = [&](int value, int t, int f) {
        ir::Inst in;
        in.op = ir::Op::TruthBranch8;
        in.uses.push_back(value);
        in.targetBlock = t;
        in.altBlock = f;
        emit(std::move(in));
        function.blocks[(size_t)currentBlock].succ.push_back(t);
        function.blocks[(size_t)currentBlock].succ.push_back(f);
    };
    auto blockTerminated = [&](int block) {
        if (block < 0 || block >= (int)function.blocks.size())
            return false;
        if (block < (int)deadBlocks.size() && deadBlocks[(size_t)block])
            return true;
        const auto& insts = function.blocks[(size_t)block].insts;
        if (insts.empty()) return false;
        ir::Op op = insts.back().op;
        return op == ir::Op::Jump || op == ir::Op::Djnz ||
               op == ir::Op::CmpBranch8 ||
               op == ir::Op::CmpBranch8Imm ||
               op == ir::Op::TruthBranch8 || op == ir::Op::Return8 ||
               op == ir::Op::Return8Imm || op == ir::Op::Return16Imm ||
               op == ir::Op::CmpBranch16 || op == ir::Op::TruthBranch16 ||
               op == ir::Op::SignBranch16 ||
               op == ir::Op::Return16 || op == ir::Op::ReturnVoid ||
               op == ir::Op::ReturnParamA ||
               op == ir::Op::ReturnParamHL;
    };
    auto newConst = [&](int64_t value, int width) {
        int v = newVReg(width);
        ir::Inst in;
        in.op = width == 1 ? ir::Op::Init8Const : ir::Op::Init16Const;
        in.defs.push_back(v);
        in.imm = width == 1 ? (value & 0xFF) : (value & 0xFFFF);
        emit(std::move(in));
        return v;
    };
    auto newAddress = [&](const std::string& label, int64_t offset) {
        int v = newVReg(2);
        ir::Inst in;
        in.op = ir::Op::Init16Operand;
        in.defs.push_back(v);
        std::string operand = label;
        if (offset > 0) operand += "+" + std::to_string((long long)offset);
        else if (offset < 0)
            operand += "-" + std::to_string((long long)-offset);
        in.operand = operand;
        emit(std::move(in));
        return v;
    };
    auto binaryForWidth = [](Tok op, int width, ir::Op& out) -> bool {
        if (width == 1) {
            switch (op) {
                case Tok::Plus: out = ir::Op::Add8; return true;
                case Tok::Minus: out = ir::Op::Sub8; return true;
                case Tok::Amp: out = ir::Op::And8; return true;
                case Tok::Pipe: out = ir::Op::Or8; return true;
                case Tok::Caret: out = ir::Op::Xor8; return true;
                default: return false;
            }
        }
        if (width == 2) {
            switch (op) {
                case Tok::Plus: out = ir::Op::Add16; return true;
                case Tok::Minus: out = ir::Op::Sub16; return true;
                case Tok::Amp: out = ir::Op::And16; return true;
                case Tok::Pipe: out = ir::Op::Or16; return true;
                case Tok::Caret: out = ir::Op::Xor16; return true;
                default: return false;
            }
        }
        return false;
    };
    auto compoundForWidth = [](Tok op, int width, ir::Op& out) -> bool {
        if (width == 1) {
            switch (op) {
                case Tok::PlusEq: out = ir::Op::Add8; return true;
                case Tok::MinusEq: out = ir::Op::Sub8; return true;
                case Tok::AmpEq: out = ir::Op::And8; return true;
                case Tok::PipeEq: out = ir::Op::Or8; return true;
                case Tok::CaretEq: out = ir::Op::Xor8; return true;
                default: return false;
            }
        }
        if (width == 2) {
            switch (op) {
                case Tok::PlusEq: out = ir::Op::Add16; return true;
                case Tok::MinusEq: out = ir::Op::Sub16; return true;
                case Tok::AmpEq: out = ir::Op::And16; return true;
                case Tok::PipeEq: out = ir::Op::Or16; return true;
                case Tok::CaretEq: out = ir::Op::Xor16; return true;
                default: return false;
            }
        }
        return false;
    };
    auto memoryType = [&](Symbol* sym) -> Type* {
        if (!sym || sym->label.empty() || !valueType(sym->type))
            return nullptr;
        if (sym->kind == SymKind::Global ||
            (sym->kind == SymKind::Local && isMemoryLocal(sym))) {
            return sym->type;
        }
        if (sym->kind == SymKind::Param &&
            (sym->addressTaken || sym->isVolatile)) {
            return sym->type;
        }
        return nullptr;
    };
    auto loadMemory = [&](Symbol* sym, Type* t) {
        int v = newVReg((int)t->size());
        ir::Inst in;
        in.op = t->size() == 1 ? ir::Op::Init8Operand
                               : ir::Op::Init16Operand;
        in.defs.push_back(v);
        in.operand = "(" + sym->label + ")";
        emit(std::move(in));
        return v;
    };
    auto storeMemory = [&](Symbol* sym, int value, Type* t) {
        ir::Inst in;
        in.op = t->size() == 1 ? ir::Op::Store8Operand
                               : ir::Op::Store16Operand;
        in.uses.push_back(value);
        in.operand = "(" + sym->label + ")";
        emit(std::move(in));
    };
    auto lvalueScalar = [&](Expr* e, int& localVReg, Symbol*& memorySym,
                            Type*& type) {
        localVReg = -1;
        memorySym = nullptr;
        type = nullptr;
        if (!e || e->kind != ExprKind::Ident || !e->sym) return false;
        auto it = varVreg.find(e->sym);
        if (it != varVreg.end()) {
            localVReg = it->second;
            type = e->sym->type;
            return valueType(type);
        }
        type = memoryType(e->sym);
        if (!type) return false;
        memorySym = e->sym;
        return true;
    };
    auto convertTo = [&](int value, Type* from, int targetWidth,
                         int& out) -> bool {
        if (!from || !valueType(from)) {
            return false;
        }
        int fromWidth = (int)from->size();
        if (fromWidth == targetWidth) {
            out = value;
            return true;
        }
        if (fromWidth == 1 && targetWidth == 2) {
            int v = newVReg(2);
            emitUnary(from->isSigned ? ir::Op::SignExtend8
                                     : ir::Op::ZeroExtend8,
                      v, value);
            out = v;
            return true;
        }
        if (fromWidth == 2 && targetWidth == 1) {
            int v = newVReg(1);
            emitUnary(ir::Op::Truncate16To8, v, value);
            out = v;
            return true;
        }
        return false;
    };
    auto valueTypeOf = [&](Expr* e) -> Type* {
        if (!e) return nullptr;
        if (e->isArrayDecayed && e->type) return e->type;
        if (e->isAddrConst && e->type) {
            if (e->type->isPtr()) return e->type;
            if (e->type->isInt() && e->type->size() == 2) return e->type;
        }
        return naturalType(e);
    };
    auto emitValueInc = [&](int v, bool inc, Type* t) -> bool {
        if (t && t->isPtr()) {
            int es = pointerElemSize(t);
            if (es < 1) es = 1;
            if (es == 1) {
                emitIncDec(v, inc, 2);
                return true;
            }
            int step = newConst(es, 2);
            emitBinary(inc ? ir::Op::Add16 : ir::Op::Sub16, v, v, step);
            return true;
        }
        if (!scalarType(t)) return false;
        emitIncDec(v, inc, (int)t->size());
        return true;
    };
    auto emitMulDiv = [&](Tok tok, int left, int right, Type* type,
                          int& out) -> bool {
        if (!type || !type->isInt() ||
            (type->size() != 1 && type->size() != 2)) {
            return false;
        }
        ir::Op op;
        if (type->size() == 1) {
            switch (tok) {
                case Tok::Star: op = ir::Op::Mul8; break;
                case Tok::Slash:
                    op = type->isSigned ? ir::Op::DivS8 : ir::Op::DivU8;
                    break;
                case Tok::Percent:
                    op = type->isSigned ? ir::Op::ModS8 : ir::Op::ModU8;
                    break;
                default: return false;
            }
        } else {
            switch (tok) {
                case Tok::Star: op = ir::Op::Mul16; break;
                case Tok::Slash:
                    op = type->isSigned ? ir::Op::DivS16 : ir::Op::DivU16;
                    break;
                case Tok::Percent:
                    op = type->isSigned ? ir::Op::ModS16 : ir::Op::ModU16;
                    break;
                default: return false;
            }
        }
        int v = newVReg((int)type->size());
        emitBinary(op, v, left, right);
        out = v;
        return true;
    };

    std::vector<int> paramVregs;
    for (size_t i = 0; i < fn->params.size(); ++i) {
        Symbol* p = fn->params[i];
        bool usedParam = p->used || p->addressTaken || p->isVolatile;
        if (!usedParam) continue;
        int width = (int)p->type->size();
        bool memoryParam = p->addressTaken || p->isVolatile;
        if (memoryParam) {
            if (p->label.empty()) return false;
            if (i == 0) {
                int v = newVReg(width);
                ir::Inst in;
                in.defs.push_back(v);
                in.op = width == 1 ? ir::Op::Init8FromParamA
                                   : ir::Op::Init16FromHL;
                emit(std::move(in));
                storeMemory(p, v, p->type);
            }
            continue;
        }
        int v = newVReg(width);
        varVreg[p] = v;
        paramVregs.push_back(v);
        function.vregs[(size_t)v].parameter = true;
        ir::Inst in;
        in.defs.push_back(v);
        if (width == 1) {
            if (i == 0) {
                in.op = ir::Op::Init8FromParamA;
            } else {
                if (p->label.empty()) return false;
                in.op = ir::Op::Init8Operand;
                in.operand = "(" + p->label + ")";
            }
        } else {
            if (i == 0) {
                in.op = ir::Op::Init16FromHL;
            } else {
                if (p->label.empty()) return false;
                in.op = ir::Op::Init16Operand;
                in.operand = "(" + p->label + ")";
            }
        }
        emit(std::move(in));
    }

    std::function<bool(Expr*, int&)> lowerExpr;
    std::function<bool(Expr*, int&, Type*&)> lowerIndexAddress;
    std::function<bool(Expr*, int&, Type*&)> lowerMemberAddress;
    struct LValue {
        int local = -1;
        Symbol* memory = nullptr;
        int addr = -1;
        Type* type = nullptr;
    };
    std::function<bool(Expr*, LValue&)> lowerLValue;
    std::function<int(const LValue&)> loadLValue;
    std::function<void(const LValue&, int)> storeLValue;
    std::function<bool(Expr*, int&, Type*&)> lowerObjectAddress;
    std::function<bool(Expr*, Type*, int, int&)> lowerScaledIndex;
    std::function<bool(int, Expr*, Type*, bool, int&)> lowerShift;
    std::function<bool(Expr*, int&)> lowerBoolValue;
    std::function<bool(Expr*)> lowerDiscard;
    std::function<bool(Expr*, int, int)> lowerCondition;
    std::function<bool(Expr*, bool, int&)> lowerCall;
    std::function<bool(Stmt*)> lowerStmt;

    lowerExpr = [&](Expr* e, int& out) -> bool {
        if (!e) return false;
        if (e->isAddrConst && !e->constLabel.empty()) {
            Type* vt = valueTypeOf(e);
            if (!vt || vt->size() != 2) return false;
            out = newAddress(e->constLabel, e->constVal);
            return true;
        }
        if (e->isArrayDecayed) {
            int addr = -1;
            Type* objectType = nullptr;
            if (!lowerObjectAddress(e, addr, objectType)) return false;
            if (!objectType || !objectType->isArray()) return false;
            out = addr;
            return true;
        }
        if (e->kind == ExprKind::Assign && e->op == Tok::Assign &&
            e->a && e->b) {
            Type* at = naturalType(e->a);
            Type* bt = naturalType(e->b);
            if (at && bt && !valueType(at) && at->size() > 0 &&
                at->size() == bt->size()) {
                int dstAddr = -1;
                int srcAddr = -1;
                Type* dstType = nullptr;
                Type* srcType = nullptr;
                if (!lowerObjectAddress(e->a, dstAddr, dstType) ||
                    !lowerObjectAddress(e->b, srcAddr, srcType) ||
                    !dstType || !srcType ||
                    dstType->size() != srcType->size()) {
                    return false;
                }
                ir::Inst cp;
                cp.op = ir::Op::CopyBlockAddr;
                cp.uses.push_back(dstAddr);
                cp.uses.push_back(srcAddr);
                cp.imm = (int64_t)dstType->size();
                emit(std::move(cp));
                out = dstAddr;
                return true;
            }
        }
        Type* et = valueTypeOf(e);
        if (!valueType(et)) return false;
        int width = (int)et->size();
        if (e->isConst && !e->isAddrConst) {
            out = newConst(e->constVal, width);
            return true;
        }
        switch (e->kind) {
            case ExprKind::Ident: {
                int local = -1;
                Symbol* memory = nullptr;
                Type* ltype = nullptr;
                if (!lvalueScalar(e, local, memory, ltype)) return false;
                if (local >= 0) {
                    out = local;
                } else {
                    out = loadMemory(memory, ltype);
                }
                return true;
            }
            case ExprKind::Index: {
                int addr;
                Type* elem = nullptr;
                if (!lowerIndexAddress(e, addr, elem)) return false;
                int v = newVReg((int)elem->size());
                ir::Inst in;
                in.op = elem->size() == 1 ? ir::Op::Load8Ptr
                                          : ir::Op::Load16Ptr;
                in.defs.push_back(v);
                in.uses.push_back(addr);
                emit(std::move(in));
                out = v;
                return true;
            }
            case ExprKind::Member: {
                int addr;
                Type* ft = nullptr;
                if (!lowerMemberAddress(e, addr, ft)) return false;
                if (!valueType(ft)) return false;
                int v = newVReg((int)ft->size());
                ir::Inst in;
                in.op = ft->size() == 1 ? ir::Op::Load8Ptr
                                        : ir::Op::Load16Ptr;
                in.defs.push_back(v);
                in.uses.push_back(addr);
                emit(std::move(in));
                out = v;
                return true;
            }
            case ExprKind::Cast: {
                if (!e->a) return false;
                // For an explicit cast, naturalType(e) is the cast target.
                // e->type may have been overwritten by an enclosing implicit
                // conversion (e.g. "(u16)(u8)v"); the inner cast still has
                // to be performed at its own target type first.
                Type* target = et;
                if (!target || !valueType(target)) {
                    return false;
                }
                int src;
                if (!lowerExpr(e->a, src)) return false;
                return convertTo(src, valueTypeOf(e->a),
                                 (int)target->size(), out);
            }
            case ExprKind::Unary: {
                if (!e->a) return false;
                switch (e->op) {
                    case Tok::Plus:
                        return lowerExpr(e->a, out);
                    case Tok::Star: {
                        Type* pt = valueTypeOf(e->a);
                        if (!pt || !pt->isPtr() || !pt->base ||
                            !valueType(pt->base)) {
                            return false;
                        }
                        int ptr;
                        if (!lowerExpr(e->a, ptr)) return false;
                        int width = (int)pt->base->size();
                        int v = newVReg(width);
                        ir::Inst in;
                        in.op = width == 1 ? ir::Op::Load8Ptr
                                           : ir::Op::Load16Ptr;
                        in.defs.push_back(v);
                        in.uses.push_back(ptr);
                        emit(std::move(in));
                        out = v;
                        return true;
                    }
                    case Tok::Amp: {
                        int addr = -1;
                        Type* objType = nullptr;
                        if (!lowerObjectAddress(e->a, addr, objType))
                            return false;
                        out = addr;
                        return true;
                    }
                    case Tok::Minus:
                    case Tok::Tilde: {
                        if (!scalarType(et)) return false;
                        int src;
                        if (!lowerExpr(e->a, src)) return false;
                        int converted;
                        if (!convertTo(src, valueTypeOf(e->a), width,
                                       converted)) {
                            return false;
                        }
                        int v = newVReg(width);
                        ir::Op op = e->op == Tok::Minus
                                        ? (width == 1 ? ir::Op::Neg8
                                                      : ir::Op::Neg16)
                                        : (width == 1 ? ir::Op::Not8
                                                      : ir::Op::Not16);
                        emitUnary(op, v, converted);
                        out = v;
                        return true;
                    }
                    case Tok::Bang:
                        return lowerBoolValue(e, out);
                    case Tok::PlusPlus:
                    case Tok::MinusMinus: {
                        LValue lv;
                        if (!lowerLValue(e->a, lv)) return false;
                        bool inc = e->op == Tok::PlusPlus;
                        int v = loadLValue(lv);
                        if (!emitValueInc(v, inc, lv.type)) return false;
                        storeLValue(lv, v);
                        out = v;
                        return true;
                    }                    default:
                        return false;
                }
            }
            case ExprKind::PostInc:
            case ExprKind::PostDec: {
                LValue lv;
                if (!lowerLValue(e->a, lv)) return false;
                int lwidth = (int)lv.type->size();
                bool inc = e->kind == ExprKind::PostInc;
                if (lv.local >= 0) {
                    int old = newVReg(lwidth);
                    ir::Inst mv;
                    mv.op = lwidth == 1 ? ir::Op::Move8 : ir::Op::Move16;
                    mv.defs.push_back(old);
                    mv.uses.push_back(lv.local);
                    emit(std::move(mv));
                    if (!emitValueInc(lv.local, inc, lv.type)) return false;
                    out = old;
                } else {
                    int old = loadLValue(lv);
                    int changed = newVReg(lwidth);
                    ir::Inst mv;
                    mv.op = lwidth == 1 ? ir::Op::Move8
                                        : ir::Op::Move16;
                    mv.defs.push_back(changed);
                    mv.uses.push_back(old);
                    emit(std::move(mv));
                    if (!emitValueInc(changed, inc, lv.type)) return false;
                    storeLValue(lv, changed);
                    out = old;
                }
                return true;
            }
            case ExprKind::Binary: {
                if (e->op == Tok::Eq || e->op == Tok::Ne ||
                    e->op == Tok::Lt || e->op == Tok::Le ||
                    e->op == Tok::Gt || e->op == Tok::Ge ||
                    e->op == Tok::AmpAmp || e->op == Tok::PipePipe) {
                    return lowerBoolValue(e, out);
                }
                Type* lt = valueTypeOf(e->a);
                Type* rt = valueTypeOf(e->b);
                bool lp = lt && lt->isPtr();
                bool rp = rt && rt->isPtr();
                if (lp || rp) {
                    if (e->op == Tok::Plus) {
                        if (lp && rp) return false;
                        Expr* ptrExpr = lp ? e->a : e->b;
                        Expr* idxExpr = lp ? e->b : e->a;
                        Type* ptrType = lp ? lt : rt;
                        Type* idxType = lp ? rt : lt;
                        int es = pointerElemSize(ptrType);
                        if (es <= 0) return false;
                        if (!idxType || !idxType->isInt() ||
                            (idxType->size() != 1 && idxType->size() != 2))
                            return false;
                        int pv, iv;
                        if (lp) {
                            if (!lowerExpr(ptrExpr, pv)) return false;
                            if (!lowerScaledIndex(idxExpr, idxType, es, iv))
                                return false;
                        } else {
                            if (!lowerScaledIndex(idxExpr, idxType, es, iv))
                                return false;
                            if (!lowerExpr(ptrExpr, pv)) return false;
                        }
                        int v = newVReg(2);
                        emitBinary(ir::Op::Add16, v, pv, iv);
                        out = v;
                        return true;
                    }
                    if (e->op == Tok::Minus && lp && !rp) {
                        int es = pointerElemSize(lt);
                        if (es <= 0) return false;
                        if (!rt || !rt->isInt() ||
                            (rt->size() != 1 && rt->size() != 2))
                            return false;
                        int pv, iv;
                        if (!lowerExpr(e->a, pv)) return false;
                        if (!lowerScaledIndex(e->b, rt, es, iv))
                            return false;
                        int v = newVReg(2);
                        emitBinary(ir::Op::Sub16, v, pv, iv);
                        out = v;
                        return true;
                    }
                    if (e->op == Tok::Minus && lp && rp) {
                        int lv0, rv0;
                        if (!lowerExpr(e->a, lv0) ||
                            !lowerExpr(e->b, rv0)) {
                            return false;
                        }
                        int l2, r2;
                        if (!convertTo(lv0, lt, 2, l2) ||
                            !convertTo(rv0, rt, 2, r2)) {
                            return false;
                        }
                        int diff = newVReg(2);
                        emitBinary(ir::Op::Sub16, diff, l2, r2);
                        int es = pointerElemSize(lt);
                        if (es < 1) es = 1;
                        if (es > 1) {
                            int ec = newConst(es, 2);
                            int res = newVReg(2);
                            emitBinary(ir::Op::DivU16, res, diff, ec);
                            diff = res;
                        }
                        out = diff;
                        return true;
                    }
                    return false;
                }
                if (e->op == Tok::Shl || e->op == Tok::Shr) {
                    if (!lt || !lt->isInt() ||
                        (lt->size() != 1 && lt->size() != 2)) {
                        return false;
                    }
                    int left;
                    if (!lowerExpr(e->a, left)) return false;
                    int converted;
                    if (!convertTo(left, lt, (int)lt->size(), converted))
                        return false;
                    int result;
                    if (!lowerShift(converted, e->b, lt,
                                    e->op == Tok::Shr, result))
                        return false;
                    out = result;
                    return true;
                }
                if (e->op == Tok::Star || e->op == Tok::Slash ||
                    e->op == Tok::Percent) {
                    if (!et || !et->isInt() ||
                        (et->size() != 1 && et->size() != 2)) {
                        return false;
                    }
                    int left, right;
                    if (!lowerExpr(e->a, left) ||
                        !lowerExpr(e->b, right)) {
                        return false;
                    }
                    int l2, r2;
                    if (!convertTo(left, valueTypeOf(e->a), width, l2) ||
                        !convertTo(right, valueTypeOf(e->b), width, r2)) {
                        return false;
                    }
                    int result;
                    if (!emitMulDiv(e->op, l2, r2, et, result))
                        return false;
                    out = result;
                    return true;
                }
                ir::Op op;
                if (!binaryForWidth(e->op, width, op)) return false;
                if (e->op == Tok::Minus && isZeroConstantExpr(e->a)) {
                    int right;
                    if (!lowerExpr(e->b, right)) return false;
                    int r2;
                    if (!convertTo(right, valueTypeOf(e->b), width, r2))
                        return false;
                    int v = newVReg(width);
                    emitUnary(width == 1 ? ir::Op::Neg8 : ir::Op::Neg16, v, r2);
                    out = v;
                    return true;
                }
                int left, right;
                if (!lowerExpr(e->a, left) ||
                    !lowerExpr(e->b, right)) {
                    return false;
                }
                int l2, r2;
                if (!convertTo(left, valueTypeOf(e->a), width, l2) ||
                    !convertTo(right, valueTypeOf(e->b), width, r2)) {
                    return false;
                }
                int v = newVReg(width);
                emitBinary(op, v, l2, r2);
                out = v;
                return true;
            }
            case ExprKind::Assign: {
                LValue lv;
                if (!lowerLValue(e->a, lv)) return false;
                if (!lv.type || !valueType(lv.type)) return false;
                int lwidth = (int)lv.type->size();
                if (lv.type->isPtr() &&
                    (e->op == Tok::PlusEq ||
                     e->op == Tok::MinusEq)) {
                    Type* rt = valueTypeOf(e->b);
                    if (!rt || !rt->isInt() ||
                        (rt->size() != 1 && rt->size() != 2)) {
                        return false;
                    }
                    int es = pointerElemSize(lv.type);
                    if (es < 1) es = 1;
                    int old;
                    if (lv.local >= 0 && exprHasSideEffect(e->b)) {
                        old = newVReg(2);
                        ir::Inst mv;
                        mv.op = ir::Op::Move16;
                        mv.defs.push_back(old);
                        mv.uses.push_back(lv.local);
                        emit(std::move(mv));
                    } else {
                        old = loadLValue(lv);
                    }
                    int scaled;
                    if (!lowerScaledIndex(e->b, rt, es, scaled))
                        return false;
                    int result = newVReg(2);
                    emitBinary(e->op == Tok::PlusEq
                                   ? ir::Op::Add16
                                   : ir::Op::Sub16,
                               result, old, scaled);
                    storeLValue(lv, result);
                    out = result;
                    return true;
                }
                if (lv.type->isPtr() && e->op != Tok::Assign) return false;
                if (e->op == Tok::Assign) {
                    Expr* negExpr = unwrapCast(e->b);
                    bool negSelf = false;
                    if (negExpr && e->a &&
                        e->a->kind == ExprKind::Ident && e->a->sym) {
                        if (negExpr->kind == ExprKind::Unary &&
                            negExpr->op == Tok::Minus) {
                            Expr* opnd = negExpr->a;
                            negSelf = opnd &&
                                      opnd->kind == ExprKind::Ident &&
                                      opnd->sym == e->a->sym;
                        } else if (negExpr->kind == ExprKind::Binary &&
                                   negExpr->op == Tok::Minus &&
                                   isZeroConstantExpr(negExpr->a)) {
                            Expr* opnd = negExpr->b;
                            negSelf = opnd &&
                                      opnd->kind == ExprKind::Ident &&
                                      opnd->sym == e->a->sym;
                        }
                    }
                    if (negSelf && lv.local >= 0 && lv.type &&
                        lv.type->isInt() &&
                        (lwidth == 1 || lwidth == 2)) {
                        ir::Inst in;
                        in.op = lwidth == 1 ? ir::Op::Neg8 : ir::Op::Neg16;
                        in.uses.push_back(lv.local);
                        in.defs.push_back(lv.local);
                        emit(std::move(in));
                        out = lv.local;
                        return true;
                    }
                    if (opts_.optimize && lv.local >= 0 && e->a &&
                        e->a->kind == ExprKind::Ident && e->b &&
                        e->b->kind == ExprKind::Binary &&
                        (e->b->op == Tok::Plus ||
                         e->b->op == Tok::Minus)) {
                        Expr* ba = e->b->a;
                        Expr* bb = e->b->b;
                        Expr* other = nullptr;
                        bool minus = e->b->op == Tok::Minus;
                        if (bb && bb->isConst && !bb->isAddrConst &&
                            bb->constVal == 1) {
                            other = ba;
                        } else if (!minus && ba && ba->isConst &&
                                   !ba->isAddrConst &&
                                   ba->constVal == 1) {
                            other = bb;
                        }
                        bool canInc = false;
                        if (lv.type && scalarType(lv.type)) {
                            canInc = true;
                        } else if (lv.type && lv.type->isPtr()) {
                            int es = pointerElemSize(lv.type);
                            canInc = (es == 1 || es == 2);
                        }
                        if (other && other->kind == ExprKind::Ident &&
                            other->sym && other->sym == e->a->sym &&
                            canInc) {
                            if (!emitValueInc(lv.local, !minus,
                                              lv.type)) {
                                return false;
                            }
                            out = lv.local;
                            return true;
                        }
                    }
                    int rhs;
                    if (!lowerExpr(e->b, rhs)) return false;
                    int converted;
                    if (!convertTo(rhs, valueTypeOf(e->b), lwidth,
                                   converted)) {
                        return false;
                    }
                    storeLValue(lv, converted);
                    out = converted;
                    return true;
                }
                if (e->op == Tok::ShlEq || e->op == Tok::ShrEq) {
                    if (!lv.type->isInt() ||
                        (lwidth != 1 && lwidth != 2)) {
                        return false;
                    }
                    int old;
                    if (lv.local >= 0 && exprHasSideEffect(e->b)) {
                        old = newVReg(lwidth);
                        ir::Inst mv;
                        mv.op = lwidth == 1 ? ir::Op::Move8
                                            : ir::Op::Move16;
                        mv.defs.push_back(old);
                        mv.uses.push_back(lv.local);
                        emit(std::move(mv));
                    } else {
                        old = loadLValue(lv);
                    }
                    int shifted;
                    if (!lowerShift(old, e->b, lv.type,
                                    e->op == Tok::ShrEq, shifted)) {
                        return false;
                    }
                    storeLValue(lv, shifted);
                    out = shifted;
                    return true;
                }
                if (e->op == Tok::StarEq || e->op == Tok::SlashEq ||
                    e->op == Tok::PercentEq) {
                    if (!lv.type->isInt() ||
                        (lwidth != 1 && lwidth != 2)) {
                        return false;
                    }
                    int old;
                    if (lv.local >= 0 && exprHasSideEffect(e->b)) {
                        old = newVReg(lwidth);
                        ir::Inst mv;
                        mv.op = lwidth == 1 ? ir::Op::Move8
                                            : ir::Op::Move16;
                        mv.defs.push_back(old);
                        mv.uses.push_back(lv.local);
                        emit(std::move(mv));
                    } else {
                        old = loadLValue(lv);
                    }
                    int rhs;
                    if (!lowerExpr(e->b, rhs)) return false;
                    int converted;
                    if (!convertTo(rhs, valueTypeOf(e->b), lwidth,
                                   converted)) {
                        return false;
                    }
                    int result;
                    if (!emitMulDiv(baseOp(e->op), old, converted,
                                    lv.type, result)) {
                        return false;
                    }
                    storeLValue(lv, result);
                    out = result;
                    return true;
                }
                ir::Op op;
                if (!compoundForWidth(e->op, lwidth, op)) return false;
                int old;
                if (lv.local >= 0 && exprHasSideEffect(e->b)) {
                    old = newVReg(lwidth);
                    ir::Inst mv;
                    mv.op = lwidth == 1 ? ir::Op::Move8
                                        : ir::Op::Move16;
                    mv.defs.push_back(old);
                    mv.uses.push_back(lv.local);
                    emit(std::move(mv));
                } else {
                    old = loadLValue(lv);
                }
                int rhs;
                if (!lowerExpr(e->b, rhs)) return false;
                int converted;
                if (!convertTo(rhs, valueTypeOf(e->b), lwidth,
                               converted)) {
                    return false;
                }
                int result = newVReg(lwidth);
                emitBinary(op, result, old, converted);
                storeLValue(lv, result);
                out = result;
                return true;
            }            case ExprKind::Cond: {
                int result = newVReg(width);
                int trueBlock = newBlock();
                int falseBlock = newBlock();
                int endBlock = newBlock();
                if (!lowerCondition(e->a, trueBlock, falseBlock))
                    return false;
                currentBlock = trueBlock;
                int trueValue;
                if (!lowerExpr(e->b, trueValue)) return false;
                int trueConverted;
                if (!convertTo(trueValue, valueTypeOf(e->b), width,
                               trueConverted)) {
                    return false;
                }
                {
                    ir::Inst mv;
                    mv.op = width == 1 ? ir::Op::Move8 : ir::Op::Move16;
                    mv.defs.push_back(result);
                    mv.uses.push_back(trueConverted);
                    emit(std::move(mv));
                }
                emitJump(endBlock);
                currentBlock = falseBlock;
                int falseValue;
                if (!lowerExpr(e->c, falseValue)) return false;
                int falseConverted;
                if (!convertTo(falseValue, valueTypeOf(e->c), width,
                               falseConverted)) {
                    return false;
                }
                {
                    ir::Inst mv;
                    mv.op = width == 1 ? ir::Op::Move8 : ir::Op::Move16;
                    mv.defs.push_back(result);
                    mv.uses.push_back(falseConverted);
                    emit(std::move(mv));
                }
                emitJump(endBlock);
                currentBlock = endBlock;
                out = result;
                return true;
            }
            case ExprKind::Call:
                return lowerCall(e, true, out);
            default:
                return false;
        }
    };

    lowerScaledIndex = [&](Expr* idxExpr, Type* idxType, int scale,
                           int& out) -> bool {
        if (!idxExpr || !idxType || !idxType->isInt() ||
            (idxType->size() != 1 && idxType->size() != 2)) {
            return false;
        }
        if (idxExpr->isConst && !idxExpr->isAddrConst) {
            out = newConst(idxExpr->constVal * scale, 2);
            return true;
        }
        int v;
        if (!lowerExpr(idxExpr, v)) return false;
        int v16;
        if (!convertTo(v, idxType, 2, v16)) return false;
        if (scale == 1) {
            out = v16;
            return true;
        }
        if (scale == 2) {
            int scaled = newVReg(2);
            emitBinary(ir::Op::Add16, scaled, v16, v16);
            out = scaled;
            return true;
        }
        if (scale <= 0) return false;
        int sc = newConst(scale, 2);
        int scaled = newVReg(2);
        emitBinary(ir::Op::Mul16, scaled, v16, sc);
        out = scaled;
        return true;
    };

    lowerShift = [&](int value, Expr* countExpr, Type* type, bool right,
                     int& out) -> bool {
        if (!type || !type->isInt() ||
            (type->size() != 1 && type->size() != 2) || !countExpr) {
            return false;
        }
        Type* ct = valueTypeOf(countExpr);
        if (!ct || !ct->isInt() ||
            (ct->size() != 1 && ct->size() != 2)) {
            return false;
        }
        ir::Op op;
        if (type->size() == 1) {
            if (!right) op = ir::Op::Shl8;
            else op = type->isSigned ? ir::Op::Sar8 : ir::Op::Shr8;
        } else {
            if (!right) op = ir::Op::Shl16;
            else op = type->isSigned ? ir::Op::Sar16 : ir::Op::Shr16;
        }
        int result = newVReg((int)type->size());
        ir::Inst in;
        in.op = op;
        in.defs.push_back(result);
        in.uses.push_back(value);
        if (countExpr->isConst && !countExpr->isAddrConst) {
            in.imm = countExpr->constVal;
        } else {
            int raw;
            if (!lowerExpr(countExpr, raw)) return false;
            int count;
            if (ct->size() == 2) {
                count = newVReg(1);
                ir::Inst tr;
                tr.op = ir::Op::Truncate16To8;
                tr.defs.push_back(count);
                tr.uses.push_back(raw);
                emit(std::move(tr));
            } else {
                count = raw;
            }
            in.uses.push_back(count);
        }
        emit(std::move(in));
        out = result;
        return true;
    };

    std::function<bool(Expr*, std::string&, int64_t&, Type*&)>
        staticAddress;
    staticAddress = [&](Expr* e, std::string& label, int64_t& offset,
                        Type*& type) -> bool {
        label.clear();
        offset = 0;
        type = nullptr;
        if (!e) return false;
        if (e->isAddrConst && !e->constLabel.empty()) {
            label = e->constLabel;
            offset = e->constVal;
            type = e->type ? e->type : naturalType(e);
            return type != nullptr;
        }
        switch (e->kind) {
            case ExprKind::Ident: {
                Symbol* sym = e->sym;
                if (!sym || sym->label.empty() || !sym->type)
                    return false;
                if (sym->kind == SymKind::Func ||
                    sym->kind == SymKind::Global) {
                    label = sym->label;
                    type = sym->type;
                    return true;
                }
                if (sym->kind == SymKind::Local ||
                    sym->kind == SymKind::Param) {
                    if (!sym->object) return false;
                    label = sym->label;
                    type = sym->type;
                    return true;
                }
                return false;
            }
            case ExprKind::Unary: {
                if (e->op != Tok::Star || !e->a) return false;
                if (!e->a->isAddrConst || e->a->constLabel.empty())
                    return false;
                Type* pt = e->a->type ? e->a->type
                                      : valueTypeOf(e->a);
                if (!pt || !pt->isPtr() || !pt->base) return false;
                label = e->a->constLabel;
                offset = e->a->constVal;
                type = pt->base;
                return true;
            }
            case ExprKind::Member: {
                if (!e->field || !e->field->type) return false;
                Type* bt = e->a
                               ? (e->a->type ? e->a->type
                                             : valueTypeOf(e->a))
                               : nullptr;
                bool arrow = e->op == Tok::Arrow ||
                             (bt && bt->isPtr());
                std::string baseLabel;
                int64_t baseOffset = 0;
                if (arrow) {
                    if (!e->a || !e->a->isAddrConst ||
                        e->a->constLabel.empty()) {
                        return false;
                    }
                    baseLabel = e->a->constLabel;
                    baseOffset = e->a->constVal;
                } else {
                    Type* baseType = nullptr;
                    if (!staticAddress(e->a, baseLabel, baseOffset,
                                       baseType)) {
                        return false;
                    }
                    if (!baseType || !baseType->isStruct())
                        return false;
                }
                label = baseLabel;
                offset = baseOffset + (int64_t)e->field->offset;
                type = e->field->type;
                return true;
            }
            case ExprKind::Index: {
                if (!e->a || !e->b) return false;
                Type* bt = e->a->type ? e->a->type
                                      : valueTypeOf(e->a);
                Type* elem = nullptr;
                std::string baseLabel;
                int64_t baseOffset = 0;
                if (bt && bt->isArray()) {
                    Type* baseType = nullptr;
                    if (!staticAddress(e->a, baseLabel, baseOffset,
                                       baseType)) {
                        return false;
                    }
                    if (!baseType || !baseType->isArray()) return false;
                    elem = baseType->base;
                } else if (bt && bt->isPtr()) {
                    elem = bt->base;
                    if (!e->a->isAddrConst ||
                        e->a->constLabel.empty()) {
                        return false;
                    }
                    baseLabel = e->a->constLabel;
                    baseOffset = e->a->constVal;
                } else {
                    return false;
                }
                if (!elem || elem->size() <= 0) return false;
                if (!e->b->isConst || e->b->isAddrConst) return false;
                label = baseLabel;
                offset = baseOffset +
                         e->b->constVal * (int64_t)elem->size();
                type = elem;
                return true;
            }
            default:
                return false;
        }
    };

    lowerObjectAddress = [&](Expr* e, int& outAddr, Type*& outType) -> bool {
        if (!e) return false;
        if (opts_.optimize) {
            std::string label;
            int64_t offset = 0;
            Type* type = nullptr;
            if (staticAddress(e, label, offset, type)) {
                outAddr = newAddress(label, offset);
                outType = type;
                return true;
            }
        }
        if (e->isAddrConst && !e->constLabel.empty()) {
            Type* t = e->type ? e->type : naturalType(e);
            if (!t) return false;
            outAddr = newAddress(e->constLabel, e->constVal);
            outType = t;
            return true;
        }
        switch (e->kind) {
            case ExprKind::Ident: {
                Symbol* sym = e->sym;
                if (!sym || sym->label.empty()) return false;
                if (sym->kind == SymKind::Func) {
                    outAddr = newAddress(sym->label, 0);
                    outType = sym->type;
                    return true;
                }
                if (sym->kind == SymKind::Global) {
                    outAddr = newAddress(sym->label, 0);
                    outType = sym->type;
                    return true;
                }
                if (sym->kind == SymKind::Local ||
                    sym->kind == SymKind::Param) {
                    if (!sym->object) return false;
                    outAddr = newAddress(sym->label, 0);
                    outType = sym->type;
                    return true;
                }
                return false;
            }
            case ExprKind::Unary: {
                if (e->op != Tok::Star || !e->a) return false;
                Type* pt = valueTypeOf(e->a);
                if (!pt || !pt->isPtr() || !pt->base) return false;
                int addr = -1;
                if (!lowerExpr(e->a, addr)) return false;
                outAddr = addr;
                outType = pt->base;
                return true;
            }
            case ExprKind::Member: {
                if (!e->field || !e->field->type) return false;
                Type* fieldType = e->field->type;
                int baseAddr = -1;
                Type* bt = e->a
                               ? (e->a->type ? e->a->type
                                             : valueTypeOf(e->a))
                               : nullptr;
                bool arrow = e->op == Tok::Arrow ||
                             (bt && bt->isPtr());
                if (arrow) {
                    if (!lowerExpr(e->a, baseAddr)) return false;
                } else {
                    Type* baseType = nullptr;
                    if (!lowerObjectAddress(e->a, baseAddr, baseType))
                        return false;
                    if (!baseType || !baseType->isStruct())
                        return false;
                }
                if (e->field->offset) {
                    int off = newConst((int64_t)e->field->offset, 2);
                    int addr = newVReg(2);
                    emitBinary(ir::Op::Add16, addr, baseAddr, off);
                    baseAddr = addr;
                }
                outAddr = baseAddr;
                outType = fieldType;
                return true;
            }
            case ExprKind::Index: {
                Expr* baseExpr = e->a;
                if (!baseExpr || !e->b) return false;
                Type* bt = baseExpr->type ? baseExpr->type
                                          : valueTypeOf(baseExpr);
                Type* elem = nullptr;
                int base = -1;
                if (bt && bt->isArray()) {
                    elem = bt->base;
                    Type* arrayType = nullptr;
                    if (!lowerObjectAddress(baseExpr, base, arrayType))
                        return false;
                } else if (bt && bt->isPtr()) {
                    elem = bt->base;
                    if (!lowerExpr(baseExpr, base)) return false;
                } else {
                    return false;
                }
                if (!elem || elem->size() <= 0) return false;
                Type* it = valueTypeOf(e->b);
                if (!it || !it->isInt() ||
                    (it->size() != 1 && it->size() != 2)) {
                    return false;
                }
                int scaled = -1;
                if (!lowerScaledIndex(e->b, it, (int)elem->size(), scaled))
                    return false;
                int addr = newVReg(2);
                emitBinary(ir::Op::Add16, addr, base, scaled);
                outAddr = addr;
                outType = elem;
                return true;
            }
            default:
                return false;
        }
    };

    lowerIndexAddress = [&](Expr* e, int& outAddr, Type*& elemType) -> bool {
        if (!e || e->kind != ExprKind::Index) return false;
        int addr = -1;
        Type* type = nullptr;
        if (!lowerObjectAddress(e, addr, type)) return false;
        outAddr = addr;
        elemType = type;
        return true;
    };

    lowerMemberAddress = [&](Expr* e, int& outAddr,
                             Type*& fieldType) -> bool {
        if (!e || e->kind != ExprKind::Member || !e->field) return false;
        int addr = -1;
        Type* type = nullptr;
        if (!lowerObjectAddress(e, addr, type)) return false;
        outAddr = addr;
        fieldType = type;
        return true;
    };
    lowerLValue = [&](Expr* e, LValue& lv) -> bool {
        if (!e) return false;
        if (e->kind == ExprKind::Ident) {
            int local = -1;
            Symbol* memory = nullptr;
            Type* type = nullptr;
            if (!lvalueScalar(e, local, memory, type)) return false;
            if (!valueType(type)) return false;
            lv.local = local;
            lv.memory = memory;
            lv.addr = -1;
            lv.type = type;
            return true;
        }
        if (e->kind == ExprKind::Index) {
            int addr;
            Type* elem = nullptr;
            if (!lowerIndexAddress(e, addr, elem)) return false;
            if (!valueType(elem)) return false;
            lv.local = -1;
            lv.memory = nullptr;
            lv.addr = addr;
            lv.type = elem;
            return true;
        }
        if (e->kind == ExprKind::Unary && e->op == Tok::Star) {
            Type* pt = valueTypeOf(e->a);
            if (!pt || !pt->isPtr() || !pt->base ||
                !valueType(pt->base)) {
                return false;
            }
            int addr;
            if (!lowerExpr(e->a, addr)) return false;
            lv.local = -1;
            lv.memory = nullptr;
            lv.addr = addr;
            lv.type = pt->base;
            return true;
        }
        if (e->kind == ExprKind::Member) {
            int addr;
            Type* ft = nullptr;
            if (!lowerMemberAddress(e, addr, ft)) return false;
            if (!valueType(ft)) return false;
            lv.local = -1;
            lv.memory = nullptr;
            lv.addr = addr;
            lv.type = ft;
            return true;
        }
        return false;
    };

    loadLValue = [&](const LValue& lv) -> int {
        if (lv.local >= 0) return lv.local;
        if (lv.memory) return loadMemory(lv.memory, lv.type);
        int v = newVReg((int)lv.type->size());
        ir::Inst in;
        in.op = lv.type->size() == 1 ? ir::Op::Load8Ptr
                                     : ir::Op::Load16Ptr;
        in.defs.push_back(v);
        in.uses.push_back(lv.addr);
        emit(std::move(in));
        return v;
    };

    storeLValue = [&](const LValue& lv, int value) {
        if (lv.local >= 0) {
            if (value == lv.local) return;
            ir::Inst mv;
            mv.op = lv.type->size() == 1 ? ir::Op::Move8
                                         : ir::Op::Move16;
            mv.defs.push_back(lv.local);
            mv.uses.push_back(value);
            emit(std::move(mv));
            return;
        }
        if (lv.memory) {
            storeMemory(lv.memory, value, lv.type);
            return;
        }
        ir::Inst st;
        st.op = lv.type->size() == 1 ? ir::Op::Store8Ptr
                                     : ir::Op::Store16Ptr;
        st.uses.push_back(lv.addr);
        st.uses.push_back(value);
        emit(std::move(st));
    };

    lowerCall = [&](Expr* e, bool wantValue, int& out) -> bool {
        if (!e || e->kind != ExprKind::Call) return false;
        Symbol* callee = nullptr;
        if (e->a && e->a->kind == ExprKind::Ident && e->a->sym &&
            e->a->sym->kind == SymKind::Func) {
            callee = e->a->sym;
        }
        if (!callee) {
            Type* ct = e->a ? e->a->type : nullptr;
            Expr* target = e->a;
            FuncSig* sig = nullptr;
            if (ct && ct->isFunc()) {
                sig = ct->fsig;
                if (e->a->kind == ExprKind::Unary &&
                    e->a->op == Tok::Star && e->a->a) {
                    target = e->a->a;
                } else {
                    return false;
                }
            } else if (ct && ct->isPtr() && ct->base &&
                       ct->base->isFunc()) {
                sig = ct->base->fsig;
            }
            if (!sig || !sig->ret) return false;
            if (e->args.size() != sig->params.size()) return false;
            if (sig->params.size() > 1) return false;
            for (Type* pt : sig->params) {
                if (!pt || !valueType(pt)) return false;
            }
            Type* iret = sig->ret;
            bool iretVoid = iret->isVoid();
            if (!iretVoid && !valueType(iret)) return false;
            if (wantValue && iretVoid) return false;
            int targetVreg;
            if (!lowerExpr(target, targetVreg)) return false;
            int argVreg = -1;
            if (!sig->params.empty()) {
                Type* pt = sig->params[0];
                int raw;
                if (!lowerExpr(e->args[0], raw)) return false;
                if (!convertTo(raw, valueTypeOf(e->args[0]),
                               (int)pt->size(), argVreg)) {
                    return false;
                }
            }
            if (sig->params.empty()) {
                ir::Inst set;
                set.op = ir::Op::SetArgHL;
                set.uses.push_back(targetVreg);
                emit(std::move(set));
                ir::Inst call;
                call.op = ir::Op::Call;
                call.operand = "__c8_call_hl";
                call.clobbersHL = !iretVoid && iret->size() == 2;
                call.clobbersA = !iretVoid && iret->size() == 1;
                emit(std::move(call));
            } else if (sig->params[0]->size() == 1) {
                ir::Inst setA;
                setA.op = ir::Op::SetArgA;
                setA.uses.push_back(argVreg);
                emit(std::move(setA));
                ir::Inst setHL;
                setHL.op = ir::Op::SetArgHL;
                setHL.uses.push_back(targetVreg);
                emit(std::move(setHL));
                ir::Inst call;
                call.op = ir::Op::Call;
                call.operand = "__c8_call_hl";
                call.clobbersHL = !iretVoid && iret->size() == 2;
                call.clobbersA = !iretVoid && iret->size() == 1;
                emit(std::move(call));
            } else {
                ir::Inst setHL;
                setHL.op = ir::Op::SetArgHL;
                setHL.uses.push_back(argVreg);
                emit(std::move(setHL));
                ir::Inst callbc;
                callbc.op = ir::Op::CallIndirectBC;
                callbc.uses.push_back(targetVreg);
                callbc.clobbersHL = !iretVoid && iret->size() == 2;
                callbc.clobbersA = !iretVoid && iret->size() == 1;
                emit(std::move(callbc));
            }
            if (iretVoid) {
                out = -1;
                return true;
            }
            if (!wantValue) {
                out = -1;
                return true;
            }
            int result = newVReg((int)iret->size());
            ir::Inst capture;
            capture.op = iret->size() == 1 ? ir::Op::Capture8Return
                                           : ir::Op::Capture16Return;
            capture.defs.push_back(result);
            emit(std::move(capture));
            out = result;
            return true;
        }
        if (callee && callee->isBuiltin) {
            const std::string& bn = callee->name;
            auto makeMove = [&](ir::Op op, int dst, int src) {
                ir::Inst mv;
                mv.op = op;
                mv.defs.push_back(dst);
                mv.uses.push_back(src);
                emit(std::move(mv));
            };
            if (bn == "c8_di" || bn == "c8_ei" || bn == "c8_halt") {
                if (!e->args.empty() || wantValue) return false;
                ir::Inst in;
                in.op = bn == "c8_di" ? ir::Op::Di
                      : bn == "c8_ei" ? ir::Op::Ei
                                      : ir::Op::Halt;
                emit(std::move(in));
                out = -1;
                return true;
            }
            if (bn == "c8_in8") {
                if (e->args.size() != 1) return false;
                int value = -1;
                if (!lowerExpr(e->args[0], value)) return false;
                int conv = -1;
                if (!convertTo(value, valueTypeOf(e->args[0]), 2, conv))
                    return false;
                int port = newVReg(2);
                makeMove(ir::Op::Move16, port, conv);
                int result = newVReg(1);
                ir::Inst in;
                in.op = ir::Op::In8;
                in.uses.push_back(port);
                in.defs.push_back(result);
                in.forced.push_back({port, ir::Reg::BC});
                in.forced.push_back({result, ir::Reg::A});
                emit(std::move(in));
                out = wantValue ? result : -1;
                return true;
            }
            if (bn == "c8_out8") {
                if (e->args.size() != 2 || wantValue) return false;
                // Evaluate both arguments left-to-right and snapshot them
                // before populating the forced BC/A registers.  This keeps
                // evaluation order and prevents the value argument from
                // clobbering an already loaded port.
                int portValue = -1;
                if (!lowerExpr(e->args[0], portValue)) return false;
                int portConv = -1;
                if (!convertTo(portValue, valueTypeOf(e->args[0]), 2,
                               portConv))
                    return false;
                int portSnap = newVReg(2);
                makeMove(ir::Op::Move16, portSnap, portConv);
                int byteValue = -1;
                if (!lowerExpr(e->args[1], byteValue)) return false;
                int byteConv = -1;
                if (!convertTo(byteValue, valueTypeOf(e->args[1]), 1,
                               byteConv))
                    return false;
                int byteSnap = newVReg(1);
                makeMove(ir::Op::Move8, byteSnap, byteConv);
                int port = newVReg(2);
                int val = newVReg(1);
                makeMove(ir::Op::Move16, port, portSnap);
                makeMove(ir::Op::Move8, val, byteSnap);
                ir::Inst in;
                in.op = ir::Op::Out8;
                in.uses = {port, val};
                in.forced.push_back({port, ir::Reg::BC});
                in.forced.push_back({val, ir::Reg::A});
                emit(std::move(in));
                out = -1;
                return true;
            }
            if (bn != "c8_memcpy" || e->args.size() != 3) return false;
            // c8_memcpy(src, dst, size): HL = source, DE = destination,
            // BC = byte count, then one inline LDIR.  Snapshot each argument
            // left-to-right before loading the forced registers so a later
            // argument evaluation cannot clobber an earlier input.
            int snaps[3] = {-1, -1, -1};
            for (int i = 0; i < 3; ++i) {
                int value = -1;
                if (!lowerExpr(e->args[(size_t)i], value)) return false;
                int conv = -1;
                if (!convertTo(value, valueTypeOf(e->args[(size_t)i]), 2,
                               conv))
                    return false;
                int snap = newVReg(2);
                makeMove(ir::Op::Move16, snap, conv);
                snaps[i] = snap;
            }
            ir::Inst block;
            block.op = ir::Op::AsmBlock;
            block.operand = "    ldir";
            block.asmFullClobber = false;
            block.asmContract = true;
            block.asmNoMem = false;
            const ir::Reg regs[3] = {ir::Reg::HL, ir::Reg::DE, ir::Reg::BC};
            for (int i = 0; i < 3; ++i) {
                int tmp = newVReg(2);
                makeMove(ir::Op::Move16, tmp, snaps[i]);
                block.uses.push_back(tmp);
                block.forced.push_back({tmp, regs[i]});
                block.asmClobbers |= physicalRegMask(regs[i]);
            }
            emit(std::move(block));
            out = -1;
            return true;
        }
        if (!callee || !callee->defined || !callee->sig ||
            !callee->sig->ret || callee->label.empty()) {
            return false;
        }
        if (e->args.size() != callee->params.size()) return false;
        Type* ret = callee->sig->ret;
        bool retVoid = ret->isVoid();
        if (!retVoid && !valueType(ret)) return false;
        if (wantValue && retVoid) return false;
        for (Symbol* p : callee->params) {
            if (!p || !valueType(p->type)) return false;
        }

        for (size_t i = e->args.size(); i-- > 1;) {
            int value;
            if (!lowerExpr(e->args[i], value)) return false;
            Symbol* p = callee->params[i];
            int converted;
            if (!convertTo(value, valueTypeOf(e->args[i]),
                           (int)p->type->size(), converted)) {
                return false;
            }
            if (p->label.empty()) return false;
            ir::Inst store;
            store.op = p->type->size() == 1 ? ir::Op::Store8Operand
                                            : ir::Op::Store16Operand;
            store.uses.push_back(converted);
            store.operand = "(" + p->label + ")";
            emit(std::move(store));
        }
        if (!e->args.empty()) {
            int value;
            if (!lowerExpr(e->args[0], value)) return false;
            Type* ptype = callee->params[0]->type;
            int converted;
            if (!convertTo(value, valueTypeOf(e->args[0]),
                           (int)ptype->size(), converted)) {
                return false;
            }
            ir::Inst set;
            set.op = ptype->size() == 1 ? ir::Op::SetArgA
                                        : ir::Op::SetArgHL;
            set.uses.push_back(converted);
            emit(std::move(set));
        }
        {
            ir::Inst call;
            call.op = ir::Op::Call;
            call.operand = callee->label;
            call.clobbersHL = !retVoid && ret->size() == 2;
            call.clobbersA = !retVoid && ret->size() == 1;
            emit(std::move(call));
        }
        if (retVoid) {
            out = -1;
            return true;
        }
        if (!wantValue) {
            out = -1;
            return true;
        }
        int result = newVReg((int)ret->size());
        ir::Inst capture;
        capture.op = ret->size() == 1 ? ir::Op::Capture8Return
                                      : ir::Op::Capture16Return;
        capture.defs.push_back(result);
        emit(std::move(capture));
        out = result;
        return true;
    };

    lowerDiscard = [&](Expr* e) -> bool {
        if (!e) return false;
        if (e->kind == ExprKind::Call) {
            int unused;
            return lowerCall(e, false, unused);
        }
        if (e->kind == ExprKind::PostInc ||
            e->kind == ExprKind::PostDec) {
            LValue lv;
            if (lowerLValue(e->a, lv)) {
                bool inc = e->kind == ExprKind::PostInc;
                if (lv.local >= 0) {
                    if (!emitValueInc(lv.local, inc, lv.type))
                        return false;
                } else {
                    int v = loadLValue(lv);
                    if (!emitValueInc(v, inc, lv.type)) return false;
                    storeLValue(lv, v);
                }
                return true;
            }
        }
        int unused;
        return lowerExpr(e, unused);
    };
    lowerCondition = [&](Expr* e, int trueBlock, int falseBlock) -> bool {
        if (!e) return false;
        if (e->kind == ExprKind::Unary && e->op == Tok::Bang) {
            if (!e->a) return false;
            return lowerCondition(e->a, falseBlock, trueBlock);
        }
        if (e->kind == ExprKind::Binary && e->op == Tok::AmpAmp) {
            int mid = newBlock();
            if (!lowerCondition(e->a, mid, falseBlock)) return false;
            currentBlock = mid;
            return lowerCondition(e->b, trueBlock, falseBlock);
        }
        if (e->kind == ExprKind::Binary && e->op == Tok::PipePipe) {
            int mid = newBlock();
            if (!lowerCondition(e->a, trueBlock, mid)) return false;
            currentBlock = mid;
            return lowerCondition(e->b, trueBlock, falseBlock);
        }
        if (e->kind == ExprKind::Binary) {
            ir::Cond cond = ir::Cond::Truth;
            bool comparison = true;
            bool relational = false;
            switch (e->op) {
                case Tok::Eq: cond = ir::Cond::Eq; break;
                case Tok::Ne: cond = ir::Cond::Ne; break;
                case Tok::Lt: cond = ir::Cond::Lt; relational = true; break;
                case Tok::Le: cond = ir::Cond::Le; relational = true; break;
                case Tok::Gt: cond = ir::Cond::Gt; relational = true; break;
                case Tok::Ge: cond = ir::Cond::Ge; relational = true; break;
                default: comparison = false; break;
            }
            if (comparison) {
                Type* lt = valueTypeOf(e->a);
                Type* rt = valueTypeOf(e->b);
                bool lPtr = lt && lt->isPtr();
                bool rPtr = rt && rt->isPtr();
                if (lPtr || rPtr) {
                    if (!lPtr || !rPtr) return false;
                } else if (!scalarType(lt) || !scalarType(rt)) {
                    return false;
                }
                int width = lPtr || rPtr
                                ? 2
                                : (int)(lt->size() > rt->size()
                                            ? lt->size()
                                            : rt->size());
                // C8 chooses signedness from the left operand; each operand is
                // widened according to its own natural signedness.  Pointer
                // comparisons are unsigned 16-bit address comparisons.
                bool signedCmp = !(lPtr || rPtr) && relational &&
                                 lt->isSigned;
                if (cond == ir::Cond::Eq || cond == ir::Cond::Ne) {
                    bool leftZero = isZeroConstantExpr(e->a);
                    bool rightZero = isZeroConstantExpr(e->b);
                    if (leftZero != rightZero) {
                        Expr* valueExpr = rightZero ? e->a : e->b;
                        Type* valueType = rightZero ? lt : rt;
                        int value;
                        if (!lowerExpr(valueExpr, value)) return false;
                        int converted;
                        if (!convertTo(value, valueType, width, converted))
                            return false;
                        if (cond == ir::Cond::Ne) {
                            if (width == 1)
                                emitTruthBranch8(converted, trueBlock,
                                                 falseBlock);
                            else
                                emitTruthBranch16(converted, trueBlock,
                                                  falseBlock);
                        } else {
                            if (width == 1)
                                emitTruthBranch8(converted, falseBlock,
                                                 trueBlock);
                            else
                                emitTruthBranch16(converted, falseBlock,
                                                  trueBlock);
                        }
                        return true;
                    }
                }
                if (width == 2 && signedCmp && !lPtr && !rPtr) {
                    bool leftZero = isZeroConstantExpr(e->a);
                    bool rightZero = isZeroConstantExpr(e->b);
                    if (leftZero != rightZero) {
                        bool signTest = false;
                        bool negTrue = false;
                        if (rightZero) {
                            if (cond == ir::Cond::Lt) {
                                signTest = true;
                                negTrue = true;
                            } else if (cond == ir::Cond::Ge) {
                                signTest = true;
                                negTrue = false;
                            }
                        } else {
                            if (cond == ir::Cond::Gt) {
                                signTest = true;
                                negTrue = true;
                            } else if (cond == ir::Cond::Le) {
                                signTest = true;
                                negTrue = false;
                            }
                        }
                        if (signTest) {
                            Expr* valueExpr = rightZero ? e->a : e->b;
                            Type* valueType = rightZero ? lt : rt;
                            int value;
                            if (!lowerExpr(valueExpr, value)) return false;
                            int converted;
                            if (!convertTo(value, valueType, 2, converted))
                                return false;
                            emitSignBranch16(converted, negTrue, trueBlock,
                                             falseBlock);
                            return true;
                        }
                    }
                }
                bool lConst = e->a && e->a->isConst &&
                              !e->a->isAddrConst;
                bool rConst = e->b && e->b->isConst &&
                              !e->b->isAddrConst;
                if (!lPtr && !rPtr &&
                    (width == 1 || (width == 2 && relational)) &&
                    lConst != rConst) {
                    bool cOnLeft = lConst;
                    Expr* cExpr = cOnLeft ? e->a : e->b;
                    Expr* vExpr = cOnLeft ? e->b : e->a;
                    Type* cType = cOnLeft ? lt : rt;
                    Type* vType = cOnLeft ? rt : lt;
                    uint64_t cBits;
                    if (width == 1) {
                        cBits = (uint64_t)(cExpr->constVal & 0xFF);
                    } else if (cType && cType->size() == 1) {
                        uint64_t b =
                            (uint64_t)(cExpr->constVal & 0xFF);
                        cBits = cType->isSigned
                                    ? ((uint64_t)(int64_t)(int8_t)b &
                                       0xFFFF)
                                    : b;
                    } else {
                        cBits = (uint64_t)(cExpr->constVal & 0xFFFF);
                    }
                    int64_t cVal = cBits;
                    if (signedCmp) {
                        if (width == 1)
                            cVal = (int64_t)(int8_t)(cBits & 0xFF);
                        else
                            cVal = (int64_t)(int16_t)(cBits & 0xFFFF);
                    }
                    ir::Cond nc = cond;
                    int64_t nVal = cVal;
                    bool alwaysTrue = false;
                    bool alwaysFalse = false;
                    if (relational) {
                        if (cOnLeft) {
                            switch (nc) {
                                case ir::Cond::Lt:
                                    nc = ir::Cond::Gt;
                                    break;
                                case ir::Cond::Le:
                                    nc = ir::Cond::Ge;
                                    break;
                                case ir::Cond::Gt:
                                    nc = ir::Cond::Lt;
                                    break;
                                case ir::Cond::Ge:
                                    nc = ir::Cond::Le;
                                    break;
                                default:
                                    break;
                            }
                        }
                        int64_t maxVal =
                            signedCmp ? (width == 1 ? 127 : 32767)
                                      : (width == 1 ? 255 : 65535);
                        if (nc == ir::Cond::Le || nc == ir::Cond::Gt) {
                            if (cVal == maxVal) {
                                alwaysTrue = nc == ir::Cond::Le;
                                alwaysFalse = nc == ir::Cond::Gt;
                            } else {
                                nc = nc == ir::Cond::Le
                                         ? ir::Cond::Lt
                                         : ir::Cond::Ge;
                                nVal = cVal + 1;
                                cBits = (width == 1)
                                            ? ((uint64_t)nVal & 0xFF)
                                            : ((uint64_t)nVal & 0xFFFF);
                            }
                        }
                    }
                    int var;
                    if (!lowerExpr(vExpr, var)) return false;
                    if (alwaysTrue || alwaysFalse) {
                        emitJump(alwaysTrue ? trueBlock : falseBlock);
                        return true;
                    }
                    if (width == 1) {
                        emitCmpBranch8Imm(var, (int64_t)(cBits & 0xFF), nc,
                                          trueBlock, falseBlock, signedCmp);
                        return true;
                    }
                    int converted;
                    if (!convertTo(var, vType, width, converted))
                        return false;
                    int c = newConst((int64_t)(cBits & 0xFFFF), 2);
                    emitCmpBranch16(converted, c, nc, trueBlock,
                                    falseBlock, signedCmp, true,
                                    (int64_t)(cBits & 0xFFFF));
                    return true;
                }
                int left, right;
                if (!lowerExpr(e->a, left) ||
                    !lowerExpr(e->b, right)) {
                    return false;
                }
                int l2, r2;
                if (!convertTo(left, lt, width, l2) ||
                    !convertTo(right, rt, width, r2)) {
                    return false;
                }
                if (width == 1) {
                    emitCmpBranch8(l2, r2, cond, trueBlock, falseBlock,
                                   signedCmp);
                } else {
                    emitCmpBranch16(l2, r2, cond, trueBlock, falseBlock,
                                    signedCmp);
                }
                return true;
            }
        }
        int value;
        if (!lowerExpr(e, value)) return false;
        Type* vt = valueTypeOf(e);
        if (!valueType(vt)) return false;
        if (vt->size() == 1) {
            emitTruthBranch8(value, trueBlock, falseBlock);
        } else {
            emitTruthBranch16(value, trueBlock, falseBlock);
        }
        return true;
    };

    lowerBoolValue = [&](Expr* e, int& out) -> bool {
        int result = newVReg(1);
        int trueBlock = newBlock();
        int falseBlock = newBlock();
        int endBlock = newBlock();
        if (!lowerCondition(e, trueBlock, falseBlock)) return false;
        currentBlock = trueBlock;
        int one = newConst(1, 1);
        {
            ir::Inst mv;
            mv.op = ir::Op::Move8;
            mv.defs.push_back(result);
            mv.uses.push_back(one);
            emit(std::move(mv));
        }
        emitJump(endBlock);
        currentBlock = falseBlock;
        int zero = newConst(0, 1);
        {
            ir::Inst mv;
            mv.op = ir::Op::Move8;
            mv.defs.push_back(result);
            mv.uses.push_back(zero);
            emit(std::move(mv));
        }
        emitJump(endBlock);
        currentBlock = endBlock;
        out = result;
        return true;
    };

    lowerStmt = [&](Stmt* s) -> bool {
        if (!s) return false;
        switch (s->kind) {
            case StmtKind::Empty:
                return true;
            case StmtKind::Block:
                for (Stmt* child : s->stmts) {
                    if (blockTerminated(currentBlock)) {
                        if (child->kind != StmtKind::Label &&
                            child->kind != StmtKind::Case &&
                            child->kind != StmtKind::Default) {
                            if (!containsFlowTarget(child)) continue;
                            currentBlock = newBlock();
                        }
                    }
                    if (!lowerStmt(child)) return false;
                }
                return true;
            case StmtKind::Decl: {
                for (Declarator* d : s->decls) {
                    if (!d || !d->symbol) return false;
                    Symbol* sym = d->symbol;
                    if (sym->kind != SymKind::Local || !sym->type) {
                        return false;
                    }
                    if (sym->isStatic) {
                        if (sym->label.empty()) return false;
                        continue;
                    }
                    if (isMemoryLocal(sym)) {
                        if (sym->label.empty()) return false;
                        if (!sym->initTemplate.empty()) {
                            ir::Inst cp;
                            cp.op = ir::Op::CopyBlock;
                            cp.operand = sym->initTemplate;
                            cp.operand2 = sym->label;
                            cp.imm = (int64_t)sym->type->size();
                            emit(std::move(cp));
                        } else if (d->init) {
                            if (!valueType(sym->type)) return false;
                            int r;
                            if (!lowerExpr(d->init, r)) return false;
                            int converted;
                            if (!convertTo(r, valueTypeOf(d->init),
                                           (int)sym->type->size(),
                                           converted)) {
                                return false;
                            }
                            storeMemory(sym, converted, sym->type);
                        } else if (sym->hasInit) {
                            return false;
                        }
                        continue;
                    }
                    if (!valueType(sym->type)) return false;
                    if (sym->isVolatile || sym->addressTaken) return false;
                    int width = (int)sym->type->size();
                    int v = newVReg(width);
                    varVreg[sym] = v;
                    if (d->init) {
                        int r;
                        if (!lowerExpr(d->init, r)) return false;
                        int converted;
                        if (!convertTo(r, valueTypeOf(d->init), width,
                                       converted)) {
                            return false;
                        }
                        ir::Inst mv;
                        mv.op = width == 1 ? ir::Op::Move8
                                           : ir::Op::Move16;
                        mv.defs.push_back(v);
                        mv.uses.push_back(converted);
                        emit(std::move(mv));
                    } else if (sym->hasInit) {
                        return false;
                    }
                }
                return true;
            }
            case StmtKind::Expr:
                if (!s->expr) return false;
                return lowerDiscard(s->expr);
            case StmtKind::If: {
                int thenBlock = newBlock();
                int endBlock = newBlock();
                int elseBlock = s->els ? newBlock() : endBlock;
                if (!lowerCondition(s->cond, thenBlock, elseBlock))
                    return false;
                currentBlock = thenBlock;
                if (!lowerStmt(s->then)) return false;
                bool thenTerminated = blockTerminated(currentBlock);
                if (!thenTerminated) emitJump(endBlock);
                bool elseTerminated = false;
                if (s->els) {
                    currentBlock = elseBlock;
                    if (!lowerStmt(s->els)) return false;
                    elseTerminated = blockTerminated(currentBlock);
                    if (!elseTerminated) emitJump(endBlock);
                }
                if (s->els && thenTerminated && elseTerminated)
                    markDead(endBlock);
                currentBlock = endBlock;
                return true;
            }
            case StmtKind::While: {
                int condBlock = newBlock();
                int bodyBlock = newBlock();
                int exitBlock = newBlock();
                emitJump(condBlock);
                currentBlock = condBlock;
                if (!lowerCondition(s->cond, bodyBlock, exitBlock))
                    return false;
                currentBlock = bodyBlock;
                breakBlocks.push_back(exitBlock);
                continueBlocks.push_back(condBlock);
                bool ok = lowerStmt(s->body);
                breakBlocks.pop_back();
                continueBlocks.pop_back();
                if (!ok) return false;
                if (!blockTerminated(currentBlock)) emitJump(condBlock);
                currentBlock = exitBlock;
                return true;
            }
            case StmtKind::Do: {
                int bodyBlock = newBlock();
                int condBlock = newBlock();
                int exitBlock = newBlock();
                emitJump(bodyBlock);
                currentBlock = bodyBlock;
                breakBlocks.push_back(exitBlock);
                continueBlocks.push_back(condBlock);
                bool ok = lowerStmt(s->body);
                breakBlocks.pop_back();
                continueBlocks.pop_back();
                if (!ok) return false;
                if (!blockTerminated(currentBlock)) emitJump(condBlock);
                currentBlock = condBlock;
                if (!lowerCondition(s->cond, bodyBlock, exitBlock))
                    return false;
                currentBlock = exitBlock;
                return true;
            }
            case StmtKind::For: {
                if (opts_.optimize && s->init &&
                    s->init->kind == StmtKind::Expr && s->init->expr) {
                    auto unwrap = [](Expr* e) {
                        while (e && e->kind == ExprKind::Cast && e->a)
                            e = e->a;
                        return e;
                    };
                    auto identSym = [&](Expr* e) -> Symbol* {
                        e = unwrap(e);
                        return (e && e->kind == ExprKind::Ident) ? e->sym
                                                                   : nullptr;
                    };
                    Expr* ie = s->init->expr;
                    Expr* cond = s->cond;
                    Expr* step = s->step;
                    Symbol* counter = nullptr;
                    Expr* start = nullptr;
                    Expr* limit = nullptr;
                    if (ie->kind == ExprKind::Assign &&
                        ie->op == Tok::Assign && ie->a && ie->b) {
                        counter = identSym(ie->a);
                        start = unwrap(ie->b);
                    }
                    if (counter && counter->kind == SymKind::Local &&
                        counter->type &&
                        (counter->type->size() == 1 ||
                         counter->type->size() == 2) &&
                        counter->type->isInt() &&
                        !counter->type->isSigned && !counter->isVolatile &&
                        !counter->addressTaken && start && start->isConst &&
                        !start->isAddrConst && start->constVal == 0 &&
                        cond && cond->kind == ExprKind::Binary &&
                        cond->op == Tok::Lt &&
                        identSym(cond->a) == counter) {
                        limit = unwrap(cond->b);
                        int width = (int)counter->type->size();
                        bool inc = false;
                        if (step) {
                            if (step->kind == ExprKind::PostInc)
                                inc = identSym(step->a) == counter;
                            else if (step->kind == ExprKind::Unary &&
                                     step->op == Tok::PlusPlus)
                                inc = identSym(step->a) == counter;
                        }
                        if (limit && limit->isConst &&
                            !limit->isAddrConst && limit->constVal >= 2 &&
                            limit->constVal <= (width == 1 ? 255 : 65535) &&
                            inc && s->body &&
                            s->body->kind == StmtKind::Block &&
                            s->body->stmts.size() == 2) {
                            Stmt* st = s->body->stmts[0];
                            Stmt* up = s->body->stmts[1];
                            Expr* assign = st && st->kind == StmtKind::Expr
                                               ? st->expr
                                               : nullptr;
                            Expr* update = up && up->kind == StmtKind::Expr
                                               ? up->expr
                                               : nullptr;
                            Symbol* ptr = nullptr;
                            Expr* value = nullptr;
                            if (assign && assign->kind == ExprKind::Assign &&
                                assign->op == Tok::Assign && assign->a &&
                                assign->b) {
                                Expr* lhs = unwrap(assign->a);
                                value = unwrap(assign->b);
                                if (lhs && lhs->kind == ExprKind::Unary &&
                                    lhs->op == Tok::Star)
                                    ptr = identSym(lhs->a);
                            }
                            bool ptrInc = false;
                            if (update && ptr) {
                                if (update->kind == ExprKind::PostInc)
                                    ptrInc = identSym(update->a) == ptr;
                                else if (update->kind == ExprKind::Unary &&
                                         update->op == Tok::PlusPlus)
                                    ptrInc = identSym(update->a) == ptr;
                            }
                            auto pit = ptr ? varVreg.find(ptr) : varVreg.end();
                            auto cit = varVreg.find(counter);
                            if (ptr && ptrInc && ptr->kind == SymKind::Local &&
                                ptr->type && ptr->type->isPtr() &&
                                ptr->type->base &&
                                ptr->type->base->size() == 1 &&
                                !ptr->isVolatile && !ptr->addressTaken &&
                                value && value->isConst &&
                                !value->isAddrConst &&
                                (value->constVal & 0xFF) == 0 &&
                                pit != varVreg.end() &&
                                cit != varVreg.end()) {
                                ir::Inst fb;
                                fb.op = ir::Op::FillBlockZero;
                                int end = newVReg(2);
                                fb.defs.push_back(end);
                                fb.uses.push_back(pit->second);
                                fb.imm = limit->constVal;
                                emit(std::move(fb));
                                varVreg[ptr] = end;
                                int cv = newVReg(width);
                                ir::Inst ci;
                                ci.op = width == 1 ? ir::Op::Init8Const
                                                   : ir::Op::Init16Const;
                                ci.defs.push_back(cv);
                                ci.imm = limit->constVal;
                                emit(std::move(ci));
                                varVreg[counter] = cv;
                                return true;
                            }
                        } else if (limit && limit->isConst &&
                                   !limit->isAddrConst &&
                                   limit->constVal >= 2 &&
                                   limit->constVal <=
                                       (width == 1 ? 255 : 65535) &&
                                   inc && s->body &&
                                   s->body->kind == StmtKind::Block &&
                                   s->body->stmts.size() == 3) {
                            auto incSym = [&](Stmt* st) -> Symbol* {
                                if (!st || st->kind != StmtKind::Expr ||
                                    !st->expr)
                                    return nullptr;
                                Expr* e = st->expr;
                                if (e->kind == ExprKind::PostInc)
                                    return identSym(e->a);
                                if (e->kind == ExprKind::Unary &&
                                    e->op == Tok::PlusPlus)
                                    return identSym(e->a);
                                return nullptr;
                            };
                            Stmt* st = s->body->stmts[0];
                            Expr* copy = st && st->kind == StmtKind::Expr
                                             ? st->expr
                                             : nullptr;
                            Symbol* dstPtr = nullptr;
                            Symbol* srcPtr = nullptr;
                            if (copy && copy->kind == ExprKind::Assign &&
                                copy->op == Tok::Assign && copy->a &&
                                copy->b) {
                                Expr* lhs = unwrap(copy->a);
                                Expr* rhs = unwrap(copy->b);
                                if (lhs && lhs->kind == ExprKind::Unary &&
                                    lhs->op == Tok::Star)
                                    dstPtr = identSym(lhs->a);
                                if (rhs && rhs->kind == ExprKind::Unary &&
                                    rhs->op == Tok::Star)
                                    srcPtr = identSym(rhs->a);
                            }
                            Symbol* i1 = incSym(s->body->stmts[1]);
                            Symbol* i2 = incSym(s->body->stmts[2]);
                            bool ptrsInc =
                                (i1 == dstPtr && i2 == srcPtr) ||
                                (i1 == srcPtr && i2 == dstPtr);
                            auto okPtr = [&](Symbol* p) {
                                return p && p->type &&
                                       p->kind == SymKind::Local &&
                                       p->type->isPtr() && p->type->base &&
                                       p->type->base->size() == 1 &&
                                       !p->isVolatile && !p->addressTaken &&
                                       varVreg.find(p) != varVreg.end();
                            };
                            if (dstPtr && dstPtr != srcPtr && ptrsInc &&
                                okPtr(srcPtr) && okPtr(dstPtr) &&
                                varVreg.find(counter) != varVreg.end()) {
                                // The loop body is a byte-for-byte forward
                                // copy.  LDIR has exactly that overlap
                                // behaviour, so it also replaces a local
                                // counted copy loop.
                                ir::Inst cp;
                                cp.op = ir::Op::CopyBlockAddr;
                                cp.uses.push_back(varVreg[dstPtr]);
                                cp.uses.push_back(varVreg[srcPtr]);
                                cp.imm = limit->constVal;
                                emit(std::move(cp));
                                int cv = newVReg(2);
                                ir::Inst ci;
                                ci.op = ir::Op::Init16Const;
                                ci.defs.push_back(cv);
                                ci.imm = limit->constVal;
                                emit(std::move(ci));
                                int dEnd = newVReg(2);
                                ir::Inst da;
                                da.op = ir::Op::Add16;
                                da.defs.push_back(dEnd);
                                da.uses = {varVreg[dstPtr], cv};
                                emit(std::move(da));
                                int sEnd = newVReg(2);
                                ir::Inst sa;
                                sa.op = ir::Op::Add16;
                                sa.defs.push_back(sEnd);
                                sa.uses = {varVreg[srcPtr], cv};
                                emit(std::move(sa));
                                varVreg[dstPtr] = dEnd;
                                varVreg[srcPtr] = sEnd;
                                int ctr = newVReg(width);
                                ir::Inst cc;
                                cc.op = width == 1 ? ir::Op::Init8Const
                                                   : ir::Op::Init16Const;
                                cc.defs.push_back(ctr);
                                cc.imm = limit->constVal;
                                emit(std::move(cc));
                                varVreg[counter] = ctr;
                                return true;
                            }
                        }

                    }
                }
                if (opts_.optimize && !fn->hasAsm) {
                    Symbol* countedCounter = nullptr;
                    int64_t fixedCount = 0;
                    std::vector<Stmt*> countedBody;
                    if (matchCountedLoopHeader(s, countedCounter, fixedCount,
                                                countedBody, true) &&
                        countedCounter && fixedCount > 0) {
                        auto refCount = [&](Stmt* node) -> int {
                            if (!node) return 0;
                            std::unordered_map<Symbol*, int> c;
                            std::unordered_set<Symbol*> t;
                            std::vector<Symbol*> ls;
                            std::unordered_set<Symbol*> sn;
                            collectSymbolInfo(node, c, t, ls, sn);
                            auto it = c.find(countedCounter);
                            return it == c.end() ? 0 : it->second;
                        };
                        int bodyUses = refCount(s->body);
                        int loopUses = refCount(s);
                        auto tc = funcSymbolCounts.find(countedCounter);
                        int totalUses =
                            tc == funcSymbolCounts.end() ? 0 : tc->second;
                        int outsideUses = totalUses - loopUses;
                        auto cit = varVreg.find(countedCounter);
                        if (bodyUses == 0 && cit != varVreg.end() &&
                            !(outsideUses > 0 &&
                              stmtContainsKind(s->body, StmtKind::Break))) {
                            int originalWidth =
                                (int)countedCounter->type->size();
                            // A DJNZ counter must live in B.  Two nested
                            // optimized loops would both force their counter
                            // there, so only the innermost loop uses DJNZ;
                            // outer loops use a normal zero-test countdown.
                            bool hasNestedFor = stmtContainsKind(
                                s->body, StmtKind::For);
                            bool useDjnz =
                                fixedCount <= 255 && !hasNestedFor;
                            int loopWidth =
                                fixedCount <= 255 ? 1 : 2;
                            int loopCounter = newVReg(loopWidth);
                            {
                                ir::Inst ci;
                                ci.op = loopWidth == 1
                                            ? ir::Op::Init8Const
                                            : ir::Op::Init16Const;
                                ci.defs.push_back(loopCounter);
                                ci.imm = fixedCount;
                                if (!useDjnz && loopWidth == 1)
                                    ci.forced.push_back(
                                        {loopCounter, ir::Reg::C});
                                emit(std::move(ci));
                            }
                            int bodyBlock = newBlock();
                            int stepBlock = newBlock();
                            int exitBlock = newBlock();
                            emitJump(bodyBlock);
                            currentBlock = bodyBlock;
                            breakBlocks.push_back(exitBlock);
                            continueBlocks.push_back(stepBlock);
                            bool ok = lowerStmt(s->body);
                            breakBlocks.pop_back();
                            continueBlocks.pop_back();
                            if (!ok) return false;
                            if (!blockTerminated(currentBlock))
                                emitJump(stepBlock);
                            currentBlock = stepBlock;
                            if (useDjnz) {
                                ir::Inst dz;
                                dz.op = ir::Op::Djnz;
                                dz.uses.push_back(loopCounter);
                                dz.targetBlock = bodyBlock;
                                dz.forced.push_back(
                                    {loopCounter, ir::Reg::B});
                                emit(std::move(dz));
                            } else if (loopWidth == 1) {
                                ir::Inst dec;
                                dec.op = ir::Op::Dec8;
                                dec.uses.push_back(loopCounter);
                                dec.defs.push_back(loopCounter);
                                emit(std::move(dec));
                                ir::Inst tb;
                                tb.op = ir::Op::TruthBranch8;
                                tb.uses.push_back(loopCounter);
                                tb.targetBlock = bodyBlock;
                                tb.altBlock = exitBlock;
                                emit(std::move(tb));
                            } else {
                                ir::Inst dec;
                                dec.op = ir::Op::Dec16;
                                dec.uses.push_back(loopCounter);
                                dec.defs.push_back(loopCounter);
                                emit(std::move(dec));
                                ir::Inst tb;
                                tb.op = ir::Op::TruthBranch16;
                                tb.uses.push_back(loopCounter);
                                tb.targetBlock = bodyBlock;
                                tb.altBlock = exitBlock;
                                emit(std::move(tb));
                            }
                            function.blocks[(size_t)stepBlock]
                                .succ.push_back(bodyBlock);
                            function.blocks[(size_t)stepBlock]
                                .succ.push_back(exitBlock);
                            currentBlock = exitBlock;
                            if (outsideUses > 0) {
                                ir::Inst rest;
                                rest.op = originalWidth == 1
                                             ? ir::Op::Init8Const
                                             : ir::Op::Init16Const;
                                rest.defs.push_back(cit->second);
                                rest.imm = fixedCount;
                                emit(std::move(rest));
                            }
                            return true;
                        }
                    }
                }
                if (s->init && !lowerStmt(s->init)) return false;
                if (blockTerminated(currentBlock)) return true;
                int condBlock = s->cond ? newBlock() : -1;
                int bodyBlock = newBlock();
                int stepBlock = newBlock();
                int exitBlock = newBlock();
                if (s->cond) {
                    emitJump(condBlock);
                    currentBlock = condBlock;
                    if (!lowerCondition(s->cond, bodyBlock, exitBlock))
                        return false;
                } else {
                    emitJump(bodyBlock);
                }
                currentBlock = bodyBlock;
                breakBlocks.push_back(exitBlock);
                continueBlocks.push_back(stepBlock);
                bool ok = lowerStmt(s->body);
                breakBlocks.pop_back();
                continueBlocks.pop_back();
                if (!ok) return false;
                if (!blockTerminated(currentBlock)) emitJump(stepBlock);
                currentBlock = stepBlock;
                if (s->step && !lowerDiscard(s->step)) return false;
                emitJump(s->cond ? condBlock : bodyBlock);
                currentBlock = exitBlock;
                return true;
            }
            case StmtKind::Break:
                if (breakBlocks.empty()) return false;
                emitJump(breakBlocks.back());
                return true;
            case StmtKind::Continue:
                if (continueBlocks.empty()) return false;
                emitJump(continueBlocks.back());
                return true;
            case StmtKind::Return: {
                if (retType->isVoid()) {
                    if (s->expr) return false;
                    ir::Inst in;
                    in.op = ir::Op::ReturnVoid;
                    emit(std::move(in));
                    return true;
                }
                if (!s->expr) return false;
                int value;
                if (!lowerExpr(s->expr, value)) return false;
                int converted;
                if (!convertTo(value, valueTypeOf(s->expr),
                               (int)retType->size(), converted)) {
                    return false;
                }
                ir::Inst in;
                in.op = retType->size() == 1 ? ir::Op::Return8
                                             : ir::Op::Return16;
                in.uses.push_back(converted);
                emit(std::move(in));
                return true;
            }
            case StmtKind::Goto: {
                if (s->name.empty()) return false;
                int target;
                auto it = labelBlocks.find(s->name);
                if (it == labelBlocks.end()) {
                    target = newBlock();
                    labelBlocks[s->name] = target;
                } else {
                    target = it->second;
                }
                emitJump(target);
                return true;
            }
            case StmtKind::Label: {
                auto it = labelBlocks.find(s->name);
                if (it == labelBlocks.end()) {
                    if (blockTerminated(currentBlock)) {
                        int b = newBlock();
                        labelBlocks[s->name] = b;
                        currentBlock = b;
                    } else if (!function.blocks[(size_t)currentBlock]
                                    .insts.empty()) {
                        int b = newBlock();
                        emitJump(b);
                        labelBlocks[s->name] = b;
                        currentBlock = b;
                    } else {
                        labelBlocks[s->name] = currentBlock;
                    }
                } else {
                    int target = it->second;
                    if (currentBlock != target) {
                        if (!blockTerminated(currentBlock)) emitJump(target);
                        currentBlock = target;
                    }
                }
                seenLabels.insert(s->name);
                return true;
            }
            case StmtKind::Asm: {
                std::string text;
                for (const std::string& line : s->asmLines) {
                    if (!text.empty()) text += "\n";
                    text += asmSubstitute(line);
                }
                if (!s->asmHadParen) {
                    // Legacy asm { ... }: opaque, clobbers every register and
                    // memory.  spillLiveAroundAsm() inserts the saves/loads.
                    if (text.empty()) return true;
                    ir::Inst in;
                    in.op = ir::Op::AsmBlock;
                    in.operand = text;
                    in.asmPure = s->asmPure;
                    in.asmFullClobber = true;
                    emit(std::move(in));
                    return true;
                }
                // Explicit contract (including the empty asm() form).  Build
                // operand temporaries, force them to the requested registers,
                // and let the allocator honour the clobber set instead of
                // spilling every live register around the block.
                ir::Inst in;
                in.op = ir::Op::AsmBlock;
                in.operand = text;
                in.asmPure = s->asmPure;
                in.asmFullClobber = false;
                in.asmContract = s->asmExplicit;
                in.asmNoMem = s->asmNoMem || s->asmPure;
                std::vector<LValue> lvals(s->asmOperands.size());
                std::vector<int> opv(s->asmOperands.size(), -1);
                std::vector<int> values(s->asmOperands.size(), -1);
                uint32_t regMask = 0;
                for (const std::string& cr : s->asmClobbers) {
                    ir::Reg rr = ir::Reg::None;
                    if (!asmIrRegName(cr, rr)) return false;
                    regMask |= physicalRegMask(rr);
                }
                // Phase 1: evaluate operand expressions and lvalue addresses
                // strictly left-to-right, snapshotting each input before any
                // later expression can clobber its register.  Nothing is
                // forced into an operand register yet; evaluating a later
                // operand must be allowed to use A/B/... as scratch.
                for (size_t ai = 0; ai < s->asmOperands.size(); ++ai) {
                    const AsmOperand& op = s->asmOperands[ai];
                    ir::Reg reg = ir::Reg::None;
                    if (!asmIrRegName(op.reg, reg)) return false;
                    regMask |= physicalRegMask(reg);
                    int width = op.width;
                    if (op.kind != AsmOperandKind::In) {
                        if (!lowerLValue(op.expr, lvals[ai])) return false;
                    }
                    if (op.kind == AsmOperandKind::In ||
                        op.kind == AsmOperandKind::InOut) {
                        int value = -1;
                        if (op.kind == AsmOperandKind::In) {
                            if (!lowerExpr(op.expr, value)) return false;
                        } else {
                            value = loadLValue(lvals[ai]);
                        }
                        int snap = newVReg(width);
                        ir::Inst mv;
                        mv.op = width == 1 ? ir::Op::Move8 : ir::Op::Move16;
                        mv.defs.push_back(snap);
                        mv.uses.push_back(value);
                        emit(std::move(mv));
                        values[ai] = snap;
                    }
                }
                // Phase 2: now populate the explicitly requested registers in
                // declaration order.  These moves are the only place where an
                // operand register is written; phase 1 is free to use it as
                // scratch.
                for (size_t ai = 0; ai < s->asmOperands.size(); ++ai) {
                    const AsmOperand& op = s->asmOperands[ai];
                    ir::Reg reg = ir::Reg::None;
                    if (!asmIrRegName(op.reg, reg)) return false;
                    int width = op.width;
                    int tmp = newVReg(width);
                    opv[ai] = tmp;
                    in.forced.push_back({tmp, reg});
                    if (op.kind == AsmOperandKind::In ||
                        op.kind == AsmOperandKind::InOut) {
                        ir::Inst mv;
                        mv.op = width == 1 ? ir::Op::Move8 : ir::Op::Move16;
                        mv.defs.push_back(tmp);
                        mv.uses.push_back(values[ai]);
                        emit(std::move(mv));
                        in.uses.push_back(tmp);
                    }
                    if (op.kind == AsmOperandKind::InOut ||
                        op.kind == AsmOperandKind::Out) {
                        in.defs.push_back(tmp);
                    }
                }
                in.asmClobbers = regMask;
                emit(std::move(in));
                // Outputs are written after the block in the same
                // left-to-right order in which the operands were declared.
                for (size_t ai = 0; ai < s->asmOperands.size(); ++ai) {
                    const AsmOperand& op = s->asmOperands[ai];
                    if (op.kind == AsmOperandKind::In) continue;
                    storeLValue(lvals[ai], opv[ai]);
                }
                return true;
            }
            case StmtKind::Switch: {
                if (!s->expr || !s->body) return false;
                Type* st = valueTypeOf(s->expr);
                if (!st || !st->isInt() ||
                    (st->size() != 1 && st->size() != 2)) {
                    return false;
                }
                int width = (int)st->size();
                IRSwitch ctx;
                ctx.endBlock = newBlock();
                std::vector<Stmt*> orderedCases;
                std::function<void(Stmt*)> scan = [&](Stmt* n) {
                    if (!n) return;
                    switch (n->kind) {
                        case StmtKind::Case:
                            if (!ctx.blocks.count(n)) {
                                ctx.blocks[n] = newBlock();
                                orderedCases.push_back(n);
                            }
                            break;
                        case StmtKind::Default:
                            if (!ctx.blocks.count(n)) {
                                ctx.blocks[n] = newBlock();
                                if (ctx.defaultBlock < 0)
                                    ctx.defaultBlock = ctx.blocks[n];
                            }
                            break;
                        case StmtKind::Block:
                            for (Stmt* child : n->stmts) scan(child);
                            break;
                        case StmtKind::If:
                            scan(n->then);
                            scan(n->els);
                            break;
                        case StmtKind::While:
                        case StmtKind::Do:
                        case StmtKind::For:
                            scan(n->body);
                            break;
                        default:
                            break;
                    }
                };
                scan(s->body);
                int value;
                if (!lowerExpr(s->expr, value)) return false;
                int sw;
                if (!convertTo(value, st, width, sw)) return false;
                for (size_t i = 0; i < orderedCases.size(); ++i) {
                    Stmt* cs = orderedCases[i];
                    int caseBlock = ctx.blocks[cs];
                    int falseBlock;
                    if (i + 1 < orderedCases.size()) {
                        falseBlock = newBlock();
                    } else {
                        falseBlock = ctx.defaultBlock >= 0
                                         ? ctx.defaultBlock
                                         : ctx.endBlock;
                    }
                    int cv = newConst(
                        cs->expr ? cs->expr->constVal : 0, width);
                    if (width == 1) {
                        emitCmpBranch8(sw, cv, ir::Cond::Eq, caseBlock,
                                       falseBlock, false);
                    } else {
                        emitCmpBranch16(sw, cv, ir::Cond::Eq, caseBlock,
                                        falseBlock, false);
                    }
                    if (i + 1 < orderedCases.size())
                        currentBlock = falseBlock;
                }
                if (orderedCases.empty()) {
                    emitJump(ctx.defaultBlock >= 0 ? ctx.defaultBlock
                                                   : ctx.endBlock);
                }
                int bodyStart = newBlock();
                currentBlock = bodyStart;
                switchStack.push_back(ctx);
                breakBlocks.push_back(ctx.endBlock);
                if (!lowerStmt(s->body)) {
                    breakBlocks.pop_back();
                    switchStack.pop_back();
                    return false;
                }
                breakBlocks.pop_back();
                if (!blockTerminated(currentBlock)) emitJump(ctx.endBlock);
                switchStack.pop_back();
                currentBlock = ctx.endBlock;
                return true;
            }
            case StmtKind::Case:
            case StmtKind::Default: {
                if (switchStack.empty()) return false;
                IRSwitch& ctx = switchStack.back();
                auto it = ctx.blocks.find(s);
                if (it == ctx.blocks.end()) return false;
                int target = it->second;
                if (currentBlock != target) {
                    if (!blockTerminated(currentBlock)) emitJump(target);
                    currentBlock = target;
                }
                return true;
            }
            default:
                return false;
        }
    };

    for (Stmt* st : td->body->stmts) {
        if (blockTerminated(currentBlock)) {
            if (st->kind != StmtKind::Label &&
                st->kind != StmtKind::Case &&
                st->kind != StmtKind::Default) {
                if (!containsFlowTarget(st)) continue;
                currentBlock = newBlock();
            }
        }
        if (!lowerStmt(st)) return false;
    }
    for (const auto& kv : labelBlocks) {
        if (!seenLabels.count(kv.first)) return false;
    }
    std::vector<char> reachable(function.blocks.size(), 0);
    std::vector<int> reachWork;
    if (!function.blocks.empty()) {
        reachable[0] = 1;
        reachWork.push_back(0);
    }
    while (!reachWork.empty()) {
        int b = reachWork.back();
        reachWork.pop_back();
        for (int s : function.blocks[(size_t)b].succ) {
            if (s < 0 || s >= (int)reachable.size()) continue;
            if (!reachable[(size_t)s]) {
                reachable[(size_t)s] = 1;
                reachWork.push_back(s);
            }
        }
    }
    for (int b = 0; b < (int)function.blocks.size(); ++b) {
        if (b == currentBlock) continue;
        if (!reachable[(size_t)b]) continue;
        if (!blockTerminated(b)) return false;
    }
    if (!blockTerminated(currentBlock)) {
        ir::Inst in;
        if (retType->isVoid()) {
            in.op = ir::Op::ReturnVoid;
        } else {
            in.op = retType->size() == 1 ? ir::Op::ReturnParamA
                                        : ir::Op::ReturnParamHL;
        }
        emit(std::move(in));
    }

    function.reserved = (1u << (int)ir::Reg::H) |
                        (1u << (int)ir::Reg::L);
    bool contractForcesIX = false;
    for (const ir::Block& bb : function.blocks)
        for (const ir::Inst& ii : bb.insts)
            for (const auto& frc : ii.forced)
                if (frc.second == ir::Reg::IX) contractForcesIX = true;
    if (!opts_.optimize2 && !contractForcesIX)
        function.reserved |= 1u << (int)ir::Reg::IX;
    if (opts_.optimize)
        sinkSingleUseParamLoads(function, paramVregs);
    std::vector<ir::Reg> regs;
    if (!allocateIRWithSpills(function, regs)) return false;
    if (!emitIRFunction(function, regs)) return false;

    return true;
}

std::string CodeGen::asmSubstitute(const std::string& line) {
    std::string out;
    size_t i = 0;
    while (i < line.size()) {
        if (line[i] != '{') {
            out += line[i++];
            continue;
        }
        size_t close = line.find('}', i + 1);
        if (close == std::string::npos) {
            out += line.substr(i);
            break;
        }
        std::string name = line.substr(i + 1, close - i - 1);
        size_t b = name.find_first_not_of(" \t");
        size_t e = name.find_last_not_of(" \t");
        if (b == std::string::npos) name.clear();
        else name = name.substr(b, e - b + 1);

        Symbol* sym = nullptr;
        auto it = asmSymbols_.find(name);
        if (it != asmSymbols_.end()) sym = it->second;
        if (!sym) {
            auto g = sema_.globals().find(name);
            if (g != sema_.globals().end()) sym = g->second;
        }

        if (sym) {
            if (sym->kind == SymKind::EnumConst) out += num(sym->constVal);
            else if (!sym->label.empty()) out += sym->label;
            else out += name;
        } else {
            out += "{" + name + "}";
        }
        i = close + 1;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Type helpers
// ---------------------------------------------------------------------------

Type* CodeGen::naturalType(Expr* e) const {
    if (!e) return nullptr;
    return e->origType ? e->origType : e->type;
}

Type* CodeGen::exprType(Expr* e) const {
    return e ? e->type : nullptr;
}

// ---------------------------------------------------------------------------
// Addresses
// ---------------------------------------------------------------------------

bool CodeGen::lvalueAddrConst(Expr* e, std::string& label, int64_t& off) {
    if (!e) return false;
    switch (e->kind) {
        case ExprKind::Ident:
            if (e->sym && !e->sym->label.empty() &&
                (e->sym->kind == SymKind::Global ||
                 e->sym->kind == SymKind::Local ||
                 e->sym->kind == SymKind::Param)) {
                label = e->sym->label;
                off = 0;
                return true;
            }
            return false;

        case ExprKind::Member: {
            if (e->op != Tok::Dot || !e->field) return false;
            if (!lvalueAddrConst(e->a, label, off)) return false;
            off += (int64_t)e->field->offset;
            return true;
        }

        case ExprKind::Index: {
            if (!e->b || !(e->b->isConst && !e->b->isAddrConst)) return false;
            Type* bt = e->a ? e->a->type : nullptr;
            // Only an array base has a compile-time address. A pointer base
            // must be loaded and dereferenced at run time.
            if (!bt || !bt->isArray()) return false;
            size_t es = 1;
            if (bt && bt->isArray() && bt->base) es = bt->base->size();
            else if (bt && bt->isPtr() && bt->base) es = bt->base->size();
            else if (e->type) es = e->type->size();
            if (!lvalueAddrConst(e->a, label, off)) return false;
            off += e->b->constVal * (int64_t)es;
            return true;
        }

        default:
            return false;
    }
}

Tok CodeGen::baseOp(Tok op) const {
    switch (op) {
        case Tok::PlusEq: return Tok::Plus;
        case Tok::MinusEq: return Tok::Minus;
        case Tok::StarEq: return Tok::Star;
        case Tok::SlashEq: return Tok::Slash;
        case Tok::PercentEq: return Tok::Percent;
        case Tok::AmpEq: return Tok::Amp;
        case Tok::PipeEq: return Tok::Pipe;
        case Tok::CaretEq: return Tok::Caret;
        case Tok::ShlEq: return Tok::Shl;
        case Tok::ShrEq: return Tok::Shr;
        default: return op;
    }
}


// ---------------------------------------------------------------------------
// Operand helpers
// ---------------------------------------------------------------------------

std::string CodeGen::simple16(Expr* e) {
    if (!e) return "";
    if (e->isAddrConst) return reloc(e->constLabel, e->constVal);
    if (e->isConst) return u16num(e->constVal);
    std::string label;
    int64_t off = 0;
    if (lvalueAddrConst(e, label, off)) {
        Type* t = e->sym ? e->sym->type : e->type;
        if (t && t->size() == 2) return memRef(label, off);
    }
    return "";
}

std::string CodeGen::memRef(const std::string& label, int64_t off) {
    if (off == 0) return "(" + label + ")";
    if (off < 0) return "(" + label + "-" + num(-off) + ")";
    return "(" + label + "+" + num(off) + ")";
}

std::string CodeGen::newLabel(const std::string& tag) {
    return "__c8_L_" + currentFunc_ + "_" + tag + "_" +
           std::to_string(labelCounter_++);
}

std::string CodeGen::allocTemp(size_t size) {
    std::string lbl = "__c8_t_" + currentFunc_ + "_" +
                      std::to_string(tempCounter_++);
    temps_.push_back({lbl, size, currentFunc_});
    return lbl;
}

// ---------------------------------------------------------------------------
// Data / BSS
// ---------------------------------------------------------------------------

void CodeGen::emitData() {
    blank();
    raw("; ---------------------------------------------------------------");
    raw("; strings and initialised data");
    raw("; ---------------------------------------------------------------");

    for (const StringLit& s : sema_.strings()) {
        if (!keepLabel(s.label)) continue;
        label(s.label);
        std::string line = "    db ";
        for (size_t i = 0; i < s.bytes.size(); ++i) {
            if (i && (i % 16) == 0) {
                raw(line);
                line = "    db ";
            } else if (i) {
                line += ",";
            }
            line += std::to_string((unsigned)s.bytes[i]);
        }
        if (!s.bytes.empty()) raw(line);
    }

    for (const auto& o : sema_.objects()) {
        if (o->isBss || !keepObject(o.get())) continue;
        label(o->label);
        size_t i = 0;
        while (i < o->size) {
            const DataReloc* rel = nullptr;
            for (const DataReloc& r : o->relocs) {
                if (r.offset == i) { rel = &r; break; }
            }
            if (rel) {
                raw("    dw " + reloc(rel->label, rel->addend));
                i += 2;
                continue;
            }
            size_t next = o->size;
            for (const DataReloc& r : o->relocs) {
                if (r.offset > i && r.offset < next) next = r.offset;
            }
            std::string line = "    db ";
            bool first = true;
            for (size_t j = i; j < next; ++j) {
                if (!first) line += ",";
                line += std::to_string((unsigned)o->bytes[j]);
                first = false;
                if (((j - i + 1) % 16) == 0 && j + 1 < next) {
                    raw(line);
                    line = "    db ";
                    first = true;
                }
            }
            raw(line);
            i = next;
        }
    }

    label("__c8_image_end");
}

void CodeGen::emitBss() {
    blank();
    raw("; ---------------------------------------------------------------");
    raw("; uninitialised data");
    raw("; ---------------------------------------------------------------");
    label("__c8_bss_start");
    label("__c8_exit_sp");
    raw("    ds 2");

    for (const auto& o : sema_.objects()) {
        if (!o->isBss || !keepObject(o.get())) continue;
        label(o->label);
        raw("    ds " + num((int64_t)o->size));
    }

    for (const Temp& t : temps_) {
        if (!keepLabel(t.label)) continue;
        label(t.label);
        raw("    ds " + num((int64_t)t.size));
    }

    label("__c8_rt_mul_a");
    raw("    ds 2");
    label("__c8_rt_cnt");
    raw("    ds 1");
    label("__c8_rt_sign");
    raw("    ds 1");
    label("__c8_bss_end");

    // Tokenized BASIC loader for SAVETAP; it is assembled after the image
    // and is therefore not part of the .bin file.
    std::vector<uint8_t> loader = buildBasicLoader(opts_.origin);
    label("__c8_basic_loader");
    for (size_t i = 0; i < loader.size(); i += 16) {
        std::string line = "    db ";
        for (size_t j = i; j < loader.size() && j < i + 16; ++j) {
            if (j != i) line += ",";
            line += std::to_string((unsigned)loader[j]);
        }
        raw(line);
    }
    label("__c8_basic_loader_end");
}

// ---------------------------------------------------------------------------
// Runtime
// ---------------------------------------------------------------------------

namespace {

const char* const kRuntimeRoutines[] = {
    "__c8_mul8",    "__c8_mul16",   "__c8_divu8",  "__c8_modu8",
    "__c8_divs8",   "__c8_mods8",   "__c8_divu16", "__c8_modu16",
    "__c8_divs16",  "__c8_mods16",  "__c8_memcpy", "__c8_memset",
    "__c8_call_hl", "__c8_call_bc",
};

struct RuntimeDependency {
    const char* routine;
    const char* needs;
};

// "routine" calls "needs", so "needs" has to stay when "routine" stays.
const RuntimeDependency kRuntimeDependencies[] = {
    {"__c8_modu8", "__c8_divu8"},   {"__c8_divs8", "__c8_divu8"},
    {"__c8_mods8", "__c8_divu8"},   {"__c8_modu16", "__c8_divu16"},
    {"__c8_divs16", "__c8_divu16"}, {"__c8_mods16", "__c8_divu16"},
};

} // namespace

bool CodeGen::runtimeUsed(const std::string& name, size_t limit) const {
    for (size_t li = 0; li < limit && li < out_.size(); ++li) {
        const std::string& text = out_[li].text;
        size_t pos = 0;
        while ((pos = text.find(name, pos)) != std::string::npos) {
            size_t end = pos + name.size();
            bool leftOk = pos == 0 ||
                !(std::isalnum((unsigned char)text[pos - 1]) ||
                  text[pos - 1] == '_');
            bool rightOk = end >= text.size() ||
                !(std::isalnum((unsigned char)text[end]) || text[end] == '_');
            if (leftOk && rightOk) return true;
            pos = end;
        }
    }
    return false;
}

void CodeGen::emitRuntime() {
    const size_t start = out_.size();
    emitRuntimeAll();

    // Keep only the routines (and their dependencies) the program calls.
    // This happens for every build; it is not tied to -O.
    std::unordered_map<std::string, bool> used;
    for (const char* name : kRuntimeRoutines) {
        used[name] = runtimeUsed(name, start);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const RuntimeDependency& d : kRuntimeDependencies) {
            if (used[d.routine] && !used[d.needs]) {
                used[d.needs] = true;
                changed = true;
            }
        }
    }

    // Each routine is one contiguous block that starts at its own label.
    struct Block {
        size_t begin;
        size_t end;
        std::string name;
    };
    std::vector<Block> blocks;
    for (size_t i = start; i < out_.size(); ++i) {
        if (out_[i].instruction) continue;
        const std::string& text = out_[i].text;
        for (const char* name : kRuntimeRoutines) {
            if (text == std::string(name) + ":") {
                if (!blocks.empty()) blocks.back().end = i;
                Block b;
                b.begin = i;
                b.end = out_.size();
                b.name = name;
                blocks.push_back(b);
                break;
            }
        }
    }

    std::vector<char> keep(out_.size() - start, 1);
    bool anyKept = false;
    for (const Block& b : blocks) {
        if (used[b.name]) {
            anyKept = true;
            continue;
        }
        for (size_t i = b.begin; i < b.end; ++i) keep[i - start] = 0;
    }
    if (!anyKept) {
        // Nothing from the runtime is referenced: drop the section entirely.
        out_.resize(start);
        return;
    }

    std::vector<AsmLine> filtered;
    filtered.reserve(out_.size());
    for (size_t i = 0; i < out_.size(); ++i) {
        if (i >= start && !keep[i - start]) continue;
        filtered.push_back(out_[i]);
    }
    out_.swap(filtered);
}

void CodeGen::emitRuntimeAll() {
    blank();
    raw("; ---------------------------------------------------------------");
    raw("; runtime");
    raw("; ---------------------------------------------------------------");

    // 8 x 8 -> low 8 bits.
    label("__c8_mul8");
    ins("ld d, a");
    ins("xor a");
    // Fixed eight-step multiplier: no B counter, no loop branch.  The
    // helper only clobbers A/D/E, so callers do not need to save BC.
    for (int i = 0; i < 8; ++i) {
        ins("add a, a");
        ins("sla e");
        const std::string skip =
            "__c8_m8_skip_" + std::to_string(i);
        ins("jr nc, " + skip);
        ins("add a, d");
        label(skip);
    }
    ins("ret");

    // 16 x 16 -> low 16 bits.
    label("__c8_mul16");
    ins("ld (__c8_rt_mul_a), hl");
    if (opts_.optimize) {
        // If the multiplier (DE) is a zero-extended byte, only its eight low
        // bits can contribute.  The IR commutative pass puts a byte operand
        // in DE when one is known; this quick path then avoids eight empty
        // high-byte iterations.
        ins("ld a, d");
        ins("or a");
        ins("ld hl, 0");
        ins("jr nz, __c8_mul16_full");
        // Byte multiplier: move its low byte into D and run eight unrolled
        // steps without a loop counter.  The general path below keeps the
        // full 16-iteration loop.
        ins("ld d, e");
        ins("ld e, 0");
        for (int i = 0; i < 8; ++i) {
            ins("add hl, hl");
            ins("ex de, hl");
            ins("add hl, hl");
            ins("ex de, hl");
            const std::string skip =
                "__c8_m16_skip_" + std::to_string(i);
            ins("jr nc, " + skip);
            ins("push de");
            ins("ld de, (__c8_rt_mul_a)");
            ins("add hl, de");
            ins("pop de");
            label(skip);
        }
        ins("ret");
        label("__c8_mul16_full");
        ins("ld b, 16");
    } else {
        ins("ld hl, 0");
        ins("ld b, 16");
    }
    label("__c8_mul16_loop");
    ins("add hl, hl");
    ins("ex de, hl");
    ins("add hl, hl");
    ins("ex de, hl");
    ins("jr nc, __c8_mul16_skip");
    ins("push de");
    ins("ld de, (__c8_rt_mul_a)");
    ins("add hl, de");
    ins("pop de");
    label("__c8_mul16_skip");
    ins("djnz __c8_mul16_loop");
    ins("ret");

    // Unsigned 8-bit division: A / E -> A quotient, D remainder.
    label("__c8_divu8");
    ins("ld c, a");
    ins("ld d, 0");
    ins("ld b, 8");
    label("__c8_divu8_loop");
    ins("sla c");
    ins("rl d");
    ins("ld a, d");
    ins("sub e");
    ins("jr c, __c8_divu8_skip");
    ins("ld d, a");
    ins("inc c");
    label("__c8_divu8_skip");
    ins("djnz __c8_divu8_loop");
    ins("ld a, c");
    ins("ret");

    label("__c8_modu8");
    ins("call __c8_divu8");
    ins("ld a, d");
    ins("ret");

    // Signed 8-bit division (truncating toward zero).
    label("__c8_divs8");
    ins("ld c, a");
    ins("xor e");
    ins("ld (__c8_rt_sign), a");
    ins("ld a, c");
    ins("bit 7, a");
    ins("jr z, __c8_divs8_a_pos");
    ins("neg");
    label("__c8_divs8_a_pos");
    ins("ld b, a");
    ins("ld a, e");
    ins("bit 7, a");
    ins("jr z, __c8_divs8_b_pos");
    ins("neg");
    label("__c8_divs8_b_pos");
    ins("ld e, a");
    ins("ld a, b");
    ins("call __c8_divu8");
    ins("ld b, a");
    ins("ld a, (__c8_rt_sign)");
    ins("bit 7, a");
    ins("jr z, __c8_divs8_done");
    ins("ld a, b");
    ins("neg");
    ins("ret");
    label("__c8_divs8_done");
    ins("ld a, b");
    ins("ret");

    label("__c8_mods8");
    ins("ld (__c8_rt_sign), a");
    ins("bit 7, a");
    ins("jr z, __c8_mods8_a_pos");
    ins("neg");
    label("__c8_mods8_a_pos");
    ins("ld b, a");
    ins("ld a, e");
    ins("bit 7, a");
    ins("jr z, __c8_mods8_b_pos");
    ins("neg");
    label("__c8_mods8_b_pos");
    ins("ld e, a");
    ins("ld a, b");
    ins("call __c8_divu8");
    ins("ld a, d");
    ins("ld b, a");
    ins("ld a, (__c8_rt_sign)");
    ins("bit 7, a");
    ins("ld a, b");
    ins("ret z");
    ins("neg");
    ins("ret");

    // Unsigned 16-bit division: HL / DE -> HL quotient, BC remainder.
    label("__c8_divu16");
    ins("ld bc, 0");
    ins("ld a, 16");
    ins("ld (__c8_rt_cnt), a");
    label("__c8_divu16_loop");
    ins("add hl, hl");
    ins("rl c");
    ins("rl b");
    ins("push hl");
    ins("ld h, b");
    ins("ld l, c");
    ins("or a");
    ins("sbc hl, de");
    ins("jr c, __c8_divu16_skip");
    ins("ld b, h");
    ins("ld c, l");
    ins("pop hl");
    ins("inc hl");
    ins("jr __c8_divu16_next");
    label("__c8_divu16_skip");
    ins("pop hl");
    label("__c8_divu16_next");
    ins("ld a, (__c8_rt_cnt)");
    ins("dec a");
    ins("ld (__c8_rt_cnt), a");
    ins("jr nz, __c8_divu16_loop");
    ins("ret");

    label("__c8_modu16");
    ins("call __c8_divu16");
    ins("ld h, b");
    ins("ld l, c");
    ins("ret");

    label("__c8_divs16");
    ins("ld a, h");
    ins("xor d");
    ins("ld (__c8_rt_sign), a");
    ins("bit 7, h");
    ins("jr z, __c8_divs16_a_pos");
    ins("xor a");
    ins("sub l");
    ins("ld l, a");
    ins("ld a, 0");
    ins("sbc a, h");
    ins("ld h, a");
    label("__c8_divs16_a_pos");
    ins("bit 7, d");
    ins("jr z, __c8_divs16_b_pos");
    ins("xor a");
    ins("sub e");
    ins("ld e, a");
    ins("ld a, 0");
    ins("sbc a, d");
    ins("ld d, a");
    label("__c8_divs16_b_pos");
    ins("call __c8_divu16");
    ins("ld a, (__c8_rt_sign)");
    ins("bit 7, a");
    ins("ret z");
    ins("xor a");
    ins("sub l");
    ins("ld l, a");
    ins("ld a, 0");
    ins("sbc a, h");
    ins("ld h, a");
    ins("ret");

    label("__c8_mods16");
    ins("ld a, h");
    ins("ld (__c8_rt_sign), a");
    ins("bit 7, h");
    ins("jr z, __c8_mods16_a_pos");
    ins("xor a");
    ins("sub l");
    ins("ld l, a");
    ins("ld a, 0");
    ins("sbc a, h");
    ins("ld h, a");
    label("__c8_mods16_a_pos");
    ins("bit 7, d");
    ins("jr z, __c8_mods16_b_pos");
    ins("xor a");
    ins("sub e");
    ins("ld e, a");
    ins("ld a, 0");
    ins("sbc a, d");
    ins("ld d, a");
    label("__c8_mods16_b_pos");
    ins("call __c8_divu16");
    ins("ld h, b");
    ins("ld l, c");
    ins("ld a, (__c8_rt_sign)");
    ins("bit 7, a");
    ins("ret z");
    ins("xor a");
    ins("sub l");
    ins("ld l, a");
    ins("ld a, 0");
    ins("sbc a, h");
    ins("ld h, a");
    ins("ret");

    // memcpy: HL destination, DE source, BC length.
    label("__c8_memcpy");
    ins("ld a, b");
    ins("or c");
    ins("ret z");
    ins("ex de, hl");          // LDIR copies (HL)->(DE), swap to src/dst
    ins("ldir");
    ins("ret");

    // memset: HL destination, A value, BC length.
    label("__c8_memset");
    ins("ld (hl), a");
    ins("dec bc");
    ins("ld a, b");
    ins("or c");
    ins("ret z");
    ins("ld d, h");
    ins("ld e, l");
    ins("inc de");
    ins("ldir");
    ins("ret");

    // Indirect call helpers.  __c8_call_hl: HL already holds the target.
    // __c8_call_bc: BC holds the target and HL holds a 16-bit argument.
    label("__c8_call_hl");
    ins("jp (hl)");
    label("__c8_call_bc");
    ins("push bc");
    ins("ret");
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

std::string CodeGen::num(int64_t v) const {
    return std::to_string(v);
}

std::string CodeGen::u8num(int64_t v) const {
    return std::to_string((int64_t)((uint64_t)v & 0xFF));
}

std::string CodeGen::u16num(int64_t v) const {
    return std::to_string((int64_t)((uint64_t)v & 0xFFFF));
}

std::string CodeGen::reloc(const std::string& label, int64_t addend) const {
    if (addend == 0) return label;
    if (addend > 0) return label + "+" + num(addend);
    return label + "-" + num(-addend);
}

bool CodeGen::writeOutput(const std::string& path) {
    std::ofstream f(path, std::ios::binary);
    if (!f) {
        diag_.error({}, "cannot open output file '" + path + "'");
        return false;
    }
    for (const AsmLine& line : out_) f << line.text << "\n";
    return true;
}

} // namespace c8
