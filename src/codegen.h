#pragma once

#include "ir.h"
#include "sema.h"
#include "opt.h"
#include <unordered_map>

namespace c8 {

// Address of the BASIC program area on a freshly started 48K Spectrum, and
// the space the tokenized loader needs below the program image.
constexpr int kBasicProgStart = 23755;
constexpr int kBasicReserve = 300;
constexpr int kBasicLoaderBytes = 36;
constexpr int kMinOrigin =
    kBasicProgStart + kBasicLoaderBytes + kBasicReserve;

class CodeGen {
public:
    CodeGen(Sema& sema, Diagnostics& diag, Options opts);
    bool emit(const std::vector<TopDecl*>& tops, const std::string& asmPath);
    const OptimizeStats& optimizeStats() const { return optStats_; }

private:
    struct Temp {
        std::string label;
        size_t size = 0;
        std::string owner;
    };

    void collectSymbolInfo(Stmt* s, std::unordered_map<Symbol*, int>& counts,
                           std::unordered_set<Symbol*>& taken,
                           std::vector<Symbol*>& locals,
                           std::unordered_set<Symbol*>& seenLocals);
    void collectSymbolInfoExpr(Expr* e,
                               std::unordered_map<Symbol*, int>& counts,
                               std::unordered_set<Symbol*>& taken);

    // Program structure.
    void emitHeader();
    void emitEntry();
    void emitFunction(TopDecl* td, Declarator* d);
    struct CountedCopyLoop {
        Symbol* dst = nullptr;
        Symbol* src = nullptr;
        Symbol* counter = nullptr;
        int64_t count = 0;
    };
    bool matchCountedLoopHeader(Stmt* loop, Symbol*& counter, int64_t& count,
                                std::vector<Stmt*>& bodyStmts,
                                bool allowWide = false) const;
    bool matchCountedCopyLoop(Stmt* loop, CountedCopyLoop& out) const;
    bool tryEmitCountedCopyFunction(TopDecl* td, Symbol* fn);
    bool tryEmitCountedFillFunction(TopDecl* td, Symbol* fn);
    bool tryEmitByteFunction(TopDecl* td, Symbol* fn);
    bool tryEmitWordFunction(TopDecl* td, Symbol* fn);
    bool emitIRFunction(const ir::Function& function,
                        const std::vector<ir::Reg>& assignment);
    bool allocateIRWithSpills(ir::Function& function,
                              std::vector<ir::Reg>& assignment);
    bool spillLiveAroundAsm(ir::Function& function);
    bool foldIRConstants(ir::Function& function);
    bool foldIRExpressions(ir::Function& function);
    bool foldIRCommutative(ir::Function& function);
    bool foldIRMoves(ir::Function& function);
    bool foldIRStrengthReduce(ir::Function& function);
    bool foldIRByteExtracts(ir::Function& function);
    bool foldPostIncrements(ir::Function& function);
    bool foldPointerPostIncrement(ir::Function& function);
    bool foldIncDecBranches(ir::Function& function);
    bool foldImm16Moves(ir::Function& function);
    bool foldImm16Arithmetic(ir::Function& function);
    bool foldHotPairClobberSave(ir::Function& function);
    bool foldDjnzCounterSave(ir::Function& function,
                             bool* changedOut = nullptr);
    bool foldTempCopyForward(ir::Function& function);
    bool foldLoadResultMoves(ir::Function& function);
    bool foldCallArgStores(ir::Function& function);
    void collectAsmSymbols(Stmt* s, std::unordered_map<std::string, Symbol*>& out);
    void emitData();
    void emitBss();
    void emitRuntime();
    void emitRuntimeAll();
    bool runtimeUsed(const std::string& name, size_t limit) const;
    bool writeOutput(const std::string& path);
    size_t bssSize() const;
    void coalesceOptimizedTemps();

    // -D: keep only symbols reachable from main.
    void computeKeptLabels(const std::vector<AsmLine>& code);
    bool keepObject(const Object* o) const;
    bool keepLabel(const std::string& label) const;

    // Small helpers shared by the IR backends.
    Type* naturalType(Expr* e) const;
    Type* exprType(Expr* e) const;
    Tok baseOp(Tok op) const;
    std::string simple16(Expr* e);
    bool lvalueAddrConst(Expr* e, std::string& label, int64_t& off);
    std::string memRef(const std::string& label, int64_t off);
    std::string newLabel(const std::string& tag);
    std::string allocTemp(size_t size);

    std::string num(int64_t v) const;
    std::string u8num(int64_t v) const;
    std::string u16num(int64_t v) const;
    std::string reloc(const std::string& label, int64_t addend) const;
    std::string asmSubstitute(const std::string& line);

    void label(const std::string& s) { out_.push_back({s + ":", false}); }
    void ins(const std::string& s);
    void raw(const std::string& s) { out_.push_back({s, false}); }
    void blank() { out_.push_back({"", false}); }

    Sema& sema_;
    Diagnostics& diag_;
    Options opts_;
    std::vector<AsmLine> out_;
    OptimizeStats optStats_;
    bool usesIX_ = false;
    std::string asmPath_;
    std::string binName_;
    std::string tapName_;
    std::string currentFunc_ = "top";
    int labelCounter_ = 0;
    int tempCounter_ = 0;
    std::vector<Temp> temps_;
    std::unordered_map<std::string, Symbol*> asmSymbols_;
    std::unordered_set<Symbol*> reachable_;
    std::unordered_set<std::string> keptLabels_;
    bool returnParamOnly_ = false;
};

} // namespace c8
