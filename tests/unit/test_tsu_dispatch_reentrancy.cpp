// A nested dispatch must not touch the list the outer dispatch is sending.
//
// N-35.  TSU dispatch is synchronously re-entrant by design: sealing a one-shot
// wordline can exhaust a write frontier, which triggers garbage collection,
// which submits transactions and re-enters the scheduler while the outer
// dispatch is still running.  That nesting is intended and this test does not
// challenge it.  What was wrong is that both dispatch paths assembled their
// command in ONE shared member, `TSUBase::transaction_dispatch_slots`, so the
// nested invocation cleared the list the outer invocation was about to send.
// The outer call then reached the PHY with an empty list and
// `transaction_list.front()` -- undefined on an empty std::list -- returned the
// sentinel, which read as null and faulted at offset 0x3c.
//
// HOW THIS OBSERVES IT RATHER THAN INSPECTING THE SOURCE.  The controller stub
// re-enters the scheduler from inside SendCommandToChip, which is exactly the
// position GC occupies in the real chain: partway through an outer dispatch,
// synchronously, on the same stack.  The stub then checks what it was actually
// handed.  If the outer command's storage were shared with the nested one, the
// outer list would arrive empty or altered; with invocation-owned storage it
// arrives exactly as it was assembled.
//
// The assertions are about transactions, not about pointers to containers:
// every submitted transaction must be dispatched exactly once, none may vanish,
// none may be duplicated, and the outer command must contain precisely what the
// outer invocation selected.
#include <algorithm>
#include <iostream>
#include <list>
#include <string>
#include <vector>

#include "TSUPriorityOutOfOrder.h"
#include "TSUBase.h"
#include "GCAndWLUnitBase.h"
#include "FTL.h"
#include "NVMPHYONFINVDDR2.h"
#include "Stats.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "FlashChip.h"

using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::GCAndWLUnitBase;
using SSD_Components::BusChannelStatus;
using SSD_Components::ChipStatus;
using SSD_Components::FTL;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::TSUPriorityOutOfOrder;
using SSD_Components::Transaction_Source_Type;
using NVM::FlashMemory::FlashChip;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER TSUBase::dispatch nested_dispatch_does_not_alias_outer_command";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

class GcStub : public GCAndWLUnitBase
{
public:
	explicit GcStub(SSD_Components::DeviceStats& stats)
		: GCAndWLUnitBase("tsu.reentrancy.gc", nullptr, nullptr, nullptr, nullptr,
		                  GC_Block_Selection_Policy_Type::GREEDY,
		                  /*gc_threshold*/ 0.05, /*preemptible_gc_enabled*/ false,
		                  /*gc_hard_threshold*/ 0.005,
		                  /*channel_count*/ 1, /*chipsPerChannel*/ 1,
		                  /*die_no_per_chip*/ 1, /*plane_no_per_die*/ 4,
		                  /*block_no_per_plane*/ 8, /*page_no_per_block*/ 16,
		                  /*sector_no_per_page*/ 8, /*use_copyback*/ false,
		                  /*rho*/ 0.0, /*max_ongoing_gc_reqs_per_plane*/ 1,
		                  /*dynamic_wearleveling_enabled*/ false,
		                  /*static_wearleveling_enabled*/ false,
		                  /*static_wearleveling_threshold*/ 100, /*seed*/ 1,
		                  stats) {}

	bool GCIsInUrgentMode(const FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const NVM::FlashMemory::PhysicalPageAddress&) override {}
};

sim_time_type readLatencies[4] = {1000, 1000, 1000, 1000};
sim_time_type programLatencies[4] = {2000, 2000, 2000, 2000};

// Re-enters the scheduler from inside SendCommandToChip, which is where GC
// re-enters it in production, and records each command it is handed.
class ReenteringControllerStub : public NVMPHYONFINVDDR2
{
public:
	explicit ReenteringControllerStub(SSD_Components::DeviceStats& stats)
		: NVMPHYONFINVDDR2("tsu.reentrancy.controller", nullptr, 1, 1, 1, 4, stats),
		  chip("tsu.reentrancy.chip", 0, 0, Flash_Technology_Type::SLC,
		       /*dieNo*/ 1, /*PlaneNoPerDie*/ 4, /*Block_no_per_plane*/ 8,
		       /*Page_no_per_block*/ 16, readLatencies, /*oneShotProgramLatency*/ 0,
		       programLatencies, /*eraseLatency*/ 5000,
		       /*suspendProgramLatency*/ 100, /*suspendEraseLatency*/ 100) {}

	BusChannelStatus GetChannelStatus(flash_channel_ID_type) override { return BusChannelStatus::IDLE; }
	FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override { return &chip; }
	ChipStatus GetChipStatus(FlashChip*) override { return ChipStatus::IDLE; }
	bool HasSuspendedCommand(FlashChip*) override { return false; }
	sim_time_type ExpectedFinishTime(FlashChip*) override { return 0; }

	void SendCommandToChip(std::list<NVMTransactionFlash*>& transactionList) override
	{
		// Record the command exactly as handed over, and note whether it was
		// empty -- an empty command is what N-35 produced, and the PHY now
		// refuses it, so seeing one here at all is the failure.
		Commands.push_back(std::vector<NVMTransactionFlash*>(
			transactionList.begin(), transactionList.end()));
		if (transactionList.empty()) {
			++EmptyCommands;
		}

		if (nested != nullptr && !ReenteredYet) {
			ReenteredYet = true;
			// Nested dispatch, synchronously, on this stack -- GC's position.
			Tsu->PrepareForTransactionSubmit();
			Tsu->SubmitTransaction(nested);
			Tsu->Schedule();
		}

		// Whatever the nested call did, the outer caller's list must be intact
		// when control returns to it.  Re-read it here after the re-entry.
		if (ReenteredYet) {
			SizeSeenAfterReentry.push_back(transactionList.size());
		}
	}

	FlashChip chip;
	std::vector<std::vector<NVMTransactionFlash*>> Commands;
	std::vector<std::size_t> SizeSeenAfterReentry;
	int EmptyCommands = 0;
	bool ReenteredYet = false;
	NVMTransactionFlash* nested = nullptr;
	TSUPriorityOutOfOrder* Tsu = nullptr;
};

struct Rig
{
	SSD_Components::DeviceStats stats;
	GcStub gc;
	FTL ftl;
	ReenteringControllerStub controller;
	TSUPriorityOutOfOrder tsu;

	Rig()
		: gc(stats),
		  ftl("tsu.reentrancy.ftl", nullptr, 1, 1, 1, 4, 8, 16, 8, 1000, 2000,
		      0.07, 1000, 1, stats),
		  controller(stats),
		  tsu("tsu.reentrancy.tsu", &ftl, &controller, Flash_Technology_Type::SLC,
		      1, 1, 1, 4, 0, 0, 0, false, false, /*oneShotProgrammingEnabled*/ false)
	{
		ftl.GC_and_WL_Unit = &gc;
		controller.Tsu = &tsu;
	}
};

void addressPlane(NVMTransactionFlash* t, unsigned int plane, unsigned int page)
{
	t->address.ChannelID = 0;
	t->address.ChipID = 0;
	t->address.DieID = 0;
	t->address.PlaneID = plane;
	t->address.PageID = page;
}

NVMTransactionFlashRD* makeRead(unsigned int plane, unsigned int page)
{
	NVMTransactionFlashRD* t = new NVMTransactionFlashRD(
		Transaction_Source_Type::USERIO, 0, 4096, 0, 0, nullptr, 0, nullptr, 0, 0);
	t->priorityClass = IOFlowPriorityClass::HIGH;
	addressPlane(t, plane, page);
	return t;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	Rig rig;

	// The outer command: two reads on distinct planes of the same die, which the
	// multiplane path groups into one command.
	NVMTransactionFlashRD* outerA = makeRead(0, 4);
	NVMTransactionFlashRD* outerB = makeRead(1, 4);
	// Submitted from inside the outer command's SendCommandToChip.
	NVMTransactionFlashRD* nested = makeRead(2, 9);
	rig.controller.nested = nested;

	rig.tsu.PrepareForTransactionSubmit();
	rig.tsu.SubmitTransaction(outerA);
	rig.tsu.SubmitTransaction(outerB);
	rig.tsu.Schedule();

	check(rig.controller.ReenteredYet,
		"the nested dispatch actually ran -- the test is exercising re-entrancy, "
		"not passing vacuously");

	check(rig.controller.EmptyCommands == 0,
		"no command reached the PHY empty; an empty command is exactly what N-35 "
		"produced before the outer list became invocation-owned");

	// The outer list must still hold its own transactions when the nested call
	// returns into it.
	bool outer_intact = true;
	for (std::size_t s : rig.controller.SizeSeenAfterReentry) {
		if (s == 0) { outer_intact = false; }
	}
	check(outer_intact,
		"after a nested dispatch returns, the outer invocation's list is still "
		"non-empty -- the nested call neither cleared nor consumed it");

	// Every submitted transaction dispatched exactly once: nothing dropped by the
	// nested clear, nothing duplicated by re-sending a shared buffer.
	std::vector<NVMTransactionFlash*> all;
	for (const std::vector<NVMTransactionFlash*>& cmd : rig.controller.Commands) {
		all.insert(all.end(), cmd.begin(), cmd.end());
	}
	for (NVMTransactionFlash* t : {static_cast<NVMTransactionFlash*>(outerA),
	                               static_cast<NVMTransactionFlash*>(outerB),
	                               static_cast<NVMTransactionFlash*>(nested)}) {
		const long n = std::count(all.begin(), all.end(), t);
		check(n == 1, std::string("each submitted transaction is dispatched exactly once "
			"(observed ") + std::to_string(n) + " for one of them)");
	}

	// No command may mix an outer transaction with the nested one: that would
	// mean the nested invocation appended into the outer invocation's list.
	bool no_mixing = true;
	for (const std::vector<NVMTransactionFlash*>& cmd : rig.controller.Commands) {
		const bool has_outer =
			std::find(cmd.begin(), cmd.end(), static_cast<NVMTransactionFlash*>(outerA)) != cmd.end()
			|| std::find(cmd.begin(), cmd.end(), static_cast<NVMTransactionFlash*>(outerB)) != cmd.end();
		const bool has_nested =
			std::find(cmd.begin(), cmd.end(), static_cast<NVMTransactionFlash*>(nested)) != cmd.end();
		if (has_outer && has_nested) { no_mixing = false; }
	}
	check(no_mixing,
		"no single command contains both an outer and the nested transaction -- the "
		"nested invocation did not append into the outer invocation's list");

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
