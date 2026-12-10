// Focused linked test: TSUBase::handleOneShotExpirationEvent discriminates
// an obsolete expiration event from a live one by comparing the event's own
// carried deadline against wordlineDeadlines' CURRENT value for that key, not
// merely by checking whether a deadline exists for that key at all.
//
// Background: the previous version of this handler only checked key
// presence. A wordline buffer can be dispatched (erasing its wordlineDeadlines
// entry) and a FRESH buffer for the SAME key started again -- registering its
// own, different deadline -- before the FIRST buffer's own expiration event
// fires. Under the old check, that stale event would find "a deadline exists
// for this key" (the new episode's) and incorrectly proceed to force an early
// dispatch attempt for the new episode, using a trigger that was never
// scheduled for it. This test reproduces exactly that key-collision scenario
// directly against the handler, without needing to drive the full one-shot
// buffering/dispatch machinery to reach it.
//
// Only the two "obsolete, must no-op" paths are exercised here (no
// wordlineDeadlines entry at all; a entry present but with a different
// deadline) -- both return before the handler ever touches the NVM
// controller, so a minimal controller/FTL-less harness (ftl=nullptr, same as
// the existing TsuHarness convention) is sufficient. The "deadline matches,
// proceeds to dispatch" path is exercised already, end-to-end, by the
// existing one-shot/pSLC test suite and by Example 04's own experiments; it
// is intentionally not duplicated here.

#include <iostream>
#include <string>

#include "TSUBase.h"
#include "NVMPHYONFINVDDR2.h"
#include "Stats.h"
#include "../sim/Engine.h"

using SSD_Components::Flash_Scheduling_Type;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::TSUBase;
using NVM::FlashMemory::FlashChip;

SSD_Components::DeviceStats device_stats;

namespace {

const char* const kTriggerMarker =
	"MQSIM-UNIT-TRIGGER TSUBase::handleOneShotExpirationEvent obsolete_event_deadline_mismatch_is_a_no_op";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

class ControllerStub : public NVMPHYONFINVDDR2
{
public:
	ControllerStub()
		: NVMPHYONFINVDDR2("oneshot.expiration.controller", nullptr, 1, 1, 1, 4, device_stats) {}
	FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override
	{
		touchedController = true;
		return nullptr;
	}
	bool touchedController = false;
};

// Test-only subclass: exposes handleOneShotExpirationEvent (protected) and
// lets the test populate/inspect wordlineDeadlines (also protected) directly,
// through thin wrappers. No production access level is widened.
class TsuHarness : public TSUBase
{
public:
	// Re-exposes the protected nested type so the free test functions below
	// (not themselves members of this class) can name it -- the same
	// test-only-wrapper spirit as HandleExpiration() below, no production
	// access level widened on TSUBase itself.
	using OneShotExpirationEventParams = TSUBase::OneShotExpirationEventParams;
	using WordlineBufferKey = TSUBase::WordlineBufferKey;

	explicit TsuHarness(ControllerStub* controller)
		: TSUBase("oneshot.expiration.harness", nullptr, controller,
		          Flash_Scheduling_Type::OUT_OF_ORDER,
		          Flash_Technology_Type::QLC,
		          /*Channel_no*/ 1, /*chipsPerChannel*/ 1,
		          /*DieNoPerChip*/ 1, /*PlaneNoPerDie*/ 4,
		          /*eraseSuspensionEnabled*/ false,
		          /*programSuspensionEnabled*/ false,
		          /*oneShotProgrammingEnabled*/ true,
		          /*WriteReasonableSuspensionTimeForRead*/ 0,
		          /*EraseReasonableSuspensionTimeForRead*/ 0,
		          /*EraseReasonableSuspensionTimeForWrite*/ 0) {}

	void SetDeadline(const WordlineBufferKey& key, sim_time_type deadline)
	{
		wordlineDeadlines[key] = deadline;
	}

	bool HasDeadline(const WordlineBufferKey& key, sim_time_type deadline)
	{
		auto it = wordlineDeadlines.find(key);
		return it != wordlineDeadlines.end() && it->second == deadline;
	}

	void HandleExpiration(MQSimEngine::SimEvent* event)
	{
		handleOneShotExpirationEvent(event);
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

TsuHarness::WordlineBufferKey makeKey()
{
	return TsuHarness::WordlineBufferKey{ 0, 0, 0, 0, 7, 4 };
}

// --- A. no wordlineDeadlines entry at all (bundle already dispatched) -------
void caseNoDeadlineEntryIsObsolete()
{
	std::cout << kTriggerMarker << std::endl;
	std::cout.flush();

	ControllerStub controller;
	TsuHarness tsu(&controller);
	auto key = makeKey();

	auto* params = new TsuHarness::OneShotExpirationEventParams{ key, /*ExpectedDeadline*/ 5000000000ULL };
	MQSimEngine::SimEvent event(5000000000ULL, &tsu, params, 0);

	tsu.HandleExpiration(&event);

	check(!controller.touchedController,
	      "no deadline entry at all: handler returns before touching the controller");
}

// --- B. a deadline entry exists, but for a DIFFERENT (newer) episode -------
// This is the exact scenario the fix targets: the bundle this event was
// created for was dispatched (its own wordlineDeadlines entry erased), and a
// FRESH buffer for the SAME key started again, registering its OWN, later
// deadline -- before this stale event's own original deadline arrives.
void caseDifferentDeadlineForSameKeyIsObsolete()
{
	ControllerStub controller;
	TsuHarness tsu(&controller);
	auto key = makeKey();

	const sim_time_type staleDeadline = 5000000000ULL;
	const sim_time_type freshDeadline = 7000000000ULL;
	tsu.SetDeadline(key, freshDeadline);

	auto* params = new TsuHarness::OneShotExpirationEventParams{ key, staleDeadline };
	MQSimEngine::SimEvent event(staleDeadline, &tsu, params, 0);

	tsu.HandleExpiration(&event);

	check(!controller.touchedController,
	      "stale event's own deadline does not match the key's current (fresh) deadline: "
	      "handler returns before touching the controller, rather than wrongly forcing an "
	      "early dispatch attempt for the fresh episode");
	check(tsu.HasDeadline(key, freshDeadline),
	      "the fresh episode's own deadline is left completely untouched by the stale event");
}

} // namespace

int main()
{
	caseNoDeadlineEntryIsObsolete();
	caseDifferentDeadlineForSameKeyIsObsolete();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
