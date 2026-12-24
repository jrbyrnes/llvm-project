//===- GCNGapTracker.h - Track gaps in VGPR live intervals ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// Tracks the gaps in VGPR live intervals while a region is scheduled.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_AMDGPU_GCNGAPTRACKER_H
#define LLVM_LIB_TARGET_AMDGPU_GCNGAPTRACKER_H

#include "GCNRegPressure.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/Register.h"

namespace llvm {

class LiveIntervals;
class MachineInstr;
class VNInfo;

/// An utility to track gaps in live intervals during the scheduling.
/// A gap lies between the last read of a VGPR's value and the next def of the
/// VGPR in the region.
class GCNGapTracker {
public:
  /// Find the gaps in the region [\p Begin, \p End) in its current order.
  /// Called before the region is scheduled; the tracker starts at the
  /// beginning of the region.
  void init(MachineBasicBlock::const_iterator Begin,
            MachineBasicBlock::const_iterator End, const LiveIntervals &LIS);

  void clear();

  /// Update the open gaps for \p MI being scheduled next.
  void advance(const MachineInstr &MI);

  /// \returns the width of the VGPRs in a gap.
  unsigned getGapVGPRs() const { return GapVGPRs; }

  /// \returns the width of the VGPRs in a gap if \p MI
  /// is scheduled next.
  unsigned getGapVGPRsAfter(const MachineInstr &MI) const;

  /// \returns the number of gaps in the region.
  unsigned getNumGaps() const { return NumGaps; }

private:
  /// Per instruction: the values it reads that are followed by a gap.
  DenseMap<const MachineInstr *,
           SmallVector<std::pair<Register, const VNInfo *>, 2>>
      Reads;
  /// Per instruction: the VGPRs whose gap its def closes.
  DenseMap<const MachineInstr *, SmallVector<Register, 2>> Defs;
  /// Unscheduled reads of each value followed by a gap.
  DenseMap<const VNInfo *, unsigned> RemainingReads;
  /// Width of each VGPR with a gap.
  DenseMap<Register, unsigned> Widths;
  /// VGPRs in an open gap.
  DenseSet<Register> InGap;
  unsigned GapVGPRs = 0;
  unsigned NumGaps = 0;
};

/// Downward RP tracker that treats a fraction of gapped VGPRs as live. The
/// register allocator cannot always reuse a register in its live interval gap,
/// so instant RP underestimates the real pressure.
class GCNGappedDownwardRPTracker : public GCNManualDownwardRPTracker {
public:
  GCNGappedDownwardRPTracker(LiveIntervals &LIS)
      : GCNManualDownwardRPTracker(LIS) {}

  /// Count \p Percent of the VGPRs in the gaps of the region
  /// [\p Begin, \p End) as live.
  void setGapPercent(unsigned Percent, MachineBasicBlock::const_iterator Begin,
                     MachineBasicBlock::const_iterator End);

  GCNRegPressure getPressure() const override;

  GCNRegPressure bumpDownwardPressure(const MachineInstr *MI,
                                      const SIRegisterInfo *TRI) const override;

  void advance(const MachineInstr &MI) override;

private:
  GCNGapTracker Gaps;
  unsigned GapPercent = 0;
};

} // namespace llvm

#endif // LLVM_LIB_TARGET_AMDGPU_GCNGAPTRACKER_H
