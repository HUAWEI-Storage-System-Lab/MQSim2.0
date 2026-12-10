// A periodic average must be guarded by the counter it divides by.
//
// THE DEFECT (N-05).  `IOFlowBase::getEndToEndRequestDelayShortTerm` read
//
//     if (STAT_serviced_request_count == 0) { return 0; }        // CUMULATIVE
//     return (uint32_t)(STAT_sum_request_delay_short_term
//         / STAT_serviced_request_count_short_term               // PERIOD
//         / SIM_TIME_TO_MICROSECONDS_COEFF);
//
// The guard tests the cumulative serviced count; the division is by the period
// count, which the periodic-log block resets to zero at every logging milestone
// (`IOFlowBase.cpp:388-390`, and the SATA twin at 570-572).  Once any request
// has ever been serviced the guard is permanently satisfied, so it stops
// protecting the division it was written to protect.  A period that saw no
// completions then divides by zero, which is undefined behaviour.
//
// The sibling `getDeviceResponseTimeShortTerm`, five lines above, already
// guarded the period counter.  The two were asymmetric from `09c80b2` onward
// and neither had been touched since; the asymmetry is the whole defect.
//
// WHY THIS IS LATENT, AND WHAT THAT MEANS FOR THIS TEST.  Both readers are
// called from exactly one place each -- inside the milestone block of a
// completion handler, immediately after the period counter is incremented -- so
// the period count is at least one at every call site that exists today.  The
// state the guard exists for is nonetheless a real, reachable state of the
// object: it is exactly what the flow holds between a milestone reset and the
// next completion, and it is what a timer-driven periodic log would read.
//
// So this test drives the production path to that state and calls the
// production reader on it.  Nothing is forced into an arrangement the simulator
// cannot hold.
//
// WHAT DISCRIMINATES, AND WHERE.  The parent revision's failure is a division by
// zero.  Whether that is observable without a sanitizer depends on the machine:
// on x86-64 the integer divide traps and the forked child below dies on SIGFPE,
// which this test reports as a failure; on AArch64 `udiv` by zero yields zero
// and the call returns quietly.  The portable, machine-independent evidence is
// therefore a sanitizer run -- `-fsanitize=undefined` reports
// "runtime error: division by zero" against the parent and nothing after -- and
// that is the form the repository already uses for this class of defect (see
// Fix D in stage6b1_leaf_fixes.md).  The assertions here state the contract;
// the fork arm catches the trapping case on the platforms that trap.

#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <iostream>
#include <string>

#include "IOFlowBase.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowBase;
using Host_Components::HostIORequest;
using Host_Components::Host_IO_Request_Type;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowBase short_term_average_guards_the_period_counter";

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "          " << detail << std::endl;
		}
		++failures;
	}
}

class ProbeFlow : public IOFlowBase
{
public:
	ProbeFlow()
		: IOFlowBase("probe.flow", /*flow_id*/ 0, /*start_lsa*/ 0, /*end_lsa*/ 1024,
			/*io_queue_id*/ 1, /*sq_size*/ 64, /*cq_size*/ 64,
			IOFlowPriorityClass::HIGH, /*stop_time*/ 0,
			/*initial_occupancy_ratio*/ 0.0,
			/*total_requests_to_be_generated*/ 0,
			HostInterface_Types::NVME, /*pcieRootComplex*/ nullptr, /*sata_hba*/ nullptr,
			/*enabled_logging*/ false, /*logging_period*/ 0, /*logging_file_path*/ "",
			/*fdpReclaimGroupIdentifier*/ 0, /*fdpPlacementHandle*/ 0,
			/*printPlaceHolder*/ 0, /*consolePrint*/ nullptr)
	{
		// The production start-up step.  It is what zeroes the three short-term
		// members -- they are not in the constructor's initialiser list -- so a
		// flow that has not been started holds indeterminate period counters and
		// is not the object this test is about.
		StartSimulation();
		// The completion path announces progress at the end and the first
		// milestone is reachable at zero, which would call through the null
		// console pointer.  Pushed out of range; the completion logic itself is
		// untouched.
		next_progress_step = 1000;
		// The milestone block is driven by the simulator clock, which does not
		// advance in a unit context.  Both period counters therefore accumulate
		// across this test and are reset only by ResetPeriod below.
		next_logging_milestone = ~(sim_time_type)0;
	}

	HostIORequest* GenerateNextRequest() override { return nullptr; }
	void GetStatistics(Utils::WorkloadStatistics&) override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}

	// The submission-side bookkeeping, and only that.
	host_command_identifier_type Admit(Host_IO_Request_Type type, LHA_type lba)
	{
		const host_command_identifier_type command_identifier = *available_command_ids.begin();
		available_command_ids.erase(available_command_ids.begin());
		HostIORequest* request = new HostIORequest();
		request->Arrival_time = 0;
		request->Enqueue_time = 0;
		request->Start_LBA = lba;
		request->LBA_count = 8;
		request->Type = type;
		request->IO_queue_info = command_identifier;
		request->Source_flow_id = 0;
		request->Placement_Identifier.Reclaim_Group_Identifier = 0;
		request->Placement_Identifier.placementHandle = 0;
		nvme_software_request_queue.insert({command_identifier, request});
		return command_identifier;
	}

	void Deliver(host_command_identifier_type command_identifier)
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

	void ServiceOne(LHA_type lba) { Deliver(Admit(Host_IO_Request_Type::READ, lba)); }

	// Transcribes the period reset the periodic-log block performs, and nothing
	// else -- IOFlowBase.cpp:388-390 on the NVMe path, 570-572 on the SATA one.
	// Reaching it through the block itself would need the simulator clock to pass
	// a milestone, which a unit context cannot arrange; the resulting object state
	// is identical either way, and that state is what the guard exists for.
	void ResetPeriod()
	{
		STAT_sum_device_response_time_short_term = 0;
		STAT_sum_request_delay_short_term = 0;
		STAT_serviced_request_count_short_term = 0;
	}

	unsigned int Cumulative() const { return STAT_serviced_request_count; }
	unsigned int Period() const { return STAT_serviced_request_count_short_term; }
	sim_time_type PeriodDelaySum() const { return STAT_sum_request_delay_short_term; }
	sim_time_type PeriodResponseSum() const { return STAT_sum_device_response_time_short_term; }

	uint32_t EndToEnd() { return getEndToEndRequestDelayShortTerm(); }
	uint32_t Response() { return getDeviceResponseTimeShortTerm(); }
};

// Runs `body` in a forked child and reports how it ended, so that a trapping
// integer divide is attributable rather than merely fatal.
struct ChildOutcome
{
	bool exited_normally = false;
	int status = 0;
	int signal_number = 0;
};

template <typename Body>
ChildOutcome RunInChild(Body body)
{
	const pid_t pid = fork();
	if (pid == 0) {
		body();
		_exit(0);
	}
	int wait_status = 0;
	ChildOutcome outcome;
	if (waitpid(pid, &wait_status, 0) < 0) {
		return outcome;
	}
	if (WIFEXITED(wait_status)) {
		outcome.exited_normally = true;
		outcome.status = WEXITSTATUS(wait_status);
	} else if (WIFSIGNALED(wait_status)) {
		outcome.signal_number = WTERMSIG(wait_status);
	}
	return outcome;
}

}  // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;

	// ---- normal path: a period with completions in it -------------------------
	// Preservation.  The repair must not touch the value any existing caller
	// receives, so the arithmetic is checked against the members themselves
	// rather than against a number this test predicts.
	{
		ProbeFlow flow;
		for (int i = 0; i < 4; ++i) {
			flow.ServiceOne(i * 64);
		}
		check(flow.Cumulative() == 4 && flow.Period() == 4,
		      "normal path: four completions advance both the cumulative and the period count",
		      "cumulative=" + std::to_string(flow.Cumulative())
		      + " period=" + std::to_string(flow.Period()));

		const uint32_t expected_delay = (uint32_t)(flow.PeriodDelaySum() / flow.Period()
		                                           / SIM_TIME_TO_MICROSECONDS_COEFF);
		const uint32_t expected_response = (uint32_t)(flow.PeriodResponseSum() / flow.Period()
		                                              / SIM_TIME_TO_MICROSECONDS_COEFF);
		check(flow.EndToEnd() == expected_delay,
		      "normal path: the end-to-end average is the period sum over the period count",
		      "got=" + std::to_string(flow.EndToEnd())
		      + " expected=" + std::to_string(expected_delay));
		check(flow.Response() == expected_response,
		      "normal path: the device-response average is unchanged too",
		      "got=" + std::to_string(flow.Response())
		      + " expected=" + std::to_string(expected_response));
	}

	// ---- a period that saw no completions -------------------------------------
	// The state a flow holds between a logging milestone and the next completion:
	// the cumulative count is nonzero, so the old guard is satisfied, and the
	// period count is zero, so the division it guards has no divisor.
	{
		ProbeFlow flow;
		for (int i = 0; i < 4; ++i) {
			flow.ServiceOne(i * 64);
		}
		flow.ResetPeriod();
		check(flow.Cumulative() == 4 && flow.Period() == 0,
		      "empty period: the cumulative count survives the reset and the period count does not "
		      "-- exactly the state in which the cumulative counter stops guarding anything",
		      "cumulative=" + std::to_string(flow.Cumulative())
		      + " period=" + std::to_string(flow.Period()));

		check(flow.EndToEnd() == 0,
		      "empty period: the end-to-end average reports zero rather than dividing by the "
		      "empty period count");
		check(flow.Response() == 0,
		      "empty period: the device-response average reports zero, as it already did -- the "
		      "two readers agree");
	}

	// ---- the same call, where a trapping divide would be fatal ----------------
	{
		const ChildOutcome outcome = RunInChild([] {
			ProbeFlow flow;
			flow.ServiceOne(0);
			flow.ResetPeriod();
			volatile uint32_t sink = flow.EndToEnd();
			(void)sink;
		});
		check(outcome.exited_normally && outcome.status == 0,
		      "empty period: reading the average does not divide, so the call is survivable on a "
		      "machine whose integer divide traps on a zero divisor",
		      outcome.exited_normally
		          ? "child exited " + std::to_string(outcome.status)
		          : "child died on signal " + std::to_string(outcome.signal_number));
	}

	// ---- a period that saw no completions, and nothing ever serviced ----------
	// The one state the old guard did cover, kept so the repair is not a swap of
	// one uncovered case for another.
	{
		ProbeFlow flow;
		check(flow.Cumulative() == 0 && flow.Period() == 0,
		      "nothing serviced: both counts start at zero");
		check(flow.EndToEnd() == 0 && flow.Response() == 0,
		      "nothing serviced: both averages report zero");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
