// Focused linked test: a completion must name the submission queue it was
// issued to, on the interface that emits it.
//
// SQ_ID is how a completion tells the receiving root complex which of its host
// nodes to hand the entry to: the complex maps SQ_ID back to a flow and indexes
// its node vector with it.  The only value that can mean anything there is a
// queue local to the interface emitting the completion, which is the stream the
// request arrived on.
//
// The SplitFTL paths used to overwrite it with UserRequest::backendTargetSsdId -
// the index of the backend SSD the DPU had routed the request to.  That number
// has no meaning in the host's root complex, which has one node per host flow;
// a DPU serving a single host flow has exactly one node there, so any request
// that had been routed to backend device 1 or beyond produced an SQ_ID that
// indexed past the end of the vector.  Backend device identity is already
// carried separately, by PCIeMessage::SourceDeviceId, which is what the root
// complex uses to route among backend queue pairs, so nothing needed SQ_ID to
// carry it.
//
// This test builds exactly that situation - a request whose stream is 0 but
// whose backend target is a higher-numbered device - and asserts both halves:
// the emitted SQ_ID names stream 0, and a root complex with a single host node
// rejects an out-of-range identity instead of reading past its vector.
//
// Everything runs through production entry points: RequestFetchUnitNVMe::
// SendCompletionQueueElement builds and sends the entry, and PCIeRootComplex::
// ConsumePcieMessage routes it.  The one override, SendWriteMessageToHost,
// intercepts the completion where a PCIe switch would otherwise carry it, which
// is also what lets the test read the SQ_ID the production code chose.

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
	"MQSIM-UNIT-TRIGGER host completion queue identity sq_id_names_local_queue";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// The stream the request arrives on, and a deliberately different backend
// device index.  The two must not be confused, and only a value greater than
// zero makes the confusion observable.
const stream_id_type kStream = 0;
const uint32_t kBackendTargetSsdId = 3;

class ProbeHostInterface : public HostInterfaceNVMe
{
public:
	explicit ProbeHostInterface(bool split_ftl_backend, bool star_routing)
		: HostInterfaceNVMe("completion.identity.hostinterface",
		                    /*max_logical_sector_address*/ 1024 * 1024,
		                    /*submission_queue_depth*/ 64,
		                    /*completion_queue_depth*/ 64,
		                    /*no_of_input_streams*/ 1,
		                    /*queue_fetch_size*/ 64,
		                    /*sectors_per_page*/ 8,
		                    /*cache*/ nullptr,
		                    /*fdpEnabled*/ false)
	{
		SetSplitFtlBackend(split_ftl_backend);
		SetSplitFtlStarCompletionRouting(star_routing);
	}

	// The completion stops here instead of crossing a PCIe switch this test does
	// not build; the entry it is handed is what the production code produced.
	void SendWriteMessageToHost(uint64_t, void* message, unsigned int) override
	{
		CompletionQueueEntry* cqe = static_cast<CompletionQueueEntry*>(message);
		SentSqIds.push_back(cqe->SQ_ID);
		SentCommandIds.push_back(cqe->Command_Identifier);
		delete cqe;
	}

	SSD_Components::RequestFetchUnitNVMe* FetchUnit()
	{
		return static_cast<SSD_Components::RequestFetchUnitNVMe*>(request_fetch_unit);
	}

	std::vector<uint16_t> SentSqIds;
	std::vector<uint16_t> SentCommandIds;
};

// A host node that records nothing but its own existence; the point of the
// second half is whether the root complex reaches for a node that is not there.
class HostFlowStub : public Communication_Components::PCIeNode
{
public:
	// The message belongs to the root complex, which releases it after the node
	// has consumed it, exactly as the real host-side flows leave it alone.
	void ConsumePcieMessage(Communication_Components::PCIeMessage*) override
	{
		++Received;
	}

	void* ReadMessagePayload(uint64_t) override { return nullptr; }

	int Received = 0;
};

UserRequest* makeLongLivedWrite(uint16_t command_identifier)
{
	UserRequest* request = new UserRequest();
	SubmissionQueueEntry* command = new SubmissionQueueEntry();
	command->Opcode = NVME_WRITE_OPCODE;
	command->Command_Identifier = command_identifier;
	request->ioCommandInfo = command;
	request->streamId = kStream;
	request->type = UserRequestType::WRITE;
	request->sizeInByte = 4096;
	request->sizeInSectors = 8;
	// The DPU routed this request to a backend device other than the first, and
	// retains ownership of it, which is what used to redirect SQ_ID.
	request->backendTargetSsdId = kBackendTargetSsdId;
	request->IsLongLivedRequest = true;
	return request;
}

void releaseRequest(UserRequest* request)
{
	delete static_cast<SubmissionQueueEntry*>(request->ioCommandInfo);
	delete request;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// -----------------------------------------------------------------------
	// The emitted completion names the local submission queue.
	// -----------------------------------------------------------------------
	// Both SplitFTL paths that used to redirect SQ_ID are exercised: a DPU-side
	// interface holding a long-lived request, and a backend interface under
	// shared-root completion routing.
	const bool kSplitFtlBackend[2] = { false, true };
	const bool kStarRouting[2] = { false, true };
	for (int variant = 0; variant < 2; variant++) {
		ProbeHostInterface host(kSplitFtlBackend[variant], kStarRouting[variant]);
		host.CreateNewStream(IOFlowPriorityClass::HIGH, 0, 1024 * 1024,
		                     0x010000000000ULL /* queue 1's submission queue */, 0x01F000000000ULL /* queue 1's completion queue */);

		UserRequest* request = makeLongLivedWrite(7);
		host.FetchUnit()->SendCompletionQueueElement(request, /*sq_head_value*/ 0);

		const std::string label = variant == 0 ? "long-lived request" : "shared-root backend";
		check(host.SentSqIds.size() == 1, label + ": exactly one completion was sent");
		if (host.SentSqIds.size() == 1) {
			check(host.SentSqIds[0] == FLOW_ID_TO_Q_ID(kStream),
			      label + ": SQ_ID names the stream the request arrived on");
			check(host.SentSqIds[0] != FLOW_ID_TO_Q_ID((stream_id_type)kBackendTargetSsdId),
			      label + ": SQ_ID is not the backend device index");
			check(host.SentCommandIds[0] == 7,
			      label + ": the completion carries the command identifier");
		}
		releaseRequest(request);
	}

	// -----------------------------------------------------------------------
	// A root complex with one host node rejects an out-of-range identity.
	// -----------------------------------------------------------------------
	HostFlowStub only_flow;
	std::vector<Communication_Components::PCIeNode*> host_nodes;
	host_nodes.push_back(&only_flow);

	Communication_Components::PCIeLink link("completion.identity.link", nullptr, nullptr);
	Communication_Components::PCIeRootComplex root_complex(&link, HostInterface_Types::NVME,
	                                                      host_nodes,
	                                                      /*use_multi_device_routing*/ false);
	link.SetRootComplex(&root_complex);

	// First the identity this fix produces: stream 0, which resolves.
	CompletionQueueEntry* good = new CompletionQueueEntry();
	good->SQ_ID = FLOW_ID_TO_Q_ID(kStream);
	root_complex.ConsumePcieMessage(new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST, 0,
		Communication_Components::PCIe_Message_Type::WRITE_REQ,
		good, sizeof(CompletionQueueEntry), 0x01F000000000ULL /* queue 1's completion queue */));
	check(only_flow.Received == 1, "a completion naming stream 0 reached the only host flow");
	delete good;

	// Then the identity the old behaviour produced: a backend device index,
	// which names a node this complex does not have.
	CompletionQueueEntry* bad = new CompletionQueueEntry();
	bad->SQ_ID = FLOW_ID_TO_Q_ID((stream_id_type)kBackendTargetSsdId);
	bool rejected = false;
	try {
		root_complex.ConsumePcieMessage(new Communication_Components::PCIeMessage(
			Communication_Components::PCIe_Destination_Type::HOST, 0,
			Communication_Components::PCIe_Message_Type::WRITE_REQ,
			bad, sizeof(CompletionQueueEntry), 0x01F000000000ULL /* queue 1's completion queue */));
	} catch (const std::out_of_range&) {
		rejected = true;
	}
	check(rejected, "a completion naming a queue this complex does not have was rejected");
	check(only_flow.Received == 1, "the rejected completion was not delivered to the only host flow");
	delete bad;

	std::cout << "  stream=" << (unsigned)kStream
	          << " backend_target_ssd=" << kBackendTargetSsdId
	          << " delivered=" << only_flow.Received << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
