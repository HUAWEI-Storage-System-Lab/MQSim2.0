// M2.4 Checkpoint 3 -- closing a verification gap the Checkpoint 2 entry gate
// identified: Checkpoint 2's own physical-operation tests (test_pslc_physical_
// operations.cpp) proved GetCommandExecutionLatencyForMode returns the right
// VALUE and that a real TSU computes the right BUNDLE SIZE, but every one-shot
// test there used a ControllerStub that overrides SendCommandToChip entirely,
// so the real NVMPHYONFINVDDR2::SendCommandToChip dispatch arithmetic --
// lines like `dieBKE->ActiveCommand->Mode = (*it)->Mode;` and the
// `Expected_finish_time = ... + GetCommandExecutionLatencyForMode(...)`
// scheduling it feeds -- had never actually executed for Mode=PSLC. No
// controlled test was pure calculation either: it ran the genuine, unstubbed
// PHY.
//
// This file closes that gap directly: a real FlashChip, a real
// ONFIChannelNVDDR2, and a real (entirely unstubbed) NVMPHYONFINVDDR2,
// registered with the actual Engine (Simulator), driven through its own
// public SendCommandToChip with hand-built transactions -- one Mode=PSLC,
// one Mode=NATIVE, on separate dies so neither waits on the other -- and the
// resulting Expected_finish_time read back is the PHY's own real scheduling
// decision, not a value this test computed itself.
//
// Independently specified latencies, not copied from any production default:
// chosen deliberately far apart (PSLC program 5000ns vs. native QLC MSB
// program 90000ns) so a correct and an incorrect dispatch could not coincide.
#include <iostream>
#include <list>
#include <string>

#include "FlashChip.h"
#include "ONFIChannelNVDDR2.h"
#include "NVMPHYONFINVDDR2.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "Engine.h"
#include "PhysicalPageAddress.h"

using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::DeviceStats;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::ONFIChannelBase;
using SSD_Components::ONFIChannelNVDDR2;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER NVMPHYONFINVDDR2::SendCommandToChip "
	"a_real_unstubbed_dispatch_schedules_pslc_mode_at_the_mandatory_explicit_latency";

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) { if (!detail.empty()) std::cout << "          " << detail << std::endl; ++failures; }
}

const unsigned int kDies = 2, kPlanes = 1, kBlocks = 8, kPages = 24;

// Independently specified -- not production defaults, not the Checkpoint-1
// closure's own fixture values. Deliberately a huge gap (18x) so a correct
// and an incorrect dispatch could never read as equal by coincidence.
const sim_time_type kNativeRead[4] = { 20000, 30000, 40000, 80000 };
const sim_time_type kNativeProgram[4] = { 40000, 60000, 70000, 90000 };
const sim_time_type kNativeErase = 3000000;
const sim_time_type kOneShotProgramLatency = 90000;
const sim_time_type kSuspendProgram = 100, kSuspendErase = 100;
const sim_time_type kPslcProgram = 5000;
const sim_time_type kPslcRead = 2000;
const sim_time_type kPslcErase = 400000;

NVMTransactionFlashWR* makeWrite(unsigned int die, unsigned int block, unsigned int page, BlockDensityMode mode)
{
	PhysicalPageAddress address(0, 0, die, 0, block, page);
	NVMTransactionFlashWR* t = new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, /*stream*/ 0, /*data_size*/ 4096,
		/*lpa*/ die * 1000 + page, /*ppa*/ die * 1000 + page, address,
		/*user_io_request*/ nullptr, FDPPlacementIdentifierType(), /*content*/ 0,
		/*related_read*/ nullptr, /*write_sectors_bitmap*/ 0xFF, /*timestamp*/ 0);
	t->Mode = mode;
	return t;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	DeviceStats stats;
	FlashChip chip("live.chip", /*channel*/ 0, /*chip*/ 0, Flash_Technology_Type::QLC,
		kDies, kPlanes, kBlocks, kPages,
		const_cast<sim_time_type*>(kNativeRead), kOneShotProgramLatency, const_cast<sim_time_type*>(kNativeProgram),
		kNativeErase, kSuspendProgram, kSuspendErase, /*commProtocolDelayRead*/ 20, /*commProtocolDelayWrite*/ 0,
		/*commProtocolDelayErase*/ 0, kPslcRead, kPslcProgram, kPslcErase);
	Simulator->AddObject(&chip);

	// NVMPHYONFINVDDR2's destructor does `delete[] channels` on the array it is
	// given (mirroring StorageSubsystemBuilder.cpp's own production
	// construction, which always heap-allocates both arrays for exactly this
	// reason) -- a stack array here is undefined behavior at teardown.
	FlashChip** chips = new FlashChip*[1];
	chips[0] = &chip;
	ONFIChannelNVDDR2* channel = new ONFIChannelNVDDR2(/*channelID*/ 0, /*chipCount*/ 1, chips, /*ChannelWidth*/ 1);

	ONFIChannelBase** channels = new ONFIChannelBase*[1];
	channels[0] = channel;
	NVMPHYONFINVDDR2 controller("live.controller", channels, /*ChannelCount*/ 1, /*chipsPerChannel*/ 1,
		/*DieNoPerChip*/ kDies, /*PlaneNoPerDie*/ kPlanes, stats);
	Simulator->AddObject(&controller);

	// Registers SetupTriggers/ValidateSimulationConfig/StartSimulation on both
	// objects and drains the (currently empty) event queue -- harmless, and
	// required before SendCommandToChip's dispatch state is trustworthy.
	Simulator->StartSimulation();
	check(Simulator->Time() == 0, "the engine starts at simulated time 0, a clean baseline for both dispatches");

	// ---- PSLC write, die 0 --------------------------------------------------
	NVMTransactionFlashWR* pslcWrite = makeWrite(/*die*/ 0, /*block*/ 0, /*page*/ 0, BlockDensityMode::PSLC);
	std::list<NVMTransactionFlash*> pslcList = { pslcWrite };
	controller.SendCommandToChip(pslcList);
	const sim_time_type pslcFinish = controller.ExpectedFinishTime(&chip);

	// ---- NATIVE write, die 1 (independent die -- neither dispatch waits on
	// the other, so both finish times are directly comparable from t=0) ------
	NVMTransactionFlashWR* nativeWrite = makeWrite(/*die*/ 1, /*block*/ 0, /*page*/ 0, BlockDensityMode::NATIVE);
	std::list<NVMTransactionFlash*> nativeList = { nativeWrite };
	controller.SendCommandToChip(nativeList);
	const sim_time_type nativeFinish = controller.ExpectedFinishTime(&chip);

	check(pslcFinish > 0, "the real, unstubbed PHY scheduled a nonzero completion time for the PSLC write",
		"pslcFinish=" + std::to_string(pslcFinish));
	check(nativeFinish > 0, "...and for the native write",
		"nativeFinish=" + std::to_string(nativeFinish));
	check(pslcFinish != nativeFinish,
		"the two modes schedule to GENUINELY DIFFERENT completion times through the real dispatch path -- "
		"not a coincidence of both reading some shared default",
		"pslcFinish=" + std::to_string(pslcFinish) + " nativeFinish=" + std::to_string(nativeFinish));
	check(pslcFinish < nativeFinish,
		"the PSLC write -- configured with the far shorter mandatory explicit program latency -- "
		"finishes sooner than the native write, confirming the real dispatch arithmetic actually "
		"consulted Mode rather than defaulting to one value for both",
		"pslcFinish=" + std::to_string(pslcFinish) + " nativeFinish=" + std::to_string(nativeFinish));

	// The gap between the two should track the gap between the two configured
	// program latencies (kNativeProgram's MSB entry, index 3, for a one-page
	// QLC program vs. kPslcProgram) -- allowing slack for channel/protocol
	// overhead this test does not itself recompute, but not so much slack that
	// a dispatch which ignored Mode entirely could pass.
	const sim_time_type expectedGap = kNativeProgram[3] - kPslcProgram;
	const sim_time_type actualGap = nativeFinish - pslcFinish;
	check(actualGap >= expectedGap / 2 && actualGap <= expectedGap * 2,
		"the finish-time gap is in the right ballpark for the configured latency difference, "
		"not an artifact of unrelated channel overhead",
		"expectedGap=" + std::to_string(expectedGap) + " actualGap=" + std::to_string(actualGap));

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
