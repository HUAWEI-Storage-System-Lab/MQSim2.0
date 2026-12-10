// An unset transaction execution time is rejected, never consumed.
//
// Q-08.  `NVMTransaction::statExecutionTime` is ASSIGNED, not accumulated, so
// unlike N-36's `statTransferTime` it keeps `INVALID_TIME` (`UINT64_MAX`) as a
// sentinel meaning "no execution time has been recorded".  N-36 deliberately did
// NOT zero-initialize it, and its unit oracle asserts the sentinel is still there
// on a fresh transaction.  That stays.
//
// What this pins is the CONSUMER's side of an invariant that was never written
// down.  `InputStreamManagerBase::UpdateTransactionStatistics` has exactly one
// caller -- the cache managers' PHY-serviced handler, for USERIO transactions
// only -- and every PHY command path assigns the field before a transaction can
// be serviced.  A transaction that never reached the PHY, a cache hit for
// instance, never reaches the consumer at all.  So arriving here with the
// sentinel is not a legitimate "it never executed" case; it means a producer
// stopped assigning, and roughly 9400 consumed transactions across six
// configurations produced zero such arrivals.
//
// The consumer therefore REJECTS it rather than substituting a value.  Each
// statistic decomposes a turnaround as
//
//     turnaround = execution + transfer + waiting
//
// and quietly treating an unrecorded execution time as zero would put a
// plausible number into a reported average while hiding the missing assignment.
// Using the sentinel directly is worse still: the subtraction wraps modulo 2^64,
// which is how this was found -- 8501 reported where 8500 is correct, an error
// small enough to pass a naive "waiting <= turnaround" check.
//
// WHAT THIS TEST PINS -- the invariant, not the symptom:
//   A  a valid executed READ is accounted exactly: execution and transfer are
//      credited and waiting is the remainder, summing to the turnaround;
//   B  a valid executed WRITE likewise;
//   C  a transaction presented with INVALID_TIME is REJECTED -- the consumer
//      fails fast, does not credit a zero execution time, and does not reach the
//      waiting-time subtraction;
//   D  the N-36 boundary is retained deliberately, not deleted: a fresh
//      transaction still has statExecutionTime == INVALID_TIME and
//      statTransferTime == 0.
//
// Case C runs in a forked child, because the rejection terminates the process:
// the child exits with a reserved code if it ever reaches the statement after
// the call, so "it fails fast" and "it does not continue" are both asserted.
#include <iostream>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#include "Engine.h"
#include "HostInterfaceBase.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "SimObject.h"

using SSD_Components::InputStreamBase;
using SSD_Components::InputStreamManagerBase;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::UserRequest;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER InputStreamManagerBase::UpdateTransactionStatistics "
	"an_unset_execution_time_is_rejected_not_consumed";

// Returned by the child only if the consumer wrongly RETURNED instead of
// rejecting, so the parent can tell "failed fast" from "carried on".
const int kChildContinued = 99;

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) {
		failures++;
		if (!detail.empty()) { std::cout << "          " << detail << std::endl; }
	}
}

// Advances simulated time so a transaction has a real turnaround.  Without it
// `Simulator->Time()` stays at 0 and every duration under test is degenerate.
class Ticker : public MQSimEngine::SimObject
{
public:
	Ticker() : SimObject("q08.ticker") {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
};

// The production consumer, with the abstract request-handling surface inert:
// only UpdateTransactionStatistics is under test and it is non-virtual.
class Streams : public InputStreamManagerBase
{
public:
	Streams() : InputStreamManagerBase(nullptr)
	{
		input_streams.push_back(new InputStreamBase());
	}
	~Streams() override
	{
		for (auto* s : input_streams) { delete s; }
		input_streams.clear();
	}
	void HandleNewArrivedRequest(UserRequest*) override {}
	void HandleArrivedWriteData(UserRequest*) override {}
	void HandleServicedRequest(UserRequest*) override {}
	InputStreamBase* stream() { return input_streams[0]; }
protected:
	void segmentUserRequest(UserRequest*) override {}
};

NVMTransactionFlashRD* makeRead()
{
	return new NVMTransactionFlashRD(
		Transaction_Source_Type::USERIO, 0, 4096, 0, 0, nullptr, 0, nullptr, 0, 0);
}

NVMTransactionFlashWR* makeWrite()
{
	return new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, 0, 4096, 0, nullptr, 0, 0, 0);
}

const sim_time_type kTurnaround = 10000;
const sim_time_type kExecution = 6000;
const sim_time_type kTransfer = 1500;

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	// ---- D: the N-36 boundary, retained on purpose --------------------------
	// If a later change makes the sentinel unnecessary, this assertion must be
	// updated with a reason -- not quietly deleted.
	{
		NVMTransactionFlashRD* rd = makeRead();
		NVMTransactionFlashWR* wr = makeWrite();
		check(rd->statExecutionTime == INVALID_TIME,
			"D: a fresh read still starts with statExecutionTime == INVALID_TIME "
			"-- assigned, not accumulated, so the sentinel is kept (N-36 boundary)",
			"statExecutionTime=" + std::to_string(rd->statExecutionTime));
		check(wr->statExecutionTime == INVALID_TIME,
			"D: and so does a fresh write");
		check(rd->statTransferTime == 0 && wr->statTransferTime == 0,
			"D: while statTransferTime still starts at 0 -- N-36 is not disturbed");
		delete rd;
		delete wr;
	}

	// Build the transactions BEFORE time advances, so each has issueTime 0 and a
	// turnaround of exactly kTurnaround once the engine has run.
	NVMTransactionFlashRD* executed_read = makeRead();
	NVMTransactionFlashRD* unexecuted_read = makeRead();
	NVMTransactionFlashWR* unexecuted_write = makeWrite();

	Ticker ticker;
	Simulator->AddObject(&ticker);
	Simulator->RegisterSimEvent(kTurnaround, &ticker);
	Simulator->StartSimulation();
	check(Simulator->Time() == kTurnaround,
		"the fixture advanced simulated time, so turnaround is a real duration",
		"Simulator->Time()=" + std::to_string(Simulator->Time()));

	// ---- A: an executed transaction is accounted exactly as before -----------
	{
		Streams streams;
		executed_read->statExecutionTime = kExecution;
		executed_read->statTransferTime = kTransfer;
		streams.UpdateTransactionStatistics(executed_read);

		InputStreamBase* s = streams.stream();
		check(s->STAT_sum_of_read_transactions_execution_time == kExecution,
			"A: an executed read credits its execution time unchanged",
			std::to_string(s->STAT_sum_of_read_transactions_execution_time));
		check(s->STAT_sum_of_read_transactions_transfer_time == kTransfer,
			"A: and its transfer time unchanged");
		check(s->STAT_sum_of_read_transactions_waiting_time == kTurnaround - kExecution - kTransfer,
			"A: and its waiting time is the remainder of the turnaround",
			"expected " + std::to_string(kTurnaround - kExecution - kTransfer)
				+ ", got " + std::to_string(s->STAT_sum_of_read_transactions_waiting_time));
		check(s->STAT_sum_of_read_transactions_execution_time
				+ s->STAT_sum_of_read_transactions_transfer_time
				+ s->STAT_sum_of_read_transactions_waiting_time == kTurnaround,
			"C: execution + transfer + waiting is exactly the turnaround");
	}

	// ---- B: a valid executed WRITE is accounted exactly as before ------------
	{
		Streams streams;
		unexecuted_write->statExecutionTime = kExecution;
		unexecuted_write->statTransferTime = kTransfer;
		streams.UpdateTransactionStatistics(unexecuted_write);

		InputStreamBase* s = streams.stream();
		check(s->STAT_sum_of_write_transactions_execution_time == kExecution,
			"B: an executed write credits its execution time unchanged",
			std::to_string(s->STAT_sum_of_write_transactions_execution_time));
		check(s->STAT_sum_of_write_transactions_transfer_time == kTransfer,
			"B: and its transfer time unchanged");
		check(s->STAT_sum_of_write_transactions_waiting_time == kTurnaround - kExecution - kTransfer,
			"B: and its waiting time is the remainder of the turnaround",
			"expected " + std::to_string(kTurnaround - kExecution - kTransfer)
				+ ", got " + std::to_string(s->STAT_sum_of_write_transactions_waiting_time));
		check(s->STAT_sum_of_write_transactions_execution_time
				+ s->STAT_sum_of_write_transactions_transfer_time
				+ s->STAT_sum_of_write_transactions_waiting_time == kTurnaround,
			"B: execution + transfer + waiting is exactly the turnaround");
	}

	// ---- C: an unset execution time is REJECTED, not consumed ----------------
	// The rejection ends the process, so it is observed in a forked child.  The
	// child exits kChildContinued if the consumer ever returns, which would mean
	// it had credited something and performed the subtraction.
	{
		check(unexecuted_read->statExecutionTime == INVALID_TIME,
			"C: the transaction under test really has no recorded execution time");
		unexecuted_read->statTransferTime = kTransfer;

		std::cout.flush();
		const pid_t child = fork();
		if (child == 0) {
			Streams streams;
			streams.UpdateTransactionStatistics(unexecuted_read);
			_exit(kChildContinued);
		}
		check(child > 0, "C: the fixture forked a child to observe the rejection");

		int status = 0;
		waitpid(child, &status, 0);
		const bool exited = WIFEXITED(status) != 0;
		const int code = exited ? WEXITSTATUS(status) : -1;
		check(!(exited && code == 0),
			"C: the consumer did NOT accept an unset execution time",
			"child exited 0");
		check(!(exited && code == kChildContinued),
			"C: and it did not carry on past the check -- no zero execution time was "
			"credited and the waiting-time subtraction was never reached",
			"child returned from UpdateTransactionStatistics");
		check((exited && code != 0 && code != kChildContinued) || !exited,
			"C: it failed fast through the repository's invariant mechanism",
			exited ? ("exit code " + std::to_string(code))
			       : ("signal " + std::to_string(WTERMSIG(status))));
	}

	delete executed_read;
	delete unexecuted_read;
	delete unexecuted_write;

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
