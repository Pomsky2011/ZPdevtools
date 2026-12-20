// zpcc - LLVM/clang-based C compiler for the DEF88186 CPU (ZeroPoint Fantasy Console)
//
// This is the "modern" companion to def88186cc.  Where def88186cc is a small,
// self-contained, DOS-portable C compiler, zpcc leans on a full clang/LLVM
// front end for fast, standards-accurate parsing and then lowers the resulting
// LLVM IR to DEF88186 assembly that the cpuasm assembler accepts.
//
// Pipeline:
//     input.c --clang(--target=msp430 -emit-llvm -O0)--> input.ll
//     input.ll --zpcc backend--> input.asm --cpuasm--> input.bin
//
// The MSP430 target is used purely as a 16-bit data-layout model: it gives us
// 16-bit int and 16-bit pointers, an exact match for the DEF88186's 16-bit
// programming model.  We never use LLVM's MSP430 code generator; zpcc walks the
// IR itself and emits DEF88186 mnemonics.
//
// ABI (identical to def88186cc so the two toolchains interoperate):
//     - 16-bit mode (REP #$30)
//     - first three arguments in A, X, Y; remaining args pushed right-to-left
//     - return value in A
//     - each function allocates a fixed-size stack frame in its prologue and
//       leaves S untouched for the body, so locals stay addressable as off,S.
//
// Supported IR subset (clang -O0): alloca, load, store, getelementptr,
// add/sub/mul/[us]div/[us]rem, and/or/xor, shl/lshr/ashr, icmp, br, ret, call,
// zext/sext/trunc/bitcast/ptrtoint/inttoptr, select, switch, memcpy/memset, and
// integer/pointer globals.  Unsupported constructs are reported with a clear
// diagnostic and no output file is left behind.
//
// Memory model: a pointer is a 16-bit offset into bank $80, the bank holding the stack and all data; a load or
// store through one is LDA/STA $800000,X (byte accesses in 8-bit mode), independent of the data bank register.
// Globals live in ROM (bank $00): they can be read by name (a global array indexed in place, a constant table),
// but their address cannot be used as a pointer value (it would be mistaken for a bank-$80 address) and they
// cannot be written - both are reported as errors.

#include "llvm/ADT/BitVector.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/GetElementPtrTypeIterator.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>

using namespace llvm;

namespace {

// ---------------------------------------------------------------------------
// Output helpers
// ---------------------------------------------------------------------------
static FILE *out = nullptr;
static bool hadError = false;

static void emit(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(out, fmt, ap);
  va_end(ap);
}

static void backendError(const std::string &msg) {
  fprintf(stderr, "zpcc: error: %s\n", msg.c_str());
  hadError = true;
}

// The global a pointer expression is rooted at (through GEPs and casts), or null.  Such a pointer addresses ROM.
static const GlobalVariable *rootGlobal(const Value *V) {
  V = V->stripPointerCasts();
  while (auto *GEP = dyn_cast<GEPOperator>(V))
    V = GEP->getPointerOperand()->stripPointerCasts();
  return dyn_cast<GlobalVariable>(V);
}

// clang's hoisted copy of a local initialiser (char s[] = "hello"; int t[3] = {1,2,3};): private, constant, named __const.*.
// At -O1 and up its address is used directly (walked by a loop, merged by a PHI, handed to an inlined callee), where at -O0
// the local array was a frame copy of it. Such a global is copied into the function's frame on entry and its address is
// that of the copy, which is exactly what the source meant.
static std::set<const GlobalVariable *> g_framedGlobals;
static bool isFramedKind(const GlobalVariable &GV) {
  return GV.isConstant() && GV.hasPrivateLinkage() && GV.getName().starts_with("__const.");
}

// The only ways a global's address may be used: as the pointer of a load, as the source of a copy, or as the base of a
// GEP / cast that is itself used that way.  Anything else would let a bank-$00 address masquerade as a bank-$80
// pointer; a store into one would write ROM.
static void checkGlobalUses(const GlobalVariable &GV) {
  std::vector<const Value *> work;
  std::set<const Value *> seen;
  work.push_back(&GV);
  while (!work.empty()) {
    const Value *V = work.back();
    work.pop_back();
    if (!seen.insert(V).second) continue;
    for (const Use &U : V->uses()) {
      const User *Usr = U.getUser();
      if (isa<LoadInst>(Usr)) continue;
      if (isa<GEPOperator>(Usr) && U.getOperandNo() == 0) { work.push_back(Usr); continue; }
      if (auto *CE = dyn_cast<ConstantExpr>(Usr)) {
        if (CE->getOpcode() == Instruction::BitCast || CE->getOpcode() == Instruction::AddrSpaceCast) {
          work.push_back(Usr);
          continue;
        }
      }
      if (isa<BitCastInst>(Usr) || isa<AddrSpaceCastInst>(Usr)) { work.push_back(Usr); continue; }
      if (auto *MT = dyn_cast<MemTransferInst>(Usr)) {
        if (U.get() == MT->getRawSource()) continue;
      }
      // passed to a callee that only reads through it and does not keep it: the call site copies the data into its frame
      if (auto *CB = dyn_cast<CallBase>(Usr)) {
        if (GV.isConstant() && CB->isArgOperand(&U) && isa<Constant>(U.get()) &&
            CB->paramHasAttr(CB->getArgOperandNo(&U), Attribute::ReadOnly) &&
            CB->doesNotCapture(CB->getArgOperandNo(&U)))
          continue;
      }
      if (isa<StoreInst>(Usr)) {
        if (U.getOperandNo() == 1) {
          backendError("store to global '" + GV.getName().str() +
                       "': globals live in ROM and are read-only (there is no writable data segment yet)");
          return;
        }
      }
      if (isFramedKind(GV)) { g_framedGlobals.insert(&GV); return; }
      backendError("the address of global '" + GV.getName().str() +
                   "' is used as a pointer value; ROM data cannot be reached through pointers "
                   "(read it by name, or copy it into a local array)");
      return;
    }
  }
}

// ---------------------------------------------------------------------------
// Per-function lowering state
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Constant expressions
// ---------------------------------------------------------------------------
// The integer a constant evaluates to (modulo 2^32), when it is plain arithmetic on integers and null: what clang's
// folding leaves behind at -O1 and up, e.g. getelementptr (i8, inttoptr (i16 16384 to ptr), i16 4).  An address of a
// global is not a number (it is a label); callers handle that separately.
static bool evalConst(const Constant *C, const DataLayout &DL, uint32_t &out) {
  if (auto *CI = dyn_cast<ConstantInt>(C)) { out = (uint32_t)CI->getZExtValue(); return true; }
  if (isa<ConstantPointerNull>(C) || isa<UndefValue>(C) || C->isNullValue()) { out = 0; return true; }
  auto *CE = dyn_cast<ConstantExpr>(C);
  if (!CE) return false;
  switch (CE->getOpcode()) {
  case Instruction::IntToPtr:
  case Instruction::PtrToInt:
  case Instruction::BitCast:
  case Instruction::ZExt:
  case Instruction::AddrSpaceCast:
    return evalConst(CE->getOperand(0), DL, out);
  case Instruction::Trunc: {
    uint32_t v;
    if (!evalConst(CE->getOperand(0), DL, v)) return false;
    unsigned bits = CE->getType()->getIntegerBitWidth();
    out = bits >= 32 ? v : (v & ((1u << bits) - 1));
    return true;
  }
  case Instruction::GetElementPtr: {
    auto *GEP = cast<GEPOperator>(CE);
    uint32_t base;
    if (!evalConst(cast<Constant>(GEP->getPointerOperand()), DL, base)) return false;
    APInt acc(16, 0);
    if (!GEP->accumulateConstantOffset(DL, acc))
      return false;
    out = (uint32_t)((base + (uint32_t)acc.getSExtValue()) & 0xFFFF);
    return true;
  }
  case Instruction::Add:
  case Instruction::Sub:
  case Instruction::Mul:
  case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor:
  case Instruction::Shl: {
    uint32_t a, b;
    if (!evalConst(CE->getOperand(0), DL, a) || !evalConst(CE->getOperand(1), DL, b)) return false;
    switch (CE->getOpcode()) {
    case Instruction::Add: out = a + b; break;
    case Instruction::Sub: out = a - b; break;
    case Instruction::Mul: out = a * b; break;
    case Instruction::And: out = a & b; break;
    case Instruction::Or:  out = a | b; break;
    case Instruction::Xor: out = a ^ b; break;
    default:               out = b >= 32 ? 0 : (a << b); break;
    }
    return true;
  }
  default:
    return false;
  }
}

// ---------------------------------------------------------------------------
// Far functions (code in other cartridge banks)
// ---------------------------------------------------------------------------
// A function is FAR if it is marked  __attribute__((section(".bankN")))  (the attribute survives onto declarations, so
// a header's prototype marks it for every caller) or the module is compiled with --bank N and defines it.  A far
// function is called with CALL (a 3-byte return address, so a NOP follows the CALL: RTL resumes one byte late), ends in
// RTL, and finds its stack arguments one byte further up.  .bank0 is a far function in bank 0.  Every other function is
// near: JSR / RTS, in bank 0.  A far function in bank N > 0 reaches near code and the runtime helpers (RTS routines in
// bank 0) with JSRF, which cpuasm turns into a CALL to a JSR/RTL stub.
static int g_bank = -1;                 // --bank N: every function this module defines is far, in bank N

static int farBankOf(const Function &F) {
  if (F.hasSection()) {
    StringRef sec = F.getSection();
    if (sec.starts_with(".bank")) {
      long long n = 0;
      if (sec.drop_front(5).getAsInteger(0, n) || n < 0 || n > 127) {
        backendError("bad section '" + sec.str() + "' on " + F.getName().str() +
                     ": expected \".bankN\" with N a cartridge bank, 0-127");
        return -1;
      }
      return (int)n;
    }
  }
  if (g_bank >= 0 && !F.isDeclaration()) return g_bank;
  return -1;
}

struct FnLower {
  Function &F;
  const DataLayout &DL;
  std::map<const Value *, int> slot;   // frame byte offset for a value's storage
  std::map<const BasicBlock *, int> blockId;
  std::map<std::pair<const BasicBlock *, const BasicBlock *>, int> edgeLabel;
  std::vector<std::pair<const BasicBlock *, const BasicBlock *>> edgeList;
  int frameSize = 0;                   // total frame bytes (word aligned)
  int labelCounter = 0;
  int spDelta = 0;                     // extra bytes currently pushed (call setup)
  int nRegArgs = 0;                    // register words pushed by the prologue (PHY/PHX/PHA); a long is two
  std::vector<int> argReg;             // first register word of each argument, or -1 when it is on the stack
  int extraSize = 0;                   // frame bytes the prologue allocates below those pushes
  int scratch0 = 0, scratch1 = 0, scratch2 = 0;   // frame slots standing in for memory temporaries
  int saveD = 0;                       // frame slot holding D across a load/store through a pointer
  std::string fnName;
  int selfBank = -1;                   // the bank this function is far in, or -1 when it is near
  std::map<std::pair<const CallBase *, unsigned>, int> romArgSlot;   // frame copy of a ROM global passed to a call
  std::map<const GlobalVariable *, int> frameGlobal;   // framed-kind globals this function uses -> frame slot of their copy
  std::map<const Value *, int> romAddr;       // while a call is set up: the frame slot (+ offset) that stands for the ROM address
  std::map<const PHINode *, int> phiTmp;      // staging slots for a block whose PHIs read each other (parallel copy)
  std::set<const BasicBlock *> phiHazard;     // blocks with such a PHI: their edge copies go through the staging slots

  FnLower(Function &Fn, const DataLayout &Layout) : F(Fn), DL(Layout) {
    fnName = F.getName().str();
    selfBank = farBankOf(F);
  }

  bool selfFar() const { return selfBank >= 0; }
  int callerBank() const { return selfFar() ? selfBank : 0; }
  int retBytes() const { return selfFar() ? 4 : 3; }   // offset of the first stack argument past the frame

  // A call to a near routine (RTS): JSR in bank 0, JSRF (a stub in the routine's bank) from any other bank.
  void emitNearCall(const std::string &name) {
    emit("    %s %s\n", callerBank() == 0 ? "JSR" : "JSRF", name.c_str());
  }

  int newLabel() { return labelCounter++; }

  static int roundWord(int n) { return (n + 1) & ~1; }

  // Words a value of this type occupies: everything up to 16 bits (and pointers) is one, i32 is two (A = low, X =
  // high in registers, low word first in memory). Wider integers are not supported - say so instead of truncating.
  int wordsOf(Type *T) {
    if (auto *IT = dyn_cast<IntegerType>(T)) {
      unsigned bw = IT->getBitWidth();
      if (bw <= 16) return 1;
      if (bw <= 32) return 2;
      backendError("integer wider than 32 bits (i" + std::to_string(bw) + ") in " + fnName);
    }
    return 1;
  }
  int wordsOf(const Value *V) { return wordsOf(V->getType()); }

  // The frame is [S+1 .. S+frameSize] once the prologue has run (S points at the next free byte, so the top of the
  // stack is S+1, not S+0), lowest address first:  extra area (allocas, temporaries, copies of stack arguments),
  // then the register arguments the prologue pushed (arg0 lowest).  A slot offset is a byte offset from S+1.
  //
  // Operand for "off,S": the slot plus the 1 that S points below the stack top, plus whatever call setup has pushed.
  // "n,S" has a one-byte operand: a frame (every SSA value has its own slot) plus pushed arguments past 255 bytes
  // cannot be addressed, and the assembler would refuse it - say why instead.
  mutable bool spReported = false;
  int sp(int slotOff) const {
    int n = slotOff + 1 + spDelta;
    if (n > 255 && !spReported) {
      spReported = true;
      backendError("function " + fnName + " needs more than 255 bytes of stack frame (zpcc gives every value its "
                   "own slot); split the function up");
    }
    return n;
  }

  // Give each value in `vals` a frame slot, letting values that are never live at the same time share one.  Liveness is
  // the usual block-level dataflow (a value used by a PHI is live at the end of the incoming block); a value's interval
  // is then the span, in layout order, from its definition to its last use or the last block it is live out of, which
  // loops stretch correctly because a value live around a back edge is live-out of the latch.  Two values share only if
  // one's last use is strictly before the other's definition (an instruction reads all its operands before it writes
  // its result, but that is not relied on).
  void shareSlots(std::vector<Instruction *> &vals, int &off) {
    const unsigned N = (unsigned)vals.size();
    if (!N) return;
    std::map<const Value *, unsigned> idx;
    for (unsigned i = 0; i < N; ++i) idx[vals[i]] = i;
    std::map<const BasicBlock *, unsigned> bid;
    std::vector<const BasicBlock *> blocks;
    std::map<const Instruction *, int> pos;
    std::vector<int> bstart, bend;
    int p = 0;
    for (BasicBlock &BB : F) {
      bid[&BB] = (unsigned)blocks.size();
      blocks.push_back(&BB);
      bstart.push_back(p);
      for (Instruction &I : BB) pos[&I] = p++;
      bend.push_back(p - 1);
    }
    const unsigned NB = (unsigned)blocks.size();
    std::vector<BitVector> use(NB, BitVector(N)), def(NB, BitVector(N)), endUse(NB, BitVector(N)),
        liveIn(NB, BitVector(N)), liveOut(NB, BitVector(N));
    std::vector<int> start(N), end(N);
    for (unsigned i = 0; i < N; ++i) start[i] = end[i] = pos[vals[i]];
    auto touch = [&](unsigned i, int at) {
      if (at < start[i]) start[i] = at;
      if (at > end[i]) end[i] = at;
    };
    for (unsigned b = 0; b < NB; ++b) {
      for (const Instruction &I : *blocks[b]) {
        // loadToA looks through no-op pointer casts, so a use of such a cast reads the value underneath at the
        // user's position: count both as used there.
        if (auto *Ph = dyn_cast<PHINode>(&I)) {
          for (unsigned k = 0; k < Ph->getNumIncomingValues(); ++k) {
            const Value *in = Ph->getIncomingValue(k);
            unsigned pb = bid[Ph->getIncomingBlock(k)];
            for (const Value *v : {in, in->stripPointerCastsSameRepresentation()}) {
              auto it = idx.find(v);
              if (it == idx.end()) continue;
              endUse[pb].set(it->second);
              touch(it->second, bend[pb]);
            }
          }
          continue;
        }
        for (const Value *op : I.operands()) {
          for (const Value *v : {op, op->stripPointerCastsSameRepresentation()}) {
            auto it = idx.find(v);
            if (it == idx.end()) continue;
            if (!def[b].test(it->second)) use[b].set(it->second);
            touch(it->second, pos[&I]);
          }
        }
        auto self = idx.find(&I);
        if (self != idx.end()) def[b].set(self->second);
      }
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (unsigned b = NB; b-- > 0;) {
        BitVector out = endUse[b];
        for (const BasicBlock *S : successors(blocks[b])) out |= liveIn[bid[S]];
        BitVector in = out;
        in.reset(def[b]);
        in |= use[b];
        if (in != liveIn[b] || out != liveOut[b]) { liveIn[b] = in; liveOut[b] = out; changed = true; }
      }
    }
    for (unsigned b = 0; b < NB; ++b) {
      for (unsigned i : liveIn[b].set_bits()) { touch(i, bstart[b]); }
      for (unsigned i : liveOut[b].set_bits()) { touch(i, bend[b]); }
    }
    // linear scan over the intervals, by start
    std::vector<unsigned> order(N);
    for (unsigned i = 0; i < N; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](unsigned a, unsigned b) {
      return start[a] != start[b] ? start[a] < start[b] : a < b;
    });
    struct Act { int end, off, size; };
    std::vector<Act> active;
    std::vector<int> pool2, pool4;
    for (unsigned i : order) {
      for (size_t k = 0; k < active.size();) {
        if (active[k].end < start[i]) {
          (active[k].size == 2 ? pool2 : pool4).push_back(active[k].off);
          active[k] = active.back();
          active.pop_back();
        } else {
          ++k;
        }
      }
      const int size = 2 * wordsOf(vals[i]);
      std::vector<int> &pool = size == 2 ? pool2 : pool4;
      int at;
      if (!pool.empty()) { at = pool.back(); pool.pop_back(); }
      else { at = off; off += size; }
      slot[vals[i]] = at;
      active.push_back({end[i], at, size});
    }
  }

  // Assign a frame slot to every alloca (its storage) and value-producing instruction, then the arguments.
  void assignSlots() {
    int off = 0;
    scratch0 = off; off += 2;
    scratch1 = off; off += 2;
    scratch2 = off; off += 2;
    saveD = off;    off += 2;
    // Register assignment: a 32-bit argument takes two of A, X, Y; once one does not fit, it and every later
    // argument is on the stack. Stack arguments are copied into the frame by the prologue.
    nRegArgs = 0;
    bool onStack = false;
    argReg.assign(F.arg_size(), -1);
    for (Argument &A : F.args()) {
      int w = wordsOf(&A);
      if (!onStack && nRegArgs + w <= 3) {
        argReg[A.getArgNo()] = nRegArgs;
        nRegArgs += w;
      } else {
        onStack = true;
        slot[&A] = off;
        off += 2 * w;
      }
    }
    std::vector<Instruction *> shared;      // values that may share a frame slot with others that are not live together
    for (BasicBlock &BB : F) {
      for (Instruction &I : BB) {
        if (auto *AI = dyn_cast<AllocaInst>(&I)) {
          uint64_t bytes =
              DL.getTypeAllocSize(AI->getAllocatedType()).getFixedValue();
          if (auto *cnt = dyn_cast<ConstantInt>(AI->getArraySize()))
            bytes *= cnt->getZExtValue();
          if (bytes < 2)
            bytes = 2;
          slot[AI] = off;
          off += roundWord((int)bytes);
          continue;
        }
        if (I.getType()->isVoidTy() || isDead(I)) continue;
        if (auto *Ph = dyn_cast<PHINode>(&I)) {      // written on the incoming edges: keeps a slot of its own
          slot[Ph] = off;
          off += 2 * wordsOf(Ph);
          for (Value *in : Ph->incoming_values())
            if (auto *ip = dyn_cast<PHINode>(in))
              if (ip != Ph && ip->getParent() == Ph->getParent()) phiHazard.insert(Ph->getParent());
          continue;
        }
        shared.push_back(&I);
      }
    }
    for (BasicBlock &BB : F)                    // ROM globals handed to calls get a RAM copy in this frame
      for (Instruction &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          for (unsigned i = 0; i < CI->arg_size(); ++i)
            if (const GlobalVariable *g = romArgGlobal(CI, i)) {
              romArgSlot[{CI, i}] = off;
              off += roundWord((int)DL.getTypeAllocSize(g->getValueType()).getFixedValue());
            }
    if (!g_framedGlobals.empty())               // copies of hoisted local initialisers this function reaches
      for (BasicBlock &BB : F)
        for (Instruction &I : BB)
          for (Value *op : I.operands()) {
            if (!isa<Constant>(op)) continue;
            const GlobalVariable *g = rootGlobal(op);
            if (g && g_framedGlobals.count(g) && !frameGlobal.count(g)) {
              frameGlobal[g] = off;
              off += roundWord((int)DL.getTypeAllocSize(g->getValueType()).getFixedValue());
            }
          }
    for (const BasicBlock *BB : phiHazard)
      for (const PHINode &Ph : BB->phis())
        if (hasSlot(&Ph)) { phiTmp[&Ph] = off; off += 2 * wordsOf(&Ph); }
    shareSlots(shared, off);
    extraSize = roundWord(off);
    for (Argument &A : F.args())
      if (argReg[A.getArgNo()] >= 0)
        slot[&A] = extraSize + 2 * argReg[A.getArgNo()];
    frameSize = extraSize + 2 * nRegArgs;
  }

  // An instruction nothing uses and that does nothing else (clang -O0 leaves e.g. a dead 'zext i1 to i64' behind a
  // conditional expression): no slot, no code, and no complaint about a type it never really computes.
  static bool isDead(const Instruction &I) {
    return I.use_empty() && !I.mayHaveSideEffects() && !I.isTerminator() && !isa<AllocaInst>(I);
  }

  bool hasSlot(const Value *V) const { return slot.count(V) != 0; }
  int slotOf(const Value *V) const { return slot.at(V); }

  // -------------------------------------------------------------------------
  // Loading operands into A
  // -------------------------------------------------------------------------

  // Emit code that leaves the *value* of V in the A register.
  void loadToA(Value *V) {
    if (!romAddr.empty()) {
      auto it = romAddr.find(V);
      if (it != romAddr.end()) {
        emit("    TSC\n");
        emit("    CLC\n");
        emit("    ADC #$%04X       ; address of the frame copy of ROM data\n", sp(it->second) & 0xFFFF);
        return;
      }
    }
    if (!frameGlobal.empty() && isa<Constant>(V)) {
      if (const GlobalVariable *g = rootGlobal(V)) {
        auto it = frameGlobal.find(g);
        if (it != frameGlobal.end()) {
          long off = 0;
          if (auto *GEP = dyn_cast<GEPOperator>(V->stripPointerCasts())) {
            APInt acc(16, 0);
            if (GEP->accumulateConstantOffset(DL, acc)) off = acc.getSExtValue();
          }
          emit("    TSC\n");
          emit("    CLC\n");
          emit("    ADC #$%04X       ; address of the frame copy of %s\n", sp(it->second + (int)off) & 0xFFFF, g->getName().str().c_str());
          return;
        }
      }
    }
    V = V->stripPointerCastsSameRepresentation();
    if (auto *CI = dyn_cast<ConstantInt>(V)) {
      emit("    LDA #$%04X\n", (unsigned)(CI->getZExtValue() & 0xFFFF));
      if (wordsOf(V) == 2)
        emit("    LDX #$%04X\n", (unsigned)((CI->getZExtValue() >> 16) & 0xFFFF));
      return;
    }
    if (isa<ConstantPointerNull>(V)) {
      emit("    LDA #$0000\n");
      return;
    }    if (isa<UndefValue>(V)) {            // undef / poison: any value will do
      emit("    LDA #$0000\n");
      if (wordsOf(V) == 2) emit("    LDX #$0000\n");
      return;
    }
    if (auto *GV = dyn_cast<GlobalValue>(V)) {
      // Address of a global is its label.
      emit("    LDA #%s\n", GV->getName().str().c_str());
      return;
    }
    if (auto *AI = dyn_cast<AllocaInst>(V)) {
      // The value of an alloca is the address of its storage: S + off.
      int off = sp(slotOf(AI));
      emit("    TSC\n");
      emit("    CLC\n");
      emit("    ADC #$%04X\n", off & 0xFFFF);
      return;
    }
    if (auto *CE = dyn_cast<ConstantExpr>(V)) {
      uint32_t cv;
      if (evalConst(CE, DL, cv)) {           // plain arithmetic on integers and null: a number
        emit("    LDA #$%04X\n", cv & 0xFFFF);
        if (wordsOf(V) == 2)
          emit("    LDX #$%04X\n", (cv >> 16) & 0xFFFF);
        return;
      }
      // Fold a constant getelementptr / cast on a global into label+offset.
      APInt acc(16, 0);
      Value *base = V;
      if (CE->getOpcode() == Instruction::GetElementPtr) {
        auto *GEP = cast<GEPOperator>(CE);
        if (GEP->accumulateConstantOffset(DL, acc)) {
          base = GEP->getPointerOperand()->stripPointerCasts();
          if (auto *GV = dyn_cast<GlobalValue>(base)) {
            long o = acc.getSExtValue();
            emit("    LDA #%s\n", GV->getName().str().c_str());
            if (o) {                       // the assembler has no label+offset operand: add the offset here
              emit("    CLC\n");
              emit("    ADC #$%04X\n", (unsigned)(o & 0xFFFF));
            }
            return;
          }
        }
      }
      backendError("unsupported constant expression in " + fnName);
      emit("    LDA #$0000\n");
      return;
    }
    if (hasSlot(V)) {
      if (wordsOf(V) == 2) {
        emit("    LDA %d,S\n", sp(slotOf(V)) + 2);
        emit("    TAX\n");
      }
      emit("    LDA %d,S\n", sp(slotOf(V)));
      return;
    }
    backendError("cannot load operand in " + fnName);
    emit("    LDA #$0000\n");
  }

  // Store A into the slot of a value-producing instruction.
  void storeAToResult(Instruction *I) {
    if (I->getType()->isVoidTy())
      return;
    emit("    STA %d,S\n", sp(slotOf(I)));
    if (wordsOf(I) == 2) {
      emit("    TXA\n");
      emit("    STA %d,S\n", sp(slotOf(I)) + 2);
    }
  }

  // Compute the effective address of a pointer operand into A.
  void addressToA(Value *Ptr) {
    if (auto *AI = dyn_cast<AllocaInst>(Ptr->stripPointerCasts())) {
      int off = sp(slotOf(AI));
      emit("    TSC\n");
      emit("    CLC\n");
      emit("    ADC #$%04X\n", off & 0xFFFF);
      return;
    }
    loadToA(Ptr); // already an address-valued operand
  }

  // -------------------------------------------------------------------------
  // Instruction lowering
  // -------------------------------------------------------------------------
  void lowerAlloca(AllocaInst *) {
    // Storage reserved in the frame; nothing to emit.
  }

  // Bytes a loaded/stored value occupies: 1 (i8 and narrower), 2 (i16, pointers) or 4 (i32).
  int accessBytes(Type *T) {
    if (auto *IT = dyn_cast<IntegerType>(T)) {
      unsigned bw = IT->getBitWidth();
      if (bw <= 8) return 1;
      if (bw <= 16) return 2;
      if (bw <= 32) return 4;
    } else if (T->isPointerTy()) {
      return 2;
    }
    backendError("load/store of an unsupported type in " + fnName);
    return 2;
  }

  void lowerLoad(LoadInst *LI) {
    Value *Ptr = LI->getPointerOperand();
    const int bytes = accessBytes(LI->getType());
    if (auto *AI = dyn_cast<AllocaInst>(Ptr->stripPointerCasts())) {
      if (bytes == 4) {
        emit("    LDA %d,S\n", sp(slotOf(AI)) + 2);
        emit("    TAX\n");
      }
      emit("    LDA %d,S\n", sp(slotOf(AI)));
      if (bytes == 1) emit("    AND #$00FF\n");
    } else {
      // Anything else is an address in bank $80, except a global read in place: that is ROM, in whatever bank the
      // code was assembled into.  The assembler can name that bank only through the global's own label, so the
      // index is the offset from the label: LDA >label,X with X = address - label.
      const GlobalVariable *g = rootGlobal(Ptr);
      addressToA(Ptr);
      if (g) {
        const std::string name = g->getName().str();
        emit("    SEC\n");
        emit("    SBC #%s\n", name.c_str());
        emit("    TAX\n");
        if (bytes == 1) {
          emit("    SEP #$20\n");
          emit("    LDA >%s,X\n", name.c_str());
          emit("    REP #$20\n");
          emit("    AND #$00FF\n");
        } else if (bytes == 4) {
          emit("    LDA >%s,X\n", name.c_str());
          emit("    STA %d,S\n", sp(scratch0));
          emit("    INX\n    INX\n");
          emit("    LDA >%s,X\n", name.c_str());
          emit("    TAY\n");
          emit("    LDA %d,S\n", sp(scratch0));
          emit("    TYX\n");
        } else {
          emit("    LDA >%s,X\n", name.c_str());
        }
      } else {
        emit("    TAX\n");
        if (bytes == 1) {
          emit("    SEP #$20\n");
          emit("    LDA $800000,X\n");
          emit("    REP #$20\n");
          emit("    AND #$00FF\n");
        } else if (bytes == 4) {
          emit("    LDA $800002,X\n");
          emit("    TAY\n");
          emit("    LDA $800000,X\n");
          emit("    TYX\n");
        } else {
          emit("    LDA $800000,X\n");
        }
      }
    }
    storeAToResult(LI);
  }

  // store i64 <constant>: -O1 merges the stores of a small constant array ({1, 2, 3, 4} of shorts) into one 64-bit store.
  // Four 16-bit stores of the constant's words, lowest first.
  void lowerStoreConst64(Value *Val, Value *Ptr) {
    const uint64_t v = cast<ConstantInt>(Val)->getZExtValue();
    if (rootGlobal(Ptr)) {
      backendError("store to a global in " + fnName + ": globals live in ROM and are read-only");
      return;
    }
    if (auto *AI = dyn_cast<AllocaInst>(Ptr->stripPointerCasts())) {
      for (int w = 0; w < 4; ++w) {
        emit("    LDA #$%04X\n", (unsigned)((v >> (16 * w)) & 0xFFFF));
        emit("    STA %d,S\n", sp(slotOf(AI)) + 2 * w);
      }
      return;
    }
    addressToA(Ptr);
    emit("    TAX\n");
    for (int w = 0; w < 4; ++w) {
      emit("    LDA #$%04X\n", (unsigned)((v >> (16 * w)) & 0xFFFF));
      emit("    STA $80000%d,X\n", 2 * w);
    }
  }

  void lowerStore(StoreInst *SI) {
    Value *Val = SI->getValueOperand();
    Value *Ptr = SI->getPointerOperand();
    if (auto *CI = dyn_cast<ConstantInt>(Val))
      if (CI->getBitWidth() == 64) { lowerStoreConst64(Val, Ptr); return; }
    const int bytes = accessBytes(Val->getType());
    if (auto *AI = dyn_cast<AllocaInst>(Ptr->stripPointerCasts())) {
      loadToA(Val);
      if (bytes == 1) {
        emit("    SEP #$20\n");
        emit("    STA %d,S\n", sp(slotOf(AI)));
        emit("    REP #$20\n");
      } else {
        emit("    STA %d,S\n", sp(slotOf(AI)));
        if (bytes == 4) {
          emit("    TXA\n");
          emit("    STA %d,S\n", sp(slotOf(AI)) + 2);
        }
      }
    } else {
      if (rootGlobal(Ptr)) {
        backendError("store to a global in " + fnName + ": globals live in ROM and are read-only");
        return;
      }
      loadToA(Val);
      emit("    STA %d,S\n", sp(scratch0));
      if (bytes == 4) {
        emit("    TXA\n");
        emit("    STA %d,S\n", sp(scratch1));
      }
      addressToA(Ptr);
      emit("    TAX\n");
      emit("    LDA %d,S\n", sp(scratch0));
      if (bytes == 1) {
        emit("    SEP #$20\n");
        emit("    STA $800000,X\n");
        emit("    REP #$20\n");
      } else {
        emit("    STA $800000,X\n");
        if (bytes == 4) {
          emit("    LDA %d,S\n", sp(scratch1));
          emit("    STA $800002,X\n");
        }
      }
    }
  }

  // The right-hand operand of an ALU instruction: "#imm", "n,S" for a value that lives in a slot, or (anything else,
  // e.g. an address) the value parked in scratch0 first.  loadToA of the left operand comes after this.
  std::string aluOperand(Value *V) {
    V = V->stripPointerCastsSameRepresentation();
    char buf[48];
    if (auto *CI = dyn_cast<ConstantInt>(V)) {
      snprintf(buf, sizeof buf, "#$%04X", (unsigned)(CI->getZExtValue() & 0xFFFF));
      return buf;
    }
    if (hasSlot(V) && !isa<AllocaInst>(V)) {
      snprintf(buf, sizeof buf, "%d,S", sp(slotOf(V)));
      return buf;
    }
    loadToA(V);
    emit("    STA %d,S\n", sp(scratch0));
    snprintf(buf, sizeof buf, "%d,S", sp(scratch0));
    return buf;
  }

  // 32-bit operators are runtime calls (lib/zp_long.asm): left operand in $80:2C00, right in $80:2C04, result in
  // A:X. A shift count is the low word of the right operand.
  void lowerBinary32(BinaryOperator *BO) {
    const char *helper = nullptr;
    switch (BO->getOpcode()) {
    case Instruction::Add:  helper = "__zp_ladd"; break;
    case Instruction::Sub:  helper = "__zp_lsub"; break;
    case Instruction::Mul:  helper = "__zp_lmul"; break;
    case Instruction::And:  helper = "__zp_land"; break;
    case Instruction::Or:   helper = "__zp_lor"; break;
    case Instruction::Xor:  helper = "__zp_lxor"; break;
    case Instruction::UDiv: helper = "__zp_ludiv"; break;
    case Instruction::SDiv: helper = "__zp_lsdiv"; break;
    case Instruction::URem: helper = "__zp_lumod"; break;
    case Instruction::SRem: helper = "__zp_lsmod"; break;
    case Instruction::Shl:  helper = "__zp_lshl"; break;
    case Instruction::LShr: helper = "__zp_llsr"; break;
    case Instruction::AShr: helper = "__zp_lasr"; break;
    default:
      backendError("unsupported 32-bit binary op in " + fnName);
      return;
    }
    loadToA(BO->getOperand(1));
    emit("    STA $802C04\n");
    emit("    TXA\n");
    emit("    STA $802C06\n");
    loadToA(BO->getOperand(0));
    emit("    STA $802C00\n");
    emit("    TXA\n");
    emit("    STA $802C02\n");
    emitNearCall(helper);
    storeAToResult(BO);
  }

  void lowerBinary(BinaryOperator *BO) {
    if (wordsOf(BO) == 2) { lowerBinary32(BO); return; }
    unsigned op = BO->getOpcode();
    Value *lhs = BO->getOperand(0), *rhs = BO->getOperand(1);
    switch (op) {
    case Instruction::Add:
    case Instruction::Sub:
    case Instruction::And:
    case Instruction::Or:
    case Instruction::Xor: {
      std::string r = aluOperand(rhs);
      loadToA(lhs);
      if (op == Instruction::Add) { emit("    CLC\n"); emit("    ADC %s\n", r.c_str()); }
      else if (op == Instruction::Sub) { emit("    SEC\n"); emit("    SBC %s\n", r.c_str()); }
      else if (op == Instruction::And) emit("    AND %s\n", r.c_str());
      else if (op == Instruction::Or)  emit("    ORA %s\n", r.c_str());
      else if (r[0] == '#') emit("    EOR %s\n", r.c_str());
      else emit("    XOR %s\n", r.c_str());   // the stack-relative form is spelled XOR
      break;
    }
    case Instruction::Mul: {
      // MUL takes a memory operand (there is no register form): A = low word of A * operand.
      std::string r = aluOperand(rhs);
      loadToA(lhs);
      emit("    MUL %s\n", r.c_str());
      break;
    }
    case Instruction::UDiv:
    case Instruction::URem:
      // DIV X,Y: X / Y -> quotient in A, remainder in X.
      loadToA(rhs);
      emit("    TAY\n");
      loadToA(lhs);
      emit("    TAX\n");
      emit("    DIV X,Y\n");
      if (op == Instruction::URem) emit("    TXA\n");
      break;
    case Instruction::SDiv:
    case Instruction::SRem:
      lowerSignedDivRem(op == Instruction::SRem, lhs, rhs, narrowBits(BO->getType()));
      break;
    case Instruction::Shl:
    case Instruction::LShr:
    case Instruction::AShr: {
      // INX/DEX down-counter: the ISA has no BNE and no working CPX immediate,
      // and DEX sets Z when the count reaches zero.
      loadToA(rhs);
      emit("    TAX\n");
      loadToA(lhs);
      if (op == Instruction::AShr) emitSextNarrow(narrowBits(BO->getType()));
      int loop = newLabel(), done = newLabel();
      emit("    INX\n");
      emit(".L%s_%d:\n", fnName.c_str(), loop);
      emit("    DEX\n");
      emit("    BEQ .L%s_%d\n", fnName.c_str(), done);
      if (op == Instruction::AShr) {
        emit("    CMP #$8000   ; C = sign bit, rotated back in below\n");
        emit("    ROR A\n");
      } else {
        emit("    %s\n", op == Instruction::Shl ? "ASL A" : "LSR A");
      }
      emit("    BRA .L%s_%d\n", fnName.c_str(), loop);
      emit(".L%s_%d:\n", fnName.c_str(), done);
      break;
    }
    default:
      backendError("unsupported binary op in " + fnName);
      emit("    LDA #$0000\n");
      break;
    }
    if (op != Instruction::And && op != Instruction::Or && op != Instruction::Xor && op != Instruction::LShr &&
        op != Instruction::UDiv && op != Instruction::URem)
      emitMaskNarrow(narrowBits(BO->getType()));
    storeAToResult(BO);
  }

  // Integers narrower than 16 bits (i1, i8, ...) live in a 16-bit slot in canonical form: zero-extended, upper bits 0.
  // clang -O0 never computes in them (C promotes to int), but -O1 and up narrow arithmetic and comparisons to i8, so the
  // operations whose result can leave the type's range mask it back, and signed operations sign-extend their operands.
  static unsigned narrowBits(const Type *T) {
    if (auto *IT = dyn_cast<IntegerType>(T))
      if (IT->getBitWidth() < 16) return IT->getBitWidth();
    return 0;
  }
  void emitMaskNarrow(unsigned nb) {
    if (nb) emit("    AND #$%04X   ; keep i%u canonical\n", (1u << nb) - 1, nb);
  }
  // A = the nb-bit value in A (canonical) as a 16-bit signed number: (x ^ S) - S with S the sign bit.
  void emitSextNarrow(unsigned nb) {
    if (!nb) return;
    emit("    EOR #$%04X   ; sign-extend i%u\n", 1u << (nb - 1), nb);
    emit("    SEC\n");
    emit("    SBC #$%04X\n", 1u << (nb - 1));
  }

  // A = |A| (16-bit two's complement).
  void emitAbs() {
    int neg = newLabel(), done = newLabel();
    emit("    BMI .L%s_%d\n", fnName.c_str(), neg);
    emit("    BRA .L%s_%d\n", fnName.c_str(), done);
    emit(".L%s_%d:\n", fnName.c_str(), neg);
    emit("    EOR #$FFFF\n");
    emit("    INC A\n");
    emit(".L%s_%d:\n", fnName.c_str(), done);
  }

  // Signed 16-bit divide / remainder on top of the unsigned DIV: divide the magnitudes, then negate the result when
  // its sign calls for it - the quotient is negative when the operand signs differ, the remainder takes the
  // dividend's sign (C99).
  void lowerSignedDivRem(bool rem, Value *lhs, Value *rhs, unsigned nb = 0) {
    const int s0 = sp(scratch0), s1 = sp(scratch1), s2 = sp(scratch2);
    loadToA(lhs);
    emitSextNarrow(nb);
    emit("    STA %d,S      ; dividend\n", s0);
    loadToA(rhs);
    emitSextNarrow(nb);
    emit("    STA %d,S      ; divisor\n", s1);
    emit("    LDA %d,S\n", s0);
    if (!rem) emit("    XOR %d,S      ; bit 15 = signs differ\n", s1);
    emit("    STA %d,S      ; sign of the result in bit 15\n", s2);
    emit("    LDA %d,S\n", s1);
    emitAbs();
    emit("    TAY            ; Y = |divisor|\n");
    emit("    LDA %d,S\n", s0);
    emitAbs();
    emit("    TAX            ; X = |dividend|\n");
    emit("    DIV X,Y\n");
    if (rem) emit("    TXA\n");
    emit("    STA %d,S\n", s0);
    emit("    LDA %d,S\n", s2);
    int neg = newLabel(), pos = newLabel(), done = newLabel();
    emit("    BMI .L%s_%d\n", fnName.c_str(), neg);
    emit("    BRA .L%s_%d\n", fnName.c_str(), pos);
    emit(".L%s_%d:\n", fnName.c_str(), neg);
    emit("    LDA %d,S\n", s0);
    emit("    EOR #$FFFF\n");
    emit("    INC A\n");
    emit("    BRA .L%s_%d\n", fnName.c_str(), done);
    emit(".L%s_%d:\n", fnName.c_str(), pos);
    emit("    LDA %d,S\n", s0);
    emit(".L%s_%d:\n", fnName.c_str(), done);
  }

  void bra(const char *op, int label) {
    emit("    %s .L%s_%d\n", op, fnName.c_str(), label);
  }
  void deflabel(int label) { emit(".L%s_%d:\n", fnName.c_str(), label); }

  // Branches the CPU really has: BEQ (Z), BMI (N), BVS (V), BCS (C) and BRA; cpuasm synthesizes BNE/BPL/BVC/BCC from
  // them. BGE is only an alias for BCS (unsigned >=), so it cannot be used for signed compares.
  //
  // Unsigned relations come straight from CMP's carry (C = lhs >= rhs). Signed ones need the overflow flag, which
  // CMP does not set but SBC does: after SEC/SBC, lhs < rhs exactly when N != V.
  // 32-bit compare: the helper leaves -1 / 0 / +1 in A, then the relation is read off that.
  void lowerICmp32(ICmpInst *CI) {
    loadToA(CI->getOperand(1));
    emit("    STA $802C04\n");
    emit("    TXA\n");
    emit("    STA $802C06\n");
    loadToA(CI->getOperand(0));
    emit("    STA $802C00\n");
    emit("    TXA\n");
    emit("    STA $802C02\n");
    emitNearCall(CI->isSigned() ? "__zp_lcmps" : "__zp_lcmpu");
    emit("    CMP #$0000\n");
    int trueL = newLabel(), falseL = newLabel(), doneL = newLabel();
    switch (CI->getPredicate()) {
    case CmpInst::ICMP_EQ:  bra("BEQ", trueL); bra("BRA", falseL); break;
    case CmpInst::ICMP_NE:  bra("BEQ", falseL); bra("BRA", trueL); break;
    case CmpInst::ICMP_ULT:
    case CmpInst::ICMP_SLT: bra("BMI", trueL); bra("BRA", falseL); break;
    case CmpInst::ICMP_ULE:
    case CmpInst::ICMP_SLE: bra("BMI", trueL); bra("BEQ", trueL); bra("BRA", falseL); break;
    case CmpInst::ICMP_UGT:
    case CmpInst::ICMP_SGT: bra("BMI", falseL); bra("BEQ", falseL); bra("BRA", trueL); break;
    case CmpInst::ICMP_UGE:
    case CmpInst::ICMP_SGE: bra("BMI", falseL); bra("BRA", trueL); break;
    default:
      backendError("unsupported icmp predicate in " + fnName);
      return;
    }
    deflabel(trueL);
    emit("    LDA #$0001\n");
    bra("BRA", doneL);
    deflabel(falseL);
    emit("    LDA #$0000\n");
    deflabel(doneL);
    storeAToResult(CI);
  }

  void lowerICmp(ICmpInst *CI) {
    if (wordsOf(CI->getOperand(0)) == 2) { lowerICmp32(CI); return; }
    Value *lhs = CI->getOperand(0), *rhs = CI->getOperand(1);
    const CmpInst::Predicate pr = CI->getPredicate();
    const bool sgn = CI->isSigned();
    const unsigned nb = narrowBits(lhs->getType());
    std::string r;
    if (nb && sgn && pr != CmpInst::ICMP_EQ && pr != CmpInst::ICMP_NE) {
      char buf[32];                          // both sides sign-extended first
      loadToA(rhs);
      emitSextNarrow(nb);
      emit("    STA %d,S\n", sp(scratch0));
      loadToA(lhs);
      emitSextNarrow(nb);
      snprintf(buf, sizeof buf, "%d,S", sp(scratch0));
      r = buf;
    } else {
      r = aluOperand(rhs);
      loadToA(lhs);
    }
    if (sgn && pr != CmpInst::ICMP_EQ && pr != CmpInst::ICMP_NE) {
      emit("    SEC\n");
      emit("    SBC %s        ; lhs - rhs: N != V means lhs < rhs\n", r.c_str());
    } else {
      emit("    CMP %s        ; flags for lhs - rhs\n", r.c_str());
    }

    int trueL = newLabel(), falseL = newLabel(), doneL = newLabel();
    auto jump = [&](const char *op, int label) { bra(op, label); };
    // "N != V" / "N == V" as branches to the true or false label.
    auto signedLess = [&](bool lessIsTrue) {
      int ovf = newLabel();
      jump("BVS", ovf);
      jump("BMI", lessIsTrue ? trueL : falseL);    // no overflow: N set means less
      jump("BRA", lessIsTrue ? falseL : trueL);
      deflabel(ovf);
      jump("BMI", lessIsTrue ? falseL : trueL);    // overflow: N set means N == V, so not less
      jump("BRA", lessIsTrue ? trueL : falseL);
    };

    switch (pr) {
    case CmpInst::ICMP_EQ:  jump("BEQ", trueL); jump("BRA", falseL); break;
    case CmpInst::ICMP_NE:  jump("BEQ", falseL); jump("BRA", trueL); break;
    case CmpInst::ICMP_UGE: jump("BCS", trueL); jump("BRA", falseL); break;
    case CmpInst::ICMP_ULT: jump("BCS", falseL); jump("BRA", trueL); break;
    case CmpInst::ICMP_UGT: jump("BEQ", falseL); jump("BCS", trueL); jump("BRA", falseL); break;
    case CmpInst::ICMP_ULE: jump("BEQ", trueL); jump("BCS", falseL); jump("BRA", trueL); break;
    case CmpInst::ICMP_SLT: signedLess(true); break;
    case CmpInst::ICMP_SGE: signedLess(false); break;
    case CmpInst::ICMP_SGT: jump("BEQ", falseL); signedLess(false); break;
    case CmpInst::ICMP_SLE: jump("BEQ", trueL); signedLess(true); break;
    default:
      backendError("unsupported icmp predicate in " + fnName);
      return;
    }

    deflabel(trueL);
    emit("    LDA #$0001\n");
    bra("BRA", doneL);
    deflabel(falseL);
    emit("    LDA #$0000\n");
    deflabel(doneL);
    storeAToResult(CI);
  }

  void lowerGEP(GetElementPtrInst *GEP) {
    // result = base + sum(index_i * stride_i)
    addressToA(GEP->getPointerOperand());
    emit("    STA %d,S     ; gep base\n", sp(scratch1));
    int constOff = 0;
    std::vector<std::pair<Value *, int>> varTerms;
    gep_type_iterator GTI = gep_type_begin(GEP);
    for (auto it = GEP->idx_begin(), end = GEP->idx_end(); it != end;
         ++it, ++GTI) {
      Value *idx = it->get();
      if (StructType *ST = GTI.getStructTypeOrNull()) {
        unsigned field = cast<ConstantInt>(idx)->getZExtValue();
        constOff += (int)DL.getStructLayout(ST)->getElementOffset(field);
      } else {
        int stride = (int)DL.getTypeAllocSize(GTI.getIndexedType())
                         .getFixedValue();
        if (auto *c = dyn_cast<ConstantInt>(idx))
          constOff += (int)c->getSExtValue() * stride;
        else
          varTerms.push_back({idx, stride});
      }
    }
    for (auto &term : varTerms) {
      loadToA(term.first);
      if (term.second != 1)
        emit("    MUL #$%04X       ; idx * stride\n", term.second & 0xFFFF);
      emit("    CLC\n");
      emit("    ADC %d,S\n", sp(scratch1));
      emit("    STA %d,S\n", sp(scratch1));
    }
    emit("    LDA %d,S\n", sp(scratch1));
    if (constOff) {
      emit("    CLC\n");
      emit("    ADC #$%04X       ; + const field offset\n", constOff & 0xFFFF);
    }
    storeAToResult(GEP);
  }

  void lowerCast(Instruction *I) {
    Value *src = I->getOperand(0);
    loadToA(src);                 // A (and X for a 32-bit source)
    const int sw = wordsOf(src), dw = wordsOf(I);
    if (auto *TR = dyn_cast<TruncInst>(I)) {
      emitMaskNarrow(narrowBits(TR->getDestTy()));
    } else if (auto *SX = dyn_cast<SExtInst>(I)) {
      if (unsigned sb = narrowBits(SX->getSrcTy())) {
        emitMaskNarrow(sb);
        emitSextNarrow(sb);
      }
      if (dw == 2 && sw == 1) {   // X = the sign of A
        int pos = newLabel(), done = newLabel();
        emit("    CMP #$0000\n");
        emit("    BPL .L%s_%d\n", fnName.c_str(), pos);
        emit("    LDX #$FFFF\n");
        emit("    BRA .L%s_%d\n", fnName.c_str(), done);
        emit(".L%s_%d:\n", fnName.c_str(), pos);
        emit("    LDX #$0000\n");
        emit(".L%s_%d:\n", fnName.c_str(), done);
      }
    } else if (auto *ZX = dyn_cast<ZExtInst>(I)) {
      emitMaskNarrow(narrowBits(ZX->getSrcTy()));
      if (dw == 2 && sw == 1)
        emit("    LDX #$0000\n");
    } else if (dw == 2 && sw == 1) {
      emit("    LDX #$0000\n");   // ptrtoint to a 32-bit integer: pointers are one word
    }
    // bitcast / inttoptr: nothing else to do (a 32-bit source's low word is already in A).
    storeAToResult(I);
  }

  void lowerSelect(SelectInst *SI) {
    int elseL = newLabel(), doneL = newLabel();
    loadToA(SI->getCondition());
    emit("    CMP #$0000\n");
    emit("    BEQ .L%s_%d\n", fnName.c_str(), elseL);
    loadToA(SI->getTrueValue());
    emit("    BRA .L%s_%d\n", fnName.c_str(), doneL);
    emit(".L%s_%d:\n", fnName.c_str(), elseL);
    loadToA(SI->getFalseValue());
    emit(".L%s_%d:\n", fnName.c_str(), doneL);
    storeAToResult(SI);
  }

  static bool hasPhi(const BasicBlock *BB) {
    return !BB->phis().empty();
  }

  // Emit copies that move each PHI's incoming value (for this edge) into the
  // PHI's frame slot. Done sequentially, which is correct for the -O0 patterns
  // clang emits for && / || / ?: .
  void emitPhiCopies(const BasicBlock *pred, const BasicBlock *succ) {
    // PHIs read the values they had on entry, all at once.  Sequential copies are right unless one PHI's incoming value
    // is another PHI of the same block (a swap): those blocks stage every copy through a temporary first.
    const bool staged = phiHazard.count(succ) != 0;
    for (const PHINode &phi : succ->phis()) {
      if (!hasSlot(&phi)) continue;               // a PHI nothing uses
      Value *in = phi.getIncomingValueForBlock(pred);
      loadToA(in);
      const int dst = staged ? phiTmp.at(&phi) : slotOf(&phi);
      emit("    STA %d,S     ; phi\n", sp(dst));
      if (wordsOf(&phi) == 2) {
        emit("    TXA\n");
        emit("    STA %d,S\n", sp(dst) + 2);
      }
    }
    if (staged) {
      for (const PHINode &phi : succ->phis()) {
        if (!hasSlot(&phi)) continue;
        emit("    LDA %d,S\n", sp(phiTmp.at(&phi)));
        emit("    STA %d,S     ; phi\n", sp(slotOf(&phi)));
        if (wordsOf(&phi) == 2) {
          emit("    LDA %d,S\n", sp(phiTmp.at(&phi)) + 2);
          emit("    STA %d,S\n", sp(slotOf(&phi)) + 2);
        }
      }
    }
  }

  // Branch target label for the edge pred->succ: either the block itself, or a
  // dedicated critical-edge block that first performs the PHI copies.
  std::string edgeTarget(const BasicBlock *pred, const BasicBlock *succ) {
    auto key = std::make_pair(pred, succ);
    if (edgeLabel.count(key)) {
      char buf[64];
      snprintf(buf, sizeof(buf), ".Ledge_%s_%d", fnName.c_str(),
               edgeLabel[key]);
      return buf;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), ".Lblk_%s_%d", fnName.c_str(), blockId[succ]);
    return buf;
  }

  void lowerBranch(BranchInst *BI) {
    const BasicBlock *cur = BI->getParent();
    if (BI->isUnconditional()) {
      const BasicBlock *succ = BI->getSuccessor(0);
      // Sole successor: safe to place PHI copies inline before the jump.
      if (hasPhi(succ))
        emitPhiCopies(cur, succ);
      emit("    BRA .Lblk_%s_%d\n", fnName.c_str(), blockId[succ]);
      return;
    }
    loadToA(BI->getCondition());
    emit("    CMP #$0000\n");
    emit("    BEQ %s\n", edgeTarget(cur, BI->getSuccessor(1)).c_str());
    emit("    BRA %s\n", edgeTarget(cur, BI->getSuccessor(0)).c_str());
  }

  // S += n without touching X or A: A is parked in Y (free: caller-saved, and no result lives in it).
  void emitPopBytes(int n) {
    emit("    TAY\n");
    emit("    TSC\n");
    emit("    CLC\n");
    emit("    ADC #$%04X\n", n & 0xFFFF);
    emit("    TCS\n");
    emit("    TYA\n");
  }

  void emitEpilogue() {
    if (frameSize)
      emitPopBytes(frameSize);
    emit(selfFar() ? "    RTL\n" : "    RTS\n");
  }

  void lowerReturn(ReturnInst *RI) {
    if (RI->getReturnValue())
      loadToA(RI->getReturnValue());
    emitEpilogue();
  }

  // memcpy / memset as byte loops (the block-move opcodes are not usable here: the assembler lacks them and MVN/MVP
  // retarget the data bank).  Pointers and the count live in scratch slots; X and Y are free inside the loop.
  void lowerMemTransfer(MemTransferInst *MI) {
    if (isa<MemMoveInst>(MI)) {
      backendError("memmove is not supported (in " + fnName + ")");
      return;
    }
    if (rootGlobal(MI->getRawDest())) {
      backendError("copy into a global in " + fnName + ": globals live in ROM and are read-only");
      return;
    }
    const GlobalVariable *sg = rootGlobal(MI->getRawSource());
    addressToA(MI->getRawDest());
    emit("    STA %d,S     ; memcpy dst\n", sp(scratch0));
    addressToA(MI->getRawSource());
    emit("    STA %d,S     ; memcpy src\n", sp(scratch1));
    loadToA(MI->getLength());
    emit("    STA %d,S     ; memcpy count\n", sp(scratch2));
    int loop = newLabel(), done = newLabel();
    emit(".L%s_%d:\n", fnName.c_str(), loop);
    emit("    LDA %d,S\n", sp(scratch2));
    emit("    CMP #$0000\n");
    emit("    BEQ .L%s_%d\n", fnName.c_str(), done);
    emit("    LDA %d,S\n", sp(scratch1));
    if (sg) {                            // ROM source: index = address - label, in the label's own bank
      emit("    SEC\n    SBC #%s\n    TAX\n", sg->getName().str().c_str());
      emit("    SEP #$20\n");
      emit("    LDA >%s,X\n", sg->getName().str().c_str());
    } else {
      emit("    TAX\n");
      emit("    SEP #$20\n");
      emit("    LDA $800000,X\n");
    }
    emit("    REP #$20\n");
    emit("    AND #$00FF\n");
    emit("    TAY\n");
    emit("    LDA %d,S\n", sp(scratch0));
    emit("    TAX\n");
    emit("    TYA\n");
    emit("    SEP #$20\n");
    emit("    STA $800000,X\n");
    emit("    REP #$20\n");
    emit("    LDA %d,S\n    INC A\n    STA %d,S\n", sp(scratch0), sp(scratch0));
    emit("    LDA %d,S\n    INC A\n    STA %d,S\n", sp(scratch1), sp(scratch1));
    emit("    LDA %d,S\n    DEC A\n    STA %d,S\n", sp(scratch2), sp(scratch2));
    emit("    BRA .L%s_%d\n", fnName.c_str(), loop);
    emit(".L%s_%d:\n", fnName.c_str(), done);
  }

  void lowerMemSet(MemSetInst *MS) {
    if (rootGlobal(MS->getRawDest())) {
      backendError("memset of a global in " + fnName + ": globals live in ROM and are read-only");
      return;
    }
    addressToA(MS->getRawDest());
    emit("    STA %d,S     ; memset dst\n", sp(scratch0));
    loadToA(MS->getValue());
    emit("    STA %d,S     ; memset byte\n", sp(scratch1));
    loadToA(MS->getLength());
    emit("    STA %d,S     ; memset count\n", sp(scratch2));
    int loop = newLabel(), done = newLabel();
    emit(".L%s_%d:\n", fnName.c_str(), loop);
    emit("    LDA %d,S\n", sp(scratch2));
    emit("    CMP #$0000\n");
    emit("    BEQ .L%s_%d\n", fnName.c_str(), done);
    emit("    LDA %d,S\n", sp(scratch0));
    emit("    TAX\n");
    emit("    LDA %d,S\n", sp(scratch1));
    emit("    SEP #$20\n");
    emit("    STA $800000,X\n");
    emit("    REP #$20\n");
    emit("    LDA %d,S\n    INC A\n    STA %d,S\n", sp(scratch0), sp(scratch0));
    emit("    LDA %d,S\n    DEC A\n    STA %d,S\n", sp(scratch2), sp(scratch2));
    emit("    BRA .L%s_%d\n", fnName.c_str(), loop);
    emit(".L%s_%d:\n", fnName.c_str(), done);
  }

  // switch: compare the (16-bit) selector against each case value in turn
  void lowerSwitch(SwitchInst *SW) {
    const BasicBlock *cur = SW->getParent();
    if (wordsOf(SW->getCondition()) == 2) {
      backendError("switch on a 32-bit value in " + fnName);
      return;
    }
    loadToA(SW->getCondition());
    emit("    STA %d,S     ; switch selector\n", sp(scratch0));
    for (auto &C : SW->cases()) {
      emit("    LDA %d,S\n", sp(scratch0));
      emit("    CMP #$%04X\n", (unsigned)(C.getCaseValue()->getZExtValue() & 0xFFFF));
      emit("    BEQ %s\n", edgeTarget(cur, C.getCaseSuccessor()).c_str());
    }
    emit("    BRA %s\n", edgeTarget(cur, SW->getDefaultDest()).c_str());
  }

  // The constant global call argument `i` of CI stands for, when it is a ROM address given to a callee that only reads
  // through it (readonly, nocapture) - what -O1 and up produce when a local copy of constant data is only passed to
  // calls - else null.
  const GlobalVariable *romArgGlobal(const CallBase *CI, unsigned i) const {
    const Value *a = CI->getArgOperand(i);
    if (!isa<Constant>(a)) return nullptr;
    const GlobalVariable *g = rootGlobal(a);
    if (!g || !g->isConstant() || g_framedGlobals.count(g)) return nullptr;
    if (!CI->paramHasAttr(i, Attribute::ReadOnly) || !CI->doesNotCapture(i)) return nullptr;
    return g;
  }

  // Copy the bytes of ROM global `g` into the frame at slot `slotOff` (byte loop, bank $80 destination).
  void emitRomToFrame(const GlobalVariable *g, int slotOff) {
    const int n = (int)DL.getTypeAllocSize(g->getValueType()).getFixedValue();
    const std::string name = g->getName().str();
    const int idx = sp(scratch2), byte = sp(scratch1);
    int loop = newLabel(), done = newLabel();
    emit("    LDA #$0000\n    STA %d,S     ; copy %s into the frame\n", idx, name.c_str());
    deflabel(loop);
    emit("    LDA %d,S\n    CMP #$%04X\n", idx, n & 0xFFFF);
    bra("BCS", done);
    emit("    TAX\n    SEP #$20\n    LDA >%s,X\n    REP #$20\n    AND #$00FF\n    STA %d,S\n", name.c_str(), byte);
    emit("    TSC\n    CLC\n    ADC #$%04X\n    CLC\n    ADC %d,S\n    TAX\n", sp(slotOff) & 0xFFFF, idx);
    emit("    LDA %d,S\n    SEP #$20\n    STA $800000,X\n    REP #$20\n", byte);
    emit("    LDA %d,S\n    INC A\n    STA %d,S\n", idx, idx);
    bra("BRA", loop);
    deflabel(done);
  }

  // llvm.cttz / ctlz / ctpop on integers of up to 16 bits: a loop over the bits (the value is canonical: zero-extended).
  // cttz and ctlz of 0 are the type's width (the "is zero undefined" flag may be set, but the width is a valid answer).
  void lowerBitCount(CallInst *CI, Intrinsic::ID id) {
    auto *IT = dyn_cast<IntegerType>(CI->getType());
    if (!IT || IT->getBitWidth() > 16) {
      backendError("bit-count intrinsic '" + CI->getCalledFunction()->getName().str() + "' on a type wider than 16 bits in " + fnName);
      return;
    }
    const unsigned W = IT->getBitWidth();
    const int val = sp(scratch0), cnt = sp(scratch1);
    int loop = newLabel(), done = newLabel(), zero = newLabel(), out = newLabel();
    loadToA(CI->getArgOperand(0));
    emit("    STA %d,S      ; value\n", val);
    emit("    LDA #$0000\n    STA %d,S      ; count\n", cnt);
    if (id == Intrinsic::ctpop) {
      deflabel(loop);
      emit("    LDA %d,S\n", val);
      bra("BEQ", done);
      emit("    AND #$0001\n");
      emit("    CLC\n    ADC %d,S\n    STA %d,S\n", cnt, cnt);
      emit("    LDA %d,S\n    LSR A\n    STA %d,S\n", val, val);
      bra("BRA", loop);
      deflabel(done);
      emit("    LDA %d,S\n", cnt);
    } else {
      emit("    LDA %d,S\n", val);
      bra("BEQ", zero);                             // no bits set: the answer is the width
      deflabel(loop);
      emit("    LDA %d,S\n", val);
      if (id == Intrinsic::cttz) emit("    AND #$0001\n");
      else emit("    AND #$%04X\n", 1u << (W - 1));
      bra("BNE", done);
      emit("    LDA %d,S\n", val);
      emit(id == Intrinsic::cttz ? "    LSR A\n" : "    ASL A\n");
      emit("    STA %d,S\n", val);
      emit("    LDA %d,S\n    INC A\n    STA %d,S\n", cnt, cnt);
      bra("BRA", loop);
      deflabel(done);
      emit("    LDA %d,S\n", cnt);
      bra("BRA", out);
      deflabel(zero);
      emit("    LDA #$%04X\n", W);
      deflabel(out);
    }
    storeAToResult(CI);
  }

  // llvm.smin / smax / umin / umax / abs / usub.sat / uadd.sat on one-word integers (what -O1 and up turn min/max/abs/
  // saturating patterns into).  Wider or narrower integers keep the explicit error: an i8 lives in a 16-bit slot with
  // unspecified high bits, so a 16-bit compare of it would be wrong.
  void lowerIntrinsicArith(CallInst *CI, Intrinsic::ID id) {
    Type *T = CI->getType();
    if (T->isIntegerTy(32) && (id == Intrinsic::smin || id == Intrinsic::smax || id == Intrinsic::umin ||
                               id == Intrinsic::umax)) {
      // 32-bit min / max: the comparison helper leaves -1 / 0 / +1 in A, then the operand to keep is reloaded.
      const bool isMin = (id == Intrinsic::smin || id == Intrinsic::umin);
      const bool isSigned = (id == Intrinsic::smin || id == Intrinsic::smax);
      Value *a = CI->getArgOperand(0), *b = CI->getArgOperand(1);
      loadToA(b);
      emit("    STA $802C04\n    TXA\n    STA $802C06\n");
      loadToA(a);
      emit("    STA $802C00\n    TXA\n    STA $802C02\n");
      emitNearCall(isSigned ? "__zp_lcmps" : "__zp_lcmpu");
      emit("    CMP #$0000\n");
      int pickA = newLabel(), pickB = newLabel(), done = newLabel();
      if (isMin) { bra("BMI", pickA); bra("BEQ", pickA); bra("BRA", pickB); }     // a <= b: a
      else       { bra("BMI", pickB); bra("BRA", pickA); }                         // a < b: b
      deflabel(pickA);
      loadToA(a);
      bra("BRA", done);
      deflabel(pickB);
      loadToA(b);
      deflabel(done);
      storeAToResult(CI);
      return;
    }
    if (!T->isIntegerTy(16)) {
      backendError("intrinsic '" + CI->getCalledFunction()->getName().str() + "' on a non-16-bit integer in " + fnName);
      return;
    }
    Value *a = CI->getArgOperand(0);
    if (id == Intrinsic::abs) {
      loadToA(a);
      emit("    CMP #$0000\n");              // N from A (a load may not set it for a constant)
      emitAbs();
      storeAToResult(CI);
      return;
    }
    Value *b = CI->getArgOperand(1);
    if (id == Intrinsic::usub_sat || id == Intrinsic::uadd_sat) {
      std::string r = aluOperand(b);
      loadToA(a);
      int ok = newLabel();
      if (id == Intrinsic::usub_sat) {
        emit("    SEC\n    SBC %s\n", r.c_str());
        emit("    BCS .L%s_%d\n", fnName.c_str(), ok);   // carry set: no borrow
        emit("    LDA #$0000\n");
      } else {
        emit("    CLC\n    ADC %s\n", r.c_str());
        emit("    BCC .L%s_%d\n", fnName.c_str(), ok);   // carry clear: no overflow
        emit("    LDA #$FFFF\n");
      }
      emit(".L%s_%d:\n", fnName.c_str(), ok);
      storeAToResult(CI);
      return;
    }
    // min / max: park both operands, compare a with b, pick one.
    const bool isSigned = (id == Intrinsic::smin || id == Intrinsic::smax);
    const bool isMin = (id == Intrinsic::smin || id == Intrinsic::umin);
    loadToA(a);
    emit("    STA %d,S\n", sp(scratch0));
    loadToA(b);
    emit("    STA %d,S\n", sp(scratch1));
    int aLess = newLabel(), aGe = newLabel(), done = newLabel();
    emit("    LDA %d,S\n", sp(scratch0));
    if (isSigned) {
      int ovf = newLabel();
      emit("    SEC\n    SBC %d,S\n", sp(scratch1));   // N != V means a < b
      bra("BVS", ovf);
      bra("BMI", aLess);
      bra("BRA", aGe);
      deflabel(ovf);
      bra("BMI", aGe);
      bra("BRA", aLess);
    } else {
      emit("    CMP %d,S\n", sp(scratch1));            // carry set: a >= b
      bra("BCS", aGe);
      bra("BRA", aLess);
    }
    deflabel(aLess);
    emit("    LDA %d,S\n", sp(isMin ? scratch0 : scratch1));
    bra("BRA", done);
    deflabel(aGe);
    emit("    LDA %d,S\n", sp(isMin ? scratch1 : scratch0));
    deflabel(done);
    storeAToResult(CI);
  }

  void lowerCall(CallInst *CI) {
    Function *callee = CI->getCalledFunction();
    unsigned n = CI->arg_size();

    if (callee && callee->isIntrinsic()) {
      if (auto *MT = dyn_cast<MemTransferInst>(CI)) { lowerMemTransfer(MT); return; }
      if (auto *MS = dyn_cast<MemSetInst>(CI)) { lowerMemSet(MS); return; }
      switch (callee->getIntrinsicID()) {
      case Intrinsic::lifetime_start:
      case Intrinsic::lifetime_end:
      case Intrinsic::dbg_declare:
      case Intrinsic::dbg_value:
      case Intrinsic::assume:
        return;                       // no code
      case Intrinsic::smin:
      case Intrinsic::smax:
      case Intrinsic::umin:
      case Intrinsic::umax:
      case Intrinsic::abs:
      case Intrinsic::usub_sat:
      case Intrinsic::uadd_sat:
        lowerIntrinsicArith(CI, callee->getIntrinsicID());
        return;
      case Intrinsic::cttz:
      case Intrinsic::ctlz:
      case Intrinsic::ctpop:
        lowerBitCount(CI, callee->getIntrinsicID());
        return;
      default:
        backendError("unsupported intrinsic '" + callee->getName().str() + "' in " + fnName);
        return;
      }
    }

    // ROM data handed to a callee that only reads it: copy it into this frame first and pass that copy's address.
    for (unsigned i = 0; i < n; ++i) {
      if (const GlobalVariable *g = romArgGlobal(CI, i)) {
        const int slotOff = romArgSlot.at({CI, i});
        emitRomToFrame(g, slotOff);
        long off = 0;
        if (auto *GEP = dyn_cast<GEPOperator>(CI->getArgOperand(i))) {
          APInt acc(16, 0);
          if (GEP->accumulateConstantOffset(DL, acc)) off = acc.getSExtValue();
        }
        romAddr[CI->getArgOperand(i)] = slotOff + (int)off;
      }
    }

    // Where each argument goes: register words (A, X, Y; a 32-bit one takes two) until one does not fit, then
    // everything from that argument on is pushed, right to left.
    std::vector<int> reg(n, -1);
    int regsUsed = 0;
    unsigned stackFrom = n;
    for (unsigned i = 0; i < n; ++i) {
      int w = wordsOf(CI->getArgOperand(i));
      if (stackFrom == n && regsUsed + w <= 3) {
        reg[i] = regsUsed;
        regsUsed += w;
      } else {
        if (stackFrom == n) stackFrom = i;
      }
    }

    // Indirect calls: the only hardware indirect-call opcode is
    // JSR (addr,X), which reads its 2-byte target from addr+X. X is also
    // this ABI's arg1 register, so an indirect call can only safely carry
    // arg0 (A) - a nonzero arg1 in X at the JSR would corrupt the target
    // address lookup (it isn't restored afterward; the callee ends up with
    // X=0 as arg1 too, and the jump itself goes to the wrong place).
    if (!callee && (n > 1 || regsUsed > 1)) {
      backendError("indirect call in " + fnName + " takes " +
                   std::to_string(n) +
                   " arguments; only 0 or 1 (one word) is supported through a function "
                   "pointer (X is both the arg1 register and the "
                   "JSR (addr,X) index register)");
      return;
    }

    if (!callee) {
      // Materialize the callee address into the shared icall_target slot
      // before touching A for arg0 below.
      loadToA(CI->getCalledOperand());
      emit("    STA icall_target\n");
    }

    // Push stack args right-to-left (a 32-bit one low word on top).  spDelta tracks the
    // shifting stack pointer so off,S operands stay correct.
    spDelta = 0;
    for (unsigned i = n; i > stackFrom; --i) {
      Value *a = CI->getArgOperand(i - 1);
      loadToA(a);
      if (wordsOf(a) == 2) {
        emit("    PHX\n");
        spDelta += 2;
      }
      emit("    PHA\n");
      spDelta += 2;
    }
    // Register args, highest register first so A (loaded last) is never disturbed; operands are values
    // already in slots, so loading one cannot clobber another.
    for (int i = (int)stackFrom - 1; i >= 0; --i) {
      Value *a = CI->getArgOperand(i);
      loadToA(a);
      if (wordsOf(a) == 1) {
        if (reg[i] == 1) emit("    TAX\n");
        else if (reg[i] == 2) emit("    TAY\n");
      } else if (reg[i] == 1) {
        emit("    TXY\n");      // X:Y = low:high
        emit("    TAX\n");
      }
    }

    if (callee) {
      const std::string cname = callee->getName().str();
      if (farBankOf(*callee) >= 0) {
        emit("    CALL %s\n", cname.c_str());
        emit("    NOP             ; RTL resumes one byte late\n");
      } else {
        if (callerBank() != 0 && stackFrom != n)
          backendError("far function " + fnName + " (bank " + std::to_string(callerBank()) + ") calls the near function " +
                       cname + " with stack arguments (more than 3 words): make " + cname + " far too");
        emitNearCall(cname);
      }
    } else {
      if (callerBank() != 0)
        backendError("indirect call in " + fnName + ": function pointers are not supported in a far bank");
      emit("    LDX #$0000\n");
      emit("    JSR (icall_target,X)\n");
    }

    romAddr.clear();
    const int pushed = spDelta;
    spDelta = 0;
    if (pushed)
      emitPopBytes(pushed);   // keeps the result in A (and X)
    if (!CI->getType()->isVoidTy())
      storeAToResult(CI);
  }

  void lowerInstruction(Instruction *I) {
    if (isDead(*I)) return;
    if (auto *AI = dyn_cast<AllocaInst>(I)) return lowerAlloca(AI);
    if (auto *LI = dyn_cast<LoadInst>(I)) return lowerLoad(LI);
    if (auto *SI = dyn_cast<StoreInst>(I)) return lowerStore(SI);
    if (auto *BO = dyn_cast<BinaryOperator>(I)) return lowerBinary(BO);
    if (auto *CI = dyn_cast<ICmpInst>(I)) return lowerICmp(CI);
    if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) return lowerGEP(GEP);
    if (auto *SI = dyn_cast<SelectInst>(I)) return lowerSelect(SI);
    if (auto *BI = dyn_cast<BranchInst>(I)) return lowerBranch(BI);
    if (auto *SW = dyn_cast<SwitchInst>(I)) return lowerSwitch(SW);
    if (auto *RI = dyn_cast<ReturnInst>(I)) return lowerReturn(RI);
    if (auto *CI = dyn_cast<CallInst>(I)) return lowerCall(CI);
    if (isa<TruncInst>(I) || isa<SExtInst>(I) || isa<ZExtInst>(I) ||
        isa<BitCastInst>(I) || isa<PtrToIntInst>(I) || isa<IntToPtrInst>(I))
      return lowerCast(I);
    if (auto *FR = dyn_cast<FreezeInst>(I)) {      // freeze: pick a definite value for undef/poison; any value will do
      loadToA(FR->getOperand(0));
      storeAToResult(FR);
      return;
    }
    if (isa<UnreachableInst>(I)) { emit("    ; unreachable\n"); return; }
    if (isa<PHINode>(I)) {
      // PHI is realized by copies emitted on predecessor edges (see
      // emitPhiCopies); nothing to do at the PHI's own site.
      return;
    }
    backendError(std::string("unsupported instruction '") +
                 I->getOpcodeName() + "' in " + fnName);
  }

  void run() {
    if (F.isDeclaration())
      return;
    assignSlots();
    int id = 0;
    for (BasicBlock &BB : F)
      blockId[&BB] = id++;

    // A critical edge is one from a block with multiple successors into a block
    // that has PHI nodes. Such edges get a dedicated landing block so the PHI
    // copies happen only on that edge.
    for (BasicBlock &BB : F) {
      auto *BI = dyn_cast<BranchInst>(BB.getTerminator());
      auto *SW = dyn_cast<SwitchInst>(BB.getTerminator());
      if (BI ? BI->isUnconditional() : !SW)
        continue;
      std::set<const BasicBlock *> done;
      for (BasicBlock *succ : successors(&BB)) {
        if (hasPhi(succ) && done.insert(succ).second) {
          int lbl = newLabel();
          edgeLabel[{&BB, succ}] = lbl;
          edgeList.push_back({&BB, succ});
        }
      }
    }

    emit("\n; Function: %s\n", fnName.c_str());
    emit("%s:\n", fnName.c_str());
    emit("    REP #$30        ; 16-bit A, X, Y\n");
    // Pushing the register arguments both spills them and starts the frame; only then is A free for TSC/SBC/TCS
    // (allocating first used to destroy arg0).
    if (nRegArgs >= 3) emit("    PHY          ; arg2\n");
    if (nRegArgs >= 2) emit("    PHX          ; arg1\n");
    if (nRegArgs >= 1) emit("    PHA          ; arg0\n");
    if (extraSize) {
      emit("    TSC\n");
      emit("    SEC\n");
      emit("    SBC #$%04X\n", extraSize & 0xFFFF);
      emit("    TCS\n");
    }
    // Copy stack arguments into frame slots: [S+frameSize+1..2] is the return address (1..3 for a far function, whose
    // CALL pushed PB as well), so the first stack argument is at S+frameSize+3 (+4), the next after it, and a 32-bit one takes two words.
    int stackOff = 0;
    for (Argument &A : F.args()) {
      if (argReg[A.getArgNo()] >= 0) continue;
      for (int w = 0; w < wordsOf(&A); ++w) {
        if (frameSize + retBytes() + stackOff > 255 && !spReported) {
          spReported = true;
          backendError("function " + fnName + " needs more than 255 bytes of stack frame (zpcc gives every value its "
                       "own slot); split the function up");
        }
        emit("    LDA %d,S     ; arg%u (stack)\n", frameSize + retBytes() + stackOff, A.getArgNo());
        emit("    STA %d,S\n", sp(slotOf(&A)) + 2 * w);
        stackOff += 2;
      }
    }

    for (auto &fg : frameGlobal) emitRomToFrame(fg.first, fg.second);

    for (BasicBlock &BB : F) {
      emit(".Lblk_%s_%d:\n", fnName.c_str(), blockId[&BB]);
      for (Instruction &I : BB)
        lowerInstruction(&I);
    }

    // Emit critical-edge landing blocks: PHI copies, then jump to the target.
    for (auto &edge : edgeList) {
      emit(".Ledge_%s_%d:\n", fnName.c_str(), edgeLabel[edge]);
      emitPhiCopies(edge.first, edge.second);
      emit("    BRA .Lblk_%s_%d\n", fnName.c_str(), blockId[edge.second]);
    }
  }
};

// ---------------------------------------------------------------------------
// Global variables
// ---------------------------------------------------------------------------
// The bytes of a constant initializer, little endian, laid out as the data layout says (structs padded, arrays
// element after element).  Returns false for anything that is not plain data (e.g. an address).
static bool fillBytes(const Constant *C, const DataLayout &DL, std::vector<uint8_t> &buf, size_t off) {
  Type *T = C->getType();
  uint64_t size = DL.getTypeAllocSize(T).getFixedValue();
  if (off + size > buf.size()) buf.resize(off + size, 0);
  if (isa<ConstantAggregateZero>(C) || isa<ConstantPointerNull>(C) || isa<UndefValue>(C) || C->isNullValue())
    return true;                                        // already zero
  if (auto *CI = dyn_cast<ConstantInt>(C)) {
    uint64_t v = CI->getZExtValue();
    for (uint64_t i = 0; i < size && i < 8; ++i) buf[off + i] = (uint8_t)((v >> (8 * i)) & 0xFF);
    return true;
  }
  if (auto *CDS = dyn_cast<ConstantDataSequential>(C)) {
    unsigned eb = CDS->getElementByteSize();
    if (!CDS->getElementType()->isIntegerTy()) return false;
    for (unsigned i = 0; i < CDS->getNumElements(); ++i) {
      uint64_t v = CDS->getElementAsInteger(i);
      for (unsigned k = 0; k < eb; ++k) buf[off + i * eb + k] = (uint8_t)((v >> (8 * k)) & 0xFF);
    }
    return true;
  }
  if (auto *CA = dyn_cast<ConstantArray>(C)) {
    uint64_t es = DL.getTypeAllocSize(CA->getType()->getElementType()).getFixedValue();
    for (unsigned i = 0; i < CA->getNumOperands(); ++i)
      if (!fillBytes(cast<Constant>(CA->getOperand(i)), DL, buf, off + i * es)) return false;
    return true;
  }
  if (auto *CS = dyn_cast<ConstantStruct>(C)) {
    const StructLayout *SL = DL.getStructLayout(cast<StructType>(CS->getType()));
    for (unsigned i = 0; i < CS->getNumOperands(); ++i)
      if (!fillBytes(cast<Constant>(CS->getOperand(i)), DL, buf, off + SL->getElementOffset(i))) return false;
    return true;
  }
  return false;
}

static void emitGlobal(GlobalVariable &GV, const DataLayout &DL) {
  if (GV.isDeclaration())
    return;
  std::string name = GV.getName().str();
  std::vector<uint8_t> bytes;
  emit("%s:\n", name.c_str());
  if (!fillBytes(GV.getInitializer(), DL, bytes, 0)) {
    backendError("unsupported initializer for global '" + name + "'");
    return;
  }
  if (bytes.empty()) bytes.push_back(0);
  for (size_t i = 0; i < bytes.size(); i += 16) {
    emit("    .byte ");
    for (size_t j = i; j < bytes.size() && j < i + 16; ++j)
      emit("%s$%02X", j > i ? "," : "", (unsigned)bytes[j]);
    emit("\n");
  }
}

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------
static bool runClang(const std::string &cSource, const std::string &llOut,
                     const std::string &optLevel, const std::string &userFlags) {
  // clang front end -> textual LLVM IR using the 16-bit MSP430 data layout.
  char cmd[4096];
  // -include stdbool.h makes bare `bool`/`true`/`false` work without an
  // explicit include, matching def88186cc's built-in bool support (the
  // "modern 1992 C" dialect both compilers accept).  userFlags carries the
  // -I/-D options passed through on the zpcc command line.
  snprintf(cmd, sizeof(cmd),
           "clang --target=msp430 -S -emit-llvm -O%s -ffreestanding "
           "-include stdbool.h -Wno-implicit-function-declaration %s "
           "-o '%s' '%s'",
           optLevel.c_str(), userFlags.c_str(), llOut.c_str(), cSource.c_str());
  int rc = system(cmd);
  return rc == 0;
}

// --no-icall-slot: leave the shared icall_target slot out of this module. Every module defines it by default, and labels are global, so two
// zpcc outputs in one program need exactly one definition: compile all but one of them with this flag.
static bool g_noIcallSlot = false;

static void emitModule(Module &M) {
  const DataLayout &DL = M.getDataLayout();
  emit("; Generated by zpcc (clang/LLVM DEF88186 backend)\n");
  emit("; ZeroPoint Fantasy Console\n\n");
  emit(".data\n");
  if (g_noIcallSlot)
    emit("; icall_target is defined by another module (--no-icall-slot)\n");
  else
    emit("icall_target: .word 0\n");
  for (GlobalVariable &GV : M.globals())
    checkGlobalUses(GV);
  for (GlobalVariable &GV : M.globals())
    emitGlobal(GV, DL);
  emit("\n.code\n");
  int curBank = 0;
  for (Function &F : M) {
    if (F.isDeclaration()) continue;
    int fb = farBankOf(F);
    if (F.getName() == "main" && fb >= 0) backendError("main cannot be a far function: the start-up code enters it with BRA");
    int b = fb >= 0 ? fb : 0;
    if (b != curBank) {
      emit("\n.BANKSEG %d\n", b);
      curBank = b;
    }
    FnLower FL(F, DL);
    FL.run();
  }
  if (curBank != 0) emit("\n.BANKSEG 0\n");
}

} // namespace

static void usage(const char *prog) {
  fprintf(stderr,
          "zpcc - clang/LLVM C compiler for the DEF88186 CPU\n\n"
          "Usage: %s [options] <input.c|input.ll>\n\n"
          "Options:\n"
          "  -o <file>     Output assembly file (default: <input>.asm)\n"
          "  -I <dir>      Add a header search directory (forwarded to clang)\n"
          "  -D <macro>    Define a preprocessor macro (forwarded to clang)\n"
          "  -O<n|s|z>    clang optimization level for the front end: -O0 (default) .. -O3, -Os, -Oz\n"
          "  --emit-llvm   Emit the intermediate .ll and stop\n"
          "  --keep-ll     Keep the intermediate .ll file\n"
          "  --no-icall-slot  Do not define the icall_target slot (for all but one module of a\n"
          "                multi-file program: labels are global, so it may be defined once)\n"
          "  --bank <n>    Put every function this file defines in cartridge bank n (a far function: CALL /\n"
          "                RTL, see \"Code in other banks\" in README.md); the program needs cpuasm's .BANKSEG\n"
          "  -h, --help    Show this help\n",
          prog);
}

int main(int argc, char **argv) {
  std::string input, output, userFlags;
  std::string optLevel = "0";
  bool emitLLVMOnly = false, keepLL = false;

  // Shell-quote a preprocessor flag argument for the clang command line.
  auto appendFlag = [&](const std::string &f) {
    if (!userFlags.empty()) userFlags += ' ';
    userFlags += '\'' + f + '\'';
  };

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
    else if (a == "-o" && i + 1 < argc) output = argv[++i];
    else if (a == "--emit-llvm") emitLLVMOnly = true;
    else if (a == "--keep-ll") keepLL = true;
    else if (a == "--no-icall-slot") g_noIcallSlot = true;
    else if (a == "--bank" && i + 1 < argc) {
      char *endp = nullptr;
      long n = strtol(argv[++i], &endp, 0);
      if (*endp || n < 0 || n > 127) { fprintf(stderr, "zpcc: --bank expects a cartridge bank, 0-127\n"); return 1; }
      g_bank = (int)n;
    }
    else if (a.rfind("-O", 0) == 0) {
      std::string v = a.substr(2);               // -O0 -O1 -O2 -O3 -Os -Oz ("-O" alone is -O1, as in clang)
      if (v.empty()) v = "1";
      if (v != "0" && v != "1" && v != "2" && v != "3" && v != "s" && v != "z") {
        fprintf(stderr, "zpcc: unknown optimisation level %s (use -O0, -O1, -O2, -O3, -Os or -Oz)\n", a.c_str());
        return 1;
      }
      optLevel = v;
    }
    // Preprocessor flags forwarded to the clang front end.
    else if (a == "-I" && i + 1 < argc) { appendFlag("-I" + std::string(argv[++i])); }
    else if (a == "-D" && i + 1 < argc) { appendFlag("-D" + std::string(argv[++i])); }
    else if (a.rfind("-I", 0) == 0 && a.size() > 2) { appendFlag(a); }
    else if (a.rfind("-D", 0) == 0 && a.size() > 2) { appendFlag(a); }
    else if (!a.empty() && a[0] == '-') { fprintf(stderr, "zpcc: unknown option %s\n", a.c_str()); return 1; }
    else if (!input.empty()) {
      fprintf(stderr, "zpcc: more than one input file (%s, %s): zpcc compiles one .c per run, see \"Several C files\" in llvm_compiler/README.md\n",
              input.c_str(), a.c_str());
      return 1;
    }
    else input = a;
  }

  if (input.empty()) { usage(argv[0]); return 1; }

  std::string base = input;
  size_t dot = base.find_last_of('.');
  if (dot != std::string::npos) base = base.substr(0, dot);
  if (output.empty()) output = base + ".asm";

  bool isIR = input.size() > 3 && input.substr(input.size() - 3) == ".ll";
  std::string llFile = isIR ? input : base + ".ll";

  if (!isIR) {
    if (!runClang(input, llFile, optLevel, userFlags)) {
      fprintf(stderr, "zpcc: clang front end failed\n");
      return 1;
    }
  }

  if (emitLLVMOnly) {
    printf("Emitted LLVM IR: %s\n", llFile.c_str());
    return 0;
  }

  LLVMContext ctx;
  SMDiagnostic err;
  std::unique_ptr<Module> M = parseIRFile(llFile, err, ctx);
  if (!M) {
    err.print("zpcc", errs());
    return 1;
  }

  out = fopen(output.c_str(), "w");
  if (!out) { fprintf(stderr, "zpcc: cannot open %s\n", output.c_str()); return 1; }
  emitModule(*M);
  fclose(out);

  if (!isIR && !keepLL)
    unlink(llFile.c_str());

  if (hadError) {
    unlink(output.c_str());     // never leave half-compiled assembly for the next tool to pick up
    fprintf(stderr, "zpcc: compilation failed; no output written\n");
    return 1;
  }
  printf("Wrote %s\n", output.c_str());
  return 0;
}
