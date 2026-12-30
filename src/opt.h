#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace c8 {

// One line of the emitted assembler.  Only lines produced by CodeGen::ins()
// are marked as instructions; labels, comments, data and inline asm are not,
// so the optimizer never rewrites something it does not understand.
struct AsmLine {
    std::string text;
    bool instruction = false;
    // For generated calls: the registers actually read and written according
    // to the C8 ABI.  Unknown/external calls leave callKnown false and keep
    // the conservative "uses everything" treatment.
    uint32_t callUse = 0;
    uint32_t callDef = 0;
    bool callKnown = false;
    // Raw instruction emitted from an explicit asm(spec) block.  Its
    // register effect comes from the contract, so the wrapper must not feed
    // the opaque text to the heuristic instruction scanner.
    bool asmContract = false;
    uint32_t asmDef = 0;
};

struct OptimizeStats {
    size_t rewrites = 0;       // number of applied rewrite rules
    size_t removed = 0;        // instructions or bytes removed
    size_t jrConversions = 0;  // jp -> jr conversions
};

// One compiler-generated BSS temporary.  Slots are private to their owning
// function, so only slots of one owner may be assigned the same address.
struct TempSlotInfo {
    std::string label;
    std::string owner;
    size_t size = 0;
};

// Peephole pass over the generated assembler.  It removes redundant
// loads/stores, duplicate returns, jumps to the following label and dead code
// after an unconditional transfer, turns tail calls into jumps, and shortens
// "jp" to "jr" where the target is provably inside the relative range.
// Stores into slots named by "droppableStores" that are immediately followed
// by a return are removed: those slots are not observable after the call.
// "foldableStores" names non-volatile automatic local/parameter slots whose
// stores may be removed once the final assembly no longer mentions the label.
// When functionBody is true, the pass runs on one function body before the
// callee-save wrapper is inserted: tail calls and jp->jr shortening are
// deferred, and BSS/slot cleanup is skipped.
std::vector<AsmLine> optimizeAssembly(
    std::vector<AsmLine> lines, OptimizeStats& stats,
    const std::unordered_set<std::string>& droppableStores,
    const std::unordered_set<std::string>& foldableStores,
    bool functionBody = false);

// Replace a straight-line save/restore between register pairs with push/pop
// of the saved pair when the backup pair is dead after the restore.  The same
// save/restore through the pair's only temporary memory slot becomes push/pop
// as well.  A short save of A through B/C/D/E becomes push af/pop af when that
// pair has no other uses.  These rules free pairs from the callee-save wrapper
// and shorten the save sequence.  The range [begin, end) belongs to one
// function; end is updated if lines are removed.  allowByteSave is false for
// main, which has no callee-save wrapper to benefit from freeing a pair.
bool foldStackTemporaries(std::vector<AsmLine>& lines, size_t begin,
                          size_t& end, bool allowByteSave);

// Parse one generated/raw assembly instruction and report its register
// effects.  Returns false for an unknown form; callers must then be
// conservative.
bool instructionRegisterEffects(const std::string& text, uint32_t& use,
                                uint32_t& def);
int instructionSizeBytes(const std::string& text);

// Give temporary slots of one function and one size the same address when
// their live ranges do not overlap.
void coalesceTempSlots(std::vector<AsmLine>& lines,
                       std::vector<TempSlotInfo>& slots);

} // namespace c8
