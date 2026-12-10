// Workload Completion Accounting Check.
//
// THE DEFECT.  HostInterfaceNVMe::FetchPendingRequests used
// Submission_head != Submission_tail as its "is there still an unfetched
// doorbell-announced command" signal. Both are ring positions wrapped modulo
// Submission_queue_size -- the same sacrifice-one-slot circular-buffer
// convention as NVME_SQ_FULL, this time on the emptiness side: at
// Submission_queue_size 1 they are BOTH ALWAYS 0, so a genuine one-command
// backlog (deferred because the fetch-concurrency gate, Queue_fetch_size, was
// momentarily saturated) looked identical to an empty queue. The deferred
// command was therefore never retried once the gate freed up.
//
// Measured end to end: a depth-1 NVMe stress run (a mixed split/unsplit
// Synthetic workload straddling the 65535-sector split boundary) reported
// "Simulation complete" at exit 0 having serviced only 73 of the 93 requests
// it ever generated -- the rest permanently stuck, with the simulator's event
// queue simply running dry once nothing further could ever be fetched.
//
// THE FIX.  Submission_backlog (HostInterfaceNVMe.h) is an explicit,
// never-wrapped count of doorbell-announced-but-unfetched commands:
// incremented once per SubmissionQueueTailPointerUpdate call (every call
// announces exactly one newly-admitted host-side command -- the sole
// producer, IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail's submission
// twin, always advances by exactly one), decremented once per successful
// fetch in both the immediate path and FetchPendingRequests's catch-up path.
//
// This test drives a real HostInterfaceNVMe/InputStreamManagerNVMe over a
// real PCIe rig (the device's own SQE fetch issues a PCIe read that a stub
// host node must answer), calling SubmissionQueueTailPointerUpdate directly
// with tail=0 on every call -- not an incrementing sequence -- because that
// IS what the real wire protocol sends at Submission_queue_size 1: the host's
// own tail-advance wraps back to 0 after every single admitted command, so
// every doorbell write at this depth looks identical.

#include <iostream>
#include <string>
#include <vector>

#include "HostInterfaceNVMe.h"
#include "PCIeLink.h"
#include "PCIeRootComplex.h"
#include "PCIeSwitch.h"
#include "Host_Interface_Defs.h"
#include "CommunicationDefinitions.h"
#include "../sim/Engine.h"

using SSD_Components::HostInterfaceNVMe;
using SSD_Components::InputStreamManagerNVMe;
using SSD_Components::InputStreamNVMe;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER HostInterfaceNVMe nvme_pending_fetch_backlog_ambiguity";

int failures = 0;

// Drains exactly the events currently in the engine's list. The device's own
// SQE fetch is a real, asynchronous PCIe read/response round trip (unlike the
// SATA path, which resolves it synchronously): RequestFetchUnitNVMe tracks
// one outstanding read per host address and refuses a second read to the same
// address before the first is consumed, so each admitted fetch must be
// allowed to complete before the next doorbell can safely reuse the same
// (depth-1) submission-queue slot.
void Drain() { Simulator->StartSimulation(); }

void check(bool condition, const std::string& what)
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Answers every device-initiated read (the device's own SQE fetch) with a
// freshly built, valid READ command -- content beyond a valid opcode and a
// nonzero sector count is irrelevant: this test drives the pending-fetch
// backlog accounting, not segmentUserRequest's own geometry.
class StubHostNode : public Communication_Components::PCIeNode
{
public:
	void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override
	{
		delete message;
	}
	void* ReadMessagePayload(uint64_t) override
	{
		SubmissionQueueEntry* sqe = new SubmissionQueueEntry();
		sqe->Opcode = NVME_READ_OPCODE;
		sqe->Command_Identifier = 0;
		sqe->Command_specific[0] = 0;
		sqe->Command_specific[1] = 0;
		sqe->Command_specific[2] = 8;   // 8 sectors
		return sqe;
	}
};

struct Rig
{
	Communication_Components::PCIeLink* link;
	Communication_Components::PCIeRootComplex* rc;
	Communication_Components::PCIeSwitch* sw;
	StubHostNode host_stub;
	HostInterfaceNVMe* nvme;
	stream_id_type stream_id;

	Rig(uint16_t depth, uint16_t queue_fetch_size)
	{
		link = new Communication_Components::PCIeLink("pfb.link", nullptr, nullptr, 1, 4, 0);
		rc = new Communication_Components::PCIeRootComplex(
			link, HostInterface_Types::NVME, std::vector<Communication_Components::PCIeNode*>{ &host_stub });
		link->SetRootComplex(rc);

		nvme = new HostInterfaceNVMe("pfb.nvme", /*max_logical_sector_address*/ 1024 * 1024,
			/*submission_queue_depth*/ depth, /*completion_queue_depth*/ depth,
			/*no_of_input_streams*/ 1, /*queue_fetch_size*/ queue_fetch_size,
			/*sectors_per_page*/ 8, /*cache*/ nullptr, /*fdpEnabled*/ false);

		sw = new Communication_Components::PCIeSwitch(
			link, std::vector<Communication_Components::PCIeNode*>{ nvme });
		link->SetPcieSwitch(sw);
		nvme->AttachDeviceToPCIe(sw, /*pcieDeviceId*/ 0);
		Simulator->AddObject(nvme);

		// Queue id 1 maps to flow id 0 (QUEUE_ID_TO_FLOW_ID) -- the single stream
		// this rig registers -- so PCIeRootComplex::readFromMemory's NVMe address
		// decode (address >> NVME_COMP_Q_MEMORY_REGION) resolves back to this same
		// stream instead of underflowing to a bogus host-node index.
		stream_id = nvme->CreateNewStream(IOFlowPriorityClass::HIGH, /*start*/ 0, /*end*/ 1024 * 1024,
			NVMeSubmissionQueueMemoryBase(1), NVMeCompletionQueueMemoryBase(1));
	}

	InputStreamNVMe* Stream() const
	{
		return static_cast<InputStreamNVMe*>(nvme->GetInputStreamManager()->GetInputStream(stream_id));
	}

	InputStreamManagerNVMe* Manager() const
	{
		return static_cast<InputStreamManagerNVMe*>(nvme->GetInputStreamManager());
	}
};

// At Submission_queue_size 1, a command deferred because Queue_fetch_size was
// already saturated must still be fetched once the gate frees -- even though
// Submission_head and Submission_tail are both always 0 at this depth, the
// exact condition that made the old head/tail-difference check permanently
// blind to a real one-command backlog.
void pendingFetchSucceedsAtDepthOne()
{
	Simulator->Reset();
	const uint16_t kDepth = 1;
	const uint16_t kQueueFetchSize = 1;
	Rig rig(kDepth, kQueueFetchSize);
	InputStreamNVMe* stream = rig.Stream();
	InputStreamManagerNVMe* mgr = rig.Manager();

	mgr->SubmissionQueueTailPointerUpdate(rig.stream_id, 0);   // first command: admitted
	Drain();   // let the first command's SQE fetch (a real async PCIe round trip) resolve
	check(stream->InProgressRequests == 1, "depth 1: the first doorbell is admitted immediately");
	check(stream->Submission_head == 0 && stream->Submission_tail == 0,
		"depth 1: head and tail are both always 0 -- the ambiguity this fix resolves");

	mgr->SubmissionQueueTailPointerUpdate(rig.stream_id, 0);   // second command: gate already saturated
	check(stream->InProgressRequests == 1,
		"depth 1: the second doorbell is deferred, since Queue_fetch_size (1) is already saturated");

	// The first command completes, freeing the one fetch slot -- exactly the
	// real path HandleServicedRequest drives via FetchPendingRequests.
	stream->InProgressRequests--;
	rig.nvme->HandleFreeSlotAvailableInCache(rig.stream_id);
	check(stream->InProgressRequests == 1,
		"depth 1: the deferred second command IS fetched once the slot frees, even "
		"though Submission_head and Submission_tail are both still 0 -- before this "
		"fix, head==tail looked exactly like 'nothing to fetch' and the command was "
		"permanently stuck");
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	pendingFetchSucceedsAtDepthOne();
	if (failures) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	} else {
		std::cout << "RESULT: PASS" << std::endl;
	}
	return failures ? 1 : 0;
}
