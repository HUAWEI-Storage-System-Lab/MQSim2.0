// A5.6 Phase 6 closure, section 1: physical-command accounting at a
// CONTROLLED OBSERVATION POINT, mid-simulation -- not via the result XML.
//
// WHY THIS CANNOT BE DEMONSTRATED VIA A RESULT DOCUMENT.  MQSimEngine::
// Engine::StartSimulation's only exit conditions are an empty event queue or
// an explicit StopSimulation() call (Engine.cpp); StopSimulation() has ZERO
// callers anywhere in this tree (confirmed by grep across src/ and tests/).
// Every physical command HandleNewArrivedRequest admits has a completion
// event already scheduled before the engine can next decide whether to stop,
// so a successfully-completing run's event queue cannot empty while any
// admitted command remains uncompleted: Physical_Commands_Submitted_* ==
// Physical_Commands_Completed_* is a STRUCTURAL INVARIANT of the result XML,
// not a property this test (or any end-to-end run) can falsify by waiting
// longer. A "pending commands" snapshot is therefore only observable with
// white-box access to the counters BEFORE the engine is asked to resolve the
// outstanding completions -- exactly what this test does, directly on
// InputStreamNVMe/InputStreamSATA, using only the two PUBLIC entry points
// that own these counters: HandleNewArrivedRequest (submission) and
// CompleteRequestToHost (completion).
//
// This also exercises OUT-OF-ORDER completion: three commands are completed
// in reverse admission order, and the completed-side counters are shown to
// still land on the correct final totals regardless of order.

#include <iostream>
#include <string>

#include "HostInterfaceNVMe.h"
#include "HostInterfaceSATA.h"
#include "PCIeLink.h"
#include "PCIeRootComplex.h"
#include "PCIeSwitch.h"
#include "Host_Interface_Defs.h"
#include "CommunicationDefinitions.h"
#include "../sim/Engine.h"

using SSD_Components::HostInterfaceNVMe;
using SSD_Components::InputStreamManagerNVMe;
using SSD_Components::InputStreamNVMe;
using SSD_Components::HostInterfaceSATA;
using SSD_Components::InputStreamManagerSATA;
using SSD_Components::InputStreamSATA;
using SSD_Components::UserRequest;
using SSD_Components::UserRequestType;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER HostInterfaceNVMe/HostInterfaceSATA physical_command_pending_snapshot";

int failures = 0;

void Drain() { Simulator->StartSimulation(); }

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "        " << detail << std::endl;
		}
		++failures;
	}
}

class StubHostNode : public Communication_Components::PCIeNode
{
public:
	void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override
	{
		delete message;
	}
	void* ReadMessagePayload(uint64_t) override
	{
		return nullptr;
	}
};

UserRequest* MakeRequest(stream_id_type stream_id, UserRequestType type, uint16_t cmd_id)
{
	UserRequest* req = new UserRequest();
	req->streamId = stream_id;
	req->type = type;
	req->sizeInSectors = 8;
	req->sizeInByte = 8 * 512;
	req->Start_LBA = 0;
	req->IsLongLivedRequest = true;   // this test owns the lifetime, not CompleteRequestToHost
	SubmissionQueueEntry* sqe = new SubmissionQueueEntry();
	sqe->Command_Identifier = cmd_id;
	req->ioCommandInfo = sqe;
	return req;
}

// ------------------------------------------------------------------- NVMe

struct NvmeRig
{
	Communication_Components::PCIeLink* link;
	Communication_Components::PCIeRootComplex* rc;
	Communication_Components::PCIeSwitch* sw;
	StubHostNode host_stub;
	HostInterfaceNVMe* nvme;
	stream_id_type stream_id;

	NvmeRig()
	{
		link = new Communication_Components::PCIeLink("pcps.nvme.link", nullptr, nullptr, 1, 4, 0);
		rc = new Communication_Components::PCIeRootComplex(
			link, HostInterface_Types::NVME, std::vector<Communication_Components::PCIeNode*>{ &host_stub });
		link->SetRootComplex(rc);

		nvme = new HostInterfaceNVMe("pcps.nvme", /*max_logical_sector_address*/ 1024 * 1024,
			/*submission_queue_depth*/ 64, /*completion_queue_depth*/ 64,
			/*no_of_input_streams*/ 1, /*queue_fetch_size*/ 64,
			/*sectors_per_page*/ 8, /*cache*/ nullptr, /*fdpEnabled*/ false);

		sw = new Communication_Components::PCIeSwitch(
			link, std::vector<Communication_Components::PCIeNode*>{ nvme });
		link->SetPcieSwitch(sw);
		nvme->AttachDeviceToPCIe(sw, /*pcieDeviceId*/ 0);
		Simulator->AddObject(nvme);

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

void nvmePendingSnapshotAndOutOfOrderCompletion()
{
	Simulator->Reset();
	NvmeRig rig;
	InputStreamNVMe* stream = rig.Stream();
	InputStreamManagerNVMe* mgr = rig.Manager();

	UserRequest* r1 = MakeRequest(rig.stream_id, UserRequestType::READ, 1);
	UserRequest* r2 = MakeRequest(rig.stream_id, UserRequestType::READ, 2);
	UserRequest* r3 = MakeRequest(rig.stream_id, UserRequestType::READ, 3);

	mgr->HandleNewArrivedRequest(r1);
	mgr->HandleNewArrivedRequest(r2);
	mgr->HandleNewArrivedRequest(r3);
	Drain();

	// THE CONTROLLED OBSERVATION POINT: three physical read commands have
	// been admitted (the device's own decode of a newly-submitted command,
	// the proven "submission" instrumentation point) and NONE have been
	// completed yet. This is exactly the "pending commands" state the
	// shipped result XML can never show for a successful run.
	check(stream->STAT_number_of_read_requests == 3,
		"NVMe: three physical read commands submitted",
		"got " + std::to_string(stream->STAT_number_of_read_requests));
	check(stream->STAT_number_of_read_requests_completed == 0,
		"NVMe: zero completed yet -- all three genuinely pending at this observation point",
		"got " + std::to_string(stream->STAT_number_of_read_requests_completed));
	check(stream->STAT_bytes_serviced_read == 0,
		"NVMe: zero bytes serviced while pending -- a pending command contributes no bytes",
		"got " + std::to_string(stream->STAT_bytes_serviced_read));

	// Complete them OUT OF ORDER: 3, then 1, then 2. Each counter is
	// incremented synchronously inside informHostRequestCompleted, before the
	// PCIe completion-queue write it then issues -- so these assertions do
	// not need that write delivered, and no Drain() is used here.
	mgr->CompleteRequestToHost(r3);
	check(stream->STAT_number_of_read_requests_completed == 1,
		"NVMe: completing the LAST-submitted command first still advances the completed count by exactly one",
		"got " + std::to_string(stream->STAT_number_of_read_requests_completed));

	mgr->CompleteRequestToHost(r1);
	mgr->CompleteRequestToHost(r2);

	check(stream->STAT_number_of_read_requests_completed == 3,
		"NVMe: out-of-order completion still reaches the correct final total",
		"got " + std::to_string(stream->STAT_number_of_read_requests_completed));
	check(stream->STAT_number_of_read_requests == stream->STAT_number_of_read_requests_completed,
		"NVMe: submitted and completed reconcile exactly once every command has landed -- "
		"the structural invariant the result XML always shows",
		"submitted " + std::to_string(stream->STAT_number_of_read_requests)
		+ " completed " + std::to_string(stream->STAT_number_of_read_requests_completed));
	check(stream->STAT_bytes_serviced_read == 3u * 8u * 512u,
		"NVMe: completed bytes equal exactly three commands' worth, counted once each "
		"regardless of completion order",
		"got " + std::to_string(stream->STAT_bytes_serviced_read));

	for (UserRequest* r : { r1, r2, r3 }) {
		delete static_cast<SubmissionQueueEntry*>(r->ioCommandInfo);
		delete r;
	}
}

// Mixed split/unsplit is already covered end-to-end by
// test_p6_statistics_provenance.py (a 70000-sector request = 1 logical
// request, 2 physical commands, byte-exact reconciliation) and by the
// unsplit case in the same file. This test's job is specifically the
// white-box pending/out-of-order case the result-XML route cannot reach.

// ------------------------------------------------------------------- SATA

struct SataRig
{
	Communication_Components::PCIeLink* link;
	Communication_Components::PCIeRootComplex* rc;
	Communication_Components::PCIeSwitch* sw;
	StubHostNode host_stub;
	HostInterfaceSATA* sata;

	SataRig()
	{
		link = new Communication_Components::PCIeLink("pcps.sata.link", nullptr, nullptr, 1, 4, 0);
		rc = new Communication_Components::PCIeRootComplex(
			link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>{ &host_stub });
		link->SetRootComplex(rc);

		sata = new HostInterfaceSATA("pcps.sata", /*ncq_depth*/ 64,
			/*max_logical_sector_address*/ 1024 * 1024, /*sectors_per_page*/ 8,
			/*cache*/ nullptr, /*request_processing_delay_ns*/ 0, /*fdpEnabled*/ false,
			/*queue_fetch_size*/ 64);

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

void sataPendingSnapshotAndOutOfOrderCompletion()
{
	Simulator->Reset();
	SataRig rig;
	InputStreamSATA* stream = rig.Stream();
	InputStreamManagerSATA* mgr = rig.Manager();

	UserRequest* r1 = MakeRequest(SATA_STREAM_ID, UserRequestType::WRITE, 1);
	UserRequest* r2 = MakeRequest(SATA_STREAM_ID, UserRequestType::WRITE, 2);

	mgr->HandleNewArrivedRequest(r1);
	mgr->HandleNewArrivedRequest(r2);
	Drain();

	check(stream->STAT_number_of_write_requests == 2,
		"SATA: two physical write commands submitted",
		"got " + std::to_string(stream->STAT_number_of_write_requests));
	check(stream->STAT_number_of_write_requests_completed == 0,
		"SATA: zero completed yet -- both genuinely pending at this observation point",
		"got " + std::to_string(stream->STAT_number_of_write_requests_completed));

	// Out of order: complete the SECOND-submitted command first. SATA's own
	// public completion entry point is HandleServicedRequest (the SATA twin
	// of NVMe's CompleteRequestToHost): it removes the request from the
	// in-flight set and, with the completion queue nowhere near full at this
	// depth, reaches informHostRequestCompleted in the same call.
	mgr->HandleServicedRequest(r2);
	check(stream->STAT_number_of_write_requests_completed == 1,
		"SATA: completing the later-submitted command first still advances the count by one",
		"got " + std::to_string(stream->STAT_number_of_write_requests_completed));
	mgr->HandleServicedRequest(r1);
	check(stream->STAT_number_of_write_requests_completed == 2,
		"SATA: out-of-order completion reaches the correct final total",
		"got " + std::to_string(stream->STAT_number_of_write_requests_completed));
	check(stream->STAT_bytes_serviced_write == 2u * 8u * 512u,
		"SATA: completed bytes equal exactly two commands' worth",
		"got " + std::to_string(stream->STAT_bytes_serviced_write));

	for (UserRequest* r : { r1, r2 }) {
		delete static_cast<SubmissionQueueEntry*>(r->ioCommandInfo);
		delete r;
	}
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	nvmePendingSnapshotAndOutOfOrderCompletion();
	sataPendingSnapshotAndOutOfOrderCompletion();
	if (failures) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	} else {
		std::cout << "RESULT: PASS" << std::endl;
	}
	return failures ? 1 : 0;
}
