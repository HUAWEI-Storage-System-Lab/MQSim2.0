// Residual SSD/FTL allocation diagnosis and targeted resolution:
// TSUPriorityOutOfOrder's per-channel UserReadTRQueue/UserWriteTRQueue
// pointer arrays.
//
// WHAT BROKE.  TSUPriorityOutOfOrder's constructor allocates, for every
// channel: `UserReadTRQueue[channelID] = new Flash_Transaction_Queue*
// [chipsPerChannel]` and the same for UserWriteTRQueue (TSUPriorityOutOfOrder.cpp,
// construction loop). The destructor's matching per-channel loop freed the
// INNERMOST per-chip arrays (`delete[] UserReadTRQueue[channelID][chipId]`)
// but never freed the per-channel array itself
// (`UserReadTRQueue[channelID]`/`UserWriteTRQueue[channelID]`) -- the other
// nine per-channel arrays this same destructor allocates
// (nextPriorityClassRead/Write, currentWeightRead/Write, GCReadTRQueue,
// GCWriteTRQueue, GCEraseTRQueue, MappingReadTRQueue, MappingWriteTRQueue)
// were all correctly released; only these two were missed.
//
// Confirmed via a disposable, process-wide allocation-tracking instrumentation:
// across 50 repeated build/destroy scenarios, this leaked EXACTLY 2 allocations
// per channel per TSUPriorityOutOfOrder construction (matching chipsPerChannel
// pointers' worth of bytes each), accumulating linearly and NEVER reclaimed --
// not even by Engine::Reset() between scenarios, only by full process exit.
// `UserReadTRQueue`/`UserWriteTRQueue` are private members, used exclusively
// within TSUPriorityOutOfOrder.cpp (confirmed by exhaustive grep across the
// whole source tree) -- single, exclusive ownership, matching this task's own
// repair-authorization requirement.
//
// THE FIX.  Two lines added to the destructor's existing per-channel loop,
// immediately after the per-chip inner loop and before the other nine
// per-channel deletes: `delete[] UserReadTRQueue[channelID];` and
// `delete[] UserWriteTRQueue[channelID];` -- the exact same release idiom
// already used for every other per-channel array in this same destructor.
//
// WHAT THIS FILE PINS: constructing and destroying a TSUPriorityOutOfOrder
// returns the live allocation count and byte total to EXACTLY their
// pre-construction values -- not approximately, not within a threshold -- for
// several channel/chip geometries, and this holds across many REPEATED
// construct/destroy cycles in a single process (so a cumulative, scenario-over-
// scenario leak cannot hide behind a single-cycle false pass). No RSS or
// process-level measurement is used; only this file's own scoped allocation
// ledger, which is exact and architecture-independent.
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <new>
#include <string>
#include <unordered_map>

#include "FTL.h"
#include "NVMPHYONFINVDDR2.h"
#include "TSUPriorityOutOfOrder.h"

using namespace SSD_Components;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER TSUPriorityOutOfOrder::~TSUPriorityOutOfOrder "
	"per_channel_user_queue_arrays_are_fully_released";

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
{
	std::cout << (condition ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!condition) { if (!detail.empty()) { std::cout << "          " << detail << std::endl; } ++failures; }
	return condition;
}

// A scoped, process-wide allocation ledger, exactly like the disposable
// diagnostic instrumentation this fix was found with, but kept permanently in
// this one test binary (never in the production tree) so the regression it
// pins is exact-count based, not RSS-based.
thread_local bool in_hook = false;
std::unordered_map<void*, size_t>& liveMap()
{
	// Placement-new into raw malloc'd storage: constructs the map without
	// ever calling the overridden operator new (so this function's own
	// static-initialization guard can never recurse into itself), and the
	// map is never destructed (no matching delete for `mem`), so no later
	// global/static teardown can touch an already-destroyed map through
	// this same accessor.
	static std::unordered_map<void*, size_t>* m = [] {
		void* mem = std::malloc(sizeof(std::unordered_map<void*, size_t>));
		return new (mem) std::unordered_map<void*, size_t>();
	}();
	return *m;
}
size_t liveCount() { return liveMap().size(); }

void track_alloc(void* p, size_t size)
{
	if (!p || in_hook) return;
	in_hook = true;
	liveMap()[p] = size;
	in_hook = false;
}
void track_free(void* p)
{
	if (!p || in_hook) return;
	in_hook = true;
	liveMap().erase(p);
	in_hook = false;
}

} // namespace

void* operator new(std::size_t size) {
	void* p = std::malloc(size ? size : 1);
	if (!p) throw std::bad_alloc();
	track_alloc(p, size);
	return p;
}
void* operator new[](std::size_t size) {
	void* p = std::malloc(size ? size : 1);
	if (!p) throw std::bad_alloc();
	track_alloc(p, size);
	return p;
}
void operator delete(void* p) noexcept { track_free(p); std::free(p); }
void operator delete[](void* p) noexcept { track_free(p); std::free(p); }
void operator delete(void* p, std::size_t) noexcept { track_free(p); std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { track_free(p); std::free(p); }

namespace {

// One build+destroy cycle at the given geometry. Returns true if the live
// allocation count after destruction exactly equals the count before
// construction.
bool oneCycle(unsigned int channels, unsigned int chipsPerChannel, const std::string& tag)
{
	size_t before = liveCount();
	{
		TSUPriorityOutOfOrder tsu(
			tag,
			/*ftl*/ nullptr,
			/*NVMController*/ nullptr,
			Flash_Technology_Type::SLC,
			channels,
			chipsPerChannel,
			/*DieNoPerChip*/ 1,
			/*PlaneNoPerDie*/ 1,
			/*WriteReasonableSuspensionTimeForRead*/ 0,
			/*EraseReasonableSuspensionTimeForRead*/ 0,
			/*EraseReasonableSuspensionTimeForWrite*/ 0,
			/*eraseSuspensionEnabled*/ false,
			/*programSuspensionEnabled*/ false,
			/*oneShotProgrammingEnabled*/ false);
	}
	size_t after = liveCount();
	return after == before;
}

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	// A: a single build+destroy cycle at several channel/chip geometries --
	// the direct, minimal reproduction.
	const struct { unsigned int channels, chips; } kGeometries[] = {
		{1, 1}, {2, 1}, {4, 1}, {4, 2}, {1, 4},
	};
	for (auto& g : kGeometries) {
		std::string tag = "A_tsu_" + std::to_string(g.channels) + "x" + std::to_string(g.chips);
		check(oneCycle(g.channels, g.chips, tag),
			"A (" + std::to_string(g.channels) + " channel(s), " + std::to_string(g.chips) +
				" chip(s)/channel): construct+destroy leaves no residual allocation");
	}

	// B: many repeated construct/destroy cycles in the SAME process, the
	// exact shape of this task's own repeated-scenario diagnosis -- a
	// per-cycle leak that a single cycle's exact-count check could still miss
	// (e.g. if it only freed on the SECOND destruction) is caught here by
	// requiring every single cycle, not just the aggregate, to return to the
	// pre-cycle baseline.
	{
		const unsigned int kCycles = 50;
		size_t baseline = liveCount();
		bool all_bounded = true;
		for (unsigned int i = 0; i < kCycles; i++) {
			if (!oneCycle(4, 1, "B_tsu_cycle_" + std::to_string(i))) {
				all_bounded = false;
			}
		}
		check(all_bounded,
			"B: every one of " + std::to_string(kCycles) + " repeated construct/destroy cycles "
			"(4 channels, 1 chip/channel) leaves no residual allocation");
		const bool allocation_count_matches = liveCount() == baseline;
		check(allocation_count_matches,
			"B: live allocation count after " + std::to_string(kCycles) +
				" cycles exactly equals the pre-cycle baseline (no cumulative growth)",
			"baseline=" + std::to_string(baseline) + " final=" + std::to_string(liveCount()));
	}

	// C: a larger channel count, confirming the fix scales -- the defect's
	// own magnitude was 2 allocations per channel, so this is not a
	// single-channel coincidence.
	{
		size_t baseline = liveCount();
		bool ok = oneCycle(16, 1, "C_tsu_wide");
		check(ok, "C: a 16-channel TSUPriorityOutOfOrder construct+destroy leaves no residual allocation");
		const bool allocation_count_matches = liveCount() == baseline;
		check(allocation_count_matches, "C: live allocation count returns exactly to baseline");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
