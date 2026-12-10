// Focused linked test: the priority scheduler must never strand a queue it can serve.
//
// TSUPriorityOutOfOrder picks the next user read or write queue with a weighted
// round-robin scan over the priority classes.  A LOW-priority queue is only
// eligible while the per-chip weight counter has decayed to one, and the scan is
// bounded by the HIGH weight, so it can exhaust its budget and give up while a
// non-empty LOW queue is sitting there.  Both selectors therefore end with a
// fallback sweep from HIGH down to LOW that returns any non-empty queue rather
// than nullptr.  Without it, work that is present and servable is simply not
// issued on those scheduling rounds.
//
// getNextReadServiceQueue and getNextWriteServiceQueue are private, so unlike
// the TSU ownership test this one cannot reach them from a subclass.  It drives
// them through the ordinary public production path instead -
// PrepareForTransactionSubmit, SubmitTransaction, Schedule - and observes which
// queue was selected solely through the transactions the controller stub is
// asked to send to the chip.  Scheduler state advances only as a consequence of
// those real calls; nothing here assigns it, mocks a selector, or restates the
// scheduling algorithm.  Each case knows which priority class it submitted, and
// asserts against that.
//
// Schedule() returns early when no transaction is waiting in the receive slots,
// and decrements its open-request counter into a fatal error if called without a
// matching PrepareForTransactionSubmit.  The driving pattern is therefore one
// prepare/submit/schedule cycle per iteration, which is also what lets the
// weighted scan walk through the states that expose the gap.
//
// The collaborators are satisfiable without building an SSD: TSUBase stores its
// FTL and controller pointers without dereferencing them, FTL's constructor is
// member initialisation plus statistics setup, and GCAndWLUnitBase's constructor
// is pure arithmetic with two pure virtuals.  SLC is chosen so that one-shot
// programming stays disabled and dispatch takes the baseline path.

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
#include "NVMTransactionFlashER.h"
#include "FlashChip.h"

using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::GCAndWLUnitBase;
using SSD_Components::BusChannelStatus;
using SSD_Components::ChipStatus;
using SSD_Components::FTL;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashER;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::TSUPriorityOutOfOrder;
using SSD_Components::Transaction_Source_Type;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTriggerMarker = "MQSIM-UNIT-TRIGGER";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Flushed immediately before a case executes, so that a differential runtime
// failure can be told apart from a setup or build failure.
void trigger(const char* what)
{
	std::cout << kTriggerMarker << " " << what << std::endl;
	std::cout.flush();
}

// The scheduler asks its garbage collector whether GC is in urgent mode before
// choosing a user queue.  Answering "no" keeps every case on the ordinary
// user-IO path.
class GcStub : public GCAndWLUnitBase
{
public:
	explicit GcStub(SSD_Components::DeviceStats& stats)
		: GCAndWLUnitBase("tsu.fallback.gc", nullptr, nullptr, nullptr, nullptr,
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
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override {}
};

sim_time_type readLatencies[4] = {1000, 1000, 1000, 1000};
sim_time_type programLatencies[4] = {2000, 2000, 2000, 2000};

// Keeps the channel and chip permanently available so that every Schedule call
// reaches the selectors, and records exactly which transactions the scheduler
// chose to issue.  That record is the only window this test has onto the
// selector's return value.
class ControllerStub : public NVMPHYONFINVDDR2
{
public:
	explicit ControllerStub(SSD_Components::DeviceStats& stats)
		: NVMPHYONFINVDDR2("tsu.fallback.controller", nullptr, 1, 1, 1, 4, stats),
		  chip("tsu.fallback.chip", 0, 0, Flash_Technology_Type::SLC,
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
		for (NVMTransactionFlash* transaction : transactionList) {
			Dispatched.push_back(transaction);
		}
		++DispatchCalls;
	}

	FlashChip chip;
	std::vector<NVMTransactionFlash*> Dispatched;
	int DispatchCalls = 0;
};

// One scheduler with the collaborators it dereferences.  A fresh instance per
// case keeps the per-chip weighted-scan state independent between cases.
struct SchedulerRig
{
	// The counters of the one device this rig stands for.  Declared before
	// every component that takes a reference to it, so it is constructed
	// first and destroyed last, exactly as the SSDDevice's member is.
	SSD_Components::DeviceStats stats;
	GcStub gc;
	FTL ftl;
	ControllerStub controller;
	TSUPriorityOutOfOrder tsu;

	SchedulerRig()
		: gc(stats),
		  ftl("tsu.fallback.ftl", nullptr,
		      /*channel_no*/ 1, /*chipsPerChannel*/ 1, /*die_no_per_chip*/ 1,
		      /*plane_no_per_die*/ 4, /*block_no_per_plane*/ 8,
		      /*page_no_per_block*/ 16, /*page_size_in_sectors*/ 8,
		      /*avg_flash_read_latency*/ 1000, /*avg_flash_program_latency*/ 2000,
		      /*over_provisioning_ratio*/ 0.07, /*max_allowed_block_erase_count*/ 1000,
		      /*seed*/ 1, stats),
		  controller(stats),
		  tsu("tsu.fallback.tsu", &ftl, &controller, Flash_Technology_Type::SLC,
		      /*Channel_no*/ 1, /*chipsPerChannel*/ 1, /*DieNoPerChip*/ 1,
		      /*PlaneNoPerDie*/ 4,
		      /*WriteReasonableSuspensionTimeForRead*/ 0,
		      /*EraseReasonableSuspensionTimeForRead*/ 0,
		      /*EraseReasonableSuspensionTimeForWrite*/ 0,
		      /*eraseSuspensionEnabled*/ false, /*programSuspensionEnabled*/ false,
		      /*oneShotProgrammingEnabled*/ false)
	{
		ftl.GC_and_WL_Unit = &gc;
	}

	// One complete submission cycle, exactly as production callers perform it.
	void submitAndSchedule(NVMTransactionFlash* transaction)
	{
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(transaction);
		tsu.Schedule();
	}
};

void addressChipZero(NVMTransactionFlash* transaction, unsigned int page)
{
	transaction->address.ChannelID = 0;
	transaction->address.ChipID = 0;
	transaction->address.DieID = 0;
	transaction->address.PlaneID = 0;
	transaction->address.PageID = page;
}

NVMTransactionFlashRD* makeRead(IOFlowPriorityClass::Priority priority, unsigned int page)
{
	NVMTransactionFlashRD* transaction = new NVMTransactionFlashRD(
		Transaction_Source_Type::USERIO, 0, 4096, 0, 0, nullptr, 0, nullptr, 0, 0);
	transaction->priorityClass = priority;
	addressChipZero(transaction, page);
	return transaction;
}

NVMTransactionFlashWR* makeWrite(IOFlowPriorityClass::Priority priority, unsigned int page)
{
	NVMTransactionFlashWR* transaction = new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, 0, 4096, 0, nullptr, 0, 0, 0);
	transaction->priorityClass = priority;
	addressChipZero(transaction, page);
	return transaction;
}

bool wasDispatched(const ControllerStub& controller, NVMTransactionFlash* transaction)
{
	return std::find(controller.Dispatched.begin(), controller.Dispatched.end(), transaction)
	       != controller.Dispatched.end();
}

const int kIterations = 8;

// Every scheduling round finds a non-empty LOW read queue, so every round must
// select it.  The rounds on which the weighted scan exhausts its budget are the
// ones that need the fallback sweep.
void caseReadLowOnly()
{
	trigger("TSUPriorityOutOfOrder::getNextReadServiceQueue read_low_only");

	SchedulerRig rig;
	std::vector<NVMTransactionFlashRD*> submitted;
	for (int i = 0; i < kIterations; i++) {
		NVMTransactionFlashRD* transaction = makeRead(IOFlowPriorityClass::LOW, 10 + i);
		submitted.push_back(transaction);
		rig.submitAndSchedule(transaction);
	}

	std::cout << "  read_low_only: dispatched " << rig.controller.Dispatched.size()
	          << " of " << kIterations << " in " << rig.controller.DispatchCalls
	          << " dispatch calls" << std::endl;

	check(rig.controller.Dispatched.size() == static_cast<size_t>(kIterations),
	      "read_low_only: every LOW read was selected and dispatched");
	for (NVMTransactionFlashRD* transaction : submitted) {
		check(wasDispatched(rig.controller, transaction),
		      "read_low_only: each submitted LOW read reached the chip");
	}

	for (NVMTransactionFlashRD* transaction : submitted) {
		delete transaction;
	}
}

// The write selector carries its own copy of the same fallback, so it needs its
// own case; nothing in the read case exercises it.
void caseWriteLowOnly()
{
	trigger("TSUPriorityOutOfOrder::getNextWriteServiceQueue write_low_only");

	SchedulerRig rig;
	std::vector<NVMTransactionFlashWR*> submitted;
	for (int i = 0; i < kIterations; i++) {
		NVMTransactionFlashWR* transaction = makeWrite(IOFlowPriorityClass::LOW, 40 + i);
		submitted.push_back(transaction);
		rig.submitAndSchedule(transaction);
	}

	std::cout << "  write_low_only: dispatched " << rig.controller.Dispatched.size()
	          << " of " << kIterations << " in " << rig.controller.DispatchCalls
	          << " dispatch calls" << std::endl;

	check(rig.controller.Dispatched.size() == static_cast<size_t>(kIterations),
	      "write_low_only: every LOW write was selected and dispatched");
	for (NVMTransactionFlashWR* transaction : submitted) {
		check(wasDispatched(rig.controller, transaction),
		      "write_low_only: each submitted LOW write reached the chip");
	}

	for (NVMTransactionFlashWR* transaction : submitted) {
		delete transaction;
	}
}

// Control case, not a historical differential: with both classes eligible at the
// same moment the ordinary weighted scan must still prefer HIGH, so the fallback
// cannot be flattening the priority order.
void caseHighPreferred()
{
	trigger("TSUPriorityOutOfOrder::getNextReadServiceQueue high_preferred");

	SchedulerRig rig;
	NVMTransactionFlashRD* highPriority = makeRead(IOFlowPriorityClass::HIGH, 70);
	NVMTransactionFlashRD* lowPriority = makeRead(IOFlowPriorityClass::LOW, 71);

	rig.tsu.PrepareForTransactionSubmit();
	rig.tsu.SubmitTransaction(highPriority);
	rig.tsu.SubmitTransaction(lowPriority);
	rig.tsu.Schedule();

	std::cout << "  high_preferred: dispatched " << rig.controller.Dispatched.size()
	          << ", first is "
	          << (rig.controller.Dispatched.empty()
	                  ? "nothing"
	                  : (rig.controller.Dispatched[0] == highPriority ? "HIGH" : "LOW"))
	          << std::endl;

	check(!rig.controller.Dispatched.empty(), "high_preferred: something was dispatched");
	check(!rig.controller.Dispatched.empty() && rig.controller.Dispatched[0] == highPriority,
	      "high_preferred: HIGH was selected before LOW");
	check(!wasDispatched(rig.controller, lowPriority),
	      "high_preferred: LOW was not selected while HIGH was pending");

	delete highPriority;
	delete lowPriority;
}

// Only an erase is queued, so both user queues are empty when the scheduler runs
// its chip-selection path.  Both user selectors are reached: serviceRead-
// Transaction's ordinary branch calls getNextReadServiceQueue and then, finding
// nothing, evaluates getNextWriteServiceQueue before giving up; serviceWrite-
// Transaction then calls the write selector again.  Only after both report
// nothing does Schedule fall through to the erase.
void caseAllUserQueuesEmpty()
{
	trigger("TSUPriorityOutOfOrder::Schedule all_user_queues_empty");

	SchedulerRig rig;
	PhysicalPageAddress eraseAddress;
	eraseAddress.ChannelID = 0;
	eraseAddress.ChipID = 0;
	eraseAddress.DieID = 0;
	eraseAddress.PlaneID = 0;
	eraseAddress.BlockID = 0;
	eraseAddress.PageID = 0;

	NVMTransactionFlashER* erase =
		new NVMTransactionFlashER(Transaction_Source_Type::GC_WL, 0, eraseAddress);
	rig.submitAndSchedule(erase);

	std::cout << "  all_user_queues_empty: dispatched " << rig.controller.Dispatched.size()
	          << ", erase dispatched " << wasDispatched(rig.controller, erase) << std::endl;

	check(rig.controller.Dispatched.size() == 1,
	      "all_user_queues_empty: exactly one transaction was dispatched");
	check(wasDispatched(rig.controller, erase),
	      "all_user_queues_empty: the dispatched transaction is the erase");

	delete erase;
}

} // namespace

int main()
{
	caseReadLowOnly();
	caseWriteLowOnly();
	caseHighPreferred();
	caseAllUserQueuesEmpty();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
