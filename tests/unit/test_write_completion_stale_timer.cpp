// Focused linked test: a superseded write-completion timer must be rejected.
//
// HostInterfaceNVMe holds write completions back and releases them either when a
// threshold is reached or when a coalescing timer expires.  Both paths call
// FlushWriteCompletions, which disarms the timer and bumps a generation counter,
// so any timer event still sitting in the simulator queue for the batch that was
// just flushed is now stale.  When such an event is finally delivered,
// ExecuteSimulatorEvent must drop it rather than flush whatever has accumulated
// since.
//
// The scenario below deliberately makes that decision load-bearing.  Two writes
// are enqueued at time 0; the second reaches the threshold, so both complete
// immediately and the timer armed by the first is superseded.  A third write is
// enqueued shortly afterwards and arms a *newer* timer.  When the superseded
// timer fires, a newer timer is therefore still armed with a live generation, so
// the armed flag alone cannot reject it - only the generation comparison can.
// The intermediate observation between the two deadlines is what proves this: it
// checks that the third write is still pending after the old deadline passed,
// and the final observation checks it was released by its own deadline rather
// than by the stale one.  A test that delivered the stale timer while nothing
// was armed, or with no newer pending request, would pass for the wrong reason.
//
// Everything runs through public production interfaces and the real MQSimEngine
// event queue: the timer events are registered by production EnqueueWriteCompletion
// and dispatched by production ExecuteSimulatorEvent.  No private state is read or
// written, no timer context is fabricated, and the coalescing algorithm is not
// restated here.
//
// Two existing production virtuals are overridden, each for its real purpose.
// SendWriteMessageToHost absorbs the completion-queue DMA because this test has
// no PCIe switch, and frees the CompletionQueueEntry it is handed.
// ShouldDeleteUserRequestAfterCompletion returns false so the test retains
// ownership of the requests and can inspect their identity and completion time -
// the same ownership transfer production performs for long-lived SplitFTL
// requests.  It runs only after the completion entry has been delivered, so it is
// a faithful observation point.
//
// This test is CURRENT-ONLY, not a historical differential: commit 09c80b2 has no
// write-completion coalescing API at all, so the test cannot be compiled against
// that baseline, and a baseline build failure is not evidence of a behavioural
// difference.  It is therefore listed in LINKED_CURRENT_ONLY and excluded from the
// differential target.

#include <iostream>
#include <string>
#include <vector>

#include "HostInterfaceNVMe.h"
#include "HostInterfaceBase.h"
#include "UserRequest.h"
#include "Host_Interface_Defs.h"
#include "../sim/Engine.h"
#include "../sim/SimObject.h"
#include "../sim/SimEvent.h"

using SSD_Components::HostInterfaceNVMe;
using SSD_Components::UserRequest;
using SSD_Components::UserRequestType;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER HostInterfaceNVMe::ExecuteSimulatorEvent stale_write_completion_timer";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// The coalescing delay, and the gap after which the newer timer is armed.  Every
// scheduled step below sits at its own simulated time, so nothing depends on the
// order in which events registered for the same instant are dispatched.
const sim_time_type kDelay = 100000;
const sim_time_type kGap = 10000;
const stream_id_type kStream = 0;

struct Completion
{
	UserRequest* Request;
	sim_time_type When;
};

class ObservingHostInterface : public HostInterfaceNVMe
{
public:
	ObservingHostInterface()
		: HostInterfaceNVMe("stale.timer.hostinterface",
		                    /*max_logical_sector_address*/ 1024 * 1024,
		                    /*submission_queue_depth*/ 1024,
		                    /*completion_queue_depth*/ 1024,
		                    /*no_of_input_streams*/ 1,
		                    /*queue_fetch_size*/ 64,
		                    /*sectors_per_page*/ 8,
		                    /*cache*/ nullptr,
		                    /*fdpEnabled*/ false,
		                    /*request_processing_delay_ns*/ 0,
		                    /*write_completion_coalescing_delay_ns*/ kDelay,
		                    /*write_completion_coalescing_threshold*/ 2,
		                    /*write_completion_coalescing_min_in_flight*/ 2) {}

	// No PCIe switch exists here, so the completion-queue DMA stops at this
	// point.  RequestFetchUnitNVMe allocates the entry and hands it over, so it
	// is released here.
	void SendWriteMessageToHost(uint64_t, void* message, unsigned int) override
	{
		++CompletionEntriesSent;
		delete static_cast<CompletionQueueEntry*>(message);
	}

	// Reached only after the completion entry was delivered.  Returning false
	// keeps this test the owner of the request, exactly as production does for a
	// long-lived request, and lets the test record which request completed when.
	bool ShouldDeleteUserRequestAfterCompletion(UserRequest* request) override
	{
		Completions.push_back(Completion{request, Simulator->Time()});
		return false;
	}

	std::vector<Completion> Completions;
	int CompletionEntriesSent = 0;
};

UserRequest* makeWriteRequest(uint16_t command_identifier)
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
	return request;
}

enum class Step : int {
	EnqueueFirstPair = 1,
	EnqueueThird = 2,
	AnnounceStaleTimer = 3,
	ObserveBetweenDeadlines = 4,
	ObserveAfterNewerDeadline = 5,
};

// Drives the scenario at the simulated times the scenario requires.  It performs
// no coalescing work of its own; it only calls the production entry points that
// InputStreamManagerNVMe::HandleServicedRequest calls, in the same order.
class ScenarioDriver : public MQSimEngine::SimObject
{
public:
	explicit ScenarioDriver(ObservingHostInterface* host)
		: SimObject("stale.timer.driver"), host_(host) {}

	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}

	void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override
	{
		switch (static_cast<Step>(event->Type)) {
		case Step::EnqueueFirstPair:
			check(host_->ShouldCoalesceWriteCompletion(kStream, 8),
			      "time 0: the gate permits the first write");
			host_->EnqueueWriteCompletion(kStream, First);
			check(host_->Completions.empty(),
			      "time 0: the first write is pending and the original timer is armed");
			check(host_->ShouldCoalesceWriteCompletion(kStream, 8),
			      "time 0: the gate permits the second write");
			host_->EnqueueWriteCompletion(kStream, Second);
			check(host_->Completions.size() == 2,
			      "time 0: reaching the threshold flushed both writes");
			break;

		case Step::EnqueueThird:
			check(host_->ShouldCoalesceWriteCompletion(kStream, 8),
			      "time 10000: the gate permits the third write");
			host_->EnqueueWriteCompletion(kStream, Third);
			check(host_->Completions.size() == 2,
			      "time 10000: the third write is pending and a newer timer is armed");
			break;

		case Step::AnnounceStaleTimer:
			std::cout << kTriggerLine << std::endl;
			std::cout.flush();
			break;

		case Step::ObserveBetweenDeadlines:
			// The superseded timer has just been delivered while the newer timer
			// is still armed.  Only the generation comparison can reject it.
			check(host_->Completions.size() == 2,
			      "after the superseded deadline: still exactly two completions");
			check(countOf(First) == 1 && completionTimeOf(First) == 0,
			      "after the superseded deadline: the first write completed once, at time 0");
			check(countOf(Second) == 1 && completionTimeOf(Second) == 0,
			      "after the superseded deadline: the second write completed once, at time 0");
			check(countOf(Third) == 0,
			      "after the superseded deadline: the third write has not been completed");
			break;

		case Step::ObserveAfterNewerDeadline:
			check(host_->Completions.size() == 3,
			      "after the newer deadline: exactly three completions in total");
			check(countOf(First) == 1, "the first write completed exactly once");
			check(countOf(Second) == 1, "the second write completed exactly once");
			check(countOf(Third) == 1, "the third write completed exactly once");
			check(completionTimeOf(Third) == kGap + kDelay,
			      "the third write was released by its own newer deadline, not the superseded one");
			check(host_->CompletionEntriesSent == 3,
			      "exactly three completion queue entries were sent");
			break;
		}
	}

	UserRequest* First = nullptr;
	UserRequest* Second = nullptr;
	UserRequest* Third = nullptr;

private:
	int countOf(UserRequest* request) const
	{
		int seen = 0;
		for (const Completion& completion : host_->Completions) {
			if (completion.Request == request) {
				++seen;
			}
		}
		return seen;
	}

	long long completionTimeOf(UserRequest* request) const
	{
		for (const Completion& completion : host_->Completions) {
			if (completion.Request == request) {
				return static_cast<long long>(completion.When);
			}
		}
		return -1;
	}

	ObservingHostInterface* host_;
};

void releaseRequest(UserRequest* request)
{
	delete static_cast<SubmissionQueueEntry*>(request->ioCommandInfo);
	delete request;
}

} // namespace

int main()
{
	ObservingHostInterface host;
	ScenarioDriver driver(&host);
	driver.First = makeWriteRequest(1);
	driver.Second = makeWriteRequest(2);
	driver.Third = makeWriteRequest(3);

	host.CreateNewStream(IOFlowPriorityClass::HIGH, 0, 1024 * 1024,
	                     /*submission_queue_base_address*/ 0x10000,
	                     /*completion_queue_base_address*/ 0x20000);

	Simulator->AddObject(&host);
	Simulator->AddObject(&driver);

	Simulator->RegisterSimEvent(0, &driver, nullptr,
	                            static_cast<int>(Step::EnqueueFirstPair));
	Simulator->RegisterSimEvent(kGap, &driver, nullptr,
	                            static_cast<int>(Step::EnqueueThird));
	Simulator->RegisterSimEvent(kDelay - 1, &driver, nullptr,
	                            static_cast<int>(Step::AnnounceStaleTimer));
	Simulator->RegisterSimEvent(kDelay + 1000, &driver, nullptr,
	                            static_cast<int>(Step::ObserveBetweenDeadlines));
	Simulator->RegisterSimEvent(kGap + kDelay + 1000, &driver, nullptr,
	                            static_cast<int>(Step::ObserveAfterNewerDeadline));

	Simulator->StartSimulation();

	std::cout << "  completions=" << host.Completions.size()
	          << " completion_entries_sent=" << host.CompletionEntriesSent << std::endl;
	for (const Completion& completion : host.Completions) {
		const SubmissionQueueEntry* command =
			static_cast<SubmissionQueueEntry*>(completion.Request->ioCommandInfo);
		std::cout << "    write " << command->Command_Identifier
		          << " completed at " << completion.When << std::endl;
	}

	releaseRequest(driver.First);
	releaseRequest(driver.Second);
	releaseRequest(driver.Third);

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
