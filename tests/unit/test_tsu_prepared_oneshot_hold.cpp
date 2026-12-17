// A one-shot bundle that cannot be issued must be held verbatim, not dropped
// and not rebuilt.
//
// N-45.  dispatchOneShotForChip selects a bundle while the target die is free,
// stamps its transactions, removes them from wordlineWriteBuffers and
// wordlineDeadlines, and seals the wordline at the block manager.  The seal can
// exhaust a write frontier, take a new block, enter garbage collection, and
// re-enter the scheduler synchronously -- and that nested dispatch can issue a
// command to the very die the outer invocation is preparing for.  The outer
// invocation then sent anyway, against a precondition that was true when it
// started and false by the time it acted.  The PHY rejects a command for a busy
// die with PRINT_ERROR, which exits the process.
//
// The maintainer-locked repair is a PREPARED-BUNDLE HOLD.  Once a bundle is
// sealed it is past the point of no return: its transactions are gone from the
// buffers, and SealOneShotWordline returns early on a second call for the same
// wordline, so the bundle cannot be recreated later.  It is therefore kept
// exactly as prepared -- same transactions, same order, same grouping -- and
// issued unchanged once the die is free.
//
// WHAT THIS TEST OBSERVES.  Three things the hold must guarantee, none of which
// can be read off the source:
//
//   1. LIFECYCLE -- while the die is busy nothing reaches the PHY; when the die
//      frees, the bundle is issued.
//   2. IDENTITY  -- the issued command holds precisely the transactions that
//      were prepared, in the order they were prepared, once each.  Not a
//      re-selection from whatever the buffers hold later, not a merge with
//      transactions that arrived in the meantime, not a re-split.
//   3. CARDINALITY -- a die holding a prepared bundle is skipped by fresh
//      selection, so fresh work never builds a second bundle for that die.
//   4. QUEUEING -- a second bundle CAN still reach the hold through nested
//      dispatch on the same die (outer and nested call both select the die
//      before either holds; see preparedOneShotBundles in TSUBase.h).  Host
//      TRIMs from KvGen reached that path end to end, where it used to stop
//      the run with PRINT_ERROR.  Both bundles must be kept and issued one at
//      a time, in hold order, as the die frees.
//
// It also asserts that the wordline is NOT sealed a second time on the retry:
// re-sealing is the one thing the prepared bundle exists to avoid.
//
// HOW IT REACHES THE PRODUCTION PATH.  The transactions go in through
// SubmitTransaction/Schedule on a real TSUPriorityOutOfOrder, so real
// buffering, real selection, the real seal call and the real revalidation all
// run.  The stub controls only what the PHY controls in production: whether the
// die is free.  Reporting a die busy is not a simulation of the bug, it IS the
// condition -- NVMPHYONFINVDDR2::IsDieAvailable reports exactly this flag, and
// SendCommandToChip fails on exactly this flag.
//
// The system-level counterpart is the N-45 reproducer, which drives the real
// garbage-collection re-entrancy end to end; this test pins the state machine.
#include <algorithm>
#include <iostream>
#include <list>
#include <string>
#include <vector>

#include "TSUPriorityOutOfOrder.h"
#include "TSUBase.h"
#include "GCAndWLUnitBase.h"
#include "FlashBlockManagerMultiStream.h"
#include "FTL.h"
#include "NVMPHYONFINVDDR2.h"
#include "Stats.h"
#include "NVMTransactionFlashWR.h"
#include "FlashChip.h"

using SSD_Components::BusChannelStatus;
using SSD_Components::ChipStatus;
using SSD_Components::FTL;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::GCAndWLUnitBase;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::TSUPriorityOutOfOrder;
using SSD_Components::Transaction_Source_Type;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER TSUBase::dispatchOneShotForChip "
	"unissuable_oneshot_bundle_is_held_verbatim_and_issued_once";

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "          " << detail << std::endl;
		}
		++failures;
	}
}

const unsigned int kChannels = 1;
const unsigned int kChips = 1;
const unsigned int kDies = 1;
const unsigned int kPlanes = 4;
const unsigned int kBlocks = 8;
const unsigned int kPages = 16;

// TLC gives oneShotBundleSize == 3; see the switch in TSUBase's constructor.
const unsigned int kBundleSize = 3;

class GcStub : public GCAndWLUnitBase
{
public:
	explicit GcStub(SSD_Components::DeviceStats& stats)
		: GCAndWLUnitBase("n45.gc", nullptr, nullptr, nullptr, nullptr,
		                  GC_Block_Selection_Policy_Type::GREEDY,
		                  /*gc_threshold*/ 0.05, /*preemptible_gc_enabled*/ false,
		                  /*gc_hard_threshold*/ 0.005,
		                  kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		                  /*sector_no_per_page*/ 8, /*use_copyback*/ false,
		                  /*rho*/ 0.0, /*max_ongoing_gc_reqs_per_plane*/ 1,
		                  /*dynamic_wearleveling_enabled*/ false,
		                  /*static_wearleveling_enabled*/ false,
		                  /*static_wearleveling_threshold*/ 100, /*seed*/ 1,
		                  stats) {}

	bool GCIsInUrgentMode(const FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override {}
};

// Counts seals so the retry can be shown not to seal again.  Delegates to the
// real implementation; nothing about sealing is reimplemented here.
class SealCountingBlockManager : public FlashBlockManagerMultiStream
{
public:
	SealCountingBlockManager()
		: FlashBlockManagerMultiStream(nullptr, /*max_allowed_block_erase_count*/ 1000,
		                               /*total_concurrent_streams_no*/ 1,
		                               kChannels, kChips, kDies, kPlanes, kBlocks, kPages) {}

	void SealOneShotWordline(const NVMTransactionFlashWR* transaction,
	                         unsigned int oneShotBundleSize)
	{
		++SealCalls;
		FlashBlockManagerMultiStream::SealOneShotWordline(transaction, oneShotBundleSize);
	}

	int SealCalls = 0;
};

sim_time_type readLatencies[4] = {1000, 1000, 1000, 1000};
sim_time_type programLatencies[4] = {2000, 2000, 2000, 2000};

// Owns the die-availability answer, which is the whole point: in production the
// die becomes busy underneath the outer dispatch, and the PHY reports it
// through exactly this call.
class ControllerStub : public NVMPHYONFINVDDR2
{
public:
	explicit ControllerStub(SSD_Components::DeviceStats& stats)
		: NVMPHYONFINVDDR2("n45.controller", nullptr, kChannels, kChips, kDies, kPlanes, stats),
		  chip("n45.chip", 0, 0, Flash_Technology_Type::TLC,
		       kDies, kPlanes, kBlocks, kPages, readLatencies,
		       /*oneShotProgramLatency*/ 3000, programLatencies, /*eraseLatency*/ 5000,
		       /*suspendProgramLatency*/ 100, /*suspendEraseLatency*/ 100) {}

	BusChannelStatus GetChannelStatus(flash_channel_ID_type) override { return BusChannelStatus::IDLE; }
	FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override { return &chip; }
	// Chip-level status stays IDLE throughout: the scheduler's entry gate is
	// chip-level, and this test is about the die-level precondition that the
	// chip-level gate does not cover.
	ChipStatus GetChipStatus(FlashChip*) override { return ChipStatus::IDLE; }
	bool HasSuspendedCommand(FlashChip*) override { return false; }
	sim_time_type ExpectedFinishTime(FlashChip*) override { return 0; }

	bool IsDieAvailable(FlashChip*, flash_die_ID_type) override
	{
		++AvailabilityQueries;
		return DieFree;
	}

	void SendCommandToChip(std::list<NVMTransactionFlash*>& transactionList) override
	{
		Commands.push_back(std::vector<NVMTransactionFlash*>(
			transactionList.begin(), transactionList.end()));
		// Mirrors the PHY's own refusal: a command for a busy die is the failure
		// N-45 was.  Recorded rather than fatal so the test can report it.
		if (!DieFree) {
			++CommandsSentToBusyDie;
		}
	}

	FlashChip chip;
	bool DieFree = true;
	int AvailabilityQueries = 0;
	int CommandsSentToBusyDie = 0;
	std::vector<std::vector<NVMTransactionFlash*>> Commands;
};

// Exposes the protected prepared-bundle state so the invariant can be observed
// directly instead of inferred from PHY traffic alone.
class TsuProbe : public TSUPriorityOutOfOrder
{
public:
	TsuProbe(FTL* ftl, NVMPHYONFINVDDR2* controller)
		: TSUPriorityOutOfOrder("n45.tsu", ftl, controller, Flash_Technology_Type::TLC,
		                        kChannels, kChips, kDies, kPlanes, 0, 0, 0,
		                        /*eraseSuspensionEnabled*/ false,
		                        /*programSuspensionEnabled*/ false,
		                        /*oneShotProgrammingEnabled*/ true) {}

	using TSUBase::preparedOneShotBundles;
	using TSUBase::preparedOneShotHolds;
	using TSUBase::preparedOneShotIssues;
	using TSUBase::oneShotBundleSize;
	// The production retry entry point.  NVMPHYONFINVDDR2 broadcasts a chip-idle
	// signal the moment the last die of a chip finishes, and TSUBase registers
	// this handler for it in SetupTriggers; it is what re-offers a held bundle.
	// No polling and no new timer were introduced for the retry, which is why the
	// test has to reach for the existing signal rather than a retry entry of its
	// own.
	using TSUBase::handleChipIdleSignal;

	using TSUBase::holdPreparedOneShotBundle;
	using TSUBase::ChipDieKey;

	std::size_t HeldBundleCount() const
	{
		std::size_t n = 0;
		for (const auto& entry : preparedOneShotBundles) {
			n += entry.second.size();
		}
		return n;
	}

	std::vector<NVMTransactionFlash*> HeldTransactions() const
	{
		std::vector<NVMTransactionFlash*> out;
		for (const auto& entry : preparedOneShotBundles) {
			for (const auto& held : entry.second) {
				out.insert(out.end(), held.Transactions.begin(),
					held.Transactions.end());
			}
		}
		return out;
	}
};

struct Rig
{
	SSD_Components::DeviceStats stats;
	GcStub gc;
	SealCountingBlockManager bm;
	FTL ftl;
	ControllerStub controller;
	TsuProbe tsu;

	Rig()
		: gc(stats),
		  ftl("n45.ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		      8, 1000, 2000, 0.07, 1000, 1, stats),
		  controller(stats),
		  tsu(&ftl, &controller)
	{
		ftl.GC_and_WL_Unit = &gc;
		ftl.BlockManager = &bm;
	}
};

// A write addressed so that all pages of one call share a wordline: the key is
// (channel, chip, die, plane, block, page / oneShotBundleSize).
NVMTransactionFlashWR* makeWrite(unsigned int plane, unsigned int block, unsigned int page)
{
	PhysicalPageAddress address;
	address.ChannelID = 0;
	address.ChipID = 0;
	address.DieID = 0;
	address.PlaneID = plane;
	address.BlockID = block;
	address.PageID = page;

	NVMTransactionFlashWR* t = new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, /*stream_id*/ 0, /*data_size*/ 4096,
		/*lpa*/ plane * 1000 + page, /*ppa*/ plane * 1000 + page, address,
		/*user_io_request*/ nullptr, /*fdpPlacementIdentifier*/ FDPPlacementIdentifierType(),
		/*content*/ 0, /*related_read*/ nullptr,
		/*write_sectors_bitmap*/ 0xFF, /*data_timestamp*/ 0);
	t->priorityClass = IOFlowPriorityClass::HIGH;
	return t;
}

void submit(TsuProbe& tsu, const std::vector<NVMTransactionFlashWR*>& writes)
{
	tsu.PrepareForTransactionSubmit();
	for (NVMTransactionFlashWR* w : writes) {
		tsu.SubmitTransaction(w);
	}
	tsu.Schedule();
}

std::vector<NVMTransactionFlash*> flatten(
	const std::vector<std::vector<NVMTransactionFlash*>>& commands)
{
	std::vector<NVMTransactionFlash*> out;
	for (const std::vector<NVMTransactionFlash*>& c : commands) {
		out.insert(out.end(), c.begin(), c.end());
	}
	return out;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	Rig rig;

	check(rig.tsu.oneShotBundleSize == kBundleSize,
		"the rig really is in one-shot mode with a bundle larger than one page -- "
		"otherwise none of what follows would be exercised",
		"oneShotBundleSize=" + std::to_string(rig.tsu.oneShotBundleSize));

	// ---- The die is taken while the bundle is being prepared. ----------------
	// A full wordline on plane 0: pages 0,1,2 all map to wordline 0.
	std::vector<NVMTransactionFlashWR*> first;
	for (unsigned int p = 0; p < kBundleSize; p++) {
		first.push_back(makeWrite(/*plane*/ 0, /*block*/ 0, /*page*/ p));
	}

	rig.controller.DieFree = false;   // the state the nested dispatch leaves behind
	submit(rig.tsu, first);

	check(rig.controller.AvailabilityQueries > 0,
		"the dispatch asked whether the die was still available before issuing -- "
		"the revalidation that N-45 was missing actually happens");

	check(rig.controller.Commands.empty(),
		"nothing was sent to the PHY while the die was busy",
		std::to_string(rig.controller.Commands.size()) + " command(s) were sent");

	check(rig.controller.CommandsSentToBusyDie == 0,
		"no command was issued against a busy die -- this is the failure N-45 was");

	check(rig.tsu.HeldBundleCount() == 1,
		"exactly one bundle is being held",
		"held=" + std::to_string(rig.tsu.HeldBundleCount()));

	check(rig.tsu.preparedOneShotHolds == 1 && rig.tsu.preparedOneShotIssues == 0,
		"the bundle is recorded as prepared-and-unissued");

	// The held bundle must be the transactions that were prepared, in order.
	std::vector<NVMTransactionFlash*> held = rig.tsu.HeldTransactions();
	bool held_matches = held.size() == first.size();
	for (std::size_t i = 0; held_matches && i < first.size(); i++) {
		if (held[i] != static_cast<NVMTransactionFlash*>(first[i])) { held_matches = false; }
	}
	check(held_matches,
		"the held bundle holds exactly the prepared transactions, in the order they "
		"were prepared -- it was moved, not rebuilt",
		"held " + std::to_string(held.size()) + " of " + std::to_string(first.size()));

	const int sealsAfterHold = rig.bm.SealCalls;

	// ---- Fresh work arrives for the same die while the bundle is held. -------
	// Cardinality: this must NOT produce a second prepared bundle for the die,
	// and must not be merged into the one already prepared.
	std::vector<NVMTransactionFlashWR*> second;
	for (unsigned int p = 0; p < kBundleSize; p++) {
		second.push_back(makeWrite(/*plane*/ 1, /*block*/ 0, /*page*/ p));
	}
	submit(rig.tsu, second);

	check(rig.tsu.HeldBundleCount() == 1,
		"fresh work for a die that already holds a prepared bundle does not create a "
		"second one -- the single-slot cardinality invariant holds",
		"held=" + std::to_string(rig.tsu.HeldBundleCount()));

	check(rig.tsu.preparedOneShotHolds == 1,
		"no second hold was recorded",
		"holds=" + std::to_string(rig.tsu.preparedOneShotHolds));

	std::vector<NVMTransactionFlash*> heldAfterFresh = rig.tsu.HeldTransactions();
	bool unmerged = heldAfterFresh.size() == first.size();
	for (std::size_t i = 0; unmerged && i < first.size(); i++) {
		if (heldAfterFresh[i] != static_cast<NVMTransactionFlash*>(first[i])) { unmerged = false; }
	}
	check(unmerged,
		"the prepared bundle was not merged with the transactions that arrived after "
		"it was sealed, and was not re-split",
		"now holds " + std::to_string(heldAfterFresh.size()) + " transactions");

	check(rig.controller.Commands.empty(),
		"still nothing sent while the die is busy, including the newly arrived work");

	// ---- The die frees.  The prepared bundle goes first, unchanged. ----------
	// Delivered through the signal the PHY raises when a chip goes idle, which is
	// the retry path in production -- not a call invented for the test.
	rig.controller.DieFree = true;
	TsuProbe::handleChipIdleSignal(&rig.tsu, &rig.controller.chip);

	check(rig.tsu.preparedOneShotIssues == 1,
		"the held bundle was issued once the die was free",
		"issues=" + std::to_string(rig.tsu.preparedOneShotIssues));

	check(rig.tsu.HeldBundleCount() == 0,
		"nothing is still held -- the bundle was not stranded");

	check(!rig.controller.Commands.empty(),
		"a command reached the PHY after the die freed");

	if (!rig.controller.Commands.empty()) {
		const std::vector<NVMTransactionFlash*>& firstCmd = rig.controller.Commands.front();
		bool issued_verbatim = firstCmd.size() == first.size();
		for (std::size_t i = 0; issued_verbatim && i < first.size(); i++) {
			if (firstCmd[i] != static_cast<NVMTransactionFlash*>(first[i])) { issued_verbatim = false; }
		}
		check(issued_verbatim,
			"the first command issued after the die freed is the prepared bundle, "
			"identical in content and order -- prepared work is not overtaken by fresh "
			"work, and is not re-selected from the buffers",
			"command size " + std::to_string(firstCmd.size()));
	}

	check(rig.bm.SealCalls == sealsAfterHold,
		"issuing the held bundle did not seal its wordline again -- the bundle was "
		"already sealed before it was held, and a second seal is exactly what the "
		"hold exists to avoid",
		"seals " + std::to_string(sealsAfterHold) + " -> " + std::to_string(rig.bm.SealCalls));

	// Every prepared transaction issued exactly once, none duplicated by being
	// both held and re-selected.
	std::vector<NVMTransactionFlash*> all = flatten(rig.controller.Commands);
	bool each_once = true;
	for (NVMTransactionFlashWR* w : first) {
		if (std::count(all.begin(), all.end(), static_cast<NVMTransactionFlash*>(w)) != 1) {
			each_once = false;
		}
	}
	check(each_once,
		"each transaction of the prepared bundle was dispatched exactly once -- the "
		"hold neither lost nor duplicated work");

	check(rig.controller.CommandsSentToBusyDie == 0,
		"across the whole lifecycle, no command was ever issued to a busy die");

	// ---- Two bundles held for one die (nested same-die dispatch). ------------
	// Reached through the production hold entry, the one both the outer and the
	// nested dispatch call.  The bundles are sealed already, so neither may be
	// dropped or merged; they go out one per die-free signal, oldest first.
	rig.controller.Commands.clear();
	rig.controller.DieFree = false;
	const unsigned long holdsBefore = rig.tsu.preparedOneShotHolds;
	const unsigned long issuesBefore = rig.tsu.preparedOneShotIssues;
	std::vector<NVMTransactionFlashWR*> nestedA;
	std::vector<NVMTransactionFlashWR*> nestedB;
	for (unsigned int p = 0; p < kBundleSize; p++) {
		nestedA.push_back(makeWrite(/*plane*/ 2, /*block*/ 1, /*page*/ p));
		nestedB.push_back(makeWrite(/*plane*/ 3, /*block*/ 1, /*page*/ p));
	}
	std::list<NVMTransactionFlash*> bundleA(nestedA.begin(), nestedA.end());
	std::list<NVMTransactionFlash*> bundleB(nestedB.begin(), nestedB.end());
	const TsuProbe::ChipDieKey die0 = { 0, 0, 0 };
	rig.tsu.holdPreparedOneShotBundle(die0, bundleA);
	rig.tsu.holdPreparedOneShotBundle(die0, bundleB);

	check(rig.tsu.HeldBundleCount() == 2 && rig.tsu.preparedOneShotHolds == holdsBefore + 2,
		"a second bundle held for the same die is queued behind the first, not "
		"rejected and not written over it",
		"held=" + std::to_string(rig.tsu.HeldBundleCount()));

	std::vector<NVMTransactionFlash*> heldBoth = rig.tsu.HeldTransactions();
	std::vector<NVMTransactionFlash*> expectBoth(nestedA.begin(), nestedA.end());
	expectBoth.insert(expectBoth.end(), nestedB.begin(), nestedB.end());
	check(heldBoth == expectBoth,
		"both held bundles keep their own transactions, in hold order");

	rig.controller.DieFree = true;
	TsuProbe::handleChipIdleSignal(&rig.tsu, &rig.controller.chip);
	check(rig.controller.Commands.size() == 1
		&& rig.controller.Commands[0] == std::vector<NVMTransactionFlash*>(nestedA.begin(), nestedA.end()),
		"the first die-free signal issues the older bundle alone, unchanged",
		std::to_string(rig.controller.Commands.size()) + " command(s)");
	check(rig.tsu.HeldBundleCount() == 1,
		"the younger bundle is still held after the first issue");

	TsuProbe::handleChipIdleSignal(&rig.tsu, &rig.controller.chip);
	check(rig.controller.Commands.size() == 2
		&& rig.controller.Commands[1] == std::vector<NVMTransactionFlash*>(nestedB.begin(), nestedB.end()),
		"the next die-free signal issues the younger bundle, unchanged",
		std::to_string(rig.controller.Commands.size()) + " command(s)");
	check(rig.tsu.HeldBundleCount() == 0
		&& rig.tsu.preparedOneShotIssues == issuesBefore + 2,
		"nothing is left held and each bundle was issued exactly once");
	check(rig.controller.CommandsSentToBusyDie == 0,
		"the queued bundles never went to a busy die");

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
