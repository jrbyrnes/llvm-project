//===- GCNGapTracker.cpp - Track gaps in VGPR live intervals --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "GCNGapTracker.h"
#include "GCNSubtarget.h"
#include "SIRegisterInfo.h"
#include "llvm/CodeGen/LiveIntervals.h"

using namespace llvm;

void GCNGapTracker::clear() {
  Reads.clear();
  Defs.clear();
  RemainingReads.clear();
  Widths.clear();
  InGap.clear();
  GapVGPRs = 0;
  NumGaps = 0;
}

void GCNGapTracker::init(MachineBasicBlock::const_iterator Begin,
                         MachineBasicBlock::const_iterator End,
                         const LiveIntervals &LIS) {
  clear();
  if (Begin == End)
    return;
  const MachineFunction &MF = *Begin->getMF();
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  const SIRegisterInfo &TRI =
      *MF.getSubtarget<GCNSubtarget>().getRegisterInfo();

  // The current value of each VGPR and its reads so far.
  struct CurrentValue {
    const VNInfo *VNI = nullptr;
    SmallVector<const MachineInstr *, 4> Reads;
  };
  DenseMap<Register, CurrentValue> Current;
  SmallVector<Register, 8> Seen;
  for (const MachineInstr &MI : make_range(Begin, End)) {
    if (MI.isDebugInstr())
      continue;
    SlotIndex Idx = LIS.getInstructionIndex(MI);
    Seen.clear();
    for (const MachineOperand &MO : MI.operands()) {
      if (!MO.isReg() || !MO.getReg().isVirtual())
        continue;
      Register Reg = MO.getReg();
      if (is_contained(Seen, Reg) || !LIS.hasInterval(Reg) ||
          !TRI.hasVGPRs(MRI.getRegClass(Reg)))
        continue;
      Seen.push_back(Reg);
      LiveQueryResult LRQ = LIS.getInterval(Reg).Query(Idx);
      const VNInfo *ReadVNI =
          MI.readsVirtualRegister(Reg) ? LRQ.valueIn() : nullptr;
      const VNInfo *DefVNI = LRQ.valueDefined();
      CurrentValue &V = Current[Reg];
      if (ReadVNI) {
        if (V.VNI != ReadVNI) {
          V.VNI = ReadVNI;
          V.Reads.clear();
        }
        V.Reads.push_back(&MI);
      }
      if (!DefVNI)
        continue;

      // A read-modify-write extends the old value instead.
      if (!ReadVNI && !V.Reads.empty()) {
        for (const MachineInstr *R : V.Reads) {
          Reads[R].push_back({Reg, V.VNI});
          ++RemainingReads[V.VNI];
        }
        Defs[&MI].push_back(Reg);
        Widths[Reg] = TRI.getRegSizeInBits(*MRI.getRegClass(Reg)) / 32;
        ++NumGaps;
      }
      V.VNI = DefVNI;
      V.Reads.clear();
    }
  }
}

void GCNGapTracker::advance(const MachineInstr &MI) {
  // The last read of a value opens its VGPR's gap, the next def closes it.
  if (auto It = Reads.find(&MI); It != Reads.end())
    for (auto [Reg, VNI] : It->second)
      if (--RemainingReads[VNI] == 0 && InGap.insert(Reg).second)
        GapVGPRs += Widths.lookup(Reg);
  if (auto It = Defs.find(&MI); It != Defs.end())
    for (Register Reg : It->second)
      if (InGap.erase(Reg))
        GapVGPRs -= Widths.lookup(Reg);
}

unsigned GCNGapTracker::getGapVGPRsAfter(const MachineInstr &MI) const {
  unsigned Result = GapVGPRs;
  if (auto It = Reads.find(&MI); It != Reads.end())
    for (auto [Reg, VNI] : It->second)
      if (RemainingReads.lookup(VNI) == 1 && !InGap.contains(Reg))
        Result += Widths.lookup(Reg);
  if (auto It = Defs.find(&MI); It != Defs.end())
    for (Register Reg : It->second)
      if (InGap.contains(Reg))
        Result -= Widths.lookup(Reg);
  return Result;
}

void GCNGapAdjustedRPTracker::setGapPercent(
    unsigned Percent, MachineBasicBlock::const_iterator Begin,
    MachineBasicBlock::const_iterator End) {
  GapPercent = Percent;
  Gaps.clear();
  if (GapPercent)
    Gaps.init(Begin, End, LIS);
}

GCNRegPressure GCNGapAdjustedRPTracker::getPressure() const {
  GCNRegPressure Pressure = GCNManualDownwardRPTracker::getPressure();
  Pressure.addVGPRs(Gaps.getGapVGPRs() * GapPercent / 100);
  return Pressure;
}

GCNRegPressure
GCNGapAdjustedRPTracker::bumpDownwardPressure(const MachineInstr *MI,
                                              const SIRegisterInfo *TRI) const {
  GCNRegPressure Pressure =
      GCNManualDownwardRPTracker::bumpDownwardPressure(MI, TRI);
  Pressure.addVGPRs(Gaps.getGapVGPRsAfter(*MI) * GapPercent / 100);
  return Pressure;
}

void GCNGapAdjustedRPTracker::advance(const MachineInstr &MI) {
  GCNManualDownwardRPTracker::advance(MI);
  if (GapPercent)
    Gaps.advance(MI);
}
