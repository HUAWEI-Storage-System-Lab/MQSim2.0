// NVMe queue addresses are computed, and the computation reproduces the tables.
//
// T2.  Three hardcoded tables bounded this simulator at nine queue identifiers:
// eighteen doorbell register constants in Host_Interface_Defs.h, eighteen
// queue-memory constants in CommunicationDefinitions.h, and a nine-case switch
// in IOFlowBase whose `default:` silently left a queue pair's addresses unset.
// All three are now computed.
//
// WHAT THIS PINS.  Every one of the thirty-six original constants, written out
// here as literals taken from the pre-T2 source rather than recomputed from the
// production formula -- a test that derives its expectations from the code it
// tests proves nothing.  Then the decoder: what it accepts, what it refuses, and
// that encode and decode are inverse over the whole operable range.
//
// THE LAYOUT IS MQSim's, NOT THE NVMe SPECIFICATION's.  SQ(y) = 0x1000 + 0x10*y
// and CQ(y) = SQ(y) + 3.  The specification would place them at
// 0x1000 + (2y)*(4<<DSTRD) and 0x1000 + (2y+1)*(4<<DSTRD), which cannot produce
// a three-byte completion displacement at any DSTRD.  Preserving the existing
// convention was the approved decision; this test exists partly to stop anyone
// "correcting" it to the specification by accident.
#include <cstdint>
#include <iostream>
#include <set>
#include <string>

#include "Host_Interface_Defs.h"

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER TryDecodeNVMeDoorbell queue_addresses_are_computed_not_tabulated";

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) { if (!detail.empty()) std::cout << "          " << detail << std::endl; ++failures; }
}

std::string hex(uint64_t v)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)v);
	return buf;
}

// The pre-T2 constants, transcribed from the removed tables.
struct Row { uint16_t q; uint64_t sq_reg, cq_reg, sq_mem, cq_mem; };
const Row kOriginal[] = {
	{ 0, 0x1000, 0x1003, 0x000000000000ULL, 0x00F000000000ULL },
	{ 1, 0x1010, 0x1013, 0x010000000000ULL, 0x01F000000000ULL },
	{ 2, 0x1020, 0x1023, 0x020000000000ULL, 0x02F000000000ULL },
	{ 3, 0x1030, 0x1033, 0x030000000000ULL, 0x03F000000000ULL },
	{ 4, 0x1040, 0x1043, 0x040000000000ULL, 0x04F000000000ULL },
	{ 5, 0x1050, 0x1053, 0x050000000000ULL, 0x05F000000000ULL },
	{ 6, 0x1060, 0x1063, 0x060000000000ULL, 0x06F000000000ULL },
	{ 7, 0x1070, 0x1073, 0x070000000000ULL, 0x07F000000000ULL },
	{ 8, 0x1080, 0x1083, 0x080000000000ULL, 0x08F000000000ULL },
};

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A.  Every original constant is reproduced exactly. -----------------
	for (const Row& r : kOriginal) {
		const std::string q = "q" + std::to_string(r.q);
		check(NVMeSubmissionTailRegister(r.q) == r.sq_reg,
			"A: " + q + " submission doorbell is the original " + hex(r.sq_reg),
			"computed " + hex(NVMeSubmissionTailRegister(r.q)));
		check(NVMeCompletionHeadRegister(r.q) == r.cq_reg,
			"A: " + q + " completion doorbell is the original " + hex(r.cq_reg),
			"computed " + hex(NVMeCompletionHeadRegister(r.q)));
		check(NVMeSubmissionQueueMemoryBase(r.q) == r.sq_mem,
			"A: " + q + " submission queue memory is the original " + hex(r.sq_mem),
			"computed " + hex(NVMeSubmissionQueueMemoryBase(r.q)));
		check(NVMeCompletionQueueMemoryBase(r.q) == r.cq_mem,
			"A: " + q + " completion queue memory is the original " + hex(r.cq_mem),
			"computed " + hex(NVMeCompletionQueueMemoryBase(r.q)));
	}

	// ---- B.  The layout rule, stated independently of the constants. --------
	check(NVMeCompletionHeadRegister(5) - NVMeSubmissionTailRegister(5) == 3,
		"B: the completion doorbell sits THREE bytes above its submission doorbell -- "
		"MQSim's convention, which no NVMe DSTRD can produce");
	check(NVMeSubmissionTailRegister(6) - NVMeSubmissionTailRegister(5) == 0x10,
		"B: the doorbell stride is 0x10 per QUEUE");
	check(NVMeSubmissionQueueMemoryBase(6) - NVMeSubmissionQueueMemoryBase(5) == (uint64_t{1} << 40),
		"B: queue memory is a separate address space with its own 2^40 stride");

	// ---- C.  Decoding accepts exactly the doorbells it should. --------------
	for (uint16_t q : { uint16_t(0), uint16_t(1), uint16_t(8), uint16_t(9),
	                    uint16_t(100), NVME_MAX_IO_QUEUE_ID }) {
		uint16_t got = 0xFFFF;
		bool is_sq = false;
		const std::string label = "q" + std::to_string(q);
		check(TryDecodeNVMeDoorbell(NVMeSubmissionTailRegister(q), got, is_sq) && got == q && is_sq,
			"C: " + label + " submission doorbell decodes to " + label + " as a SUBMISSION",
			"got q" + std::to_string(got) + " is_submission=" + (is_sq ? "1" : "0"));
		got = 0xFFFF; is_sq = true;
		check(TryDecodeNVMeDoorbell(NVMeCompletionHeadRegister(q), got, is_sq) && got == q && !is_sq,
			"C: " + label + " completion doorbell decodes to " + label + " as a COMPLETION",
			"got q" + std::to_string(got) + " is_submission=" + (is_sq ? "1" : "0"));
	}

	// ---- D.  Round trip over the whole operable range, with no aliasing. ----
	{
		std::set<uint64_t> seen;
		bool round_trip = true, unique = true;
		for (uint16_t q = 0; q <= NVME_MAX_IO_QUEUE_ID; q++) {
			for (int half = 0; half < 2; half++) {
				const uint64_t a = half == 0 ? NVMeSubmissionTailRegister(q)
				                             : NVMeCompletionHeadRegister(q);
				if (!seen.insert(a).second) unique = false;
				uint16_t got = 0xFFFF; bool is_sq = false;
				if (!TryDecodeNVMeDoorbell(a, got, is_sq) || got != q || is_sq != (half == 0)) {
					round_trip = false;
				}
			}
		}
		check(round_trip, "D: encode then decode is the identity for every queue 0.."
			+ std::to_string(NVME_MAX_IO_QUEUE_ID));
		check(unique, "D: no two doorbell addresses in that range alias");
	}

	// ---- E.  Queue memory does not collide and stays out of data memory. ----
	{
		bool ordered = true, below_data = true;
		for (uint16_t q = 0; q <= NVME_MAX_IO_QUEUE_ID; q++) {
			const uint64_t sq = NVMeSubmissionQueueMemoryBase(q);
			const uint64_t cq = NVMeCompletionQueueMemoryBase(q);
			if (!(sq < cq)) ordered = false;
			if (q < NVME_MAX_IO_QUEUE_ID && !(cq < NVMeSubmissionQueueMemoryBase((uint16_t)(q + 1)))) {
				ordered = false;
			}
			if (!(cq < DATA_MEMORY_REGION) || !(sq < DATA_MEMORY_REGION)) below_data = false;
		}
		check(ordered, "E: queue memory regions are strictly ordered and never overlap");
		check(below_data,
			"E: every queue's memory stays below DATA_MEMORY_REGION -- which is why "
			"the maximum queue id is " + std::to_string(NVME_MAX_IO_QUEUE_ID)
			+ " and not 255, whose submission queue would start exactly on it");
		check(NVMeSubmissionQueueMemoryBase(255) == DATA_MEMORY_REGION,
			"E: and q255's submission queue WOULD start exactly on DATA_MEMORY_REGION, "
			"stated so the bound cannot be raised without noticing");
	}

	// ---- F.  Invalid addresses are refused. ---------------------------------
	{
		struct Bad { uint64_t address; const char* why; };
		const Bad kBad[] = {
			{ 0x0000, "below the doorbell base" },
			{ 0x0FFF, "one byte below the doorbell base" },
			{ 0x1001, "inside q0's stride but not a doorbell" },
			{ 0x1002, "one byte below q0's completion doorbell" },
			{ 0x1004, "one byte above q0's completion doorbell" },
			{ 0x100F, "the last byte of q0's stride" },
			{ 0x1015, "between q1's completion doorbell and q2's submission doorbell" },
			{ 0x1000 + 0x10ULL * 255, "q255, one past the operable maximum" },
			{ 0x1000 + 0x10ULL * 4096, "far above the operable maximum" },
			{ UINT64_MAX, "the largest representable address" },
		};
		for (const Bad& b : kBad) {
			uint16_t got = 0xFFFF; bool is_sq = false;
			check(!TryDecodeNVMeDoorbell(b.address, got, is_sq),
				std::string("F: ") + hex(b.address) + " is refused -- " + b.why);
		}
	}

	// ---- G.  Queue 0 remains the admin queue. -------------------------------
	check(NVME_ADMIN_QUEUE_ID == 0,
		"G: queue 0 is the administrative queue identifier");
	{
		uint16_t got = 0xFFFF; bool is_sq = false;
		check(TryDecodeNVMeDoorbell(NVMeSubmissionTailRegister(0), got, is_sq) && got == 0,
			"G: its doorbell is still decodable -- the ADDRESS is valid; refusing it as an "
			"I/O queue is the dispatch's job, and IOFlowBase throws for it");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
