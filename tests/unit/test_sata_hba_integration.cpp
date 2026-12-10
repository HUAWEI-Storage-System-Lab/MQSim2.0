// A5.4 Phase 4: SATA integration and completion correctness.
//
// THE DEFECTS THIS PINS.  Three independent bugs were found and fixed while
// wiring every generator through SATA, each invisible on the NVMe path because
// NVMe never shares this code:
//
//   1. SATAHBA::ConsumePcieMessage deleted the PCIeMessage it was handed, and so
//      did its caller (PCIeRootComplex::ConsumePcieMessage, which deletes
//      unconditionally after the switch returns) -- a double free that
//      corrupted the heap on every SATA completion past the first, surfacing as
//      a segfault several events later rather than at the free itself.
//   2. HostInterfaceSATA's WRITE_DATA fetch used the COPYDATA macro, whose
//      non-integrated branch (`DEST = SRC`) is a pointer ALIAS, not a copy. Once
//      SATA writes got a real per-command host-memory buffer
//      (RegisterSataWriteDataBuffer, below), aliasing onto it meant the
//      device's own UserRequest::data pointed INTO the host's
//      std::vector<char>; the device's later `delete[] data` then freed memory
//      the vector still owned, so the host's own erase on completion
//      double-freed it a second way.
//   3. SATAHBA::ReadNcqEntry never carried the FDP placement identifier through
//      Command_specific[4]/[5] the way IOFlowBase::NVMeReadSqe does, so every
//      FDP-enabled SATA write reached the block manager with no placement
//      identifier at all.
//
// This test drives SATAHBA's and IOFlowBase's PUBLIC surface directly, exactly
// as test_host_request_splitting.cpp drives IOFlowBase's: no PCIe round trip to
// a real device (HostInterfaceSATA) is modelled, because none of the three
// defects above are in the device -- they are all on the host side of the
// SATA/NVMe split, in SATAHBA and in IOFlowBase's SATA-specific paths. A
// minimal PCIeNode stub on the device side exists only to let the HBA's own
// internal doorbell write (WriteToDevice) land somewhere other than a PRINT_ERROR
// about an empty PCIe switch; it is never asked to behave like a real device.

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "SATAHBA.h"
#include "IOFlowBase.h"
#include "PCIeLink.h"
#include "PCIeRootComplex.h"
#include "PCIeSwitch.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowBase;
using Host_Components::HostIORequest;
using Host_Components::Host_IO_Request_Type;
using Host_Components::SATAHBA;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER SATAHBA sata_host_completion_correctness";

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

// Swallows the HBA's own doorbell write (WriteToDevice) so PCIeSwitch finds a
// node at index 0 instead of PRINT_ERROR'ing about an empty switch. Never
// asked to emulate a device fetch -- see the file header for why that is out
// of scope for the defects this test pins.
class DummyDeviceNode : public Communication_Components::PCIeNode
{
public:
	void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override
	{
		delete message;
	}
	void* ReadMessagePayload(uint64_t) override { return nullptr; }
};

// Records what the generator was handed on completion, and delegates to the
// base class exactly as every real sataConsumeIoRequest override does.
class ProbeFlow : public IOFlowBase
{
public:
	// A sentinel far outside IOFlowEventTypes' own small range (0, 1, 2), so
	// RunAt's events can share this flow's ExecuteSimulatorEvent dispatch with
	// the real DELAYED_COMPLETION_READY events this test now needs dispatched
	// (every real generator's own ExecuteSimulatorEvent forwards that one to
	// HandleDelayedCompletion; a bare override that did nothing, as this class
	// had before timing was in scope, never exercised a configured delay at all).
	static const int kRunAtEventType = 9001;

	ProbeFlow(const std::string& name, Communication_Components::PCIeRootComplex* rc, SATAHBA* hba,
		sim_time_type host_completion_check_delay = 0)
		: IOFlowBase(name, /*flow_id*/ 0, /*start_lsa*/ 0, /*end_lsa*/ 1u << 22,
			/*io_queue_id*/ 1, /*sq_size*/ 64, /*cq_size*/ 64,
			IOFlowPriorityClass::HIGH, /*stop_time*/ 0,
			/*initial_occupancy_ratio*/ 0.0, /*total_requests_to_be_generated*/ 0,
			HostInterface_Types::SATA, rc, hba,
			/*enabled_logging*/ false, /*logging_period*/ 0, /*logging_file_path*/ "",
			/*fdpReclaimGroupIdentifier*/ 0, /*fdpPlacementHandle*/ 0,
			/*printPlaceHolder*/ 0, /*consolePrint*/ nullptr,
			Host_Completion_Check_Mode::INTERRUPT, host_completion_check_delay)
	{
		next_progress_step = 1000;
	}

	HostIORequest* GenerateNextRequest() override { return nullptr; }
	void GetStatistics(Utils::WorkloadStatistics&) override {}
	void ValidateSimulationConfig() override {}

	void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override
	{
		if (event->Type == static_cast<int>(Host_Components::IOFlowEventTypes::DELAYED_COMPLETION_READY)) {
			HandleDelayedCompletion(event);   // every real generator's override does this
			return;
		}
		if (event->Type == kRunAtEventType) {
			auto* fn = static_cast<std::function<void()>*>(event->Parameters);
			(*fn)();
			delete fn;
		}
	}

	// Schedules an arbitrary test action through the real engine, so a test can
	// make "the device posts this completion" happen at a SPECIFIC simulated
	// time rather than at whatever Simulator->Time() happens to be when the
	// test calls into the HBA directly.
	void RunAt(sim_time_type t, std::function<void()> fn)
	{
		Simulator->RegisterSimEvent(t, this, new std::function<void()>(std::move(fn)), kRunAtEventType);
	}

	// The REAL entry point every generator calls -- protected in IOFlowBase,
	// public here so the test can drive an oversized request through the exact
	// same submitIoRequest -> splitAndSubmitIoRequest -> submitIoRequestImmediate
	// path a real flow uses, SATA branch included.
	void Submit(HostIORequest* request) { submitIoRequest(request); }

	void sataConsumeIoRequest(HostIORequest* request) override
	{
		notified_count++;
		notified_lba = request->Start_LBA;
		notified_sectors = request->LBA_count;
		notified_type = request->Type;
		notified_time = Simulator->Time();
		IOFlowBase::sataConsumeIoRequest(request);   // deletes request
	}

	// Item 4's fault-injection seam: MQSim's SATA completion carries no device
	// failure status (same as NVMe's CQE phase tag), so this is a TEST DOUBLE
	// driving the aggregator, not an invented device failure mechanism -- the
	// exact pattern test_host_request_splitting.cpp uses for the NVMe overload.
	bool childCompletionFailed(const HostIORequest* request) const override
	{
		return fail_command_valid && request->IO_queue_info == fail_command;
	}
	uint16_t fail_command = 0;
	bool fail_command_valid = false;

	unsigned int notified_count = 0;
	LHA_type notified_lba = 0;
	unsigned int notified_sectors = 0;
	Host_IO_Request_Type notified_type = Host_IO_Request_Type::READ;
	sim_time_type notified_time = 0;
};

HostIORequest* MakeRequest(Host_IO_Request_Type type, LHA_type lba, unsigned int sectors,
	uint16_t source_flow_id, uint16_t rgi, uint16_t ruh)
{
	HostIORequest* r = new HostIORequest();
	r->Arrival_time = 0;
	r->Enqueue_time = 0;
	r->Start_LBA = lba;
	r->LBA_count = sectors;
	r->Type = type;
	r->Source_flow_id = source_flow_id;
	r->Placement_Identifier.Reclaim_Group_Identifier = rgi;
	r->Placement_Identifier.placementHandle = ruh;
	return r;
}

// Drains exactly the events currently in the engine's list -- SATAHBA and
// ProbeFlow's lifecycle hooks are no-ops, so repeated calls across the test's
// several steps are safe and each only processes what was registered since the
// last call.
void Drain() { Simulator->StartSimulation(); }

// Posts the completion for `command_id` through SATAHBA::ConsumePcieMessage
// exactly as PCIeRootComplex would -- one message, one eventual delete -- and
// drains the resulting CONSUME_IO_REQUEST event.
void CompleteCommand(SATAHBA& hba, uint16_t command_id)
{
	CompletionQueueEntry* cqe = new CompletionQueueEntry();
	cqe->Command_specific = 0;
	cqe->Reserved = 0;
	cqe->Command_Identifier = command_id;
	cqe->SQ_Head = hba.GetSataNcqInfo()->Submission_queue_head;
	cqe->SQ_ID = 0;
	cqe->SF_P = 0;
	Communication_Components::PCIeMessage* completion_message = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST, 0,
		Communication_Components::PCIe_Message_Type::WRITE_REQ, cqe, sizeof(*cqe),
		/*address*/ 0);
	hba.ConsumePcieMessage(completion_message);
	Drain();
}

void ncqDepthReflectsConfiguration()
{
	/* Simulator is a process-wide singleton: _ObjectList and _EventList persist
	 * across every scenario in this binary, not just within one. Without this,
	 * Simulator->AddObject(&hba)/(&flow) below registers the ADDRESS of a
	 * stack-local object that this function deletes on return, and that
	 * dangling entry sits in _ObjectList forever -- harmless until a LATER
	 * scenario's stack reuses the same memory, at which point the engine's own
	 * per-object lifecycle calls (SetupTriggers/ValidateSimulationConfig/
	 * StartSimulation, run over every object ever registered, every time
	 * Drain() is called) walk into it and crash. Reset() clears both lists (and
	 * the clock) before each scenario registers anything of its own. */
	Simulator->Reset();
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("depth.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("depth.hba", /*ncq_size*/ 777, /*delay*/ 0, rc, &io_flows);
	check(hba.GetSataNcqInfo()->Submission_queue_size == 777,
		"SATAHBA's NCQ is sized from the constructor argument, not a hardcoded constant");
}

void writeRoundTripAndCompletion()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("w.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("w.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("w.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	// Submit a WRITE and drain the SUBMIT_IO_REQUEST event: the HBA assigns a
	// command identifier, enqueues the request in its own NCQ and NCQ memory
	// image, and fires its doorbell write (swallowed by DummyDeviceNode).
	HostIORequest* req = MakeRequest(Host_IO_Request_Type::WRITE,
		/*lba*/ 424242, /*sectors*/ 8, /*source_flow_id*/ 0, /*rgi*/ 7, /*ruh*/ 3);
	hba.SubmitIoRequest(req);
	Drain();
	check(req->IO_queue_info == 0, "the first command on an empty NCQ is assigned identifier 0");

	// Defect 3: decode the SQE as the device would, straight off the HBA's own
	// NCQ memory image. This is also where RegisterSataWriteDataBuffer (the
	// write-data-buffer fix) is invoked.
	SubmissionQueueEntry* sqe = hba.ReadNcqEntry(hba.GetSataNcqInfo()->Submission_queue_memory_base_address);
	check(sqe->Command_specific[4] == 7 && sqe->Command_specific[5] == 3,
		"the FDP placement identifier is carried through Command_specific[4]/[5], as NVMeReadSqe does");
	const uint64_t write_data_address = sqe->PRP_entry_1;
	delete sqe;

	// Defect 2: the write-data buffer the registration above allocated is
	// reachable through IOFlowBase::ReadMessagePayload, routed via
	// SATAHBA::ReadMessagePayload exactly as a device's write-data fetch would
	// reach it -- and it is a real, independent buffer, not a borrowed pointer
	// into something else.
	void* payload = hba.ReadMessagePayload(write_data_address);
	check(payload != nullptr, "the write-data buffer SATAHBA::ReadNcqEntry registered is fetchable");
	std::memset(payload, 0xAB, 8 * SECTOR_SIZE_IN_BYTE);   // a device would DMA real bytes in here

	// Complete the command: construct the CQE the device would post, and feed
	// it through SATAHBA::ConsumePcieMessage exactly as PCIeRootComplex would
	// (one message, one eventual delete -- this is the double-free site:
	// Defect 1 freed the same PCIeMessage a second time right here).
	CompletionQueueEntry* cqe = new CompletionQueueEntry();
	cqe->Command_specific = 0;
	cqe->Reserved = 0;
	cqe->Command_Identifier = req->IO_queue_info;
	cqe->SQ_Head = hba.GetSataNcqInfo()->Submission_queue_head;
	cqe->SQ_ID = 0;
	cqe->SF_P = 0;
	Communication_Components::PCIeMessage* completion_message = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST, 0,
		Communication_Components::PCIe_Message_Type::WRITE_REQ, cqe, sizeof(*cqe),
		/*address*/ 0);
	hba.ConsumePcieMessage(completion_message);
	Drain();

	check(flow.notified_count == 1, "the flow's sataConsumeIoRequest ran exactly once");
	check(flow.notified_lba == 424242 && flow.notified_sectors == 8
		&& flow.notified_type == Host_IO_Request_Type::WRITE,
		"the flow was notified with the same request it submitted");

	const uint16_t completed_id = req->IO_queue_info;   // req is deleted by now; capture first
	(void)completed_id;
	check(hba.GetSataNcqInfo()->queue.find(0) == hba.GetSataNcqInfo()->queue.end(),
		"the completed command's slot in the native queue is cleared");
}

void readCompletionCarriesNoWriteBuffer()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("r.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("r.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("r.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	HostIORequest* req = MakeRequest(Host_IO_Request_Type::READ,
		/*lba*/ 99, /*sectors*/ 16, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	hba.SubmitIoRequest(req);
	Drain();

	SubmissionQueueEntry* sqe = hba.ReadNcqEntry(hba.GetSataNcqInfo()->Submission_queue_memory_base_address);
	check(sqe->Opcode == NVME_READ_OPCODE, "a READ decodes to the read opcode, not the write one");
	delete sqe;

	CompletionQueueEntry* cqe = new CompletionQueueEntry();
	cqe->Command_specific = 0;
	cqe->Reserved = 0;
	cqe->Command_Identifier = req->IO_queue_info;
	cqe->SQ_Head = hba.GetSataNcqInfo()->Submission_queue_head;
	cqe->SQ_ID = 0;
	cqe->SF_P = 0;
	Communication_Components::PCIeMessage* completion_message = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST, 0,
		Communication_Components::PCIe_Message_Type::WRITE_REQ, cqe, sizeof(*cqe),
		/*address*/ 0);
	hba.ConsumePcieMessage(completion_message);
	Drain();

	check(flow.notified_count == 1 && flow.notified_type == Host_IO_Request_Type::READ
		&& flow.notified_lba == 99 && flow.notified_sectors == 16,
		"a READ completes through the same funnel with its own fields intact");
}

// P4-5: submitIoRequest splits an oversized request identically for SATA and
// NVMe, and SATAHBA calls deliverSataCompletion -- not sataConsumeIoRequest
// directly -- so that a split request's children are aggregated exactly as
// deliverNvmeCompletion aggregates NVMe's: one notification, naming the
// original parent, only once every child has settled.
void splitWriteAggregatesToOneNotification()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("s.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("s.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("s.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	// 80000 sectors exceeds the 65535-sector command limit, so this submits as
	// two physical children: (1000, 65535) and (66535, 14465).
	HostIORequest* parent = MakeRequest(Host_IO_Request_Type::WRITE,
		/*lba*/ 1000, /*sectors*/ 80000, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(parent);
	Drain();
	check(hba.GetSataNcqInfo()->queue.size() == 2,
		"an 80000-sector WRITE submits as two physical commands, not one");

	// Register each child's write-data buffer, exactly as a device decoding both
	// SQEs in turn would.
	SubmissionQueueEntry* sqe0 = hba.ReadNcqEntry(hba.GetSataNcqInfo()->Submission_queue_memory_base_address);
	delete sqe0;
	SubmissionQueueEntry* sqe1 = hba.ReadNcqEntry(
		hba.GetSataNcqInfo()->Submission_queue_memory_base_address + sizeof(SubmissionQueueEntry));
	delete sqe1;

	// Complete the FIRST child: the parent must not be notified yet.
	CompleteCommand(hba, 0);
	check(flow.notified_count == 0,
		"the parent is not notified after only the first of two children settles");

	// Complete the SECOND child: exactly one notification follows, naming the
	// ORIGINAL parent -- not either child's LBA or (65535-sector) size.
	CompleteCommand(hba, 1);
	check(flow.notified_count == 1, "the parent is notified exactly once, after the last child settles");
	check(flow.notified_lba == 1000 && flow.notified_sectors == 80000
		&& flow.notified_type == Host_IO_Request_Type::WRITE,
		"the notification names the logical parent's own LBA and sector count, not a child's");
}

// Schedules the device-side completion of `command_id` to arrive at exactly
// simulated time `at`, through the real engine -- not synchronously at
// whatever Simulator->Time() happens to be, which is what CompleteCommand
// above does. Used to give physical children DIFFERENT, CONTROLLED device
// completion times.
void ScheduleCompletion(ProbeFlow& flow, SATAHBA& hba, uint16_t command_id, sim_time_type at)
{
	flow.RunAt(at, [&hba, command_id]() {
		CompletionQueueEntry* cqe = new CompletionQueueEntry();
		cqe->Command_specific = 0;
		cqe->Reserved = 0;
		cqe->Command_Identifier = command_id;
		cqe->SQ_Head = hba.GetSataNcqInfo()->Submission_queue_head;
		cqe->SQ_ID = 0;
		cqe->SF_P = 0;
		Communication_Components::PCIeMessage* completion_message = new Communication_Components::PCIeMessage(
			Communication_Components::PCIe_Destination_Type::HOST, 0,
			Communication_Components::PCIe_Message_Type::WRITE_REQ, cqe, sizeof(*cqe),
			/*address*/ 0);
		hba.ConsumePcieMessage(completion_message);
	});
}

// P4 closure item 1, zero delay: with Host_Completion_Check_Delay == 0 the
// generator sees the completion at exactly the device's own completion time
// -- no wait is introduced where none is configured.
void zeroCompletionCheckDelayIsImmediate()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("tz.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("tz.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("tz.flow", rc, &hba, /*host_completion_check_delay*/ 0);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	HostIORequest* req = MakeRequest(Host_IO_Request_Type::WRITE,
		/*lba*/ 10, /*sectors*/ 8, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(req);
	Drain();

	// Simulator is a process-wide singleton whose clock only moves forward
	// across this whole test binary, never resets per scenario -- so every
	// timestamp here is relative to whatever it has already reached, not a
	// bare literal, or "Illegal request to register a simulation event before
	// Now!" follows the moment an earlier scenario has pushed it past that
	// literal.
	const sim_time_type base = Simulator->Time() + 100;
	ScheduleCompletion(flow, hba, /*command_id*/ 0, /*at*/ base + 500);
	Drain();

	check(flow.notified_count == 1, "the flow is notified after the device-completion event runs");
	check(flow.notified_time == base + 500,
		"with Host_Completion_Check_Delay == 0, the generator sees completion at exactly the "
		"device's own completion time, not later");
}

// P4 closure item 1, nonzero delay: the generator sees host-visible
// completion -- device-completion time PLUS Host_Completion_Check_Delay --
// not the earlier device-completion time itself.
void nonzeroCompletionCheckDelayIsHostVisibleTime()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("tn.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("tn.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	const sim_time_type kDelay = 3000;
	ProbeFlow flow("tn.flow", rc, &hba, kDelay);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	HostIORequest* req = MakeRequest(Host_IO_Request_Type::READ,
		/*lba*/ 20, /*sectors*/ 8, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(req);
	Drain();

	const sim_time_type base = Simulator->Time() + 100;
	ScheduleCompletion(flow, hba, /*command_id*/ 0, /*at*/ base + 500);
	Drain();

	check(flow.notified_count == 1, "the flow is notified once the delayed completion fires");
	check(flow.notified_time == base + 500 + kDelay,
		"the generator sees completion at device-completion time PLUS "
		"Host_Completion_Check_Delay (3000), the host-VISIBLE time, not the raw "
		"device-completion time");
}

// P4 closure item 1, two-child split READ with out-of-order, independently
// timed device completions: proves (a) each child's Host_Completion_Check_Delay
// applies independently -- not serialized or summed across children -- (b) no
// premature notification before the LAST child becomes host-visible, and (c)
// "last" means last in ARRIVAL order, not command-id or LBA order: the
// LBA-earlier child (id 0) is made to complete device-side SECOND here.
void splitReadDifferentChildCompletionTimes()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("tr.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("tr.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	const sim_time_type kDelay = 1500;
	ProbeFlow flow("tr.flow", rc, &hba, kDelay);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	// 80000 sectors -> child 0 = (1000, 65535), child 1 = (66535, 14465).
	HostIORequest* parent = MakeRequest(Host_IO_Request_Type::READ,
		/*lba*/ 1000, /*sectors*/ 80000, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(parent);
	Drain();

	const sim_time_type base = Simulator->Time() + 100;
	// Child 1 (the LBA-LATER, higher-id child) completes device-side FIRST, at
	// base+1000 -> host-visible at base+1000+1500=base+2500.
	ScheduleCompletion(flow, hba, /*command_id*/ 1, /*at*/ base + 1000);
	// Child 0 (the LBA-EARLIER, lower-id child) completes device-side SECOND,
	// at base+5000 -> host-visible at base+5000+1500=base+6500. Out of
	// id/LBA order on purpose, to prove "last" is about arrival, not identity.
	ScheduleCompletion(flow, hba, /*command_id*/ 0, /*at*/ base + 5000);

	// A checkpoint between child 1's host-visible time (base+2500) and child
	// 0's (base+6500): the parent must not have been notified yet.
	unsigned int mid_count = 999;
	flow.RunAt(base + 3000, [&flow, &mid_count]() { mid_count = flow.notified_count; });

	Drain();

	check(mid_count == 0,
		"after child 1 became host-visible but before child 0 did, "
		"the parent has not been notified: each child's delay ran independently, not serialized");
	check(flow.notified_count == 1, "the parent is notified exactly once, after the LAST child "
		"becomes host-visible");
	check(flow.notified_time == base + 6500,
		"the notification lands at child 0's device-completion (base+5000) plus the SAME "
		"1500ns delay every child gets, not summed across children and not child 1's earlier time");
	check(flow.notified_lba == 1000 && flow.notified_sectors == 80000
		&& flow.notified_type == Host_IO_Request_Type::READ,
		"the notification still names the logical parent, not either child");
}

// P4 closure item 1, the WRITE twin of the above: the write-data-buffer
// fix (release at device-completion time, in ConsumeSataCompletion, not at
// the generator's delayed notification) must hold regardless of which
// child's device completion arrives first.
void splitWriteDifferentChildCompletionTimes()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("tw.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("tw.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	const sim_time_type kDelay = 1500;
	ProbeFlow flow("tw.flow", rc, &hba, kDelay);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	HostIORequest* parent = MakeRequest(Host_IO_Request_Type::WRITE,
		/*lba*/ 2000, /*sectors*/ 80000, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(parent);
	Drain();

	// Register both children's write-data buffers, as a device decoding each
	// SQE in turn would -- this is also what RegisterSataWriteDataBuffer's
	// "Duplicate write-data buffer" check would catch if the release timing
	// fix regressed.
	SubmissionQueueEntry* sqe0 = hba.ReadNcqEntry(hba.GetSataNcqInfo()->Submission_queue_memory_base_address);
	delete sqe0;
	SubmissionQueueEntry* sqe1 = hba.ReadNcqEntry(
		hba.GetSataNcqInfo()->Submission_queue_memory_base_address + sizeof(SubmissionQueueEntry));
	delete sqe1;

	// Child 0 completes device-side FIRST this time (order shouldn't matter),
	// child 1 second.
	const sim_time_type base = Simulator->Time() + 100;
	ScheduleCompletion(flow, hba, /*command_id*/ 0, /*at*/ base + 2000);
	ScheduleCompletion(flow, hba, /*command_id*/ 1, /*at*/ base + 4000);
	Drain();

	check(flow.notified_count == 1, "the split WRITE is notified exactly once, after its last "
		"child settles, with no 'Duplicate write-data buffer' exception along the way");
	check(flow.notified_time == base + 4000 + kDelay,
		"the notification lands at the last child's device-completion time plus the "
		"configured 1500ns delay");
	check(flow.notified_lba == 2000 && flow.notified_sectors == 80000
		&& flow.notified_type == Host_IO_Request_Type::WRITE,
		"the notification names the logical parent's own LBA and sector count");
}

// P4 closure item 4: a failed SATA child must not produce a silent successful
// logical parent completion, and the remaining children must still drain
// (settle their transport state) before the logical failure is finalized --
// exactly test_host_request_splitting.cpp's runFailureChild/failureCases
// pattern, reused here for the SATA funnel. PRINT_ERROR calls std::cin.get()
// then exit(1), so this runs in a forked child with stdin from /dev/null and
// the parent inspects how it died.
int runSataFailureChild()
{
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("tf.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("tf.hba", /*ncq_size*/ 32, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("tf.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	// 150000 sectors -> three children: (1000,65535), (66535,65535), (132070,18930).
	HostIORequest* parent = MakeRequest(Host_IO_Request_Type::WRITE,
		/*lba*/ 1000, /*sectors*/ 150000, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(parent);
	Drain();

	// Fail the MIDDLE child (command id 1 -- NOT the last), so a correct
	// aggregator still delivers child 2's completion and drains its transport
	// state before the logical failure is finalized.
	flow.fail_command = 1;
	flow.fail_command_valid = true;

	for (uint16_t id = 0; id < 3; ++id) {
		CompleteCommand(hba, id);
	}

	// Unreachable: the aggregator must not report a failed logical request as
	// a silent success.
	std::printf("REACHED_SUCCESS notified=%u\n", flow.notified_count);
	return 0;
}

// A5.4 Phase 4 final shared queue-capacity repair.  SATA_SQ_FULL (SATAHBA.h)
// used to infer fullness from Submission_queue_tail+1==Submission_queue_head,
// the classic circular-buffer convention that sacrifices one slot to tell full
// from empty -- so a ring allocated with exactly ncq_size entries could only
// ever hold ncq_size-1 of them, and a configured depth of 1 reported itself
// permanently full with nothing ever admitted. The fix compares
// GetSataNcqInfo()->queue.size() (the true physical occupancy: one entry per
// command currently admitted and not yet completed) directly against
// Submission_queue_size. These scenarios drive SATAHBA's real admission and
// completion handlers -- SubmitIoRequest and ConsumePcieMessage, exactly as
// IOFlowBase::submitIoRequestImmediate and the device's own completion
// postings do -- at the configured depths the brief requires, including depth
// 1 itself, and prove the required properties directly against the live NCQ
// rather than via any temporary instrumentation.
void sataQueueCapacityNeverExceedsConfiguredDepth()
{
	const uint16_t depths[] = { 1, 2, 4, 16 };
	for (uint16_t depth : depths) {
		Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
		Communication_Components::PCIeLink* link =
			new Communication_Components::PCIeLink("cap.link", nullptr, nullptr, 1, 4, 0);
		Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
			link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
		link->SetRootComplex(rc);
		DummyDeviceNode device;
		Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
			link, std::vector<Communication_Components::PCIeNode*>{ &device });
		link->SetPcieSwitch(sw);

		std::vector<Host_Components::IOFlowBase*> io_flows;
		SATAHBA hba("cap.hba", depth, /*delay*/ 0, rc, &io_flows);
		Simulator->AddObject(&hba);
		rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

		ProbeFlow flow("cap.flow", rc, &hba);
		io_flows.push_back(&flow);
		Simulator->AddObject(&flow);

		const unsigned int total = (unsigned int)depth + 3;   // more requests than capacity
		unsigned int max_occupancy = 0;
		for (unsigned int i = 0; i < total; ++i) {
			HostIORequest* req = MakeRequest(
				(i % 2 == 0) ? Host_IO_Request_Type::READ : Host_IO_Request_Type::WRITE,
				/*lba*/ 1000 + i * 16, /*sectors*/ 8, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
			hba.SubmitIoRequest(req);
			Drain();
			const size_t occ = hba.GetSataNcqInfo()->queue.size();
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

		// Drain everything, deliberately in REVERSE identifier order where more than
		// one command is live at once: "completion ordering does not break
		// accounting" means the gate must not assume FIFO settlement.
		unsigned int completed = 0;
		while (completed < total) {
			std::vector<uint16_t> live;
			for (auto& kv : hba.GetSataNcqInfo()->queue) {
				live.push_back(kv.first);
			}
			check(live.size() <= depth, "depth " + std::to_string(depth)
				+ ": occupancy during drain never exceeds the configured depth");
			if (live.empty()) break;   // nothing admitted yet to complete; shouldn't happen here
			std::sort(live.begin(), live.end());
			const uint16_t id = live.back();   // reverse order: highest live identifier first
			CompleteCommand(hba, id);
			++completed;
			const size_t occ_after = hba.GetSataNcqInfo()->queue.size();
			check(occ_after <= depth, "depth " + std::to_string(depth)
				+ ": occupancy right after a completion still does not exceed the configured depth");
		}
		check(flow.notified_count == total, "depth " + std::to_string(depth)
			+ ": every one of the " + std::to_string(total) + " submitted requests was "
			"eventually notified -- no quiet termination with pending work, and the waiting "
			"ones became eligible once capacity freed");
		check(hba.GetSataNcqInfo()->queue.size() == 0, "depth " + std::to_string(depth)
			+ ": zero outstanding work at normal termination");
	}
}

// Item 3's 70000-sector split, at the tightest possible depth: only ONE of
// the two children can ever be admitted at once, so this is the direct proof
// that "no premature concurrency-slot release" and "parent completes only
// after last child becomes host-visible" both hold even when capacity forces
// the children to be admitted one at a time rather than together.
void sataSplitRequestAtDepthOne(Host_IO_Request_Type type)
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("sd1.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("sd1.hba", /*ncq_size*/ 1, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("sd1.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	const std::string type_name = (type == Host_IO_Request_Type::WRITE) ? "WRITE" : "READ";

	// 70000 sectors exceeds the 65535-sector command limit: two physical
	// children, (1000, 65535) and (66535, 4465).
	HostIORequest* parent = MakeRequest(type, /*lba*/ 1000, /*sectors*/ 70000,
		/*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(parent);
	Drain();
	check(hba.GetSataNcqInfo()->queue.size() == 1, "depth-1 split " + type_name
		+ ": only the FIRST child is admitted -- the second waits for capacity, exactly as "
		"an ordinary request would at this depth");

	// The device would decode SQE 0 here; not needed for this test's assertions,
	// since it targets the admission/completion gate, not transfer decoding
	// (item 3 covers decode-site sector counts separately).

	CompleteCommand(hba, 0);
	check(flow.notified_count == 0, "depth-1 split " + type_name
		+ ": the parent is NOT notified after only the first child settles -- no premature "
		"concurrency-slot release to the generator");
	check(hba.GetSataNcqInfo()->queue.size() == 1, "depth-1 split " + type_name
		+ ": the freed slot was immediately handed to the second (previously waiting) "
		"child, not left idle");

	CompleteCommand(hba, 0);   // the identifier is recycled, so this completes the SECOND child
	check(flow.notified_count == 1, "depth-1 split " + type_name
		+ ": the parent is notified exactly once, only once the LAST child becomes "
		"host-visible");
	check(flow.notified_lba == 1000 && flow.notified_sectors == 70000 && flow.notified_type == type,
		"depth-1 split " + type_name + ": the single notification names the logical "
		"parent's own LBA and sector count");
	check(hba.GetSataNcqInfo()->queue.size() == 0, "depth-1 split " + type_name
		+ ": zero outstanding work at normal termination");
}

// Two oversized WRITEs (4 physical children total) sharing a 2-deep queue:
// only one parent's worth of children fits at a time, so this proves multiple
// split parents can make progress rather than one starving the other.
void sataMultipleSplitParentsShareLimitedCapacity()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("msp.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("msp.hba", /*ncq_size*/ 2, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("msp.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	HostIORequest* parent_a = MakeRequest(Host_IO_Request_Type::WRITE, /*lba*/ 1000, /*sectors*/ 70000,
		/*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(parent_a);
	Drain();
	HostIORequest* parent_b = MakeRequest(Host_IO_Request_Type::WRITE, /*lba*/ 500000, /*sectors*/ 70000,
		/*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(parent_b);
	Drain();

	check(hba.GetSataNcqInfo()->queue.size() == 2, "both of parent A's children fit in the "
		"2-deep queue -- parent B's two children wait entirely behind them");

	// Settle parent A fully: both its children, by identifier.
	std::vector<uint16_t> live_ids;
	for (auto& kv : hba.GetSataNcqInfo()->queue) live_ids.push_back(kv.first);
	std::sort(live_ids.begin(), live_ids.end());
	check(live_ids.size() == 2, "exactly two commands are live before parent A is settled");
	CompleteCommand(hba, live_ids[0]);
	check(flow.notified_count == 0, "parent A is not notified after only its first child settles");
	CompleteCommand(hba, live_ids[1]);
	check(flow.notified_count == 1, "parent A is notified once both of its children settle, "
		"even with parent B's children still waiting behind them");

	// Parent B's children must now have been admitted by the drain this freed.
	check(hba.GetSataNcqInfo()->queue.size() == 2, "parent B's two children were admitted the "
		"instant parent A's children vacated the queue -- parent B makes progress rather than "
		"starving");
	std::vector<uint16_t> live_ids_b;
	for (auto& kv : hba.GetSataNcqInfo()->queue) live_ids_b.push_back(kv.first);
	std::sort(live_ids_b.begin(), live_ids_b.end());
	CompleteCommand(hba, live_ids_b[0]);
	CompleteCommand(hba, live_ids_b[1]);
	check(flow.notified_count == 2, "parent B is notified too, once both of ITS children settle");
	check(flow.notified_lba == 500000 && flow.notified_sectors == 70000,
		"the second notification names parent B, not parent A repeated");
	check(hba.GetSataNcqInfo()->queue.size() == 0, "zero outstanding work at normal termination");
}

// A split WRITE interleaved with ordinary READs at the same tight depth: the
// capacity gate must not distinguish a split child from an ordinary command
// when admitting -- both just compete for the same physical slots.
void sataMixedSplitAndUnsplitInterleaved()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("mix.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("mix.hba", /*ncq_size*/ 2, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("mix.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	HostIORequest* split_parent = MakeRequest(Host_IO_Request_Type::WRITE, /*lba*/ 1000,
		/*sectors*/ 70000, /*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	flow.Submit(split_parent);
	Drain();
	check(hba.GetSataNcqInfo()->queue.size() == 2, "the split WRITE's two children fill the "
		"2-deep queue by themselves");

	HostIORequest* ordinary1 = MakeRequest(Host_IO_Request_Type::READ, /*lba*/ 2000, /*sectors*/ 8,
		/*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	hba.SubmitIoRequest(ordinary1);
	Drain();
	HostIORequest* ordinary2 = MakeRequest(Host_IO_Request_Type::READ, /*lba*/ 3000, /*sectors*/ 8,
		/*source_flow_id*/ 0, /*rgi*/ 0, /*ruh*/ 0);
	hba.SubmitIoRequest(ordinary2);
	Drain();
	check(hba.GetSataNcqInfo()->queue.size() == 2, "the two ordinary READs wait entirely behind "
		"the split WRITE's children -- the gate counts physical commands, not logical requests");

	std::vector<uint16_t> live_ids;
	for (auto& kv : hba.GetSataNcqInfo()->queue) live_ids.push_back(kv.first);
	std::sort(live_ids.begin(), live_ids.end());
	CompleteCommand(hba, live_ids[0]);
	CompleteCommand(hba, live_ids[1]);
	check(flow.notified_count == 1, "the split WRITE's single logical notification fires once "
		"both of its children settle");

	check(hba.GetSataNcqInfo()->queue.size() == 2, "both waiting ordinary READs were admitted "
		"the instant the split WRITE's children vacated the queue");
	std::vector<uint16_t> live_ids2;
	for (auto& kv : hba.GetSataNcqInfo()->queue) live_ids2.push_back(kv.first);
	std::sort(live_ids2.begin(), live_ids2.end());
	CompleteCommand(hba, live_ids2[0]);
	CompleteCommand(hba, live_ids2[1]);
	check(flow.notified_count == 3, "both ordinary READs are notified too -- one notification "
		"per logical request, three total for one split WRITE plus two ordinary READs");
	check(hba.GetSataNcqInfo()->queue.size() == 0, "zero outstanding work at normal termination");
}

// 50 logical requests cycled through a 4-deep queue one admission at a time:
// Submission_queue_tail/head wrap past Submission_queue_size many times over,
// and available_command_ids recycles the same handful of identifiers
// repeatedly. Proves wraparound remains correct independent of the capacity
// fix (which touches only the full-check, never the tail/head arithmetic).
void sataRingWraparoundManyCycles()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("wrap.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("wrap.hba", /*ncq_size*/ 4, /*delay*/ 0, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("wrap.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	const unsigned int total = 50;
	// Saturate the queue first.
	for (unsigned int i = 0; i < 4; ++i) {
		HostIORequest* req = MakeRequest(Host_IO_Request_Type::READ, 1000 + i * 16, 8, 0, 0, 0);
		hba.SubmitIoRequest(req);
		Drain();
	}
	check(hba.GetSataNcqInfo()->queue.size() == 4, "the 4-deep queue is saturated before cycling");

	unsigned int submitted = 4;
	unsigned int max_tail_seen = 0;
	while (submitted < total || hba.GetSataNcqInfo()->queue.size() > 0) {
		std::vector<uint16_t> live_ids;
		for (auto& kv : hba.GetSataNcqInfo()->queue) live_ids.push_back(kv.first);
		if (!live_ids.empty()) {
			CompleteCommand(hba, live_ids.front());
		}
		if (submitted < total) {
			HostIORequest* req = MakeRequest(Host_IO_Request_Type::WRITE,
				1000 + submitted * 16, 8, 0, 0, 0);
			hba.SubmitIoRequest(req);
			Drain();
			++submitted;
		}
		if (hba.GetSataNcqInfo()->Submission_queue_tail > max_tail_seen) {
			max_tail_seen = hba.GetSataNcqInfo()->Submission_queue_tail;
		}
		check(hba.GetSataNcqInfo()->queue.size() <= 4,
			"occupancy never exceeds the configured depth of 4 during wraparound cycling");
	}
	check(max_tail_seen < 4, "Submission_queue_tail wraps within [0, Submission_queue_size) "
		"throughout -- it never grows unbounded");
	check(flow.notified_count == total, "all " + std::to_string(total)
		+ " requests completed across many ring wraparounds -- no lost, duplicated, or "
		"prematurely completed I/O");
	check(hba.GetSataNcqInfo()->queue.size() == 0, "zero outstanding work at normal termination");
}

// A nonzero HBA processing delay stretches admission out over simulated time
// (SATAHBA::ExecuteSimulatorEvent's SUBMIT_IO_REQUEST case re-registers itself
// hba_processing_delay apart for each queued submission) -- the capacity gate
// must still hold under that staggering, not just when every admission
// happens at the same instant.
void sataDepthOneWithNonzeroSubmissionDelay()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	Communication_Components::PCIeLink* link =
		new Communication_Components::PCIeLink("delay.link", nullptr, nullptr, 1, 4, 0);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::SATA, std::vector<Communication_Components::PCIeNode*>());
	link->SetRootComplex(rc);
	DummyDeviceNode device;
	Communication_Components::PCIeSwitch* sw = new Communication_Components::PCIeSwitch(
		link, std::vector<Communication_Components::PCIeNode*>{ &device });
	link->SetPcieSwitch(sw);

	std::vector<Host_Components::IOFlowBase*> io_flows;
	SATAHBA hba("delay.hba", /*ncq_size*/ 1, /*delay*/ 500, rc, &io_flows);
	Simulator->AddObject(&hba);
	rc->SetHostNodes(std::vector<Communication_Components::PCIeNode*>{ &hba });

	ProbeFlow flow("delay.flow", rc, &hba);
	io_flows.push_back(&flow);
	Simulator->AddObject(&flow);

	for (unsigned int i = 0; i < 3; ++i) {
		HostIORequest* req = MakeRequest(Host_IO_Request_Type::READ, 1000 + i * 16, 8, 0, 0, 0);
		hba.SubmitIoRequest(req);
	}
	Drain();   // one call drains every staggered SUBMIT_IO_REQUEST event registered above
	check(hba.GetSataNcqInfo()->queue.size() == 1, "with a nonzero per-submission HBA delay, "
		"depth 1 still admits exactly one of the three queued requests");

	CompleteCommand(hba, 0);
	CompleteCommand(hba, 0);
	CompleteCommand(hba, 0);
	check(flow.notified_count == 3, "all three eventually complete under a nonzero submission "
		"delay -- the gate is not defeated by, nor dependent on, zero-delay submission");
	check(hba.GetSataNcqInfo()->queue.size() == 0, "zero outstanding work at normal termination");
}

void sataFailurePropagation()
{
	Simulator->Reset();   // see ncqDepthReflectsConfiguration's comment
	int pipefd[2];
	if (pipe(pipefd) != 0) { check(false, "pipe()"); return; }
	pid_t pid = fork();
	if (pid == 0) {
		::close(pipefd[0]);
		::dup2(pipefd[1], STDOUT_FILENO);
		::dup2(pipefd[1], STDERR_FILENO);
		FILE* devnull = std::freopen("/dev/null", "r", stdin);
		(void)devnull;
		_exit(runSataFailureChild());
	}
	::close(pipefd[1]);
	std::string out;
	char buf[4096];
	ssize_t n;
	while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
	::close(pipefd[0]);
	int status = 0;
	::waitpid(pid, &status, 0);

	const bool exited = WIFEXITED(status) != 0;
	const bool silent_success = out.find("REACHED_SUCCESS") != std::string::npos;
	check(exited && WEXITSTATUS(status) == 1 && !silent_success,
		"a failed SATA child fails the logical WRITE: the run stops with a diagnostic "
		"instead of reporting success");
	check(out.find("physical commands failed") != std::string::npos,
		"the diagnostic names the failed physical command count");
	check(out.find("1 of 3") != std::string::npos || out.find("of 3 physical") != std::string::npos,
		"the diagnostic shows all three children settled -- including the two AFTER the "
		"failed one -- none cancelled");
	check(out.find("PARTIALLY MODIFIED") != std::string::npos,
		"a partially failed multi-child WRITE is reported as partially modified, with no "
		"rollback implied");
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	ncqDepthReflectsConfiguration();
	writeRoundTripAndCompletion();
	readCompletionCarriesNoWriteBuffer();
	splitWriteAggregatesToOneNotification();
	zeroCompletionCheckDelayIsImmediate();
	nonzeroCompletionCheckDelayIsHostVisibleTime();
	splitReadDifferentChildCompletionTimes();
	splitWriteDifferentChildCompletionTimes();
	sataQueueCapacityNeverExceedsConfiguredDepth();
	sataSplitRequestAtDepthOne(Host_IO_Request_Type::WRITE);
	sataSplitRequestAtDepthOne(Host_IO_Request_Type::READ);
	sataMultipleSplitParentsShareLimitedCapacity();
	sataMixedSplitAndUnsplitInterleaved();
	sataRingWraparoundManyCycles();
	sataDepthOneWithNonzeroSubmissionDelay();
	sataFailurePropagation();
	if (failures) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	} else {
		std::cout << "RESULT: PASS" << std::endl;
	}
	return failures ? 1 : 0;
}
