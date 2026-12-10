// Focused linked test: an exhausted KV prefix address space is a failure, never
// a silent alias.
//
// IOFlowKVSession maps a logical session to a prefix with an affine permutation
// of the prefix pool, `(a*id + b) mod P`.  The modulus is what makes the map a
// permutation, and it used to be applied for ANY session id: logical session P
// therefore received exactly the base LBA of logical session 0.  Two unrelated
// sessions then read and wrote the same blocks, and nothing downstream could
// tell - the per-request records, the per-layer records, the TTFT series and the
// result XML all look ordinary.  ValidateSimulationConfig noticed the condition
// and printed
//
//     [KV] WARNING ...: this run needs N distinct prefixes but the address range
//     holds P; prefixes will repeat and sessions will share blocks.
//
// and then let the run proceed.  A warning upstream of every number an
// experiment reports is not a safeguard, least of all in a batch campaign where
// nobody reads the log of a run that exited zero.
//
// The invariant asserted here: distinct prefixes may share storage only when the
// workload's own prefix identity says they are the same prefix.  Running out of
// configured address space is not such a reason, so it fails explicitly, with a
// diagnostic, before any LBA is handed out - and therefore before any
// transaction could be issued against a mapping that would be wrong.
//
// Two of the five cases assert a hard failure of the whole simulator
// (PRINT_ERROR writes to stderr and exits 1).  They are run in a forked child so
// that the exit status is the assertion: a test that merely called the function
// would take the process down with it, and a test that only inspected a returned
// value could not distinguish "refused" from "warned and carried on".

#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "IOFlowKVSession.h"
#include "IOFlowBase.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowKVSession;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowKVSession prefix_address_space_exhaustion_is_refused";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
	}

// A small geometry, so the whole pool can be walked exhaustively.
const unsigned int kLayers = 3;
const unsigned int kRequestsPerLayer = 5;
const unsigned int kRequestSizeSectors = 8;

// The five address-layout seeds the campaign froze, plus the identity layout.
const unsigned int kSeeds[] = { 0u, 1u, 7u, 11u, 23u, 42u };

bool refusesWith(LHA_type range_start, LHA_type range_end, unsigned int id,
	LHA_type prefix, unsigned int seed, std::string& message)
{
	try {
		(void)IOFlowKVSession::PrefixBaseLba(range_start, range_end, id, prefix, seed);
		return false;
	} catch (const std::out_of_range& error) {
		message = error.what();
		return true;
	} catch (...) {
		message = "(an exception that is not std::out_of_range)";
		return false;
	}
}

// Build a flow with the plumbing nulled out.  Nothing reached by
// ValidateSimulationConfig or by a WAVE_START event touches the PCIe root
// complex or the SATA HBA, and the constructor body only stores its arguments,
// so this is enough to drive both failure paths through production code.
IOFlowKVSession* makeFlow(LHA_type range_start, LHA_type range_end,
	unsigned int slots, unsigned int waves, unsigned int slot_index = 0,
	sim_time_type wave_interval = 1000000)
{
	return new IOFlowKVSession("host.kv.exhaustion", 0,
		range_start, range_end,
		/*io_queue_id*/ 1, /*sq*/ 64, /*cq*/ 64,
		IOFlowPriorityClass::Priority::HIGH, /*initial_occupancy_ratio*/ 0.0,
		slot_index, slots, kLayers, kRequestsPerLayer, kRequestSizeSectors,
		/*max_outstanding*/ 4, /*compute_interval*/ 1000,
		/*first_wave_start*/ 1000, wave_interval, waves,
		/*address_layout_seed*/ 0, /*record_prefix*/ "", /*capture_prefix*/ "",
		HostInterface_Types::NVME, nullptr, nullptr,
		/*enabled_logging*/ false, /*logging_period*/ 0, /*logging_file_path*/ "",
		/*fdpReclaimGroupIdentifier*/ 0, /*fdpPlacementHandle*/ 0,
		/*printPlaceHolder*/ 0, /*consolePrint*/ nullptr);
}

// Runs `body` in a forked child and reports how it ended.  The child's stdout is
// left alone so a PRINT_ERROR diagnostic is visible when the test fails.
struct ChildResult { bool exited; int status; bool signalled; int signal; };

ChildResult runInChild(void (*body)())
{
	std::cout.flush();
	std::cerr.flush();
	const pid_t pid = fork();
	if (pid == 0) {
		body();
		// Reaching here means the code under test did NOT terminate the run.
		_exit(0);
	}
	int raw = 0;
	waitpid(pid, &raw, 0);
	ChildResult r{};
	r.exited = WIFEXITED(raw);
	r.status = r.exited ? WEXITSTATUS(raw) : -1;
	r.signalled = WIFSIGNALED(raw);
	r.signal = r.signalled ? WTERMSIG(raw) : 0;
	return r;
}

LHA_type g_prefix = 0;

// Case B, validation path: a run needing one prefix more than the pool holds.
void childValidateOneShort()
{
	const LHA_type range_end = g_prefix * 8 - 1;          // capacity 8
	IOFlowKVSession* flow = makeFlow(0, range_end, /*slots*/ 3, /*waves*/ 3);  // needs 9
	flow->ValidateSimulationConfig();
}

// Case A, validation path: a run needing exactly what the pool holds.
void childValidateExactlySufficient()
{
	const LHA_type range_end = g_prefix * 8 - 1;          // capacity 8
	IOFlowKVSession* flow = makeFlow(0, range_end, /*slots*/ 4, /*waves*/ 2);  // needs 8
	flow->ValidateSimulationConfig();
}

// Case E: a wave arriving at runtime that would need a prefix beyond the pool.
//
// ValidateSimulationConfig is meant to make this unreachable, so the only way to
// exercise the runtime guard is to drive a wave id past the pool directly - which
// is also the case that matters, because it is the path a geometry change after
// validation would take.  The guard is the try/catch around PrefixBaseLba in
// beginWave: without it the std::out_of_range unwinds out of a SimEvent handler
// and terminates the process with no MQSim diagnostic and half-written records.
//
// This runs before beginWave touches the engine or submits anything, which is
// what lets it be driven with the plumbing nulled out.  The OTHER guard in
// beginWave - a wave arriving while its slot is still active - needs a live
// Simulator and a real PCIe root complex to reach, so it is exercised end to end
// under tests/experiment/ rather than here; an attempt to drive it from this
// test crashed in Simulator->Time() instead of asserting anything.
void childLateWaveBeyondPool()
{
	const LHA_type range_end = g_prefix * 8 - 1;          // capacity 8
	// One wave, so validation passes; then wave 8 is delivered by hand.
	IOFlowKVSession* flow = makeFlow(0, range_end, /*slots*/ 1, /*waves*/ 1);
	flow->ValidateSimulationConfig();
	MQSimEngine::SimEvent late(1000, flow, (void*)(intptr_t)8, 1000);  // KVEvent::WAVE_START
	flow->ExecuteSimulatorEvent(&late);
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	const LHA_type prefix =
		IOFlowKVSession::PrefixSizeInSectors(kLayers, kRequestsPerLayer, kRequestSizeSectors);
	g_prefix = prefix;

	// ---- A. capacity just sufficient -> succeeds -----------------------------
	{
		const LHA_type range_end = prefix * 8 - 1;
		const unsigned int capacity =
			IOFlowKVSession::PrefixCapacity(0, range_end, prefix);
		check(capacity == 8, "a range of exactly eight prefixes has capacity eight");

		bool all_placed = true, all_inside = true;
		std::set<LHA_type> bases;
		for (unsigned int id = 0; id < capacity; id++) {
			try {
				const LHA_type base = IOFlowKVSession::PrefixBaseLba(0, range_end, id, prefix);
				bases.insert(base);
				// base's own LHA_type is unsigned, so it is never negative;
				// only the upper bound needs checking.
				if (base + prefix - 1 > range_end) all_inside = false;
			} catch (...) {
				all_placed = false;
			}
		}
		check(all_placed, "every session the pool can hold is placed");
		check(bases.size() == capacity, "and each lands on a prefix of its own");
		check(all_inside, "and every prefix lies wholly inside the configured range");
	}

	// ---- B. capacity one allocation short -> explicit failure ----------------
	{
		const LHA_type range_end = prefix * 8 - 1;      // capacity 8, ids 0..7
		std::string message;
		const bool refused = refusesWith(0, range_end, 8, prefix, 0, message);
		check(refused, "the first session beyond the pool is refused, not wrapped");
		check(message.find("address space is exhausted") != std::string::npos,
		      "and the diagnostic says the address space is exhausted");
		check(message.find("must not share prefixes") != std::string::npos,
		      "and states the invariant that was violated");

		// The old behaviour, stated as a negative assertion so a regression is
		// caught by name: session 8 must NOT be given session 0's base LBA.
		bool aliased = false;
		try {
			const LHA_type zero = IOFlowKVSession::PrefixBaseLba(0, range_end, 0, prefix);
			const LHA_type eight = IOFlowKVSession::PrefixBaseLba(0, range_end, 8, prefix);
			aliased = (zero == eight);
		} catch (const std::out_of_range&) {
			aliased = false;
		}
		check(!aliased, "session P is not silently aliased onto session 0");

		// Every id past the end is refused, not just the first.
		bool all_refused = true;
		for (unsigned int id = 8; id < 40; id++) {
			std::string ignored;
			if (!refusesWith(0, range_end, id, prefix, 0, ignored)) all_refused = false;
		}
		check(all_refused, "and so is every session past the end of the pool");
	}

	// ---- C. two independent prefixes never overlap ----------------------------
	{
		const LHA_type range_end = prefix * 16 - 1;
		const unsigned int capacity = IOFlowKVSession::PrefixCapacity(0, range_end, prefix);
		bool overlap = false, in_range = true;
		unsigned int pairs = 0;
		for (unsigned int seed : kSeeds) {
			std::vector<LHA_type> bases;
			for (unsigned int id = 0; id < capacity; id++) {
				bases.push_back(IOFlowKVSession::PrefixBaseLba(0, range_end, id, prefix, seed));
			}
			for (size_t i = 0; i < bases.size(); i++) {
				if (bases[i] + prefix - 1 > range_end) in_range = false;
				for (size_t j = i + 1; j < bases.size(); j++) {
					pairs++;
					const LHA_type lo = bases[i] < bases[j] ? bases[i] : bases[j];
					const LHA_type hi = bases[i] < bases[j] ? bases[j] : bases[i];
					if (lo + prefix > hi) overlap = true;
				}
			}
		}
		check(!overlap, "no two live prefixes overlap, at any frozen seed ("
		      + std::to_string(pairs) + " pairs)");
		check(in_range, "and every prefix stays inside the configured range");
	}

	// ---- D. genuine shared prefix still reuses the intended state -------------
	//
	// The intended sharing in this flow is identity of the logical session: the
	// same session id must land on the same blocks every time it is asked for,
	// from any slot, any semantic mode and any physical model - that is what makes
	// a paired comparison a comparison of devices rather than of addresses.  The
	// fix must not have broken that.
	{
		const LHA_type range_end = prefix * 8 - 1;
		bool stable = true, layers_stable = true;
		for (unsigned int seed : kSeeds) {
			for (unsigned int id = 0; id < 8; id++) {
				const LHA_type first = IOFlowKVSession::PrefixBaseLba(0, range_end, id, prefix, seed);
				for (int repeat = 0; repeat < 4; repeat++) {
					if (IOFlowKVSession::PrefixBaseLba(0, range_end, id, prefix, seed) != first) {
						stable = false;
					}
				}
				// And the blocks inside the prefix are the same blocks too.
				for (unsigned int layer = 0; layer < kLayers; layer++) {
					for (unsigned int req = 0; req < kRequestsPerLayer; req++) {
						const LHA_type a = IOFlowKVSession::RequestLba(first, layer, req,
							kRequestsPerLayer, kRequestSizeSectors);
						const LHA_type b = IOFlowKVSession::RequestLba(first, layer, req,
							kRequestsPerLayer, kRequestSizeSectors);
						if (a != b) layers_stable = false;
					}
				}
			}
		}
		check(stable, "re-reading the same logical session gives the same prefix base");
		check(layers_stable, "and the same request LBAs inside it");
	}

	// ---- A/B, validation path: the run is refused before it starts ------------
	{
		const ChildResult ok = runInChild(&childValidateExactlySufficient);
		check(ok.exited && ok.status == 0,
		      "a run needing exactly the pool's capacity passes validation");

		const ChildResult bad = runInChild(&childValidateOneShort);
		check(bad.exited && bad.status != 0,
		      "a run needing one prefix more than the pool holds is refused at "
		      "validation, before any wave is scheduled");
		check(!bad.signalled,
		      "and it is a controlled exit, not a crash or an uncaught exception");
	}

	// ---- E. delayed-wave exhaustion follows the same rule ---------------------
	{
		const ChildResult late = runInChild(&childLateWaveBeyondPool);
		check(late.exited && late.status != 0,
		      "a wave whose session would fall beyond the pool is refused at the wave");
		check(!late.signalled,
		      "and it is a controlled exit, not an uncaught exception out of the "
		      "event handler");
	}

	std::cout << "  prefix_sectors=" << prefix
	          << " pool_at_8_prefixes=" << IOFlowKVSession::PrefixCapacity(0, prefix * 8 - 1, prefix)
	          << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
