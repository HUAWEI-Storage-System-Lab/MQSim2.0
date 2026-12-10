// Engine::StartSimulation's unresolved-phase-barrier failure path: a
// deliberately small, device-free synthetic fixture.
//
// Stage B2's physical-quiescence barrier added one invariant to the engine's
// own event loop: MQSim's only extension mechanism is scheduling a SimEvent
// for some future (or current) time, so an EMPTY event queue is structural
// proof nothing can ever happen again. If a MQSimEngine::PhaseBarrierObserver
// is still registered at that exact point, the experiment ended with
// outstanding work that never reached quiescence -- Engine::StartSimulation
// reports this as an explicit, diagnosable BLOCKED failure (PRINT_ERROR,
// exit(1)), never as a silently successful run.
//
// This is deliberately NOT exercised through a real device/GC-starvation
// reproducer: constructing a geometry that reliably reaches the exact
// zero-free/zero-ongoing-GC admission edge, without being flaky or an
// unbounded search, is a different (and open) qualification question. The
// engine's own invariant does not care WHY a barrier stays unresolved -- a
// trivial observer that simply never releases exercises the identical code
// path with no device, no TSU, no PHY, and no GC at all.
//
// WHY A SUBPROCESS for the deadlock case: PRINT_ERROR writes to stderr and
// calls exit(1) (after a std::cin.get(), hence /dev/null on stdin), so the
// barrier firing ends the process by design -- exactly the
// test_gc_erase_completion_invariant.cpp pattern, reused here unchanged.
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "Engine.h"

using MQSimEngine::PhaseBarrierObserver;
using MQSimEngine::SimEvent;
using MQSimEngine::SimObject;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER Engine::StartSimulation "
	"unresolved_phase_barrier_at_event_queue_exhaustion";

// A phrase from the production diagnostic (Engine.cpp), not from this test.
const char* const kExpectedDiagnostic =
	"outstanding device work never reached physical quiescence";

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

// A trivial SimObject: schedules nothing of its own, does nothing on its own
// event, exists only so RegisterSimEvent has a real target to fire against.
class DummyTarget : public SimObject
{
public:
	DummyTarget(const sim_object_id_type& id) : SimObject(id) {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(SimEvent*) override { executed_count++; }
	int executed_count = 0;
};

// Never releases on its own; a test can force release via ForceRelease(),
// and counts how many times the engine actually invoked it, so a test can
// assert it is not invoked again after it has deregistered itself.
class NeverReleasingObserver : public PhaseBarrierObserver
{
public:
	void CheckAndRelease() override
	{
		invoked_count++;
		if (release_on_next_check) {
			Simulator->ClearPhaseBarrierObserver();
			released = true;
		}
	}
	int invoked_count = 0;
	bool release_on_next_check = false;
	bool released = false;
};

// The child half for the deadlock case: register a never-releasing observer,
// schedule exactly one event against a dummy target, run the engine. The
// event queue empties right after that one event executes, with the
// observer still registered -- Engine::StartSimulation's own invariant
// must fire here.
int runDeadlock()
{
	Simulator->Reset();
	DummyTarget target("dummy.target");
	Simulator->AddObject(&target);

	NeverReleasingObserver observer;
	Simulator->RegisterPhaseBarrierObserver(&observer);

	Simulator->RegisterSimEvent(/*fireTime=*/0, &target);
	Simulator->StartSimulation();

	// Only reachable if Engine::StartSimulation's own invariant did not fire.
	std::cerr << "GUARD-DID-NOT-FIRE" << std::endl;
	return 3;
}

} // namespace

int main(int argc, char** argv)
{
	if (argc > 1 && std::strcmp(argv[1], "--violate") == 0) {
		return runDeadlock();
	}

	std::cout << kTrigger << std::endl;

	// ---- Scenario 1: an ordinary completed simulation, no barrier at all ----
	{
		Simulator->Reset();
		DummyTarget target("dummy.target.1");
		Simulator->AddObject(&target);
		Simulator->RegisterSimEvent(0, &target);
		Simulator->RegisterSimEvent(5, &target);
		Simulator->StartSimulation();
		check(target.executed_count == 2,
			"an ordinary simulation with no barrier registered runs both scheduled "
			"events to completion and returns normally",
			"executed_count=" + std::to_string(target.executed_count));
		check(!Simulator->HasPhaseBarrierObserver(),
			"no phase barrier is registered after an ordinary run");
	}

	// ---- Scenario 2: a barrier that DOES release successfully ----
	{
		Simulator->Reset();
		DummyTarget target("dummy.target.2");
		Simulator->AddObject(&target);
		NeverReleasingObserver observer; // despite the name, told to release below
		observer.release_on_next_check = true;
		Simulator->RegisterPhaseBarrierObserver(&observer);
		Simulator->RegisterSimEvent(0, &target);
		Simulator->StartSimulation();
		check(observer.released,
			"a barrier that releases on its first check is actually released");
		check(!Simulator->HasPhaseBarrierObserver(),
			"a successfully released barrier leaves the engine with no registered "
			"observer -- the ordinary, non-BLOCKED completion path");
		check(observer.invoked_count == 1,
			"a released observer is checked exactly once -- not invoked again "
			"after it deregistered itself (its own lifetime, from the engine's "
			"perspective, ended at release)",
			"invoked_count=" + std::to_string(observer.invoked_count));
	}

	// ---- Scenario 3: an explicit StopSimulation, distinct from a deadlock ----
	{
		// A StopSimulation-triggering SimObject: calls Simulator->StopSimulation()
		// from inside its own ExecuteSimulatorEvent, exactly the mechanism
		// test_pslc_foldback_concurrency.cpp's own Rig::drainOneCompletion uses
		// (see Engine.h's own comment on StopSimulation/ResumeSimulation).
		class StoppingTarget : public SimObject {
		public:
			StoppingTarget(const sim_object_id_type& id) : SimObject(id) {}
			void StartSimulation() override {}
			void ValidateSimulationConfig() override {}
			void ExecuteSimulatorEvent(SimEvent*) override { Simulator->StopSimulation(); }
		};
		Simulator->Reset();
		StoppingTarget target("dummy.target.3");
		Simulator->AddObject(&target);
		NeverReleasingObserver observer; // left registered AND unresolved, deliberately
		Simulator->RegisterPhaseBarrierObserver(&observer);
		Simulator->RegisterSimEvent(0, &target);
		// If this were mistaken for the deadlock case, StartSimulation would
		// PRINT_ERROR/exit(1) right here, and the rest of this test would never
		// run -- the mere fact that execution continues past this call already
		// is the proof. (Engine::StartSimulation's own check is explicitly
		// "_EventList->Count == 0 && !stop && ...": an explicit stop takes the
		// OTHER loop-exit branch, never reaching the unresolved-barrier check.)
		Simulator->StartSimulation();
		check(Simulator->HasPhaseBarrierObserver(),
			"after an explicit StopSimulation, the still-unresolved barrier remains "
			"registered (the run was paused, not failed) -- confirming this really "
			"took the stop branch, not a silent skip of the barrier check");
		Simulator->ResumeSimulation(); // leaves the engine in a clean state for the next Reset()
	}

	// ---- Scenario 4 (the deadlock itself): subprocess, exactly test_gc_erase_
	// completion_invariant.cpp's established fork/exec/pipe pattern ----
	{
		int err_pipe[2];
		if (pipe(err_pipe) != 0) {
			check(false, "could not create a pipe for the child's stderr");
		} else {
			const pid_t pid = fork();
			if (pid < 0) {
				check(false, "could not fork the deadlock child");
			} else if (pid == 0) {
				const int devnull = open("/dev/null", O_RDONLY);
				if (devnull >= 0) { dup2(devnull, STDIN_FILENO); }
				dup2(err_pipe[1], STDERR_FILENO);
				close(err_pipe[0]);
				close(err_pipe[1]);
				execl(argv[0], argv[0], "--violate", static_cast<char*>(nullptr));
				_exit(127);
			} else {
				close(err_pipe[1]);
				std::string captured;
				char buffer[4096];
				ssize_t n;
				while ((n = read(err_pipe[0], buffer, sizeof(buffer))) > 0) {
					captured.append(buffer, static_cast<std::size_t>(n));
				}
				close(err_pipe[0]);

				int status = 0;
				waitpid(pid, &status, 0);

				check(!WIFSIGNALED(status),
					"an unresolved barrier at event-queue exhaustion does NOT kill the "
					"process with a signal",
					WIFSIGNALED(status) ? ("killed by signal " + std::to_string(WTERMSIG(status))) : "");
				check(WIFEXITED(status),
					"the child exits normally rather than terminating abnormally");
				check(WIFEXITED(status) && WEXITSTATUS(status) != 127,
					"the violation child actually ran (exec succeeded)");
				check(WIFEXITED(status) && WEXITSTATUS(status) != 3,
					"Engine::StartSimulation's own invariant fired -- execution did not "
					"fall through past event-queue exhaustion with the barrier still "
					"registered",
					captured.find("GUARD-DID-NOT-FIRE") != std::string::npos
						? "the child returned normally instead of failing" : "");
				check(WIFEXITED(status) && WEXITSTATUS(status) == 1,
					"the child fails with the repository's error exit status 1",
					WIFEXITED(status) ? ("exit " + std::to_string(WEXITSTATUS(status))) : "");
				check(captured.find("ERROR:") != std::string::npos,
					"the failure is reported through the repository's own error mechanism");
				check(captured.find(kExpectedDiagnostic) != std::string::npos,
					"the diagnostic names the condition that was violated (outstanding "
					"work that never reached physical quiescence), so a maintainer can "
					"distinguish this from an ordinary successful simulation end",
					captured.substr(0, 400));
			}
		}
	}

	std::cout << "  failures=" << failures << std::endl;
	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
