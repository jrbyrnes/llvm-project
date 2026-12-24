//===- GCNGapTrackerTest.cpp ----------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "GCNGapTracker.h"
#include "AMDGPUUnitTests.h"
#include "GCNRegPressure.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/MachineFunctionAnalysis.h"
#include "gtest/gtest.h"

using namespace llvm;

namespace {

class GCNGapTrackerTest : public AMDGPUCodeGenTestBase {
public:
  void SetUp() override { setUpImpl("amdgcn--", "gfx1250", ""); }

  /// Parse \p Body as the body of function "f" and set up the tracker for bb.1.
  void init(StringRef Body) {
    std::string MIR = (R"(
name: f
tracksRegLiveness: true
body: |
)" + Body + R"(
...
)")
                          .str();
    ASSERT_TRUE(parseMIR(MIR));
    MachineFunction &MF = getMF("f");
    LIS = &MFAM.getResult<LiveIntervalsAnalysis>(MF);
    MBB = MF.getBlockNumbered(1);
    for (MachineInstr &MI : *MBB)
      Instrs.push_back(&MI);
    Tracker.reset(MBB->begin(), MBB->end(), *LIS);
  }

  const MachineInstr &instr(unsigned I) const { return *Instrs[I]; }

  /// \returns the gap-adjusted VGPR pressure of bb.1.
  unsigned gapAdjustedPressure() const {
    return computeGapAdjustedVGPRPressure(
        MBB->begin(), MBB->end(), getLiveRegsBefore(instr(0), *LIS), *LIS);
  }

  LiveIntervals *LIS = nullptr;
  MachineBasicBlock *MBB = nullptr;
  SmallVector<MachineInstr *, 8> Instrs;
  GCNGapTracker Tracker;
};

// The value live into the region dies and is then redefined.
TEST_F(GCNGapTrackerTest, LiveInGap) {
  init(R"(
  bb.0:
    %0:vgpr_32 = V_MOV_B32_e32 1, implicit $exec

  bb.1:
    S_NOP 0, implicit %0
    S_NOP 0
    %0:vgpr_32 = V_MOV_B32_e32 2, implicit $exec
    S_NOP 0, implicit %0
    S_ENDPGM 0
)");
  EXPECT_EQ(Tracker.getNumGaps(), 1U);
  EXPECT_EQ(Tracker.getGapVGPRs(), 0U);

  // The last read opens the gap, the def closes it.
  EXPECT_EQ(Tracker.getGapVGPRsAfter(instr(0)), 1U);
  Tracker.schedule(instr(0));
  EXPECT_EQ(Tracker.getGapVGPRs(), 1U);
  Tracker.schedule(instr(1));
  EXPECT_EQ(Tracker.getGapVGPRs(), 1U);
  EXPECT_EQ(Tracker.getGapVGPRsAfter(instr(2)), 0U);
  Tracker.schedule(instr(2));
  EXPECT_EQ(Tracker.getGapVGPRs(), 0U);
  Tracker.schedule(instr(3));
  EXPECT_EQ(Tracker.getGapVGPRs(), 0U);
}

// A VGPR with multiple gaps.
TEST_F(GCNGapTrackerTest, MultipleGaps) {
  init(R"(
  bb.0:
    %0:vgpr_32 = V_MOV_B32_e32 1, implicit $exec

  bb.1:
    S_NOP 0, implicit %0
    %0:vgpr_32 = V_MOV_B32_e32 2, implicit $exec
    S_NOP 0, implicit %0
    %0:vgpr_32 = V_MOV_B32_e32 3, implicit $exec
    S_NOP 0, implicit %0
    S_ENDPGM 0
)");
  EXPECT_EQ(Tracker.getNumGaps(), 2U);
  unsigned Expected[] = {1, 0, 1, 0, 0, 0};
  for (unsigned I = 0; I < Instrs.size(); ++I) {
    Tracker.schedule(instr(I));
    EXPECT_EQ(Tracker.getGapVGPRs(), Expected[I]) << "after instruction " << I;
  }
}

// A read-modify-write extends the old value.
TEST_F(GCNGapTrackerTest, ReadModifyWrite) {
  init(R"(
  bb.0:
    %0:vgpr_32 = V_MOV_B32_e32 1, implicit $exec

  bb.1:
    S_NOP 0, implicit %0
    %0:vgpr_32 = V_ADD_U32_e32 %0, %0, implicit $exec
    S_NOP 0, implicit %0
    S_ENDPGM 0
)");
  EXPECT_EQ(Tracker.getNumGaps(), 0U);
  for (MachineInstr *MI : Instrs) {
    EXPECT_EQ(Tracker.getGapVGPRsAfter(*MI), 0U);
    Tracker.schedule(*MI);
    EXPECT_EQ(Tracker.getGapVGPRs(), 0U);
  }
}

// Reads can be scheduled in any order, the gap opens at the read
// scheduled last.
TEST_F(GCNGapTrackerTest, LastOfSeveralReads) {
  init(R"(
  bb.0:
    %0:vgpr_32 = V_MOV_B32_e32 1, implicit $exec

  bb.1:
    S_NOP 0, implicit %0
    S_NOP 0, implicit %0
    %0:vgpr_32 = V_MOV_B32_e32 2, implicit $exec
    S_NOP 0, implicit %0
    S_ENDPGM 0
)");
  EXPECT_EQ(Tracker.getNumGaps(), 1U);
  // Schedule the reads in reverse order.
  EXPECT_EQ(Tracker.getGapVGPRsAfter(instr(1)), 0U);
  Tracker.schedule(instr(1));
  EXPECT_EQ(Tracker.getGapVGPRs(), 0U);
  EXPECT_EQ(Tracker.getGapVGPRsAfter(instr(0)), 1U);
  Tracker.schedule(instr(0));
  EXPECT_EQ(Tracker.getGapVGPRs(), 1U);
  Tracker.schedule(instr(2));
  EXPECT_EQ(Tracker.getGapVGPRs(), 0U);
}

// The VGPRs in gaps are counted as the live ones.
TEST_F(GCNGapTrackerTest, GapAdjustedPressure) {
  init(R"(
  bb.0:
    %0:vgpr_32 = V_MOV_B32_e32 1, implicit $exec

  bb.1:
    S_NOP 0, implicit %0
    %1:vgpr_32 = V_MOV_B32_e32 2, implicit $exec
    %2:vgpr_32 = V_MOV_B32_e32 3, implicit $exec
    S_NOP 0, implicit %1, implicit %2
    %0:vgpr_32 = V_MOV_B32_e32 4, implicit $exec
    S_NOP 0, implicit %0
    S_ENDPGM 0
)");
  // %1 and %2 are live while %0 is in its gap.
  EXPECT_EQ(gapAdjustedPressure(), 3U);
}

TEST_F(GCNGapTrackerTest, GapAdjustedPressureNoGaps) {
  init(R"(
  bb.0:
    %0:vgpr_32 = V_MOV_B32_e32 1, implicit $exec

  bb.1:
    %1:vgpr_32 = V_MOV_B32_e32 2, implicit $exec
    S_NOP 0, implicit %0, implicit %1
    S_ENDPGM 0
)");
  EXPECT_EQ(gapAdjustedPressure(), 2U);
}

} // end anonymous namespace
