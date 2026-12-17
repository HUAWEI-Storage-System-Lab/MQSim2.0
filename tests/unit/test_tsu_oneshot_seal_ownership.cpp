// A one-shot wordline seal that reenters the scheduler must not leave the
// outer invocation holding -- or resending -- a transaction a nested
// dispatch already claimed and sent.
//
// ROOT CAUSE.  dispatchOneShotForChip's removal/seal loop walks `selected`
// (one entry per key in a multiplane bundle) and, for each PARTIAL entry,
// calls FlashBlockManagerBase::SealOneShotWordline -- which, in production,
// can exhaust a write frontier, admit garbage collection, and synchronously
// re-enter the scheduler (N-35's own documented nesting; this test does not
// challenge that nesting, exactly as test_tsu_dispatch_reentrancy does not).
// A nested dispatchOneShotForChip call for the SAME chip then runs its own,
// fresh candidate scan of wordlineWriteBuffers/wordlineKeysByChipDie --
// which still lists every key the OUTER call has not yet reached in its own
// removal loop, because the index cleanup (wordlineKeysByChipDie.erase) only
// runs once, after the whole removal loop, not per key. If the outer call's
// own `selected` has more than one key, the nested call can legitimately
// select, remove, seal, and dispatch a key the outer call had already
// chosen for ITSELF -- before the outer call's own removal loop reaches
// that key. The outer call's local `dispatch_slots`, however, was already
// built with that key's transaction in it, and nothing removed it when the
// outer call's own removal step found the key gone. When the die then comes
// up busy (because the nested call just occupied it) the outer call holds
// its *entire* original dispatch_slots -- including the transaction the
// nested call already dispatched -- in a prepared bundle. When that bundle
// is later issued, the stolen transaction is sent, and will eventually
// complete and be deleted, a SECOND time: a duplicate dispatch, and (once
// the first, real dispatch completes and frees it) a stale dereference and
// a double deletion waiting to happen.
//
// HOW THIS OBSERVES IT RATHER THAN INSPECTING THE SOURCE.  A seal-counting,
// reentering FlashBlockManagerMultiStream stub re-enters the scheduler from
// inside SealOneShotWordline -- exactly where GC occupies it in production
// (the comment above TSUBase::issueCommandToChip's own dispatch_slots
// documents this nesting) -- by submitting a third, unrelated write that
// forces Schedule() to run the chip's dispatch path again. The reentering
// write's own key is deliberately not related to A/B's wordline: the
// invariant under test is that reentrancy happening AT ALL is enough to
// expose the bug, not that the reentering write shares A/B's wordline.  Two
// writes on different planes of the same block (so they group into one
// multiplane bundle) are forced through the partial/expired dispatch path
// with forcePartial=true, standing in for the real timer-driven path
// (handleOneShotExpirationEvent) deterministically rather than waiting on
// simulated time -- the removal/seal loop this exercises is identical
// either way.
//
// The assertions are about transactions, not about internals: no
// transaction may be sent to the PHY more than once, the bundle actually
// held must not contain a transaction another command already carries, and
// each wordline is sealed with the transaction that belongs to it.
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
	"reentrant_seal_does_not_strand_a_stolen_transaction_in_the_outer_bundle";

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
		: GCAndWLUnitBase("seal-own.gc", nullptr, nullptr, nullptr, nullptr,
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

sim_time_type readLatencies[4] = {1000, 1000, 1000, 1000};
sim_time_type programLatencies[4] = {2000, 2000, 2000, 2000};

class TsuProbe;

// Re-enters the scheduler from inside SealOneShotWordline -- GC's own
// position in production -- on the FIRST seal call only, regardless of
// which transaction it is called with: the race exists the instant any
// seal reenters, independent of the (separately wrong, in the unfixed
// code) choice of which transaction gets passed.
class ReenteringBlockManager : public FlashBlockManagerMultiStream
{
public:
	ReenteringBlockManager()
		: FlashBlockManagerMultiStream(nullptr, /*max_allowed_block_erase_count*/ 1000,
		                               /*total_concurrent_streams_no*/ 1,
		                               kChannels, kChips, kDies, kPlanes, kBlocks, kPages) {}

	void SealOneShotWordline(const NVMTransactionFlashWR* transaction,
	                          unsigned int oneShotBundleSize) override;

	std::vector<const NVMTransactionFlashWR*> SealedTransactions;
	NVMTransactionFlashWR* ReentrantTrigger = nullptr;
	TsuProbe* Tsu = nullptr;
	bool ReenteredYet = false;
};

// Owns die availability: free until a command is actually sent, then busy --
// mirroring the PHY precondition N-45's own revalidation checks.
class ControllerStub : public NVMPHYONFINVDDR2
{
public:
	explicit ControllerStub(SSD_Components::DeviceStats& stats)
		: NVMPHYONFINVDDR2("seal-own.controller", nullptr, kChannels, kChips, kDies, kPlanes, stats),
		  chip("seal-own.chip", 0, 0, Flash_Technology_Type::TLC,
		       kDies, kPlanes, kBlocks, kPages, readLatencies,
		       /*oneShotProgramLatency*/ 3000, programLatencies, /*eraseLatency*/ 5000,
		       /*suspendProgramLatency*/ 100, /*suspendEraseLatency*/ 100) {}

	BusChannelStatus GetChannelStatus(flash_channel_ID_type) override { return BusChannelStatus::IDLE; }
	FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override { return &chip; }
	ChipStatus GetChipStatus(FlashChip*) override { return ChipStatus::IDLE; }
	bool HasSuspendedCommand(FlashChip*) override { return false; }
	sim_time_type ExpectedFinishTime(FlashChip*) override { return 0; }

	bool IsDieAvailable(FlashChip*, flash_die_ID_type) override
	{
		++AvailabilityQueries;
		return !DieBusy;
	}

	void SendCommandToChip(std::list<NVMTransactionFlash*>& transactionList) override
	{
		Commands.push_back(std::vector<NVMTransactionFlash*>(
			transactionList.begin(), transactionList.end()));
		// A command occupies the die, exactly as in production: the very
		// thing that makes the outer invocation's re-check (N-45) matter.
		DieBusy = true;
	}

	FlashChip chip;
	bool DieBusy = false;
	int AvailabilityQueries = 0;
	std::vector<std::vector<NVMTransactionFlash*>> Commands;
};

// Exposes the protected pieces needed to force the partial/expired dispatch
// path deterministically (standing in for the real timer in
// handleOneShotExpirationEvent) and to read back prepared-bundle state.
class TsuProbe : public TSUPriorityOutOfOrder
{
public:
	TsuProbe(FTL* ftl, NVMPHYONFINVDDR2* controller)
		: TSUPriorityOutOfOrder("seal-own.tsu", ftl, controller, Flash_Technology_Type::TLC,
		                        kChannels, kChips, kDies, kPlanes, 0, 0, 0,
		                        /*eraseSuspensionEnabled*/ false,
		                        /*programSuspensionEnabled*/ false,
		                        /*oneShotProgrammingEnabled*/ true) {}

	using TSUBase::preparedOneShotBundles;
	using TSUBase::oneShotBundleSize;
	using TSUBase::dispatchOneShotForChip;
	using TSUBase::handleChipIdleSignal;
	using TSUBase::wordlineDeadlines;
	using TSUBase::WordlineBufferKey;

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

void ReenteringBlockManager::SealOneShotWordline(const NVMTransactionFlashWR* transaction,
                                                   unsigned int oneShotBundleSize)
{
	SealedTransactions.push_back(transaction);
	if (!ReenteredYet) {
		ReenteredYet = true;
		// Synchronous re-entry into the scheduler, triggered by this seal --
		// N-35's own documented nesting point. The trigger write's own key is
		// unrelated to A/B's wordline on purpose: reentrancy alone, not a
		// coincidence of address, is what exposes the bug.
		Tsu->PrepareForTransactionSubmit();
		Tsu->SubmitTransaction(ReentrantTrigger);
		Tsu->Schedule();
	}
	FlashBlockManagerMultiStream::SealOneShotWordline(transaction, oneShotBundleSize);
}

struct Rig
{
	SSD_Components::DeviceStats stats;
	GcStub gc;
	ReenteringBlockManager bm;
	FTL ftl;
	ControllerStub controller;
	TsuProbe tsu;

	Rig()
		: gc(stats),
		  ftl("seal-own.ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		      8, 1000, 2000, 0.07, 1000, 1, stats),
		  controller(stats),
		  tsu(&ftl, &controller)
	{
		ftl.GC_and_WL_Unit = &gc;
		ftl.BlockManager = &bm;
		bm.Tsu = &tsu;
	}
};

// A write addressed so that every page of one call shares a wordline: the
// key is (channel, chip, die, plane, block, page / oneShotBundleSize).
NVMTransactionFlashWR* makeWrite(unsigned int plane, unsigned int block, unsigned int page, LPA_type lpa)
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
		lpa, /*ppa*/ lpa, address,
		/*user_io_request*/ nullptr, /*fdpPlacementIdentifier*/ FDPPlacementIdentifierType(),
		/*content*/ 0, /*related_read*/ nullptr,
		/*write_sectors_bitmap*/ 0xFF, /*data_timestamp*/ 0);
	t->priorityClass = IOFlowPriorityClass::HIGH;
	return t;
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
		"the rig really is in one-shot mode with a bundle larger than one page",
		"oneShotBundleSize=" + std::to_string(rig.tsu.oneShotBundleSize));

	// A (plane 0) and B (plane 1) share block 0, page 0 -- the same wordline
	// ID -- so the multiplane grouping step combines them into one
	// `selected` with two entries. Each is alone in its own buffer (1 write,
	// bundle size 3), so each is partial.
	NVMTransactionFlashWR* A = makeWrite(/*plane*/ 0, /*block*/ 0, /*page*/ 0, /*lpa*/ 100);
	NVMTransactionFlashWR* B = makeWrite(/*plane*/ 1, /*block*/ 0, /*page*/ 0, /*lpa*/ 200);
	// Unrelated to A/B's wordline on purpose (see ReenteringBlockManager).
	NVMTransactionFlashWR* trigger = makeWrite(/*plane*/ 2, /*block*/ 1, /*page*/ 0, /*lpa*/ 300);
	rig.bm.ReentrantTrigger = trigger;

	rig.tsu.PrepareForTransactionSubmit();
	rig.tsu.SubmitTransaction(A);
	rig.tsu.SubmitTransaction(B);
	rig.tsu.Schedule();

	// B's wordline deadline is set to "already expired" directly, standing
	// in for real simulated time elapsing (handleOneShotExpirationEvent's
	// real path) deterministically. This is what lets the NESTED dispatch --
	// triggered below with forcePartial=false, exactly as production's own
	// reentrant path calls it -- select and steal B on its own, the same way
	// a real wordline timeout would once enough simulated time had passed.
	// Without this, the nested call's own expiry check correctly finds
	// nothing ready and the theft this test is built to catch cannot occur.
	TsuProbe::WordlineBufferKey bKey{0, 0, 0, /*plane*/ 1, /*block*/ 0, /*wordline*/ 0};
	rig.tsu.wordlineDeadlines[bKey] = 0;

	// Submitting alone only buffers A and B (bufferWriteTransactions); it
	// does not dispatch them, since neither wordline is full. Force the
	// OUTER call's own partial/expired path now, deterministically, standing
	// in for the real timer-driven path (handleOneShotExpirationEvent) for
	// A's own wordline -- the nested call below uses the real, unforced path.
	rig.controller.AvailabilityQueries = 0;
	bool dispatched = rig.tsu.dispatchOneShotForChip(&rig.controller.chip, nullptr, /*forcePartial*/ true);

	check(dispatched,
		"forcing the partial/expired path actually dispatched (or held) a bundle -- "
		"otherwise the removal/seal loop under test never ran");

	check(rig.bm.ReenteredYet,
		"the seal actually re-entered the scheduler -- the test is exercising "
		"reentrancy, not passing vacuously");

	check(rig.bm.SealedTransactions.size() >= 2,
		"both A's and B's wordlines were sealed (one partial seal per key in the "
		"multiplane bundle)",
		"seals=" + std::to_string(rig.bm.SealedTransactions.size()));
	if (rig.bm.SealedTransactions.size() >= 2) {
		check(rig.bm.SealedTransactions[0] == A,
			"the FIRST key processed (A, plane 0) is sealed with A's own transaction, "
			"not an unrelated key's");
	}

	// The core invariant: no transaction reaches the PHY more than once,
	// across every command issued so far (the nested dispatch's own send)
	// plus whatever is issued later when any held bundle's die frees.
	std::vector<NVMTransactionFlash*> issuedSoFar = flatten(rig.controller.Commands);
	std::vector<NVMTransactionFlash*> heldNow = rig.tsu.HeldTransactions();

	// If the die is free again, nothing should be held; if it's busy
	// (because the nested call sent a command), whatever is held must not
	// also already be among the issued commands -- that would BE the
	// duplicate dispatch this bug produces.
	bool noOverlap = true;
	for (NVMTransactionFlash* held_tr : heldNow) {
		if (std::find(issuedSoFar.begin(), issuedSoFar.end(), held_tr) != issuedSoFar.end()) {
			noOverlap = false;
		}
	}
	check(noOverlap,
		"nothing already sent to the PHY by the nested dispatch is ALSO held for a "
		"later, separate send -- a transaction the nested call already dispatched "
		"must not be stranded in the outer invocation's own bundle",
		"held=" + std::to_string(heldNow.size()) + " issued_so_far=" + std::to_string(issuedSoFar.size()));

	// Drain whatever is held, exactly as production does: free the die and
	// let the chip-idle signal retry it.
	if (!heldNow.empty()) {
		rig.controller.DieBusy = false;
		TsuProbe::handleChipIdleSignal(&rig.tsu, &rig.controller.chip);
	}

	check(rig.tsu.HeldTransactions().empty(),
		"nothing is left stranded once the die frees and the retry runs");

	// Final, end-to-end check: across the WHOLE run, A and B were each sent
	// to the PHY exactly once.
	std::vector<NVMTransactionFlash*> allCommands = flatten(rig.controller.Commands);
	for (NVMTransactionFlashWR* t : {A, B}) {
		const long n = std::count(allCommands.begin(), allCommands.end(),
			static_cast<NVMTransactionFlash*>(t));
		check(n == 1,
			std::string("each of A and B is sent to the PHY exactly once (observed ")
				+ std::to_string(n) + " for one of them) -- no double dispatch");
	}

	// No single command may carry the same transaction twice either (a
	// weaker, same-command variant of the duplicate-dispatch failure).
	bool noDuplicateWithinCommand = true;
	for (const std::vector<NVMTransactionFlash*>& cmd : rig.controller.Commands) {
		std::vector<NVMTransactionFlash*> seen;
		for (NVMTransactionFlash* t : cmd) {
			if (std::find(seen.begin(), seen.end(), t) != seen.end()) {
				noDuplicateWithinCommand = false;
			}
			seen.push_back(t);
		}
	}
	check(noDuplicateWithinCommand, "no single command contains the same transaction twice");

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
