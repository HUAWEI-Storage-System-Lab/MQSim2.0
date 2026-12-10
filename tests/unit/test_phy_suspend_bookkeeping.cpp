// Suspending one die takes exactly one die out of a chip's active count.
//
// N-48.  `ChipBookKeepingEntry::PrepareSuspend` used to set
// `No_of_active_dies = 0`, which is only right on a one-die chip.  On any other
// chip it discarded the count of every die still executing, and the chip then
// looked idle to everything that reads that counter.  Its partner
// `PrepareResume` set `HasSuspend = false` and restored nothing, so the count
// could never come back even in principle.
//
// The caller made it worse: it invoked `PrepareSuspend` only when the command
// was still in `OngoingDieCMDTransfers`, which it never is once it has started
// executing -- the case in which a suspension is actually wanted -- so the chip
// bookkeeping was usually skipped altogether.
//
// WHAT THIS PINS.  The arithmetic, which is the whole of the contract: one
// suspend removes exactly one die, one resume returns exactly one, the pair
// balances over repeated cycles, and `HasSuspend` tracks it. The multi-die cases
// are the ones the old `= 0` got wrong, so they are stated separately rather
// than inferred from the single-die case.
//
// A decrement at zero is checked too.  `No_of_active_dies` is unsigned, so
// underflow wraps to a huge value instead of going negative and every later
// comparison silently reads the wrong answer; the guard has to fail where it
// happens.  `PRINT_ERROR` ends the process by design, so that case runs in a
// forked child, the arrangement `test_gc_erase_completion_invariant` established.
//
// NOT COVERED HERE, and why.  Resuming only the dies that are actually suspended
// lives in `NVMPHYONFINVDDR2::sendResumeCommandToChip`, and the live-command
// revalidation lives in the schedulers; both need a chip, a PHY and a running
// engine behind them, and `FlashChip::Dies` is private so a test cannot pose the
// die states they read.  They are covered by the system matrix instead, where
// resuming a non-suspended die would show up immediately as suspends and resumes
// failing to balance.
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#include "NVMPHYONFINVDDR2.h"

using SSD_Components::ChipBookKeepingEntry;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER ChipBookKeepingEntry::PrepareSuspend "
	"one_suspend_removes_exactly_one_active_die";

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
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
	return condition;
}

ChipBookKeepingEntry chipWith(unsigned int active_dies)
{
	ChipBookKeepingEntry e;
	e.HasSuspend = false;
	e.No_of_active_dies = active_dies;
	return e;
}

// Decrementing an already-zero count must fail rather than wrap.
int runUnderflow()
{
	ChipBookKeepingEntry e = chipWith(0);
	e.PrepareSuspend();
	std::cerr << "GUARD-DID-NOT-FIRE active=" << e.No_of_active_dies << std::endl;
	return 3;
}

}  // namespace

int main(int argc, char** argv)
{
	if (argc > 1 && std::strcmp(argv[1], "--underflow") == 0) {
		return runUnderflow();
	}

	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// One die on a one-die chip: the case the old code happened to get right.
	{
		ChipBookKeepingEntry e = chipWith(1);
		e.PrepareSuspend();
		check(e.No_of_active_dies == 0 && e.HasSuspend,
			"one-die chip: suspending its die leaves no die active and marks the chip suspended",
			"active " + std::to_string(e.No_of_active_dies));
		e.PrepareResume();
		check(e.No_of_active_dies == 1 && !e.HasSuspend,
			"one-die chip: resuming restores the die and clears the suspended mark",
			"active " + std::to_string(e.No_of_active_dies));
	}

	// Four dies, one suspended: the case `No_of_active_dies = 0` destroyed.
	{
		ChipBookKeepingEntry e = chipWith(4);
		e.PrepareSuspend();
		check(e.No_of_active_dies == 3,
			"four-die chip: suspending ONE die leaves the other three counted as active",
			"active " + std::to_string(e.No_of_active_dies) + ", expected 3");
		check(e.HasSuspend, "four-die chip: the chip is marked as having a suspension");
		e.PrepareResume();
		check(e.No_of_active_dies == 4 && !e.HasSuspend,
			"four-die chip: resuming returns exactly one die, not all of them",
			"active " + std::to_string(e.No_of_active_dies) + ", expected 4");
	}

	// Two dies suspended and resumed independently.
	{
		ChipBookKeepingEntry e = chipWith(4);
		e.PrepareSuspend();
		e.PrepareSuspend();
		check(e.No_of_active_dies == 2,
			"two of four dies suspended: the count falls by exactly two",
			"active " + std::to_string(e.No_of_active_dies));
		e.PrepareResume();
		check(e.No_of_active_dies == 3,
			"resuming one of the two returns exactly one die",
			"active " + std::to_string(e.No_of_active_dies));
		e.PrepareResume();
		check(e.No_of_active_dies == 4,
			"resuming the second returns the chip to its full complement",
			"active " + std::to_string(e.No_of_active_dies));
	}

	// Repeated cycles must not drift.
	{
		ChipBookKeepingEntry e = chipWith(2);
		for (int i = 0; i < 50; i++) {
			e.PrepareSuspend();
			e.PrepareResume();
		}
		check(e.No_of_active_dies == 2 && !e.HasSuspend,
			"fifty suspend/resume cycles leave the active-die count exactly where it started",
			"active " + std::to_string(e.No_of_active_dies));
	}

	// A decrement at zero must fail loudly rather than wrap.
	{
		int err_pipe[2];
		std::string captured;
		int status = -1;
		if (pipe(err_pipe) == 0) {
			const pid_t pid = fork();
			if (pid == 0) {
				const int devnull = open("/dev/null", O_RDONLY);
				if (devnull >= 0) { dup2(devnull, STDIN_FILENO); }
				dup2(err_pipe[1], STDERR_FILENO);
				close(err_pipe[0]);
				close(err_pipe[1]);
				execl(argv[0], argv[0], "--underflow", static_cast<char*>(nullptr));
				_exit(127);
			}
			close(err_pipe[1]);
			char buf[4096];
			ssize_t n;
			while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0) {
				captured.append(buf, static_cast<std::size_t>(n));
			}
			close(err_pipe[0]);
			waitpid(pid, &status, 0);
		}
		check(WIFEXITED(status) && WEXITSTATUS(status) != 127,
			"underflow: the child actually ran");
		check(captured.find("GUARD-DID-NOT-FIRE") == std::string::npos,
			"underflow: suspending with no die active does not silently wrap the count",
			captured.find("GUARD-DID-NOT-FIRE") != std::string::npos
				? "the counter wrapped instead of failing" : "");
		check(!WIFSIGNALED(status),
			"underflow: the failure is controlled, not a signal");
		check(WIFEXITED(status) && WEXITSTATUS(status) == 1,
			"underflow: the child fails with the repository's error exit status 1",
			WIFEXITED(status) ? ("exit " + std::to_string(WEXITSTATUS(status))) : "");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
