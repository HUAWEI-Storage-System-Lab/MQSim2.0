// Focused linked test: a PCIe read completion must reach the device that asked
// for the read, and that device must pair it with the read that asked for it.
//
// Two independent identities are involved, and this test asserts both because a
// failure of either one silently gives a device somebody else's data.
//
// Routing.  A read request carries the identity of the device that issued it in
// PCIeMessage::SourceDeviceId, and PCIeRootComplex::readFromMemory is what turns
// that into the destination of the completion.  For submission-queue reads it
// always did; for write-data reads - every address at or above DATA_MEMORY_REGION
// - it did not, and left the destination at device 0.  On a shared root complex
// with several backend SSDs that meant every backend write-data completion was
// delivered to device 0 regardless of who requested it.
//
// Correlation.  A host interface has several reads outstanding at once and their
// completions arrive in whatever order the fabric produces.  RequestFetchUnitNVMe
// therefore has to match an arriving completion to the read it answers.  It does
// so by the host address the completion carries, which is the same address the
// unit put on the request.  Matching by taking the front of a FIFO instead is
// correct only if completions come back in issue order, and it degenerates badly
// when they do not: a completion is paired with an unrelated read, and a
// completion arriving at a device that issued no read at all pops an empty list.
//
// The test delivers completions in an order different from the issue order, so a
// FIFO implementation cannot pass it, and it asserts payload identity rather than
// merely that some buffer was filled - payload bytes are the only thing that
// distinguishes a correct pairing from a wrong one.
//
// Everything runs through public production entry points: PCIeRootComplex::
// ConsumePcieMessage for the routing half, and HostInterfaceBase::
// ConsumePcieMessage - the entry point PCIeLink itself calls - for the
// correlation half.  One virtual, SendReadMessageToHost, is overridden in the
// correlation half to record the address the production code chose and to stop
// the request at that point, because that half deliberately has no fabric.

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "HostInterfaceNVMe.h"
#include "HostInterfaceBase.h"
#include "UserRequest.h"
#include "Host_Interface_Defs.h"
#include "PCIeLink.h"
#include "PCIeSwitch.h"
#include "PCIeRootComplex.h"
#include "PCIeMessage.h"
#include "PCIeNode.h"
#include "CommunicationDefinitions.h"
#include "../sim/Engine.h"

using SSD_Components::HostInterfaceNVMe;
using SSD_Components::UserRequest;
using SSD_Components::UserRequestType;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER PCIe read completion identity routing_and_correlation";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// ---------------------------------------------------------------------------
// Routing half
// ---------------------------------------------------------------------------

// Stands in for a backend SSD hanging off the switch.  It only records what it
// was handed, which is exactly what the routing decision is being judged on.
class RecordingDevice : public Communication_Components::PCIeNode
{
public:
	void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override
	{
		ReceivedAddresses.push_back(message->Address);
		delete message;
	}

	void* ReadMessagePayload(uint64_t) override { return nullptr; }

	std::vector<uint64_t> ReceivedAddresses;
};

// Stands in for the host-side memory a read is served from.  Returning a
// distinct buffer per node lets the test tell which node was consulted.
class RecordingMemory : public Communication_Components::PCIeNode
{
public:
	explicit RecordingMemory(int index) : Index(index) {}

	void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override
	{
		delete message;
	}

	void* ReadMessagePayload(uint64_t address) override
	{
		ServedAddresses.push_back(address);
		return &Index;
	}

	int Index;
	std::vector<uint64_t> ServedAddresses;
};

// ---------------------------------------------------------------------------
// Correlation half
// ---------------------------------------------------------------------------

const unsigned int kWriteBytes = 4096;
const int kConcurrentReads = 3;
const int kDeliveryOrder[kConcurrentReads] = { 2, 0, 1 };

class ProbeHostInterface : public HostInterfaceNVMe
{
public:
	ProbeHostInterface()
		: HostInterfaceNVMe("pcie.read.identity.hostinterface",
		                    /*max_logical_sector_address*/ 1024 * 1024,
		                    /*submission_queue_depth*/ 64,
		                    /*completion_queue_depth*/ 64,
		                    /*no_of_input_streams*/ 1,
		                    /*queue_fetch_size*/ 64,
		                    /*sectors_per_page*/ 8,
		                    /*cache*/ nullptr,
		                    /*fdpEnabled*/ false) {}

	// This half of the test has no PCIe fabric, so the read request stops here.
	// Recording the address is also the point: it is the identity the production
	// code chose, and the one the completion must later be matched against.
	void SendReadMessageToHost(uint64_t address, unsigned int) override
	{
		RequestedAddresses.push_back(address);
	}

	SSD_Components::RequestFetchUnitNVMe* FetchUnit()
	{
		return static_cast<SSD_Components::RequestFetchUnitNVMe*>(request_fetch_unit);
	}

	std::vector<uint64_t> RequestedAddresses;
};

UserRequest* makeWriteRequest(uint16_t command_identifier)
{
	UserRequest* request = new UserRequest();
	SubmissionQueueEntry* command = new SubmissionQueueEntry();
	command->Opcode = NVME_WRITE_OPCODE;
	command->Command_Identifier = command_identifier;
	// The same per-command write-data address encoding the host and the backend
	// queue pair both use.
	command->PRP_entry_1 = NVMeWriteDataAddress(0, command_identifier);
	request->ioCommandInfo = command;
	request->streamId = 0;
	request->type = UserRequestType::WRITE;
	request->sizeInByte = kWriteBytes;
	request->sizeInSectors = kWriteBytes / 512;
	return request;
}

void releaseRequest(UserRequest* request)
{
	delete[] (char*)request->data;
	request->data = nullptr;
	delete static_cast<SubmissionQueueEntry*>(request->ioCommandInfo);
	delete request;
}

void deliverReadCompletion(ProbeHostInterface& host, uint64_t address,
                           void* payload, unsigned int payload_size)
{
	Communication_Components::PCIeMessage* message = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::DEVICE,
		0,
		Communication_Components::PCIe_Message_Type::READ_COMP,
		payload,
		payload_size,
		address);
	host.ConsumePcieMessage(message);
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// -----------------------------------------------------------------------
	// Routing: a write-data read issued by device 1 must come back to device 1.
	// -----------------------------------------------------------------------
	RecordingDevice device0;
	RecordingDevice device1;
	std::vector<Communication_Components::PCIeNode*> device_nodes;
	device_nodes.push_back(&device0);
	device_nodes.push_back(&device1);

	RecordingMemory memory0(0);
	RecordingMemory memory1(1);
	std::vector<Communication_Components::PCIeNode*> memory_nodes;
	memory_nodes.push_back(&memory0);
	memory_nodes.push_back(&memory1);

	Communication_Components::PCIeLink link("pcie.read.identity.link", nullptr, nullptr);
	Communication_Components::PCIeSwitch pcie_switch(&link, device_nodes);
	Communication_Components::PCIeRootComplex root_complex(&link, HostInterface_Types::NVME,
	                                                      memory_nodes,
	                                                      /*use_multi_device_routing*/ true);
	link.SetRootComplex(&root_complex);
	link.SetPcieSwitch(&pcie_switch);
	Simulator->AddObject(&link);

	const uint64_t write_data_address_of_device_1 = NVMeWriteDataAddress(1, 3);
	Communication_Components::PCIeMessage* read_request = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST,
		0,
		Communication_Components::PCIe_Message_Type::READ_REQ,
		(void*)(intptr_t)kWriteBytes,
		sizeof(unsigned int),
		write_data_address_of_device_1,
		/*source_device_id*/ 1);
	root_complex.ConsumePcieMessage(read_request);

	// A submission-queue read from the same device, to show the address class
	// that already routed correctly still does.
	Communication_Components::PCIeMessage* sq_read_request = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST,
		0,
		Communication_Components::PCIe_Message_Type::READ_REQ,
		(void*)(intptr_t)sizeof(SubmissionQueueEntry),
		sizeof(unsigned int),
		NVMeSubmissionQueueMemoryBase(1),
		/*source_device_id*/ 1);
	root_complex.ConsumePcieMessage(sq_read_request);

	Simulator->StartSimulation();

	check(device0.ReceivedAddresses.empty(),
	      "device 0 received no completion for a read it did not issue");
	check(device1.ReceivedAddresses.size() == 2,
	      "device 1 received both of the completions for the reads it issued");
	if (device1.ReceivedAddresses.size() == 2) {
		check(device1.ReceivedAddresses[0] == write_data_address_of_device_1,
		      "the write-data completion carried the address device 1 asked for");
		check(device1.ReceivedAddresses[1] == NVMeSubmissionQueueMemoryBase(1),
		      "the submission-queue completion carried the address device 1 asked for");
	}
	check(memory1.ServedAddresses.size() == 2 && memory0.ServedAddresses.empty(),
	      "both reads were served from device 1's host memory, not device 0's");

	Simulator->Reset();

	// -----------------------------------------------------------------------
	// Correlation: out-of-order completions must each reach their own read.
	// -----------------------------------------------------------------------
	ProbeHostInterface host;
	host.CreateNewStream(IOFlowPriorityClass::HIGH, 0, 1024 * 1024,
	                     /*submission_queue_base_address*/ NVMeSubmissionQueueMemoryBase(1),
	                     /*completion_queue_base_address*/ NVMeCompletionQueueMemoryBase(1));

	std::vector<UserRequest*> requests;
	for (int i = 0; i < kConcurrentReads; i++) {
		requests.push_back(makeWriteRequest((uint16_t)(i + 1)));
	}

	for (int i = 0; i < kConcurrentReads; i++) {
		host.FetchUnit()->FetchWriteData(requests[i]);
	}
	check(host.RequestedAddresses.size() == (size_t)kConcurrentReads,
	      "one read was issued per outstanding write");
	check(host.FetchUnit()->PendingPcieReadCount() == (size_t)kConcurrentReads,
	      "all three reads are outstanding at the same time");
	for (int i = 0; i < kConcurrentReads; i++) {
		for (int j = i + 1; j < kConcurrentReads; j++) {
			check(host.RequestedAddresses[i] != host.RequestedAddresses[j],
			      "reads " + std::to_string(i) + " and " + std::to_string(j)
			      + " were issued for different host addresses");
		}
	}

	// A distinct payload per read, so a wrong pairing is visible in the bytes.
	std::vector<std::vector<char> > payloads;
	for (int i = 0; i < kConcurrentReads; i++) {
		payloads.push_back(std::vector<char>(kWriteBytes, (char)('A' + i)));
	}

	for (int k = 0; k < kConcurrentReads; k++) {
		const int i = kDeliveryOrder[k];
		deliverReadCompletion(host, host.RequestedAddresses[i], payloads[i].data(), kWriteBytes);
	}

	check(host.FetchUnit()->PendingPcieReadCount() == 0,
	      "every outstanding read was consumed exactly once");
	for (int i = 0; i < kConcurrentReads; i++) {
		const char expected = (char)('A' + i);
		const char* data = (const char*)requests[i]->data;
		check(data != nullptr,
		      "write " + std::to_string(i) + " received its data");
		check(data != nullptr && data[0] == expected && data[kWriteBytes - 1] == expected,
		      "write " + std::to_string(i) + " received its own payload and not another read's");
	}

	// A completion for an address this device never requested is rejected rather
	// than paired with an unrelated read.
	bool unknown_rejected = false;
	try {
		deliverReadCompletion(host, NVMeWriteDataAddress(0, 999), payloads[0].data(), kWriteBytes);
	} catch (const std::invalid_argument&) {
		unknown_rejected = true;
	}
	check(unknown_rejected, "a completion with no outstanding read was rejected");

	// Issuing a second read for an address that is already outstanding is
	// rejected, so two reads can never share one identity.
	bool duplicate_rejected = false;
	host.FetchUnit()->FetchWriteData(requests[0]);
	try {
		host.FetchUnit()->FetchWriteData(requests[0]);
	} catch (const std::logic_error&) {
		duplicate_rejected = true;
	}
	check(duplicate_rejected, "a second read for an outstanding address was rejected");
	deliverReadCompletion(host, host.RequestedAddresses[0], payloads[0].data(), kWriteBytes);
	check(host.FetchUnit()->PendingPcieReadCount() == 0,
	      "the pending-read table is empty at the end");

	std::cout << "  routed_to_device1=" << device1.ReceivedAddresses.size()
	          << " routed_to_device0=" << device0.ReceivedAddresses.size()
	          << " concurrent_reads=" << kConcurrentReads << std::endl;

	for (int i = 0; i < kConcurrentReads; i++) {
		releaseRequest(requests[i]);
	}

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
