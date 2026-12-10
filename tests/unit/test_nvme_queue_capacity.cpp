// A5.4 Phase 4 final shared queue-capacity repair: NVMe side.
//
// THE DEFECT.  NVME_SQ_FULL (IOFlowBase.h) inferred fullness from
// Submission_queue_tail+1==Submission_queue_head, the classic circular-buffer
// convention that sacrifices one slot to tell full from empty. A ring
// allocated with exactly Submission_queue_size entries could therefore only
// ever hold Submission_queue_size-1 of them, so a configured depth of 1
// reported itself permanently full with nothing ever admitted -- an NVMe
// submission queue could never accept a single command.
//
// THE FIX.  nvme_software_request_queue (IOFlowBase.h) already holds exactly
// one entry per physical command currently admitted to the device and not yet
// completed -- inserted the instant a command is admitted and erased the
// instant it completes, in submitIoRequestImmediate, nvmeConsumeIoRequest and
// settleChildTransport. Its size is the true physical occupancy, independent
// of where head/tail sit. NVME_SQ_FULL now takes that map as a second
// argument and compares its size directly against the configured capacity,
// which uses every slot the ring was actually allocated with. This is the
// NVMe twin of test_sata_hba_integration.cpp's
// sataQueueCapacityNeverExceedsConfiguredDepth and friends -- see that file's
// comments for the full root-cause narrative.
//
// This test drives IOFlowBase's real production entry points directly
// (submitIoRequest / submitIoRequestImmediate for admission,
// ConsumePcieMessage / deliverNvmeCompletion for completion) through a
// test-only subclass, exactly as test_host_request_splitting.cpp and
// test_sata_hba_integration.cpp already do. A real PCIeLink / PCIeRootComplex
// / PCIeSwitch with a swallowing stub device is required because
// submitIoRequestImmediate's NVMe branch posts its doorbell write through the
// real PCIe routing path (WriteToDevice -> PCIeLink::Deliver ->
// PCIeSwitch::DeliverToDevice), which throws if no device node is attached.

#include <algorithm>
#include <cstdio>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "IOFlowBase.h"
#include "PCIeLink.h"
#include "PCIeRootComplex.h"
#include "PCIeSwitch.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowBase;
using Host_Components::HostIORequest;
using Host_Components::Host_IO_Request_Type;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowBase nvme_sq_capacity_depth_enforcement";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Swallows the host's doorbell write so PCIeSwitch finds a node at index 0
// instead of PRINT_ERROR'ing about an empty switch. Never asked to emulate a
// real device fetch: this test drives completion synthetically, exactly as
// test_sata_hba_integration.cpp's DummyDeviceNode does for SATA.
class DummyDeviceNode : public Communication_Components::PCIeNode
{
public:
	void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override
	{
		delete message;
	}
	void* ReadMessagePayload(uint64_t) override { return nullptr; }
};

class ProbeFlow : public IOFlowBase
{
public:
	ProbeFlow(const std::string& name, Communication_Components::PCIeRootComplex* rc,
		uint16_t queue_size, sim_time_type host_request_submission_delay = 0)
		: IOFlowBase(name, /*flow_id*/ 0, /*start_lsa*/ 0, /*end_lsa*/ 1u << 22,
			/*io_queue_id*/ 1, /*sq_size*/ queue_size, /*cq_size*/ queue_size,
			IOFlowPriorityClass::HIGH, /*stop_time*/ 0,
			/*initial_occupancy_ratio*/ 0.0, /*total_requests_to_be_generated*/ 0,
			HostInterface_Types::NVME, rc, /*sata_hba*/ nullptr,
			/*enabled_logging*/ false, /*logging_period*/ 0, /*logging_file_path*/ "",
			/*fdpReclaimGroupIdentifier*/ 0, /*fdpPlacementHandle*/ 0,
			/*printPlaceHolder*/ 0, /*consolePrint*/ nullptr,
			Host_Completion_Check_Mode::INTERRUPT, /*host_completion_check_delay*/ 0,
			host_request_submission_delay)
	{
		next_progress_step = 1000;
	}

	HostIORequest* GenerateNextRequest() override { return nullptr; }
	void GetStatistics(Utils::WorkloadStatistics&) override {}
	void ValidateSimulationConfig() override {}

	void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override
	{
		if (event->Type == static_cast<int>(Host_Components::IOFlowEventTypes::DELAYED_REQUEST_READY)) {
			HandleDelayedSubmit(event);
			return;
		}
		if (event->Type == static_cast<int>(Host_Components::IOFlowEventTypes::DELAYED_COMPLETION_READY)) {
			HandleDelayedCompletion(event);
			return;
		}
	}

	// The real entry point every generator calls -- protected in IOFlowBase,
	// public here so the test can drive the exact same
	// submitIoRequest -> splitAndSubmitIoRequest -> submitIoRequestImmediate
	// path a real flow uses.
	void Submit(HostIORequest* request) { submitIoRequest(request); }

	// Direct read of the true physical occupancy -- nvme_software_request_queue
	// is protected in IOFlowBase, accessible here as a derived class exactly as
	// ProbeFlow in test_host_request_splitting.cpp reads findOutstandingRequest.
	size_t Occupancy() const { return nvme_software_request_queue.size(); }
	size_t WaitingCount() const { return waiting_requests.size(); }
	uint16_t ConfiguredDepth() const { return nvme_queue_pair.Submission_queue_size; }
	uint16_t CurrentSqTail() const { return nvme_queue_pair.Submission_queue_tail; }
	uint16_t CurrentSqHead() const { return nvme_queue_pair.Submission_queue_head; }

	// findOutstandingRequest is protected in IOFlowBase; this is a thin public
	// wrapper so free functions in this test file (which are not members of
	// IOFlowBase or any of its subclasses) can enumerate currently-admitted
	// command identifiers without widening IOFlowBase's own public surface.
	HostIORequest* Find(uint16_t command_identifier) const
	{
		return findOutstandingRequest(command_identifier);
	}

	void nvmeConsumeIoRequest(CompletionQueueEntry* cqe) override
	{
		notified_count++;
		HostIORequest* req = findOutstandingRequest(cqe->Command_Identifier);
		if (req != nullptr) {
			notified_lba = req->Start_LBA;
			notified_sectors = req->LBA_count;
			notified_type = req->Type;
		}
		IOFlowBase::nvmeConsumeIoRequest(cqe);   // deletes cqe and the request
	}

	unsigned int notified_count = 0;
	LHA_type notified_lba = 0;
	unsigned int notified_sectors = 0;
	Host_IO_Request_Type notified_type = Host_IO_Request_Type::READ;
};

HostIORequest* MakeRequest(Host_IO_Request_Type type, LHA_type lba, unsigned int sectors)
{
	HostIORequest* r = new HostIORequest();
	r->Arrival_time = 0;
	r->Enqueue_time = 0;
	r->Start_LBA = lba;
	r->LBA_count = sectors;
	r->Type = type;
	r->Source_flow_id = 0;
	r->Placement_Identifier.Reclaim_Group_Identifier = 0;
	r->Placement_Identifier.placementHandle = 0;
	return r;
}

void Drain() { Simulator->StartSimulation(); }

// Posts the completion for `command_id` through IOFlowBase::ConsumePcieMessage
// exactly as PCIeRootComplex would deliver a real device's completion-queue
// posting: one message, consumed (not re-freed here -- nvmeConsumeIoRequest
// owns the CQE's lifetime, same as the SATA side owns its own CQE).
void CompleteCommand(ProbeFlow& flow, uint16_t command_id)
{
	CompletionQueueEntry* cqe = new CompletionQueueEntry();
	cqe->Command_specific = 0;
	cqe->Reserved = 0;
	cqe->Command_Identifier = command_id;
	cqe->SQ_Head = flow.CurrentSqHead();
	cqe->SQ_ID = 0;
	cqe->SF_P = 0;
	Communication_Components::PCIeMessage* completion_message = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST, 0,
		Communication_Components::PCIe_Message_Type::WRITE_REQ, cqe, sizeof(*cqe),
		/*address*/ 0);
	flow.ConsumePcieMessage(completion_message);
	delete completion_message;   // IOFlowBase::ConsumePcieMessage never frees the message itself
	Drain();
}

struct Rig
{
	Communication_Components::PCIeLink* link;
	Communication_Components::PCIeRootComplex* rc;
	Communication_Components::PCIeSwitch* sw;
	DummyDeviceNode device;
	ProbeFlow* flow;

	Rig(const std::string& name, uint16_t depth, sim_time_type host_request_submission_delay = 0)
	{
		link = new Communication_Components::PCIeLink(name + ".link", nullptr, nullptr, 1, 4, 0);
		rc = new Communication_Components::PCIeRootComplex(
			link, HostInterface_Types::NVME, std::vector<Communication_Components::PCIeNode*>());
		link->SetRootComplex(rc);
		sw = new Communication_Components::PCIeSwitch(
			link, std::vector<Communication_Components::PCIeNode*>{ &device });
		link->SetPcieSwitch(sw);

		flow = new ProbeFlow(name + ".flow", rc, depth, host_request_submission_delay);
		Simulator->AddObject(flow);
		rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ flow });
	}
};

void nvmeQueueCapacityNeverExceedsConfiguredDepth()
{
	const uint16_t depths[] = { 1, 2, 4, 16 };
	for (uint16_t depth : depths) {
		Simulator->Reset();
		Rig rig("cap", depth);
		ProbeFlow& flow = *rig.flow;

		const unsigned int total = (unsigned int)depth + 3;
		unsigned int max_occupancy = 0;
		for (unsigned int i = 0; i < total; ++i) {
			HostIORequest* req = MakeRequest(
				(i % 2 == 0) ? Host_IO_Request_Type::READ : Host_IO_Request_Type::WRITE,
				1000 + i * 16, 8);
			flow.Submit(req);
			Drain();
			const size_t occ = flow.Occupancy();
			if (occ > max_occupancy) max_occupancy = (unsigned int)occ;
			check(occ <= depth, "depth " + std::to_string(depth) + ": after submitting request "
				+ std::to_string(i) + ", physical occupancy (" + std::to_string(occ)
				+ ") does not exceed the configured depth");
		}
		check(max_occupancy == depth, "depth " + std::to_string(depth)
			+ ": the queue actually reaches full configured capacity ("
			+ std::to_string(max_occupancy) + " of " + std::to_string(depth)
			+ "), not stuck below it -- the defect this fix removes made depth 1 report "
			"full with zero ever admitted");
		check(flow.WaitingCount() == total - max_occupancy, "depth " + std::to_string(depth)
			+ ": the remaining " + std::to_string(total - max_occupancy)
			+ " requests sit in the waiting queue rather than being lost or admitted anyway");

		// Drain in reverse identifier order: completion ordering must not break
		// accounting.
		unsigned int completed = 0;
		while (completed < total) {
			std::vector<uint16_t> live;
			for (uint16_t id = 0; id < 65535 && live.size() < flow.Occupancy(); ++id) {
				if (flow.Find(id) != nullptr) live.push_back(id);
			}
			check(live.size() <= depth, "depth " + std::to_string(depth)
				+ ": occupancy during drain never exceeds the configured depth");
			if (live.empty()) break;
			const uint16_t id = live.back();
			CompleteCommand(flow, id);
			++completed;
			check(flow.Occupancy() <= depth, "depth " + std::to_string(depth)
				+ ": occupancy right after a completion still does not exceed the configured depth");
		}
		check(flow.notified_count == total, "depth " + std::to_string(depth)
			+ ": every one of the " + std::to_string(total) + " submitted requests was "
			"eventually notified -- no quiet termination with pending work");
		check(flow.Occupancy() == 0, "depth " + std::to_string(depth)
			+ ": zero outstanding work at normal termination");
	}
}

void nvmeSplitRequestAtDepthOne(Host_IO_Request_Type type)
{
	Simulator->Reset();
	Rig rig("sd1", /*depth*/ 1);
	ProbeFlow& flow = *rig.flow;
	const std::string type_name = (type == Host_IO_Request_Type::WRITE) ? "WRITE" : "READ";

	// 70000 sectors exceeds the 65535-sector command limit: two physical
	// children, (1000, 65535) and (66535, 4465).
	HostIORequest* parent = MakeRequest(type, /*lba*/ 1000, /*sectors*/ 70000);
	flow.Submit(parent);
	Drain();
	check(flow.Occupancy() == 1, "depth-1 split " + type_name
		+ ": only the FIRST child is admitted -- the second waits for capacity");

	std::vector<uint16_t> live;
	for (uint16_t id = 0; id < 65535 && live.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live.push_back(id);
	}
	check(live.size() == 1, "exactly one command is live before the first child settles");
	const uint16_t first_child_id = live[0];

	CompleteCommand(flow, first_child_id);
	check(flow.notified_count == 0, "depth-1 split " + type_name
		+ ": the parent is NOT notified after only the first child settles -- no premature "
		"concurrency-slot release to the generator");
	check(flow.Occupancy() == 1, "depth-1 split " + type_name
		+ ": the freed slot was immediately handed to the second (previously waiting) child");

	std::vector<uint16_t> live2;
	for (uint16_t id = 0; id < 65535 && live2.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live2.push_back(id);
	}
	check(live2.size() == 1, "exactly one command is live before the second child settles");
	CompleteCommand(flow, live2[0]);
	check(flow.notified_count == 1, "depth-1 split " + type_name
		+ ": the parent is notified exactly once, only once the LAST child becomes host-visible");
	check(flow.notified_lba == 1000 && flow.notified_sectors == 70000 && flow.notified_type == type,
		"depth-1 split " + type_name + ": the single notification names the logical parent's "
		"own LBA and sector count");
	check(flow.Occupancy() == 0, "depth-1 split " + type_name
		+ ": zero outstanding work at normal termination");
}

void nvmeMultipleSplitParentsShareLimitedCapacity()
{
	Simulator->Reset();
	Rig rig("msp", /*depth*/ 2);
	ProbeFlow& flow = *rig.flow;

	HostIORequest* parent_a = MakeRequest(Host_IO_Request_Type::WRITE, 1000, 70000);
	flow.Submit(parent_a);
	Drain();
	HostIORequest* parent_b = MakeRequest(Host_IO_Request_Type::WRITE, 500000, 70000);
	flow.Submit(parent_b);
	Drain();

	check(flow.Occupancy() == 2, "both of parent A's children fit in the 2-deep queue -- "
		"parent B's two children wait entirely behind them");

	std::vector<uint16_t> live_a;
	for (uint16_t id = 0; id < 65535 && live_a.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live_a.push_back(id);
	}
	check(live_a.size() == 2, "exactly two commands are live before parent A is settled");
	CompleteCommand(flow, live_a[0]);
	check(flow.notified_count == 0, "parent A is not notified after only its first child settles");
	CompleteCommand(flow, live_a[1]);
	check(flow.notified_count == 1, "parent A is notified once both of its children settle, "
		"even with parent B's children still waiting behind them");

	check(flow.Occupancy() == 2, "parent B's two children were admitted the instant parent A's "
		"children vacated the queue -- parent B makes progress rather than starving");
	std::vector<uint16_t> live_b;
	for (uint16_t id = 0; id < 65535 && live_b.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live_b.push_back(id);
	}
	CompleteCommand(flow, live_b[0]);
	CompleteCommand(flow, live_b[1]);
	check(flow.notified_count == 2, "parent B is notified too, once both of ITS children settle");
	check(flow.notified_lba == 500000 && flow.notified_sectors == 70000,
		"the second notification names parent B, not parent A repeated");
	check(flow.Occupancy() == 0, "zero outstanding work at normal termination");
}

void nvmeMixedSplitAndUnsplitInterleaved()
{
	Simulator->Reset();
	Rig rig("mix", /*depth*/ 2);
	ProbeFlow& flow = *rig.flow;

	HostIORequest* split_parent = MakeRequest(Host_IO_Request_Type::WRITE, 1000, 70000);
	flow.Submit(split_parent);
	Drain();
	check(flow.Occupancy() == 2, "the split WRITE's two children fill the 2-deep queue by themselves");

	HostIORequest* ordinary1 = MakeRequest(Host_IO_Request_Type::READ, 2000, 8);
	flow.Submit(ordinary1);
	Drain();
	HostIORequest* ordinary2 = MakeRequest(Host_IO_Request_Type::READ, 3000, 8);
	flow.Submit(ordinary2);
	Drain();
	check(flow.Occupancy() == 2, "the two ordinary READs wait entirely behind the split WRITE's "
		"children -- the gate counts physical commands, not logical requests");

	std::vector<uint16_t> live;
	for (uint16_t id = 0; id < 65535 && live.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live.push_back(id);
	}
	CompleteCommand(flow, live[0]);
	CompleteCommand(flow, live[1]);
	check(flow.notified_count == 1, "the split WRITE's single logical notification fires once "
		"both of its children settle");

	check(flow.Occupancy() == 2, "both waiting ordinary READs were admitted the instant the "
		"split WRITE's children vacated the queue");
	std::vector<uint16_t> live2;
	for (uint16_t id = 0; id < 65535 && live2.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live2.push_back(id);
	}
	CompleteCommand(flow, live2[0]);
	CompleteCommand(flow, live2[1]);
	check(flow.notified_count == 3, "both ordinary READs are notified too -- three total "
		"notifications for one split WRITE plus two ordinary READs");
	check(flow.Occupancy() == 0, "zero outstanding work at normal termination");
}

void nvmeRingWraparoundManyCycles()
{
	Simulator->Reset();
	Rig rig("wrap", /*depth*/ 4);
	ProbeFlow& flow = *rig.flow;

	const unsigned int total = 50;
	for (unsigned int i = 0; i < 4; ++i) {
		HostIORequest* req = MakeRequest(Host_IO_Request_Type::READ, 1000 + i * 16, 8);
		flow.Submit(req);
		Drain();
	}
	check(flow.Occupancy() == 4, "the 4-deep queue is saturated before cycling");

	unsigned int submitted = 4;
	uint16_t max_tail_seen = 0;
	while (submitted < total || flow.Occupancy() > 0) {
		std::vector<uint16_t> live;
		for (uint16_t id = 0; id < 65535 && live.size() < flow.Occupancy(); ++id) {
			if (flow.Find(id) != nullptr) live.push_back(id);
		}
		if (!live.empty()) {
			CompleteCommand(flow, live.front());
		}
		if (submitted < total) {
			HostIORequest* req = MakeRequest(Host_IO_Request_Type::WRITE, 1000 + submitted * 16, 8);
			flow.Submit(req);
			Drain();
			++submitted;
		}
		if (flow.CurrentSqTail() > max_tail_seen) max_tail_seen = flow.CurrentSqTail();
		check(flow.Occupancy() <= 4, "occupancy never exceeds the configured depth of 4 during "
			"wraparound cycling");
	}
	check(max_tail_seen < 4, "Submission_queue_tail wraps within [0, Submission_queue_size) "
		"throughout -- it never grows unbounded");
	check(flow.notified_count == total, "all " + std::to_string(total)
		+ " requests completed across many ring wraparounds -- no lost, duplicated, or "
		"prematurely completed I/O");
	check(flow.Occupancy() == 0, "zero outstanding work at normal termination");
}

// A nonzero Host_Request_Submission_Delay staggers admission out over
// simulated time (IOFlowBase::submitIoRequestWithDelay registers a
// DELAYED_REQUEST_READY event per request rather than admitting in place) --
// the capacity gate must still hold under that staggering.
void nvmeDepthOneWithNonzeroSubmissionDelay()
{
	Simulator->Reset();
	Rig rig("delay", /*depth*/ 1, /*host_request_submission_delay*/ 500);
	ProbeFlow& flow = *rig.flow;

	for (unsigned int i = 0; i < 3; ++i) {
		HostIORequest* req = MakeRequest(Host_IO_Request_Type::READ, 1000 + i * 16, 8);
		flow.Submit(req);
	}
	Drain();   // one call drains every staggered DELAYED_REQUEST_READY event registered above
	check(flow.Occupancy() == 1, "with a nonzero host request submission delay, depth 1 still "
		"admits exactly one of the three queued requests");

	std::vector<uint16_t> live;
	for (uint16_t id = 0; id < 65535 && live.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live.push_back(id);
	}
	CompleteCommand(flow, live[0]);
	live.clear();
	for (uint16_t id = 0; id < 65535 && live.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live.push_back(id);
	}
	CompleteCommand(flow, live[0]);
	live.clear();
	for (uint16_t id = 0; id < 65535 && live.size() < flow.Occupancy(); ++id) {
		if (flow.Find(id) != nullptr) live.push_back(id);
	}
	CompleteCommand(flow, live[0]);
	check(flow.notified_count == 3, "all three eventually complete under a nonzero submission "
		"delay -- the gate is not defeated by, nor dependent on, zero-delay submission");
	check(flow.Occupancy() == 0, "zero outstanding work at normal termination");
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	nvmeQueueCapacityNeverExceedsConfiguredDepth();
	nvmeSplitRequestAtDepthOne(Host_IO_Request_Type::WRITE);
	nvmeSplitRequestAtDepthOne(Host_IO_Request_Type::READ);
	nvmeMultipleSplitParentsShareLimitedCapacity();
	nvmeMixedSplitAndUnsplitInterleaved();
	nvmeRingWraparoundManyCycles();
	nvmeDepthOneWithNonzeroSubmissionDelay();
	if (failures) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	} else {
		std::cout << "RESULT: PASS" << std::endl;
	}
	return failures ? 1 : 0;
}
