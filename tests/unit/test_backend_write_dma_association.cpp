// Focused linked test: a backend write-data DMA must be served the buffer of
// the write that owns it.
//
// DeviceManagerBackendQueuePair submits backend NVMe commands on behalf of the
// SplitFTL host FTL.  Several writes can be outstanding on one queue pair at
// once, and each of them is later followed by a separate PCIe read of its write
// data.  The queue pair therefore has to decide, when such a read arrives, which
// of the outstanding writes it belongs to.
//
// That decision is made from the write-data address the queue pair itself put in
// the submission queue entry: every write is given its own address, and the
// address on the incoming read is what selects the owner.  This test asserts the
// two halves of that contract - distinct addresses for concurrently outstanding
// writes, and buffer identity on lookup - and it delivers the data reads in an
// order different from the submission order, so a design that assumed arrival
// order could not pass.
//
// Asserting buffer *identity* rather than merely "a buffer was returned" is what
// makes this test meaningful.  Payload contents are deliberately abstract in
// MQSim: the bytes are never inspected, so a queue pair that hands back the
// wrong request's buffer produces no wrong number anywhere in the simulator
// output.  The only observable consequence is the one this test checks.
//
// Everything runs through the public production interface - SubmitRequest to
// place a command, then the PCIeNode entry point ReadMessagePayload for both the
// submission queue fetch and the write-data read - on a real PCIeLink and
// PCIeRootComplex.  No private state is read or written and no production
// behaviour is restated here.
//
// The test owns the three requests and the transport objects it builds, and
// releases them at the end.  The data buffers themselves are allocated by the
// production path on first touch, which is precisely the allocation this test
// exists to attribute correctly.

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "DeviceManager.h"
#include "PCIeLink.h"
#include "PCIeRootComplex.h"
#include "UserRequest.h"
#include "Host_Interface_Defs.h"
#include "../sim/Engine.h"

using SplitFTLComponents::DeviceManagerBackendQueuePair;
using SSD_Components::UserRequest;
using SSD_Components::UserRequestType;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER DeviceManagerBackendQueuePair::ReadMessagePayload write_data_association";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Three concurrent writes are the smallest number that distinguishes
// "remembers the most recent write" from "remembers every outstanding write":
// with two, delivering the older one first already fails, but the newer one
// would still be served correctly by accident.
const int kWrites = 3;

// Delivery order for the write-data reads.  It is neither the submission order
// nor its reverse, so neither a single most-recent slot nor a stack can satisfy
// it.
const int kDeliveryOrder[kWrites] = { 2, 0, 1 };

const unsigned int kSectorSize = 512;
const uint16_t kQueueSize = 8;
const unsigned int kBackendSsdId = 1;

UserRequest* makeWriteRequest(uint64_t start_lba, unsigned int size_in_byte)
{
	UserRequest* request = new UserRequest();
	request->type = UserRequestType::WRITE;
	request->Start_LBA = start_lba;
	request->sizeInByte = size_in_byte;
	request->sizeInSectors = size_in_byte / kSectorSize;
	return request;
}

} // namespace

int main()
{
	// The queue pair is wired to a real root complex over a real link, because
	// SubmitRequest rings the submission doorbell through it.
	DeviceManagerBackendQueuePair* queue_pair = new DeviceManagerBackendQueuePair(
		kBackendSsdId, kQueueSize,
		/*root_complex*/ nullptr,
		/*device_id_for_routing*/ (uint16_t)kBackendSsdId,
		/*completion_callback*/ nullptr,
		/*completion_context*/ nullptr);

	std::vector<Communication_Components::PCIeNode*> nodes;
	nodes.push_back(queue_pair);
	Communication_Components::PCIeLink* link = new Communication_Components::PCIeLink(
		"backend.write.dma.link", /*root_complex*/ nullptr, /*pcie_switch*/ nullptr);
	Communication_Components::PCIeRootComplex* root_complex =
		new Communication_Components::PCIeRootComplex(link, HostInterface_Types::NVME, nodes,
		                                             /*use_multi_device_routing*/ true);
	link->SetRootComplex(root_complex);
	queue_pair->SetRootComplex(root_complex);

	// Place three writes.  None of them completes, so all three are outstanding
	// together for the whole test.
	std::vector<UserRequest*> requests;
	for (int i = 0; i < kWrites; i++) {
		UserRequest* request = makeWriteRequest((uint64_t)(i + 1) * 4096,
		                                        4096u * (unsigned int)(i + 1));
		check(queue_pair->SubmitRequest(request),
		      "write " + std::to_string(i) + " was accepted by the queue pair");
		requests.push_back(request);
	}

	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// Fetching a submission queue entry is what assigns that command its
	// write-data address, exactly as the backend device does before it reads the
	// data.
	std::vector<uint64_t> addresses;
	for (int i = 0; i < kWrites; i++) {
		uint64_t sqe_address = 0x010000000000ULL /* queue 1's submission queue */
			+ (uint64_t)i * sizeof(SubmissionQueueEntry);
		SubmissionQueueEntry* sqe =
			(SubmissionQueueEntry*)queue_pair->ReadMessagePayload(sqe_address);
		addresses.push_back(sqe->PRP_entry_1);
		delete sqe;
	}
	for (int i = 0; i < kWrites; i++) {
		for (int j = i + 1; j < kWrites; j++) {
			check(addresses[i] != addresses[j],
			      "writes " + std::to_string(i) + " and " + std::to_string(j)
			      + " were given different write-data addresses");
		}
	}

	// Deliver the write-data reads out of submission order.  Each must be served
	// the buffer of its own request and of no other.
	for (int k = 0; k < kWrites; k++) {
		const int i = kDeliveryOrder[k];
		void* buffer = queue_pair->ReadMessagePayload(addresses[i]);
		check(buffer != nullptr,
		      "the read for write " + std::to_string(i) + " returned a buffer");
		check(buffer == requests[i]->data,
		      "the read for write " + std::to_string(i) + " returned write "
		      + std::to_string(i) + "'s own buffer");
		for (int j = 0; j < kWrites; j++) {
			if (j != i) {
				check(buffer != requests[j]->data,
				      "the read for write " + std::to_string(i)
				      + " did not return write " + std::to_string(j) + "'s buffer");
			}
		}
	}

	// A write-data address that no outstanding write owns is rejected rather
	// than silently served with somebody else's buffer.
	bool unknown_rejected = false;
	try {
		queue_pair->ReadMessagePayload(addresses[0] + 0x5000);
	} catch (const std::invalid_argument&) {
		unknown_rejected = true;
	}
	check(unknown_rejected, "an unowned write-data address was rejected");

	// Re-registering an address that is already outstanding is rejected too, so
	// two live writes can never share one address.
	bool duplicate_rejected = false;
	try {
		delete (SubmissionQueueEntry*)queue_pair->ReadMessagePayload(0x010000000000ULL /* queue 1's submission queue */);
	} catch (const std::logic_error&) {
		duplicate_rejected = true;
	}
	check(duplicate_rejected, "a duplicate write-data address was rejected");

	std::cout << "  writes=" << kWrites << " distinct_addresses=" << addresses.size() << std::endl;
	for (int i = 0; i < kWrites; i++) {
		std::cout << "    write " << i << " address " << addresses[i]
		          << " buffer " << requests[i]->data << std::endl;
	}

	for (int i = 0; i < kWrites; i++) {
		delete[] (char*)requests[i]->data;
		requests[i]->data = nullptr;
		delete requests[i];
	}
	delete root_complex;
	delete link;
	delete queue_pair;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
