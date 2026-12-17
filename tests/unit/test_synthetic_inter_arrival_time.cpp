// Focused linked test: IOFlowParameterSetSynthetic::AverageInterArrivalTimeNanoSec,
// the mean inter-arrival time HostSystem passes to every synthetic and ZNS flow.
//
// Background: HostSystem computed it inline as
//   NanoSecondCoeff / ((Bandwidth / SECTOR_SIZE_IN_BYTE) / Average_Request_Size)
// in integer arithmetic. The inner quotient is a whole number of requests per
// second, so it truncated to 0 whenever one request was larger than one second
// of bandwidth, and the outer division then divided by zero. On x86-64 that is
// SIGFPE at HostSystem construction, before any request runs. It was found by
// tests/storage/test_p6_statistics_provenance.py's 70000-sector run (Bandwidth
// 131072 B/s = 256 sectors/s, request 70000 sectors), which crashed with exit
// -8 even though its flow is QUEUE_DEPTH and never uses the value: it was
// computed for every flow with a nonzero Bandwidth.
//
// This test pins the helper directly: the crashing inputs give the exact
// bytes-per-request / bytes-per-second time, the cases the old integer
// formula got exactly right are unchanged, and the zero and overflow edges are
// defined.

#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

#include "IOFlowParameterSet.h"

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowParameterSetSynthetic::AverageInterArrivalTimeNanoSec "
	"sub_one_request_per_second_is_not_a_zero_divisor";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

sim_time_type iat(uint64_t bandwidth, unsigned int sectors)
{
	return IOFlowParameterSetSynthetic::AverageInterArrivalTimeNanoSec(bandwidth, sectors);
}

// The previous inline formula, evaluated only where its integer rate is
// nonzero (anywhere else it divided by zero).
sim_time_type oldFormula(uint64_t bandwidth, unsigned int sectors)
{
	const uint64_t rate = (bandwidth / SECTOR_SIZE_IN_BYTE) / sectors;
	return (sim_time_type)(NanoSecondCoeff / rate);
}

// --- A. the storage test's own inputs: under one request per second -------
void caseSubOneRequestPerSecond()
{
	// 70000 sectors * 512 B = 35,840,000 B per request at 131072 B/s
	// = 273.4375 s = 273,437,500,000 ns.
	const sim_time_type t = iat(131072, 70000);
	check(t == 273437500000ULL,
	      "70000-sector request at 131072 B/s is 273437500000 ns, got " + std::to_string(t));

	// One sector more than one second of bandwidth: the old rate was exactly 0.
	check((131072 / SECTOR_SIZE_IN_BYTE) / 257 == 0, "precondition: old integer rate is 0");
	check(iat(131072, 257) == 1003906250ULL,
	      "257 sectors at 256 sectors/s is 1003906250 ns, got " + std::to_string(iat(131072, 257)));

	// Bandwidth below one sector per second: the old Bandwidth/512 was 0 too.
	check(iat(100, 1) == 5120000000ULL,
	      "1 sector at 100 B/s is 5120000000 ns, got " + std::to_string(iat(100, 1)));
}

// --- B. where the old integer rate was exact, nothing changes --------------
void caseExactRatesUnchanged()
{
	// 8e9 B/s is the canonical throughput workloads' Bandwidth; 131072 is the
	// storage test's. Each request size here divides the per-second sector
	// count exactly, so the old formula had no truncation error.
	const uint64_t bandwidths[] = { 8000000000ULL, 131072ULL, 1048576ULL };
	const unsigned int sizes[] = { 1, 2, 4, 8, 16, 32, 64, 128, 256 };
	for (uint64_t b : bandwidths) {
		for (unsigned int s : sizes) {
			const uint64_t sectors_per_sec = b / SECTOR_SIZE_IN_BYTE;
			if (sectors_per_sec % s != 0) continue;
			const uint64_t rate = sectors_per_sec / s;
			if (rate == 0 || NanoSecondCoeff % rate != 0) continue;
			check(iat(b, s) == oldFormula(b, s),
			      "bandwidth " + std::to_string(b) + " size " + std::to_string(s) +
			      ": new " + std::to_string(iat(b, s)) + " == old " +
			      std::to_string(oldFormula(b, s)));
		}
	}
	check(iat(8000000000ULL, 8) == 512, "8 sectors at 8e9 B/s is 512 ns");
	check(iat(8000000000ULL, 256) == 16384, "256 sectors at 8e9 B/s is 16384 ns");
}

// --- C. the edges are defined, not a trap ----------------------------------
void caseEdges()
{
	check(iat(0, 70000) == 0, "Bandwidth 0 means no rate configured: 0");
	check(iat(0, 0) == 0, "Bandwidth 0 and size 0: 0");
	// The old formula divided by zero here as well ((B/512)/0).
	check(iat(131072, 0) == 0, "request size 0 at a nonzero bandwidth: 0, not a trap");
	check(iat(1, std::numeric_limits<unsigned int>::max()) ==
	      std::numeric_limits<sim_time_type>::max(),
	      "a time beyond sim_time_type saturates instead of overflowing the cast");
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	caseSubOneRequestPerSecond();
	caseExactRatesUnchanged();
	caseEdges();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
