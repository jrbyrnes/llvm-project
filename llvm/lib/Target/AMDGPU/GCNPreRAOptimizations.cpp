//===-- GCNPreRAOptimizations.cpp -----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// This pass combines split register tuple initialization into a single pseudo:
///
///   undef %0.sub1:sreg_64 = S_MOV_B32 1
///   %0.sub0:sreg_64 = S_MOV_B32 2
/// =>
///   %0:sreg_64 = S_MOV_B64_IMM_PSEUDO 0x200000001
///
/// This is to allow rematerialization of a value instead of spilling. It is
/// supposed to be done after register coalescer to allow it to do its job and
/// before actual register allocation to allow rematerialization.
///
/// Right now the pass only handles 64 bit SGPRs with immediate initializers,
/// although the same shall be possible with other register classes and
/// instructions if necessary.
///
/// This pass also adds register allocation hints to COPY.
/// The hints will be post-processed by SIRegisterInfo::getRegAllocationHints.
/// When using True16, we often see COPY moving a 16-bit value between a VGPR_32
/// and a VGPR_16. If we use the VGPR_16 that corresponds to the lo16 bits of
/// the VGPR_32, the COPY can be completely eliminated.
///
//===----------------------------------------------------------------------===//

#include "GCNPreRAOptimizations.h"
#include "AMDGPU.h"
#include "AMDGPUCoExecInfo.h"
#include "GCNPreRAAntiHints.h"
#include "GCNRegPressure.h"
#include "GCNSubtarget.h"
#include "MCTargetDesc/AMDGPUMCTargetDesc.h"
#include "SIInstrInfo.h"
#include "SIMachineFunctionInfo.h"
#include "SIRegisterInfo.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/Register.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/InitializePasses.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

#define DEBUG_TYPE "amdgpu-pre-ra-optimizations"

static cl::opt<bool>
    EnableAntiHints("amdgpu-anti-hints", cl::Hidden,
                    cl::desc("Enable register allocation anti-hints."),
                    cl::init(true));

static cl::opt<bool> EnableLoopCarriedAcc(
    "amdgpu-loop-carried-acc", cl::Hidden,
    cl::desc("Raise the spill weight of loop-carried WMMA accumulators and "
             "steer them above v255."),
    cl::init(true));

namespace {

class GCNPreRAOptimizationsImpl {
private:
  const SIInstrInfo *TII;
  const SIRegisterInfo *TRI;
  MachineRegisterInfo *MRI;
  LiveIntervals *LIS;
  const MachineLoopInfo *MLI;
  TargetSchedModel SchedModel;

  bool processReg(Register Reg);
  void hintTrue16Copy(const MachineInstr &MI);
  bool optimizeBVHStack(MachineInstr &MI);
  bool flowsInto(const LiveRange &LR, const VNInfo *From, const VNInfo *To,
                 const MachineLoop &L) const;
  bool isCarriedAround(const LiveRange &LR, SlotIndex Idx,
                       const MachineLoop &L) const;
  bool isCarriedAround(const MachineInstr &MI, const MachineLoop &L) const;
  void markLoopCarriedAccumulators(MachineFunction &MF);

public:
  GCNPreRAOptimizationsImpl(LiveIntervals *LS, const MachineLoopInfo *LI)
      : LIS(LS), MLI(LI) {}
  bool run(MachineFunction &MF);
};

class GCNPreRAOptimizationsLegacy : public MachineFunctionPass {
public:
  static char ID;

  GCNPreRAOptimizationsLegacy() : MachineFunctionPass(ID) {}

  bool runOnMachineFunction(MachineFunction &MF) override;

  StringRef getPassName() const override {
    return "AMDGPU Pre-RA optimizations";
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LiveIntervalsWrapperPass>();
    AU.addRequired<MachineLoopInfoWrapperPass>();
    AU.setPreservesAll();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
};
} // End anonymous namespace.

INITIALIZE_PASS_BEGIN(GCNPreRAOptimizationsLegacy, DEBUG_TYPE,
                      "AMDGPU Pre-RA optimizations", false, false)
INITIALIZE_PASS_DEPENDENCY(LiveIntervalsWrapperPass)
INITIALIZE_PASS_DEPENDENCY(MachineLoopInfoWrapperPass)
INITIALIZE_PASS_END(GCNPreRAOptimizationsLegacy, DEBUG_TYPE,
                    "Pre-RA optimizations", false, false)

char GCNPreRAOptimizationsLegacy::ID = 0;

char &llvm::GCNPreRAOptimizationsID = GCNPreRAOptimizationsLegacy::ID;

bool GCNPreRAOptimizationsImpl::processReg(Register Reg) {
  MachineInstr *Def0 = nullptr;
  MachineInstr *Def1 = nullptr;
  uint64_t Init = 0;
  bool Changed = false;
  SmallSet<Register, 32> ModifiedRegs;
  bool IsAGPRDst = TRI->isAGPRClass(MRI->getRegClass(Reg));

  for (MachineInstr &I : MRI->def_instructions(Reg)) {
    switch (I.getOpcode()) {
    default:
      return false;
    case AMDGPU::V_ACCVGPR_WRITE_B32_e64:
      break;
    case AMDGPU::COPY: {
      // Some subtargets cannot do an AGPR to AGPR copy directly, and need an
      // intermdiate temporary VGPR register. Try to find the defining
      // accvgpr_write to avoid temporary registers.

      if (!IsAGPRDst)
        return false;

      Register SrcReg = I.getOperand(1).getReg();

      if (!SrcReg.isVirtual())
        break;

      // Check if source of copy is from another AGPR.
      bool IsAGPRSrc = TRI->isAGPRClass(MRI->getRegClass(SrcReg));
      if (!IsAGPRSrc)
        break;

      // def_instructions() does not look at subregs so it may give us a
      // different instruction that defines the same vreg but different subreg
      // so we have to manually check subreg.
      Register SrcSubReg = I.getOperand(1).getSubReg();
      for (auto &Def : MRI->def_instructions(SrcReg)) {
        if (SrcSubReg != Def.getOperand(0).getSubReg())
          continue;

        if (Def.getOpcode() == AMDGPU::V_ACCVGPR_WRITE_B32_e64) {
          const MachineOperand &DefSrcMO = Def.getOperand(1);

          // Immediates are not an issue and can be propagated in
          // postrapseudos pass. Only handle cases where defining
          // accvgpr_write source is a vreg.
          if (DefSrcMO.isReg() && DefSrcMO.getReg().isVirtual()) {
            // Propagate source reg of accvgpr write to this copy instruction
            I.getOperand(1).setReg(DefSrcMO.getReg());
            I.getOperand(1).setSubReg(DefSrcMO.getSubReg());

            // Reg uses were changed, collect unique set of registers to update
            // live intervals at the end.
            ModifiedRegs.insert(DefSrcMO.getReg());
            ModifiedRegs.insert(SrcReg);

            Changed = true;
          }

          // Found the defining accvgpr_write, stop looking any further.
          break;
        }
      }
      break;
    }
    case AMDGPU::S_MOV_B32:
      if (I.getOperand(0).getReg() != Reg || !I.getOperand(1).isImm() ||
          I.getNumOperands() != 2)
        return false;

      switch (I.getOperand(0).getSubReg()) {
      default:
        return false;
      case AMDGPU::sub0:
        if (Def0)
          return false;
        Def0 = &I;
        Init |= Lo_32(I.getOperand(1).getImm());
        break;
      case AMDGPU::sub1:
        if (Def1)
          return false;
        Def1 = &I;
        Init |= static_cast<uint64_t>(I.getOperand(1).getImm()) << 32;
        break;
      }
      break;
    }
  }

  // For AGPR reg, check if live intervals need to be updated.
  if (IsAGPRDst) {
    if (Changed) {
      for (Register RegToUpdate : ModifiedRegs) {
        LIS->removeInterval(RegToUpdate);
        LIS->createAndComputeVirtRegInterval(RegToUpdate);
      }
    }

    return Changed;
  }

  // For SGPR reg, check if we can combine instructions.
  if (!Def0 || !Def1 || Def0->getParent() != Def1->getParent())
    return Changed;

  LLVM_DEBUG(dbgs() << "Combining:\n  " << *Def0 << "  " << *Def1
                    << "    =>\n");

  if (SlotIndex::isEarlierInstr(LIS->getInstructionIndex(*Def1),
                                LIS->getInstructionIndex(*Def0)))
    std::swap(Def0, Def1);

  LIS->RemoveMachineInstrFromMaps(*Def0);
  LIS->RemoveMachineInstrFromMaps(*Def1);
  auto NewI = BuildMI(*Def0->getParent(), *Def0, Def0->getDebugLoc(),
                      TII->get(AMDGPU::S_MOV_B64_IMM_PSEUDO), Reg)
                  .addImm(Init);

  Def0->eraseFromParent();
  Def1->eraseFromParent();
  LIS->InsertMachineInstrInMaps(*NewI);
  LIS->removeInterval(Reg);
  LIS->createAndComputeVirtRegInterval(Reg);

  LLVM_DEBUG(dbgs() << "  " << *NewI);

  return true;
}

bool GCNPreRAOptimizationsLegacy::runOnMachineFunction(MachineFunction &MF) {
  if (skipFunction(MF.getFunction()))
    return false;
  LiveIntervals *LIS = &getAnalysis<LiveIntervalsWrapperPass>().getLIS();
  const MachineLoopInfo *MLI =
      &getAnalysis<MachineLoopInfoWrapperPass>().getLI();
  return GCNPreRAOptimizationsImpl(LIS, MLI).run(MF);
}

PreservedAnalyses
GCNPreRAOptimizationsPass::run(MachineFunction &MF,
                               MachineFunctionAnalysisManager &MFAM) {
  LiveIntervals *LIS = &MFAM.getResult<LiveIntervalsAnalysis>(MF);
  const MachineLoopInfo *MLI = &MFAM.getResult<MachineLoopAnalysis>(MF);
  GCNPreRAOptimizationsImpl(LIS, MLI).run(MF);
  return PreservedAnalyses::all();
}

// True if value To of LR is computed from value From within L. Values are
// followed back through phis in L other than at its header, and through defs
// that read the previous value, such as a tied WMMA accumulator or a rescale
// of it. A def that does not read the previous value breaks the chain.
bool GCNPreRAOptimizationsImpl::flowsInto(const LiveRange &LR,
                                          const VNInfo *From, const VNInfo *To,
                                          const MachineLoop &L) const {
  SmallVector<const VNInfo *, 8> Worklist = {To};
  SmallPtrSet<const VNInfo *, 8> Visited;
  while (!Worklist.empty()) {
    const VNInfo *VNI = Worklist.pop_back_val();
    if (VNI == From)
      return true;
    if (!Visited.insert(VNI).second)
      continue;
    if (VNI->isPHIDef()) {
      const MachineBasicBlock *MBB = LIS->getMBBFromIndex(VNI->def);
      if (MBB == L.getHeader() || !L.contains(MBB))
        continue;
      for (const MachineBasicBlock *Pred : MBB->predecessors())
        if (const VNInfo *In = LR.getVNInfoBefore(LIS->getMBBEndIdx(Pred)))
          Worklist.push_back(In);
      continue;
    }
    // The previous value is live into the def only if the def reads it.
    if (const VNInfo *In = LR.Query(VNI->def).valueIn())
      Worklist.push_back(In);
  }
  return false;
}

// True if the value of LR that the instruction at Idx reads comes from the phi
// at the header of L, and the value it defines flows back to that phi through
// a latch.
bool GCNPreRAOptimizationsImpl::isCarriedAround(const LiveRange &LR,
                                                SlotIndex Idx,
                                                const MachineLoop &L) const {
  const MachineBasicBlock *Header = L.getHeader();
  const VNInfo *HeaderVNI = LR.getVNInfoAt(LIS->getMBBStartIdx(Header));
  if (!HeaderVNI || !HeaderVNI->isPHIDef() ||
      LIS->getMBBFromIndex(HeaderVNI->def) != Header)
    return false;
  LiveQueryResult Q = LR.Query(Idx);
  if (!Q.valueIn() || !Q.valueDefined() ||
      !flowsInto(LR, HeaderVNI, Q.valueIn(), L))
    return false;
  SmallVector<MachineBasicBlock *, 4> Latches;
  L.getLoopLatches(Latches);
  return any_of(Latches, [&](const MachineBasicBlock *Latch) {
    const VNInfo *Out = LR.getVNInfoBefore(LIS->getMBBEndIdx(Latch));
    return Out && flowsInto(LR, Q.valueDefined(), Out, L);
  });
}

// True if the accumulator of WMMA MI is carried around the back edge of L.
// Only the lanes MI accumulates into count, so other lanes or other values of
// the register that are live around the loop do not make it carried.
bool GCNPreRAOptimizationsImpl::isCarriedAround(const MachineInstr &MI,
                                                const MachineLoop &L) const {
  const MachineOperand &Dst = MI.getOperand(0);
  Register Reg = Dst.getReg();
  const LiveInterval &LI = LIS->getInterval(Reg);
  SlotIndex Idx = LIS->getInstructionIndex(MI);
  LaneBitmask AccMask = Dst.getSubReg()
                            ? TRI->getSubRegIndexLaneMask(Dst.getSubReg())
                            : MRI->getMaxLaneMaskForVReg(Reg);
  if (!LI.hasSubRanges())
    return isCarriedAround(LI, Idx, L);
  bool Carried = false;
  for (const LiveInterval::SubRange &SR : LI.subranges()) {
    if ((SR.LaneMask & AccMask).none())
      continue;
    if (!isCarriedAround(SR, Idx, L))
      return false;
    Carried = true;
  }
  return Carried;
}

// Flag the accumulators of WMMAs that are carried around a loop, so that
// SIRegisterInfo can raise their spill weight and steer them above v255.
// Flags propagate to split products, so no later pass has to repeat this.
void GCNPreRAOptimizationsImpl::markLoopCarriedAccumulators(
    MachineFunction &MF) {
  // Accumulators of different loops in one nest can be live at the same
  // time, so they are gated together, per outermost loop.
  struct LoopNest {
    SmallSetVector<Register, 32> Accs;
    // Loops that some accumulator is carried around.
    SmallSetVector<const MachineLoop *, 4> Loops;
  };
  MapVector<const MachineLoop *, LoopNest> Nests;
  // A register already found carried in a loop is not checked again there.
  // One register can hold unrelated values, so only some of its WMMAs in a
  // loop may be carried.
  SmallDenseSet<std::pair<Register, const MachineLoop *>, 32> Carried;
  for (MachineBasicBlock &MBB : MF) {
    const MachineLoop *Loop = MLI->getLoopFor(&MBB);
    if (!Loop)
      continue;
    for (const MachineInstr &MI : MBB) {
      if (!SIInstrInfo::isWMMA(MI))
        continue;
      const MachineOperand &Dst = MI.getOperand(0);
      if (!Dst.isReg() || !Dst.isTied() || !Dst.getReg().isVirtual() ||
          !LIS->hasInterval(Dst.getReg()) ||
          Carried.contains({Dst.getReg(), Loop}))
        continue;
      LoopNest *Nest = nullptr;
      for (const MachineLoop *L = Loop; L; L = L->getParentLoop()) {
        if (!isCarriedAround(MI, *L))
          continue;
        Carried.insert({Dst.getReg(), L});
        if (!Nest)
          Nest = &Nests[Loop->getOutermostLoop()];
        Nest->Loops.insert(L);
      }
      if (Nest)
        Nest->Accs.insert(Dst.getReg());
    }
  }

  const GCNSubtarget &ST = MF.getSubtarget<GCNSubtarget>();
  SIMachineFunctionInfo *MFI = MF.getInfo<SIMachineFunctionInfo>();
  unsigned BlockSize = MFI->getDynamicVGPRBlockSize();
  unsigned LoVGPRs = AMDGPU::VGPR_32_Lo256RegClass.getNumRegs();
  for (const auto &[Outermost, Nest] : Nests) {
    // Steering parks the accumulators above v255. That only helps once the
    // nest needs more than v0-v255, and must not lower occupancy. Every
    // carried accumulator is live into the header of the loops it is carried
    // around, so the highest pressure at those headers is a cheap lower bound
    // on what the nest needs. Counting all of the nest's accumulators as live
    // at once is an upper bound on what steering adds.
    unsigned Pressure = 0;
    for (const MachineLoop *L : Nest.Loops)
      Pressure = std::max(
          Pressure,
          getRegPressure(*MRI, getLiveRegs(LIS->getMBBStartIdx(L->getHeader()),
                                           *LIS, *MRI))
              .getArchVGPRNum());
    unsigned AccVGPRs = 0;
    for (Register Reg : Nest.Accs)
      AccVGPRs += TRI->getRegSizeInBits(*MRI->getRegClass(Reg)) / 32;
    bool Steer = Pressure > LoVGPRs &&
                 ST.getOccupancyWithNumVGPRs(LoVGPRs + AccVGPRs, BlockSize) >=
                     ST.getOccupancyWithNumVGPRs(Pressure, BlockSize);
    LLVM_DEBUG(dbgs() << (Steer ? "Flagging" : "Not flagging") << ' '
                      << Nest.Accs.size()
                      << " loop-carried accumulators in the loop nest at "
                      << printMBBReference(*Outermost->getHeader()) << " ("
                      << AccVGPRs << " VGPRs, header pressure " << Pressure
                      << ")\n");
    if (!Steer)
      continue;
    for (Register Reg : Nest.Accs)
      MFI->setFlag(Reg, AMDGPU::VirtRegFlag::LOOP_CARRIED_ACC);
  }
}

void GCNPreRAOptimizationsImpl::hintTrue16Copy(const MachineInstr &MI) {
  Register Dst = MI.getOperand(0).getReg();
  Register Src = MI.getOperand(1).getReg();
  const TargetRegisterClass *DstRC = TRI->getRegClassForReg(*MRI, Dst);
  bool IsDst16Bit = AMDGPU::VGPR_16RegClass.hasSubClassEq(DstRC);
  if (Dst.isVirtual() && IsDst16Bit && Src.isPhysical() &&
      TRI->getRegClassForReg(*MRI, Src) == &AMDGPU::VGPR_32RegClass)
    MRI->setRegAllocationHint(Dst, 0, TRI->getSubReg(Src, AMDGPU::lo16));
  if (Src.isVirtual() && MRI->getRegClass(Src) == &AMDGPU::VGPR_16RegClass &&
      Dst.isPhysical() && DstRC == &AMDGPU::VGPR_32RegClass)
    MRI->setRegAllocationHint(Src, 0, TRI->getSubReg(Dst, AMDGPU::lo16));
  if (!Dst.isVirtual() || !Src.isVirtual())
    return;
  if (MRI->getRegClass(Dst) == &AMDGPU::VGPR_32RegClass &&
      MRI->getRegClass(Src) == &AMDGPU::VGPR_16RegClass) {
    MRI->setRegAllocationHint(Dst, AMDGPURI::Size32, Src);
    MRI->setRegAllocationHint(Src, AMDGPURI::Size16, Dst);
  }
  if (IsDst16Bit && MRI->getRegClass(Src) == &AMDGPU::VGPR_32RegClass)
    MRI->setRegAllocationHint(Dst, AMDGPURI::Size16, Src);
}

bool GCNPreRAOptimizationsImpl::optimizeBVHStack(MachineInstr &MI) {
  SmallVector<Register, 2> UseRegs;

  // Find BVH sources for this DS_BVH_STACK instruction.
  auto CheckUse = [&](MachineOperand &Use) {
    Register Reg = Use.getReg();
    for (const MachineInstr &Src : MRI->def_instructions(Reg)) {
      if (!SIInstrInfo::isImage(Src))
        continue;
      const AMDGPU::MIMGInfo *Info = AMDGPU::getMIMGInfo(Src.getOpcode());
      const AMDGPU::MIMGBaseOpcodeInfo *BaseInfo =
          AMDGPU::getMIMGBaseOpcodeInfo(Info->BaseOpcode);
      if (!BaseInfo->BVH)
        continue;
      UseRegs.push_back(Reg);
      break;
    }
  };
  CheckUse(*TII->getNamedOperand(MI, AMDGPU::OpName::data0));
  CheckUse(*TII->getNamedOperand(MI, AMDGPU::OpName::data1));

  if (UseRegs.empty())
    return false;

  // Add implicit uses for entire BVH source registers.
  // This avoids partial reallocation of register which could
  // introduce a premature s_wait_bvhcnt.
  for (Register Reg : UseRegs) {
    MI.addOperand(MachineOperand::CreateReg(Reg, false, true));
    LIS->removeInterval(Reg);
    LIS->createAndComputeVirtRegInterval(Reg);
  }
  LLVM_DEBUG(dbgs() << "Added implicit uses to: " << MI);

  return true;
}

bool GCNPreRAOptimizationsImpl::run(MachineFunction &MF) {
  const GCNSubtarget &ST = MF.getSubtarget<GCNSubtarget>();
  TII = ST.getInstrInfo();
  MRI = &MF.getRegInfo();
  TRI = ST.getRegisterInfo();

  // Anti-hints only steer register allocation, so they do not count as a
  // modification of the function.
  if (EnableAntiHints) {
    SchedModel.init(&ST);
    AMDGPU::HazardContext HCtx{TII, TRI, MRI, LIS, &ST, &SchedModel};
    AMDGPU::applyAntiHintRules(MF, HCtx);
  }

  bool Changed = false;

  // Like the anti-hints above, these flags only adjust spill weights and
  // allocation hints.
  if (EnableLoopCarriedAcc && ST.hasGFX1250Insts())
    markLoopCarriedAccumulators(MF);

  for (unsigned I = 0, E = MRI->getNumVirtRegs(); I != E; ++I) {
    Register Reg = Register::index2VirtReg(I);
    if (!LIS->hasInterval(Reg))
      continue;
    const TargetRegisterClass *RC = MRI->getRegClass(Reg);
    if ((RC->getSizeInBits() != 64 || !TRI->isSGPRClass(RC)) &&
        (ST.hasGFX90AInsts() || !TRI->isAGPRClass(RC)))
      continue;

    Changed |= processReg(Reg);
  }

  const bool HasBVHStack = ST.hasBVHDualAndBVH8Insts();
  const bool HasRealTrue16 = ST.useRealTrue16Insts();

  if (!HasRealTrue16 && !HasBVHStack)
    return Changed;

  for (MachineBasicBlock &MBB : MF) {
    for (MachineInstr &MI : MBB) {
      // Add RA hints to improve True16 COPY elimination.
      if (HasRealTrue16 && MI.getOpcode() == AMDGPU::COPY) {
        hintTrue16Copy(MI);
        continue;
      }
      // Add implicit uses to avoid early wait on intersect ray instructions.
      if (HasBVHStack &&
          (MI.getOpcode() == AMDGPU::DS_BVH_STACK_RTN_B32 ||
           MI.getOpcode() == AMDGPU::DS_BVH_STACK_PUSH8_POP1_RTN_B32 ||
           MI.getOpcode() == AMDGPU::DS_BVH_STACK_PUSH8_POP2_RTN_B64)) {
        Changed |= optimizeBVHStack(MI);
        continue;
      }
    }
  }

  return Changed;
}
