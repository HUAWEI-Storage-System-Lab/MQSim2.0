// A completion must name a request the host actually has outstanding.
//
// THE DEFECT (N-4).  The shared completion path looked the request up with
//
//     HostIORequest* request = nvme_software_request_queue[cqe->Command_Identifier];
//     nvme_software_request_queue.erase(cqe->Command_Identifier);
//     sim_time_type device_response_time = Simulator->Time() - request->Enqueue_time;
//
// `nvme_software_request_queue` is a std::unordered_map, so operator[] on an
// identifier that names no outstanding request SILENTLY INSERTS a null entry and
// the next line dereferences it.  Nothing on the path ever checked that the
// completion corresponded to a live request.  The same operator[] appeared in the
// three flow overrides that recover their own per-request state before delegating
// to the base, so a stray identifier was materialised as a null entry there too,
// and the base then found that entry and dereferenced it.
//
// WHAT THE TEST DRIVES.  `nvmeConsumeIoRequest(CompletionQueueEntry*)` -- the real
// entry point the NVMe completion path calls, on a real IOFlowBase.  A test-only
// subclass exists to admit requests the way submission does and to hand back
// completions; no production access level is widened and no part of the
// completion algorithm is restated here.
//
// WHY fork().  An unknown identifier is an internal protocol violation and the
// hardened path ends the process through PRINT_ERROR, which is the convention for
// invariant failures throughout MQSim.  Each negative case therefore runs in a
// forked child and the parent inspects how the child died.  That distinction is
// also what discriminates against the parent revision: before the fix the child
// dies on a SIGNAL, dereferencing the null the lookup had just inserted; after
// it, the child exits normally with status 1 having printed a diagnostic that
// names the identifier.  Both are non-zero, so the exit status alone proves
// nothing -- the manner of death is the evidence.
//
// The child's stdin is redirected from /dev/null because PRINT_ERROR calls
// std::cin.get() before exit(), which would otherwise block the whole unit suite
// on a terminal.

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "IOFlowBase.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowBase;
using Host_Components::HostIORequest;
using Host_Components::Host_IO_Request_Type;
// CompletionQueueEntry is at global scope, in Host_Interface_Defs.h.

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowBase completion_identifier_names_a_live_request";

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

// Admits requests the way submitIoRequest does -- take the lowest free command
// identifier, record the request under it -- and delivers completions through the
// production entry point.  Nothing else is reimplemented.
class ProbeFlow : public IOFlowBase
{
public:
	ProbeFlow()
		: IOFlowBase("probe.flow", /*flow_id*/ 0, /*start_lsa*/ 0, /*end_lsa*/ 1024,
			/*io_queue_id*/ 1, /*sq_size*/ 64, /*cq_size*/ 64,
			IOFlowPriorityClass::HIGH, /*stop_time*/ 0,
			/*initial_occupancy_ratio*/ 0.0,
			// Zero: the progress display is the only thing that would reach the
			// console-print pointer, and it is skipped when nothing is expected.
			/*total_requests_to_be_generated*/ 0,
			HostInterface_Types::NVME, /*pcieRootComplex*/ nullptr, /*sata_hba*/ nullptr,
			/*enabled_logging*/ false, /*logging_period*/ 0, /*logging_file_path*/ "",
			/*fdpReclaimGroupIdentifier*/ 0, /*fdpPlacementHandle*/ 0,
			/*printPlaceHolder*/ 0, /*consolePrint*/ nullptr)
	{
		// The completion path ends by announcing progress, and `progress >=
		// next_progress_step` is true at 0 >= 0, which would call through the
		// console-print pointer.  A real terminal display is not what this test is
		// about and writing ANSI cursor motion into the unit log would obscure it,
		// so the first milestone is pushed past any value progress can reach.  The
		// completion logic itself is untouched.
		next_progress_step = 1000;
	}

	HostIORequest* GenerateNextRequest() override { return nullptr; }
	void GetStatistics(Utils::WorkloadStatistics&) override {}
	// SimObject's contract.  Nothing here schedules an event or validates a
	// configuration: the completion entry point is driven directly.
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}

	// The submission-side bookkeeping, and only that.
	uint16_t Admit(Host_IO_Request_Type type, LHA_type lba, unsigned int sectors)
	{
		const uint16_t command_identifier = *available_command_ids.begin();
		available_command_ids.erase(available_command_ids.begin());
		HostIORequest* request = new HostIORequest();
		request->Arrival_time = 0;
		request->Enqueue_time = 0;
		request->Start_LBA = lba;
		request->LBA_count = sectors;
		request->Type = type;
		request->IO_queue_info = command_identifier;
		request->Source_flow_id = 0;
		request->Placement_Identifier.Reclaim_Group_Identifier = 0;
		request->Placement_Identifier.placementHandle = 0;
		nvme_software_request_queue.insert({(sim_time_type)command_identifier, request});
		return command_identifier;
	}

	// The completion entry is heap-allocated because nvmeConsumeIoRequest takes
	// ownership of it and deletes it, exactly as the NVMe path hands one over.
	void Deliver(uint16_t command_identifier)
	{
		CompletionQueueEntry* cqe = new CompletionQueueEntry();
		cqe->Command_specific = 0;
		cqe->Reserved = 0;
		cqe->Command_Identifier = command_identifier;
		cqe->SQ_Head = nvme_queue_pair.Submission_queue_head;
		cqe->SQ_ID = io_queue_id;
		cqe->SF_P = 0;
		nvmeConsumeIoRequest(cqe);
	}

	std::size_t Outstanding() const { return nvme_software_request_queue.size(); }
	bool IdentifierIsFree(uint16_t id) const { return available_command_ids.count(id) != 0; }
	unsigned int Serviced() const { return STAT_serviced_request_count; }
	// Deliberately NOT the production helper: this test must compile against the
	// parent revision too, where that helper does not exist, or it could not
	// demonstrate the behavioural difference it exists to demonstrate.
	HostIORequest* Peek(uint16_t id) const
	{
		auto found = nvme_software_request_queue.find((sim_time_type)id);
		return found == nvme_software_request_queue.end() ? nullptr : found->second;
	}
};

struct ChildOutcome
{
	bool exited_normally = false;
	int status = 0;
	int signal_number = 0;
	std::string output;
};

// Runs `body` in a forked child and reports how it ended.  The child's output is
// captured so the diagnostic can be matched: a controlled failure has to be
// attributable, not merely non-zero.
template <typename Body>
ChildOutcome RunInChild(Body body)
{
	int pipe_fds[2];
	if (pipe(pipe_fds) != 0) {
		std::cout << "  FAIL  could not create a pipe for the child" << std::endl;
		++failures;
		return ChildOutcome{};
	}

	const pid_t pid = fork();
	if (pid == 0) {
		close(pipe_fds[0]);
		dup2(pipe_fds[1], STDOUT_FILENO);
		dup2(pipe_fds[1], STDERR_FILENO);
		close(pipe_fds[1]);
		// PRINT_ERROR blocks on std::cin.get() before exiting.
		if (freopen("/dev/null", "r", stdin) == nullptr) {
			_exit(120);
		}
		body();
		// Reaching here means the call the child was asked to make returned, which
		// for a negative case is itself the failure.
		std::cout.flush();
		_exit(0);
	}

	close(pipe_fds[1]);
	ChildOutcome outcome;
	char buffer[4096];
	ssize_t n;
	while ((n = read(pipe_fds[0], buffer, sizeof(buffer))) > 0) {
		outcome.output.append(buffer, (std::size_t)n);
	}
	close(pipe_fds[0]);

	int wait_status = 0;
	waitpid(pid, &wait_status, 0);
	if (WIFEXITED(wait_status)) {
		outcome.exited_normally = true;
		outcome.status = WEXITSTATUS(wait_status);
	} else if (WIFSIGNALED(wait_status)) {
		outcome.signal_number = WTERMSIG(wait_status);
	}
	return outcome;
}

void CheckControlledFailure(const ChildOutcome& outcome, const std::string& what,
                            const std::string& identity_fragment)
{
	check(outcome.exited_normally,
	      what + ": ends through the controlled diagnostic path rather than a fatal signal"
	      + (outcome.exited_normally ? "" : " (signal " + std::to_string(outcome.signal_number) + ")"));
	check(outcome.exited_normally && outcome.status != 0,
	      what + ": exits non-zero, so the run does not continue with corrupted accounting");
	check(outcome.output.find("ERROR:") != std::string::npos,
	      what + ": prints a diagnostic");
	check(outcome.output.find("names no outstanding request") != std::string::npos,
	      what + ": the diagnostic says the identifier names no outstanding request");
	check(outcome.output.find(identity_fragment) != std::string::npos,
	      what + ": the diagnostic names the offending command identifier (" + identity_fragment + ")");
	check(outcome.output.find("probe.flow") != std::string::npos,
	      what + ": and the flow it arrived at, so the failure is attributable");
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	MQSimEngine::Engine* engine = MQSimEngine::Engine::Instance();
	(void)engine;

	// ---- B. a valid completion on the correct path retires exactly that request ----
	{
		ProbeFlow flow;
		const uint16_t id = flow.Admit(Host_IO_Request_Type::READ, 0, 8);
		check(flow.Outstanding() == 1, "valid completion: one request is outstanding before it");
		flow.Deliver(id);
		check(flow.Outstanding() == 0, "valid completion: the request is retired");
		check(flow.Serviced() == 1, "valid completion: serviced exactly once");
		check(flow.IdentifierIsFree(id), "valid completion: the command identifier is returned for reuse");
	}

	// ---- E. several outstanding requests retire independently and exactly once ----
	{
		ProbeFlow flow;
		std::vector<uint16_t> ids;
		for (unsigned int i = 0; i < 5; i++) {
			ids.push_back(flow.Admit(i % 2 ? Host_IO_Request_Type::WRITE : Host_IO_Request_Type::READ,
			                         (LHA_type)i * 8, 8));
		}
		check(flow.Outstanding() == 5, "multiple outstanding: five requests are tracked at once");
		check(ids[0] != ids[1] && ids[1] != ids[2],
		      "multiple outstanding: each request holds a distinct command identifier");
		// Complete them out of submission order; identity, not order, decides.
		flow.Deliver(ids[3]);
		check(flow.Outstanding() == 4 && flow.Serviced() == 1,
		      "multiple outstanding: completing one retires one, not all");
		check(flow.Peek(ids[0]) != nullptr && flow.Peek(ids[3]) == nullptr,
		      "multiple outstanding: the completion retired the request it named and no other");
		flow.Deliver(ids[0]);
		flow.Deliver(ids[4]);
		flow.Deliver(ids[1]);
		flow.Deliver(ids[2]);
		check(flow.Outstanding() == 0 && flow.Serviced() == 5,
		      "multiple outstanding: all five retire, each counted exactly once");
	}

	// ---- no lookup may create map state ---------------------------------------
	{
		ProbeFlow flow;
		const uint16_t id = flow.Admit(Host_IO_Request_Type::READ, 0, 8);
		const std::size_t before = flow.Outstanding();
		check(flow.Peek(60000) == nullptr,
		      "absent identifier: reported as absent rather than invented");
		check(flow.Outstanding() == before,
		      "absent identifier: observing it creates no map entry (a guard on the invariant "
		      "the fix restores; the discriminating evidence is the negative cases below)");
		flow.Deliver(id);
	}

	// ---- A. a completely unknown identifier ------------------------------------
	{
		const ChildOutcome outcome = RunInChild([] {
			ProbeFlow flow;
			flow.Admit(Host_IO_Request_Type::READ, 0, 8);
			flow.Deliver(60000);   // never submitted
		});
		CheckControlledFailure(outcome, "unknown identifier", "60000");
	}

	// ---- D. a stale identifier, after its request has been retired -------------
	{
		const ChildOutcome outcome = RunInChild([] {
			ProbeFlow flow;
			const uint16_t id = flow.Admit(Host_IO_Request_Type::READ, 0, 8);
			flow.Deliver(id);      // legitimate
			flow.Deliver(id);      // the same completion again
		});
		CheckControlledFailure(outcome, "duplicate completion", "0");
		check(outcome.output.find("1 request(s) outstanding") == std::string::npos,
		      "duplicate completion: the second delivery does not report the retired request as "
		      "still outstanding");
	}

	// ---- C. an identifier that belongs to a different outstanding request -------
	// The identifier is live, but it is not the one whose completion is being
	// delivered.  This must retire the request the identifier names, never the one
	// the caller had in mind -- so it succeeds, and the check is that it retired
	// exactly the named one.  Nothing in the current architecture can tell the two
	// apart, which is what the request-identity note in the stage artifact records.
	{
		ProbeFlow flow;
		const uint16_t first = flow.Admit(Host_IO_Request_Type::READ, 0, 8);
		const uint16_t second = flow.Admit(Host_IO_Request_Type::WRITE, 64, 8);
		HostIORequest* const second_request = flow.Peek(second);
		flow.Deliver(first);
		check(flow.Peek(second) == second_request,
		      "cross-identity: completing one identifier leaves the other request untouched and "
		      "still owned");
		check(flow.Outstanding() == 1, "cross-identity: exactly one request remains outstanding");
		flow.Deliver(second);
		check(flow.Outstanding() == 0, "cross-identity: and it retires on its own completion");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
