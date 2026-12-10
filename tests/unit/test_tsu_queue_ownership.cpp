// Focused linked test: TSU dispatch removes each transaction from its owner queue.
//
// TSUBase::issueCommandToChip may be handed two candidate source queues.  It
// selects one group of transactions to dispatch to a chip and must then remove
// each dispatched transaction from the queue that actually held it.  Removing a
// transaction from a queue that never held it corrupts that queue's QueueProbe
// statistics, and on an empty queue it drives the probe's occupancy counter
// below zero.
//
// This test drives the real production function.  TSUBase::issueCommandToChip is
// protected, so the test reaches it through a test-only subclass declared here;
// no production access level is widened, no friend or preprocessor hack is used,
// and no accessor is added to production for testing.  The ownership algorithm
// is never reimplemented: each case knows which queue it pushed a transaction
// into and asserts against that, so restoring a blind removal from both source
// queues makes this test fail.
//
// The constructor dependencies are satisfiable without building an SSD.  TSUBase
// stores its FTL and controller pointers without dereferencing them, and on the
// baseline dispatch path the chip pointer is never used, so a stub controller
// that returns nullptr from GetChip and records SendCommandToChip is sufficient.
// SLC is chosen deliberately: TSUBase forces one-shot programming off for it,
// which keeps the baseline multiplane path rather than the one-shot path that
// returns before the removal loop.
//
// Not covered, by design: the "Cannot determine the owner queue of a dispatched
// flash transaction" branch.  transaction_dispatch_slots is cleared on every
// iteration and filled only from transactions that were indexed, and indexing
// always records a non-null owner, so that branch is unreachable through this
// function.  Reaching it would require extracting the removal loop into a helper
// the test could call directly, which would mean changing production code; it is
// left uncovered instead.
//
// Each production call is preceded by a flushed trigger marker so that a
// differential runtime failure can be told apart from a setup or build failure.
//
// Three cases below (caseOnlyOneGroupSelected, caseFirstEncounteredPage
// GroupWinsAmongThree, caseSelectionStableAcrossManyDecoyPages) specifically
// assert the documented deterministic scheduling policy -- see
// docs/TSU_SCHEDULING_DETERMINISM.md -- added after a cross-platform
// reproducibility investigation found the previous version of this
// function let an internal unordered_map's own, standard-library-specific
// iteration order decide which of several eligible page groups got
// dispatched. caseOnlyOneGroupSelected previously asserted only "exactly
// one of the two was dispatched" ("which group the production code picks
// is an internal ordering detail"); it now asserts WHICH one, since that
// is no longer true.

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <list>
#include <stdexcept>
#include <string>
#include <vector>

#include "TSUBase.h"
#include "NVMPHYONFINVDDR2.h"
#include "Stats.h"
#include "NVMTransactionFlashRD.h"
#include "Flash_Transaction_Queue.h"

using SSD_Components::Flash_Scheduling_Type;
using SSD_Components::Flash_Transaction_Queue;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::TSUBase;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::Transaction_Type;
using NVM::FlashMemory::FlashChip;

// Components record into the counters of the device they serve, and in
// production the SSDDevice owns them.  Nothing here reads them, so one
// standing instance at file scope - which outlives every stub below - is
// all the constructors need.
SSD_Components::DeviceStats device_stats;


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

// Records what the TSU dispatched, and keeps the chip pointer out of the way.
// The baseline dispatch path never dereferences the chip, so nullptr is safe.
class ControllerStub : public NVMPHYONFINVDDR2
{
public:
	ControllerStub()
		: NVMPHYONFINVDDR2("tsu.ownership.controller", nullptr, 1, 1, 1, 4, device_stats) {}

	FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override
	{
		return nullptr;
	}

	void SendCommandToChip(std::list<NVMTransactionFlash*>& transactionList) override
	{
		Dispatched = transactionList;
		++DispatchCalls;
	}

	std::list<NVMTransactionFlash*> Dispatched;
	int DispatchCalls = 0;
};

// Test-only subclass.  It exists solely to call the protected production
// function from within a derived context.
class TsuHarness : public TSUBase
{
public:
	explicit TsuHarness(ControllerStub* controller)
		: TSUBase("tsu.ownership.harness", nullptr, controller,
		          Flash_Scheduling_Type::OUT_OF_ORDER,
		          Flash_Technology_Type::SLC,
		          /*Channel_no*/ 1, /*chipsPerChannel*/ 1,
		          /*DieNoPerChip*/ 1, /*PlaneNoPerDie*/ 4,
		          /*eraseSuspensionEnabled*/ false,
		          /*programSuspensionEnabled*/ false,
		          /*oneShotProgrammingEnabled*/ false,
		          /*WriteReasonableSuspensionTimeForRead*/ 0,
		          /*EraseReasonableSuspensionTimeForRead*/ 0,
		          /*EraseReasonableSuspensionTimeForWrite*/ 0) {}

	bool Issue(Flash_Transaction_Queue* sourceQueue1, Flash_Transaction_Queue* sourceQueue2,
	           const char* caseName)
	{
		std::cout << kTriggerMarker << " issueCommandToChip " << caseName << std::endl;
		std::cout.flush();
		return issueCommandToChip(sourceQueue1, sourceQueue2, Transaction_Type::READ, false);
	}

	void Schedule() override {}
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}

protected:
	bool serviceReadTransaction(FlashChip*) override { return false; }
	bool serviceWriteTransaction(FlashChip*) override { return false; }
	bool serviceEraseTransaction(FlashChip*) override { return false; }
};

NVMTransactionFlashRD* makeReadTransaction(unsigned int die, unsigned int plane, unsigned int page)
{
	NVMTransactionFlashRD* transaction = new NVMTransactionFlashRD(
		Transaction_Source_Type::USERIO, 0, 4096, 0, 0, nullptr, 0, nullptr, 0, 0);
	transaction->address.ChannelID = 0;
	transaction->address.ChipID = 0;
	transaction->address.DieID = die;
	transaction->address.PlaneID = plane;
	transaction->address.PageID = page;
	return transaction;
}

bool contains(const Flash_Transaction_Queue& queue, NVMTransactionFlash* transaction)
{
	return std::find(queue.begin(), queue.end(), transaction) != queue.end();
}

bool wasDispatched(const ControllerStub& controller, NVMTransactionFlash* transaction)
{
	return std::find(controller.Dispatched.begin(), controller.Dispatched.end(), transaction)
	       != controller.Dispatched.end();
}

// Two dispatchable transactions owned by different queues: both belong to the
// same die and page and occupy different planes, so both are selected in one
// multiplane command and each must be removed from its own queue.
void caseBothQueuesContributeDispatchedTransactions()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	Flash_Transaction_Queue owner1, owner2;
	owner1.SetId("owner1");
	owner2.SetId("owner2");

	NVMTransactionFlashRD* first = makeReadTransaction(0, 0, 10);
	NVMTransactionFlashRD* second = makeReadTransaction(0, 1, 10);
	owner1.push_back(first);
	owner2.push_back(second);

	bool threw = false;
	bool issued = false;
	try {
		issued = tsu.Issue(&owner1, &owner2, "both_queues_contribute");
	} catch (const std::logic_error& error) {
		threw = true;
		std::cout << "  unexpected logic_error: " << error.what() << std::endl;
	}

	check(!threw, "both_queues_contribute: no exception");
	check(issued, "both_queues_contribute: issueCommandToChip returns true");
	check(controller.DispatchCalls == 1, "both_queues_contribute: exactly one dispatch");
	check(controller.Dispatched.size() == 2, "both_queues_contribute: two transactions dispatched");
	check(wasDispatched(controller, first) && wasDispatched(controller, second),
	      "both_queues_contribute: both transactions are the dispatched ones");
	check(!contains(owner1, first), "both_queues_contribute: first removed from its owner");
	check(!contains(owner2, second), "both_queues_contribute: second removed from its owner");
	check(owner1.size() == 0, "both_queues_contribute: owner1 holds nothing else");
	check(owner2.size() == 0, "both_queues_contribute: owner2 holds nothing else");

	delete first;
	delete second;
}

// Two queues whose transactions sit on different pages, so only one group is
// selected. The queue that did not supply the dispatched transaction must be
// left exactly as it was.
//
// Which group is selected is NOT an internal, unspecified ordering detail --
// see docs/TSU_SCHEDULING_DETERMINISM.md for the documented contract: the
// page group whose first eligible transaction is encountered EARLIEST in the
// existing source-queue traversal (sourceQueue1 walked in full, then
// sourceQueue2) is the one dispatched. Here, inOwner1 (sourceQueue1) is
// encountered before inOwner2 (sourceQueue2), regardless of either
// transaction's own page ID (10 vs. 99) or of dieToPageToTr's own internal
// hash-table iteration order -- so inOwner1 is the one REQUIRED to be
// dispatched, not merely "whichever the production code happens to pick".
void caseOnlyOneGroupSelected()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	Flash_Transaction_Queue owner1, owner2;
	owner1.SetId("owner1");
	owner2.SetId("owner2");

	NVMTransactionFlashRD* inOwner1 = makeReadTransaction(0, 0, 10);
	NVMTransactionFlashRD* inOwner2 = makeReadTransaction(0, 1, 99);
	owner1.push_back(inOwner1);
	owner2.push_back(inOwner2);

	bool threw = false;
	bool issued = false;
	try {
		issued = tsu.Issue(&owner1, &owner2, "only_one_group_selected");
	} catch (const std::logic_error& error) {
		threw = true;
		std::cout << "  unexpected logic_error: " << error.what() << std::endl;
	}

	check(!threw, "only_one_group_selected: no exception");
	check(issued, "only_one_group_selected: issueCommandToChip returns true");
	check(controller.DispatchCalls == 1, "only_one_group_selected: exactly one dispatch");
	check(controller.Dispatched.size() == 1, "only_one_group_selected: one transaction dispatched");

	// Deterministic, not "whichever": sourceQueue1's own transaction must win.
	check(wasDispatched(controller, inOwner1),
	      "only_one_group_selected: sourceQueue1's transaction (encountered first) is the one dispatched");
	check(!wasDispatched(controller, inOwner2),
	      "only_one_group_selected: sourceQueue2's transaction is NOT dispatched this round");
	check(!contains(owner1, inOwner1), "only_one_group_selected: dispatched removed from its owner");
	check(owner1.size() == 0, "only_one_group_selected: owner of dispatched is now empty");
	check(contains(owner2, inOwner2), "only_one_group_selected: undispatched still in its queue");
	check(owner2.size() == 1, "only_one_group_selected: non-owner queue not mutated");

	delete inOwner1;
	delete inOwner2;
}

// Three distinct page groups on the same die (not merely two), with the
// winning page's own ID (50) neither the smallest (10) nor the largest (99)
// among them -- this specifically distinguishes "first encountered in
// source-queue order" (the documented policy) from "sorted by page ID"
// (a plausible-looking but explicitly rejected alternative fix) and from
// an unordered_map's own native bucket order (what this fix replaces).
// sourceQueue1 holds only the page-50 transaction, so it is encountered
// before anything in sourceQueue2, regardless of sourceQueue2's own
// internal (page 10 then page 99) push order.
void caseFirstEncounteredPageGroupWinsAmongThree()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	Flash_Transaction_Queue sourceQueue1, sourceQueue2;
	sourceQueue1.SetId("sourceQueue1");
	sourceQueue2.SetId("sourceQueue2");

	NVMTransactionFlashRD* page50 = makeReadTransaction(0, 0, 50);
	NVMTransactionFlashRD* page10 = makeReadTransaction(0, 1, 10);
	NVMTransactionFlashRD* page99 = makeReadTransaction(0, 2, 99);
	sourceQueue1.push_back(page50);
	sourceQueue2.push_back(page10);
	sourceQueue2.push_back(page99);

	bool threw = false;
	bool issued = false;
	try {
		issued = tsu.Issue(&sourceQueue1, &sourceQueue2, "first_encountered_wins_among_three");
	} catch (const std::logic_error& error) {
		threw = true;
		std::cout << "  unexpected logic_error: " << error.what() << std::endl;
	}

	check(!threw, "first_encountered_wins_among_three: no exception");
	check(issued, "first_encountered_wins_among_three: issueCommandToChip returns true");
	check(controller.Dispatched.size() == 1,
	      "first_encountered_wins_among_three: exactly one page group's transaction dispatched");
	check(wasDispatched(controller, page50),
	      "first_encountered_wins_among_three: page 50 (sourceQueue1, encountered first) wins -- "
	      "neither the lowest (10) nor the highest (99) page ID");
	check(!wasDispatched(controller, page10) && !wasDispatched(controller, page99),
	      "first_encountered_wins_among_three: neither sourceQueue2 transaction is dispatched this round");
	check(sourceQueue1.size() == 0, "first_encountered_wins_among_three: sourceQueue1 now empty");
	check(sourceQueue2.size() == 2, "first_encountered_wins_among_three: sourceQueue2 untouched");

	delete page50;
	delete page10;
	delete page99;
}

// The same scenario as above, but with many additional, non-conflicting
// decoy page groups (each on its own distinct page, all after page 50 in
// source-queue order) inserted first into sourceQueue1 -- enough to force
// multiple internal hash-table rehashes of dieToPageToTr within this one
// call. The documented policy depends only on source-queue encounter
// order, never on the unordered_map's own internal arrangement, so page 50
// (still the FIRST page encountered, since it precedes every decoy in
// sourceQueue1's own walk order) must still be the one selected regardless
// of how many other entries exist alongside it.
void caseSelectionStableAcrossManyDecoyPages()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	Flash_Transaction_Queue sourceQueue1, sourceQueue2;
	sourceQueue1.SetId("sourceQueue1");
	sourceQueue2.SetId("sourceQueue2");

	// page50 is pushed FIRST, so it is the first page encountered in
	// sourceQueue1's own walk order, even though dozens of other pages
	// follow it in the same queue.
	NVMTransactionFlashRD* page50 = makeReadTransaction(0, 0, 50);
	sourceQueue1.push_back(page50);
	std::vector<NVMTransactionFlashRD*> decoys;
	for (unsigned int decoyPage = 1000; decoyPage < 1050; decoyPage++) {
		// Plane 0 reused deliberately: these decoys are never meant to be
		// dispatched (they share page50's own die but a later encounter
		// position), so their own plane assignment is irrelevant to this
		// test -- only their presence, forcing dieToPageToTr to grow, matters.
		NVMTransactionFlashRD* decoy = makeReadTransaction(0, 0, decoyPage);
		sourceQueue1.push_back(decoy);
		decoys.push_back(decoy);
	}

	bool threw = false;
	bool issued = false;
	try {
		issued = tsu.Issue(&sourceQueue1, &sourceQueue2, "selection_stable_across_many_decoy_pages");
	} catch (const std::logic_error& error) {
		threw = true;
		std::cout << "  unexpected logic_error: " << error.what() << std::endl;
	}

	check(!threw, "selection_stable_across_many_decoy_pages: no exception");
	check(issued, "selection_stable_across_many_decoy_pages: issueCommandToChip returns true");
	check(wasDispatched(controller, page50),
	      "selection_stable_across_many_decoy_pages: page 50 (encountered first) still wins "
	      "with 50 other page groups present");

	delete page50;
	for (auto* decoy : decoys) delete decoy;
}

// An empty but non-null first source queue, with the only transaction in the
// second.  The transaction must be removed from the second queue, and the empty
// first queue must not be touched.
void caseEmptyFirstQueue()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	Flash_Transaction_Queue empty, owner;
	empty.SetId("empty");
	owner.SetId("owner");

	NVMTransactionFlashRD* transaction = makeReadTransaction(0, 0, 10);
	owner.push_back(transaction);

	bool threw = false;
	bool issued = false;
	try {
		issued = tsu.Issue(&empty, &owner, "empty_first_queue");
	} catch (const std::logic_error& error) {
		threw = true;
		std::cout << "  unexpected logic_error: " << error.what() << std::endl;
	}

	check(!threw, "empty_first_queue: no exception");
	check(issued, "empty_first_queue: issueCommandToChip returns true");
	check(controller.DispatchCalls == 1, "empty_first_queue: exactly one dispatch");
	check(controller.Dispatched.size() == 1, "empty_first_queue: one transaction dispatched");
	check(wasDispatched(controller, transaction), "empty_first_queue: the queued transaction was dispatched");
	check(!contains(owner, transaction), "empty_first_queue: removed from its owner");
	check(owner.size() == 0, "empty_first_queue: owner is now empty");
	check(empty.size() == 0, "empty_first_queue: empty non-owner queue not mutated");

	delete transaction;
}

// The same transaction reachable from both source queues is an ownership
// contradiction and must be rejected before anything is dispatched.
void caseSameTransactionInBothQueues()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	Flash_Transaction_Queue owner1, owner2;
	owner1.SetId("owner1");
	owner2.SetId("owner2");

	NVMTransactionFlashRD* shared = makeReadTransaction(0, 0, 10);
	owner1.push_back(shared);
	owner2.push_back(shared);

	bool threw = false;
	std::string message;
	try {
		tsu.Issue(&owner1, &owner2, "same_transaction_in_both_queues");
	} catch (const std::logic_error& error) {
		threw = true;
		message = error.what();
	}

	check(threw, "same_transaction_in_both_queues: logic_error is thrown");
	check(message == "A flash transaction is present in more than one scheduling queue",
	      "same_transaction_in_both_queues: message identifies the duplicate owner");
	check(controller.DispatchCalls == 0, "same_transaction_in_both_queues: nothing was dispatched");

	delete shared;
}

// The ordinary single-source-queue call, which every erase dispatch and many
// read and write dispatches use.
void caseSingleSourceQueue()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	Flash_Transaction_Queue owner;
	owner.SetId("owner");

	NVMTransactionFlashRD* transaction = makeReadTransaction(0, 0, 10);
	owner.push_back(transaction);

	bool threw = false;
	bool issued = false;
	try {
		issued = tsu.Issue(&owner, nullptr, "single_source_queue");
	} catch (const std::logic_error& error) {
		threw = true;
		std::cout << "  unexpected logic_error: " << error.what() << std::endl;
	}

	check(!threw, "single_source_queue: no exception");
	check(issued, "single_source_queue: issueCommandToChip returns true");
	check(controller.DispatchCalls == 1, "single_source_queue: exactly one dispatch");
	check(controller.Dispatched.size() == 1, "single_source_queue: one transaction dispatched");
	check(wasDispatched(controller, transaction), "single_source_queue: the queued transaction was dispatched");
	check(!contains(owner, transaction), "single_source_queue: removed from its owner");
	check(owner.size() == 0, "single_source_queue: owner is now empty");

	delete transaction;
}

} // namespace

int main()
{
	caseBothQueuesContributeDispatchedTransactions();
	caseOnlyOneGroupSelected();
	caseFirstEncounteredPageGroupWinsAmongThree();
	caseSelectionStableAcrossManyDecoyPages();
	caseEmptyFirstQueue();
	caseSameTransactionInBothQueues();
	caseSingleSourceQueue();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
