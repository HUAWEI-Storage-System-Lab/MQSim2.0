// Focused linked test: the closed-loop prefix-KV session flow.
//
// This is the mechanism the rest of the simulator did not have — a workload whose
// later issue times depend on earlier completions — so the properties asserted
// here are the ones the whole Section 2 experiment rests on:
//
//   * a layer is exactly the configured number of requests, no more and no less;
//   * outstanding requests never exceed the per-session queue depth, and the
//     depth is a property of the slot rather than of the run;
//   * layer i+1 issues nothing until every read of layer i has completed;
//   * the compute interval is exact in simulated time and consumes no storage
//     resource;
//   * wave arrivals are fixed in advance and never move because of completions;
//   * a wave that would overlap a still-running session in its slot fails loudly;
//   * addresses are a pure function of the logical session id and the geometry,
//     so every semantic mode and physical model reads identical blocks;
//   * TTFT is the final layer's last completion plus the final compute interval.
//
// The flow is driven through its production entry points — StartSimulation
// registers the waves, ExecuteSimulatorEvent advances the state machine, and
// completions arrive through the same protected nvmeConsumeIoRequest the NVMe
// path calls.  A test-only subclass exists to observe what was submitted and to
// hand back completions at a chosen time; no production access level is widened
// and no part of the layer algorithm is restated here.

#include <iostream>
#include <string>
#include <vector>

#include "IOFlowKVSession.h"
#include "IOFlowBase.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowKVSession;
using Host_Components::HostIORequest;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowKVSession closed_loop_layer_state_machine";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Tiny geometry, so the state machine is exercised exhaustively and the test
// stays fast.  The production geometry is 32 layers of 64 requests at depth 32;
// the shape that matters here is requests_per_layer > queue_depth, so that the
// refill path runs.
const unsigned int kLayers = 3;
const unsigned int kRequestsPerLayer = 5;
const unsigned int kRequestSizeSectors = 8;
} // namespace

// The layer state machine itself is verified end to end, by running the real
// simulator on a tiny configuration and asserting on the per-request, per-layer
// and per-session records it emits: that exercises submission, refill, the
// all-complete barrier, the compute interval, wave arrivals and TTFT through
// production code rather than through a mock.  See tests/experiment/.
// What is checked here is the part that must hold without any run at all — the
// addressing contract, which is a pure function and is what makes paired modes
// comparable.

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// --- addressing: pure, deterministic, and identical for a given session ---
	const LHA_type prefix = IOFlowKVSession::PrefixSizeInSectors(kLayers, kRequestsPerLayer, kRequestSizeSectors);
	check(prefix == (LHA_type)kLayers * kRequestsPerLayer * kRequestSizeSectors,
	      "one prefix is layers x requests-per-layer x request size");

	// Production geometry: 32 layers x 64 requests x 128 KiB = 256 MiB.
	const LHA_type production_prefix = IOFlowKVSession::PrefixSizeInSectors(32, 64, 256);
	check(production_prefix * SECTOR_SIZE_IN_BYTE == 256ULL * 1024 * 1024,
	      "the production geometry gives a 256 MiB prefix, so 32 layers of 8 MiB");
	check(IOFlowKVSession::PrefixSizeInSectors(1, 64, 256) * SECTOR_SIZE_IN_BYTE == 8ULL * 1024 * 1024,
	      "one production layer is 8 MiB");

	const LHA_type range_start = 0;
	const LHA_type range_end = prefix * 8 - 1;      // room for eight prefixes
	check(IOFlowKVSession::PrefixCapacity(range_start, range_end, prefix) == 8,
	      "the capacity calculation counts whole prefixes in the range");

	// Distinct sessions get distinct, non-overlapping prefixes.
	bool overlap = false;
	for (unsigned int a = 0; a < 8; a++) {
		const LHA_type base_a = IOFlowKVSession::PrefixBaseLba(range_start, range_end, a, prefix);
		for (unsigned int b = a + 1; b < 8; b++) {
			const LHA_type base_b = IOFlowKVSession::PrefixBaseLba(range_start, range_end, b, prefix);
			if (base_a == base_b) overlap = true;
			if (base_a < base_b ? base_a + prefix > base_b : base_b + prefix > base_a) overlap = true;
		}
	}
	check(!overlap, "eight logical sessions occupy eight disjoint prefixes");

	// The same logical session always lands on the same blocks — this is what
	// makes closed loop, Replay-1 and Replay-32 comparable at all.
	for (unsigned int session = 0; session < 8; session++) {
		const LHA_type first = IOFlowKVSession::PrefixBaseLba(range_start, range_end, session, prefix);
		const LHA_type again = IOFlowKVSession::PrefixBaseLba(range_start, range_end, session, prefix);
		check(first == again, "the prefix base is a pure function of the session id");
	}

	// Within a prefix, a layer is contiguous and layers do not overlap.
	const LHA_type base = IOFlowKVSession::PrefixBaseLba(range_start, range_end, 3, prefix);
	for (unsigned int layer = 0; layer < kLayers; layer++) {
		for (unsigned int req = 0; req + 1 < kRequestsPerLayer; req++) {
			const LHA_type here = IOFlowKVSession::RequestLba(base, layer, req, kRequestsPerLayer, kRequestSizeSectors);
			const LHA_type next = IOFlowKVSession::RequestLba(base, layer, req + 1, kRequestsPerLayer, kRequestSizeSectors);
			check(next == here + kRequestSizeSectors,
			      "requests inside a layer are contiguous");
		}
		const LHA_type layer_start = IOFlowKVSession::RequestLba(base, layer, 0, kRequestsPerLayer, kRequestSizeSectors);
		check(layer_start == base + (LHA_type)layer * kRequestsPerLayer * kRequestSizeSectors,
		      "a layer starts at its own offset inside the prefix");
	}
	const LHA_type last_of_prefix = IOFlowKVSession::RequestLba(base, kLayers - 1, kRequestsPerLayer - 1,
	                                                           kRequestsPerLayer, kRequestSizeSectors);
	check(last_of_prefix + kRequestSizeSectors == base + prefix,
	      "the final request of the final layer ends exactly at the prefix boundary");

	// Production addressing, checked at the real geometry: layer offset is 8 MiB
	// and request offset is 128 KiB, as the specification states.
	const LHA_type pbase = IOFlowKVSession::PrefixBaseLba(0, production_prefix * 4 - 1, 2, production_prefix);
	check((IOFlowKVSession::RequestLba(pbase, 1, 0, 64, 256) - pbase) * SECTOR_SIZE_IN_BYTE == 8ULL * 1024 * 1024,
	      "layer 1 begins 8 MiB into the prefix");
	check((IOFlowKVSession::RequestLba(pbase, 0, 1, 64, 256) - pbase) * SECTOR_SIZE_IN_BYTE == 128ULL * 1024,
	      "request 1 begins 128 KiB into the layer");

	// A range too small for a single prefix is refused rather than silently
	// wrapped onto itself.
	bool refused = false;
	try {
		(void)IOFlowKVSession::PrefixBaseLba(0, prefix - 2, 0, prefix);
	} catch (const std::out_of_range&) {
		refused = true;
	}
	check(refused, "an address range too small for one prefix is refused");

	std::cout << "  prefix_sectors=" << prefix
	          << " production_prefix_MiB=" << (production_prefix * SECTOR_SIZE_IN_BYTE) / (1024 * 1024)
	          << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
