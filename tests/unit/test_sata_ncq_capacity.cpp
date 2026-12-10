// A5.4 Phase 4 NCQ-capacity-verification closure: HostInterfaceSATA's fetch
// concurrency was never bounded by a dedicated Queue_Fetch_Size-equivalent --
// InputStreamManagerSATA::SubmissionQueueTailPointerUpdate fetched
// unconditionally (gated only by CanAcceptMoreUserIO(), cache backpressure, a
// different concern) and HostInterfaceSATA::FetchPendingRequests substituted
// ncq_depth (the NATIVE COMMAND QUEUE's admission capacity) for it.
//
// Measured consequence, end to end against the real binary: with
// IO_Queue_Depth=4 and the frozen reference's Queue_Fetch_Size=1, a mixed
// split/unsplit READ+WRITE Synthetic workload reached 18 commands
// SIMULTANEOUSLY OUTSTANDING at the native queue -- 4.5x the configured
// depth -- while the identical workload over NVMe (whose own
// SubmissionQueueTailPointerUpdate has always gated on Queue_fetch_size)
// never exceeded 3. Both interfaces share the same degenerate behavior at
// IO_Queue_Depth=1 (SATA_SQ_FULL/NVME_SQ_FULL's "sacrifice one slot" circular
// buffer convention taken to its limiting case: zero usable slots, so no
// command is ever admitted) -- that is a separate, genuinely shared,
// architecturally broader defect, reported rather than fixed here.
//
// This test drives InputStreamManagerSATA::SubmissionQueueTailPointerUpdate
// and HostInterfaceSATA::HandleFreeSlotAvailableInCache (the production entry
// points a real doorbell write and a real cache-backpressure release reach,
// respectively) directly, with queue_fetch_size deliberately set BELOW
// ncq_depth, and reads InputStreamSATA::InProgressRequests (a public data
// member) to prove the fetch-concurrency gate is gated by the smaller value,
// not the larger one.

#include <iostream>
#include <string>
#include <vector>

#include "HostInterfaceSATA.h"
#include "PCIeLink.h"
#include "PCIeRootComplex.h"
#include "PCIeSwitch.h"
#include "Host_Interface_Defs.h"
#include "../sim/Engine.h"

using SSD_Components::HostInterfaceSATA;
using SSD_Components::InputStreamManagerSATA;
using SSD_Components::InputStreamSATA;
// SATA_STREAM_ID is a preprocessor macro (defined inside the SSD_Components
// namespace block in HostInterfaceSATA.h, but macros are never namespaced),
// so it is already visible here with no qualification needed.

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER HostInterfaceSATA sata_ncq_fetch_concurrency_capacity";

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

// Answers every device-initiated read (the device's own SQE fetch) with a
// freshly built, valid READ command, so RequestFetchUnitSATA::
// ProcessPcieReadMessage's REQUEST_INFO case never throws. Content beyond a
// valid opcode and a nonzero sector count is irrelevant to this test: it
// drives the FETCH-CONCURRENCY gate, not segmentUserRequest's own geometry.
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
		sqe->Opcode = SATA_READ_OPCODE;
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
	HostInterfaceSATA* sata;

	Rig(uint16_t ncq_depth, uint16_t queue_fetch_size)
	{
		link = new Communication_Components::PCIeLink("ncq.link", nullptr, nullptr, 1, 4, 0);
		rc = new Communication_Components::PCIeRootComplex(
			link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>{ &host_stub });
		link->SetRootComplex(rc);

		sata = new HostInterfaceSATA("ncq.sata", ncq_depth,
			/*max_logical_sector_address*/ 1024 * 1024, /*sectors_per_page*/ 8,
			/*cache*/ nullptr, /*request_processing_delay_ns*/ 0, /*fdpEnabled*/ false,
			queue_fetch_size);

		sw = new Communication_Components::PCIeSwitch(
			link, std::vector<Communication_Components::PCIeNode*>{ sata });
		link->SetPcieSwitch(sw);
		sata->AttachDeviceToPCIe(sw, /*pcieDeviceId*/ 0);
		sata->SetNcqAddress(/*submission_queue_base_address*/ 0x1000, /*completion_queue_base_address*/ 0x2000);
	}

	InputStreamSATA* Stream() const
	{
		return static_cast<InputStreamSATA*>(sata->GetInputStreamManager()->GetInputStream(SATA_STREAM_ID));
	}

	InputStreamManagerSATA* Manager() const
	{
		return static_cast<InputStreamManagerSATA*>(sata->GetInputStreamManager());
	}
};

// P4 NCQ-capacity closure, item 1: a burst of doorbell tail-pointer writes --
// one per arriving command, exactly what ProcessPcieWriteMessage's
// NCQ_SUBMISSION_REGISTER case forwards into this same call on every real
// command submission -- must never push InProgressRequests past
// queue_fetch_size, even though ncq_depth is configured much larger.
void fetchConcurrencyCapsAtQueueFetchSizeNotNcqDepth()
{
	Simulator->Reset();
	const uint16_t kNcqDepth = 8;
	const uint16_t kQueueFetchSize = 2;
	Rig rig(kNcqDepth, kQueueFetchSize);
	InputStreamSATA* stream = rig.Stream();
	InputStreamManagerSATA* mgr = rig.Manager();

	unsigned int max_observed = 0;
	for (uint16_t tail = 1; tail <= kNcqDepth; ++tail) {
		mgr->SubmissionQueueTailPointerUpdate(tail);
		if (stream->InProgressRequests > max_observed) {
			max_observed = stream->InProgressRequests;
		}
		check(stream->InProgressRequests <= kQueueFetchSize,
			"after doorbell tail=" + std::to_string(tail) + ", InProgressRequests ("
			+ std::to_string(stream->InProgressRequests) + ") does not exceed the "
			"configured Queue_Fetch_Size (" + std::to_string(kQueueFetchSize)
			+ "), even though ncq_depth (" + std::to_string(kNcqDepth) + ") is far larger");
	}
	check(max_observed == kQueueFetchSize,
		"the gate still lets fetches happen up to the configured limit (reached "
		+ std::to_string(max_observed) + " of " + std::to_string(kQueueFetchSize)
		+ "), not stuck at zero");
}

// P4 NCQ-capacity closure, item 1: "waiting commands eventually become
// eligible" -- once an in-flight fetch's slot frees (the real path: a
// completion decrements InProgressRequests and calls FetchPendingRequests,
// here stood in for directly since this test targets the gate, not the full
// completion round trip), HandleFreeSlotAvailableInCache admits exactly one
// more waiting command, never more -- proving the catch-up path is ALSO
// gated by queue_fetch_size, not ncq_depth, matching the primary path above.
void catchUpPathRespectsQueueFetchSizeToo()
{
	Simulator->Reset();
	const uint16_t kNcqDepth = 8;
	const uint16_t kQueueFetchSize = 2;
	Rig rig(kNcqDepth, kQueueFetchSize);
	InputStreamSATA* stream = rig.Stream();
	InputStreamManagerSATA* mgr = rig.Manager();

	// Saturate the gate, then advance the tail further so a backlog exists
	// (Submission_head != Submission_tail) beyond what was admitted.
	for (uint16_t tail = 1; tail <= kNcqDepth; ++tail) {
		mgr->SubmissionQueueTailPointerUpdate(tail);
	}
	check(stream->InProgressRequests == kQueueFetchSize,
		"the gate is saturated at queue_fetch_size with a backlog still pending");

	// One in-flight fetch "completes" (stood in for directly, as this test
	// targets FetchPendingRequests's own gate, not the full completion path
	// HandleServicedRequest drives in production).
	stream->InProgressRequests--;
	rig.sata->HandleFreeSlotAvailableInCache(SATA_STREAM_ID);
	check(stream->InProgressRequests == kQueueFetchSize,
		"HandleFreeSlotAvailableInCache admits exactly ONE more backlogged command "
		"once a slot frees, restoring the gate to queue_fetch_size -- not ncq_depth");

	// Calling it again with no further slot freed must NOT admit another.
	rig.sata->HandleFreeSlotAvailableInCache(SATA_STREAM_ID);
	check(stream->InProgressRequests == kQueueFetchSize,
		"and calling the catch-up path again with the gate already full admits nothing more");
}

// Workload Completion Accounting Check.  HostInterfaceSATA::FetchPendingRequests
// used Submission_head != Submission_tail as its "is there still an unfetched
// doorbell-announced command" signal -- the same sacrifice-one-slot
// circular-buffer convention as SATA_SQ_FULL, this time on the emptiness side:
// head and tail are both ring positions wrapped modulo ncq_depth, so at
// ncq_depth 1 they are BOTH ALWAYS 0 (confirmed below), making a genuine
// one-command backlog look identical to an empty queue. A command deferred by
// a saturated fetch-concurrency gate was therefore never retried once a slot
// freed, at depth 1 specifically (reachable at any depth too, given enough
// deferred fetches to wrap the ring exactly once, but guaranteed at depth 1).
// Measured end to end: a depth-1 SATA stress run reported "Simulation
// complete" at exit 0 with most of its window permanently stuck.
//
// This test drives SubmissionQueueTailPointerUpdate with tail=0 on every call
// -- not an incrementing sequence -- because that IS what the real wire
// protocol sends at ncq_depth 1: SATA_UPDATE_SQ_TAIL wraps the host's own tail
// back to 0 after every single admitted command, so every doorbell write at
// this depth looks identical. Submission_backlog (HostInterfaceSATA.h) is the
// explicit, never-wrapped fix.
void catchUpPathWorksAtNcqDepthOne()
{
	Simulator->Reset();
	const uint16_t kNcqDepth = 1;
	const uint16_t kQueueFetchSize = 1;
	Rig rig(kNcqDepth, kQueueFetchSize);
	InputStreamSATA* stream = rig.Stream();
	InputStreamManagerSATA* mgr = rig.Manager();

	mgr->SubmissionQueueTailPointerUpdate(0);   // first command: admitted
	check(stream->InProgressRequests == 1, "depth 1: the first doorbell is admitted immediately");
	check(stream->Submission_head == 0 && stream->Submission_tail == 0,
		"depth 1: head and tail are both always 0 -- the ambiguity this fix resolves");

	mgr->SubmissionQueueTailPointerUpdate(0);   // second command: the fetch-concurrency gate is already saturated
	check(stream->InProgressRequests == 1,
		"depth 1: the second doorbell is deferred, since queue_fetch_size (1) is already saturated");

	// The first command completes, freeing the one fetch slot -- exactly the
	// real path HandleServicedRequest drives via FetchPendingRequests.
	stream->InProgressRequests--;
	rig.sata->HandleFreeSlotAvailableInCache(SATA_STREAM_ID);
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
	fetchConcurrencyCapsAtQueueFetchSizeNotNcqDepth();
	catchUpPathRespectsQueueFetchSizeToo();
	catchUpPathWorksAtNcqDepthOne();
	if (failures) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	} else {
		std::cout << "RESULT: PASS" << std::endl;
	}
	return failures ? 1 : 0;
}
