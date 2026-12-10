// P2.4 FDP multi-producer generator, Stage B1: phase-gated scheduling.
//
// A producer's Phase (Host_Components::MultiProducerSpec::Phase, default 0,
// absent from every Stage A fixture) is a preparation/measurement ORDERING,
// not a scheduling weight: IOFlowMultiProducerSynthetic::pickProducer() must
// never pick a producer in phase P+1 until every producer in phase <=P is
// BOTH out of quota AND fully drained (every one of its generated requests
// has already been serviced). This is the mechanism Stage B1 relies on for a
// genuine phase boundary between a warm-up/preparation producer (e.g. SEQ)
// and measurement-phase producers (e.g. INV, RND) -- see
// IOFlowMultiProducerSynthetic::pickProducer's own comment for why quota
// exhaustion ALONE is not sufficient under QD>1 (several of a producer's own
// requests can still be outstanding after its quota reaches zero).
//
// This file reaches into IOFlowMultiProducerSynthetic's private producers_
// vector (-fno-access-control, same technique as
// test_fdp_multi_producer_placement.cpp reaching into FlashBlockManagerFDP's
// private state) to simulate completions WITHOUT a real device: setting a
// producer's own serviced_count up to its generated_count is exactly what a
// real completion does to that counter (see nvmeConsumeIoRequest), and
// pickProducer reads only these already-public-interface-exposed counters
// (ProducerGeneratedCount/ProducerServicedCount are already public accessors;
// this file needs write access, which those accessors do not expose by
// design -- a test should not get to mutate production state through a
// production-facing API that exists for read-only diagnostics).
//
// Proves:
//   1. A phase-1 producer is never picked while a phase-0 producer still has
//      quota remaining (the trivial, quota-only case Stage A already
//      implied).
//   2. A phase-1 producer is STILL never picked once phase-0's quota reaches
//      zero but before phase-0's generated requests are all serviced --- the
//      property a naive quota-only gate would get wrong, and the concrete
//      reason this mechanism exists.
//   3. Once every phase-0 producer is fully drained (serviced catches up to
//      generated), the phase-1 producer becomes immediately eligible.
//   4. Partial draining (some, not all, phase-0 completions simulated) still
//      blocks phase 1 -- the gate is an ALL-drained condition, not a
//      first-completion condition.
//   5. With every producer left at the default Phase 0 (no Stage B1 fixture
//      involved), behaviour is unchanged from Stage A: both producers are
//      interleaved by the ordinary weighted round robin from the first pick.
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "IOFlowMultiProducerSynthetic.h"
#include "Engine.h"

using Host_Components::IOFlowMultiProducerSynthetic;
using Host_Components::MultiProducerSpec;
using Host_Components::HostIORequest;

namespace {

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

MultiProducerSpec makeSpec(std::string id, uint64_t range_offset, uint64_t range_len,
	int addr_seed, int size_seed, unsigned int quota, unsigned int phase)
{
	MultiProducerSpec s;
	s.Producer_Id = std::move(id);
	s.LBA_Range_Start_Offset = range_offset;
	s.LBA_Range_Length_Sectors = range_len;
	s.Address_Distribution = Utils::Address_Distribution_Type::STREAMING;
	s.Request_Size_Distribution = Utils::Request_Size_Distribution_Type::FIXED;
	s.Average_Request_Size = 32;
	s.Generated_Aligned_Addresses = true;
	s.Address_Alignment_Unit = 32;
	s.Address_Seed = addr_seed;
	s.Size_Seed = size_seed;
	s.Request_Quota = quota;
	s.FDP_Reclaim_Group_Identifier = 0;
	s.FDP_Placement_Handle = 0;
	s.Phase = phase;
	return s;
}

IOFlowMultiProducerSynthetic* makeFlow(const std::vector<MultiProducerSpec>& specs, unsigned int total)
{
	Simulator->Reset();
	return new IOFlowMultiProducerSynthetic(
		"test.MultiProducer.PhaseGating", /*flow_id=*/0,
		/*start_lsa_on_device=*/0, /*end_lsa_on_device=*/1023,
		/*io_queue_id=*/1, /*nvme_sq_size=*/64, /*nvme_cq_size=*/64,
		IOFlowPriorityClass::HIGH,
		Utils::Request_Generator_Type::QUEUE_DEPTH,
		/*average_number_of_enqueued_requests=*/1,
		/*stop_time=*/0,
		/*total_req_count=*/total,
		specs,
		HostInterface_Types::NVME,
		/*pcie_root_complex=*/nullptr,
		/*sata_hba=*/nullptr,
		/*enabled_logging=*/false, /*logging_period=*/0, /*logging_file_path=*/"",
		/*printPlaceHolder=*/0,
		/*consolePrint=*/nullptr);
}

// Reaches into the private producers_ vector by name, exploiting
// -fno-access-control. Index 0 is always phase 0 ("SEQ"-like) and index 1 is
// always phase 1 ("RND"-like) in every scenario below.
void simulateCompletions(IOFlowMultiProducerSynthetic* flow, size_t producer_index, unsigned int count)
{
	flow->producers_[producer_index].serviced_count += count;
}

} // namespace

int main()
{
	std::cout << "MQSIM-UNIT-TRIGGER IOFlowMultiProducerSynthetic::pickProducer "
		"fdp_multi_producer_phase_gating_p2_4_stage_b1" << std::endl;

	// ---- Scenario 1+2+3+4: the full gating lifecycle under concurrency ----
	{
		std::vector<MultiProducerSpec> specs{
			makeSpec("SEQ", 0, 256, 101, 201, /*quota=*/4, /*phase=*/0),
			makeSpec("RND", 256, 256, 301, 401, /*quota=*/4, /*phase=*/1),
		};
		auto* flow = makeFlow(specs, 8);

		// Generate all 4 of SEQ's quota WITHOUT simulating any completions --
		// modelling QD4-style concurrent generation where nothing has finished
		// yet. Every one of these must come from SEQ (index 0): confirmed by
		// address range, since SEQ's own range is [0,256) and RND's is
		// [256,512).
		std::vector<HostIORequest*> seq_reqs;
		for (int i = 0; i < 4; i++) {
			HostIORequest* r = flow->GenerateNextRequest();
			check(r != nullptr, "S1: SEQ request " + std::to_string(i + 1) + " of 4 was generated");
			if (r != nullptr) {
				check(r->Start_LBA < 256,
					"S1: SEQ request " + std::to_string(i + 1) + " falls in SEQ's own range",
					"Start_LBA=" + std::to_string(r->Start_LBA));
				seq_reqs.push_back(r);
			}
		}
		check(flow->ProducerGeneratedCount(0) == 4, "S1: SEQ's generated_count reached its quota of 4");
		check(flow->ProducerServicedCount(0) == 0, "S1: none of SEQ's requests have been serviced yet");

		// SEQ's quota is now exhausted (remaining_quota==0) but NONE of its 4
		// requests have been serviced: a naive quota-only gate would already
		// admit RND here. The drain-aware gate must not.
		HostIORequest* premature = flow->GenerateNextRequest();
		check(premature == nullptr,
			"S2: RND is NOT picked once SEQ's quota is merely exhausted, before any of SEQ's own "
			"requests have completed -- quota exhaustion alone must not open the phase gate");

		// Simulate SEQ's completions one at a time, confirming the gate stays
		// shut until the LAST one lands.
		simulateCompletions(flow, 0, 1);
		check(flow->GenerateNextRequest() == nullptr,
			"S4: RND is still not picked after only 1 of SEQ's 4 outstanding requests has been "
			"serviced -- the gate is an ALL-drained condition, not a first-completion condition");
		simulateCompletions(flow, 0, 1);
		check(flow->GenerateNextRequest() == nullptr,
			"S4: RND is still not picked after 2 of SEQ's 4 outstanding requests have been serviced");
		simulateCompletions(flow, 0, 1);
		check(flow->GenerateNextRequest() == nullptr,
			"S4: RND is still not picked after 3 of SEQ's 4 outstanding requests have been serviced");

		// The 4th and last SEQ completion fully drains phase 0: RND must now
		// become immediately eligible.
		simulateCompletions(flow, 0, 1);
		check(flow->ProducerServicedCount(0) == flow->ProducerGeneratedCount(0),
			"S3: SEQ is now fully drained (serviced_count == generated_count == 4)");
		HostIORequest* first_rnd = flow->GenerateNextRequest();
		check(first_rnd != nullptr,
			"S3: RND becomes eligible the instant SEQ is fully drained, not merely out of quota");
		if (first_rnd != nullptr) {
			check(first_rnd->Start_LBA >= 256,
				"S3: the first eligible request after the phase boundary is genuinely RND's own, "
				"not a replay of SEQ's", "Start_LBA=" + std::to_string(first_rnd->Start_LBA));
			delete first_rnd;
		}

		for (auto* r : seq_reqs) delete r;
		delete flow;
	}

	// ---- Scenario 5: every producer at the default Phase 0 behaves like Stage A ----
	{
		std::vector<MultiProducerSpec> specs{
			makeSpec("A", 0, 256, 101, 201, /*quota=*/6, /*phase=*/0),
			makeSpec("B", 0, 256, 301, 401, /*quota=*/4, /*phase=*/0),
		};
		auto* flow = makeFlow(specs, 10);

		int total = 0;
		bool saw_b_before_a_exhausted = false;
		while (true) {
			HostIORequest* r = flow->GenerateNextRequest();
			if (r == nullptr) break;
			total++;
			if (flow->ProducerGeneratedCount(0) < 6 && flow->ProducerGeneratedCount(1) > 0) {
				saw_b_before_a_exhausted = true;
			}
			delete r;
		}
		check(total == 10, "S5: both phase-0 producers' quotas (6+4) are realized exactly",
			"total=" + std::to_string(total));
		check(saw_b_before_a_exhausted,
			"S5: with no phase separation configured, the two producers interleave by ordinary "
			"weighted round robin from the first pick, exactly like Stage A -- not serialized by "
			"an accidental phase-gate side effect");
		delete flow;
	}

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
