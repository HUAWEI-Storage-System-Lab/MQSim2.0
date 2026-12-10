// A5.5 Phase 5, P5-1: FTL::ComputeBackgroundOccupancyPercent is the one place
// the "total occupancy minus staged application occupancy" arithmetic happens.
// No currently supported workload type (Synthetic, TraceBased, KvGen, MoE,
// KV-session) stages application-level data at configuration time -- every
// GetStatistics override leaves Utils::WorkloadStatistics::
// Staged_application_occupancy_ratio at its default of 0.0 -- so this function
// is never called with a nonzero `staged_percent` by any production path today.
// It is tested directly here, as a pure static function, so the
// subtraction-and-rejection contract the brief requires (P5-1: "If staged
// application occupancy exceeds the target, reject the configuration with a
// clear diagnostic") is a real, exercised code path rather than a promise with
// nothing behind it.
//
// WHY A FORK FOR THE REJECTION CASE.  PRINT_ERROR calls std::cin.get() before
// exit(), so a direct call from the main test process would hang waiting for
// input. The rejection case runs in a forked child with stdin from /dev/null,
// exactly the pattern test_host_request_splitting.cpp and
// test_sata_hba_integration.cpp use for the same reason.

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <string>

#include "FTL.h"

using SSD_Components::FTL;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER FTL::ComputeBackgroundOccupancyPercent staged_occupancy_contract";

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

// Forks, redirects stdin to /dev/null (PRINT_ERROR's std::cin.get() would
// otherwise block), calls ComputeBackgroundOccupancyPercent with the given
// arguments, and reports success (prints nothing, computed and returned
// normally) via a sentinel on stdout. The parent inspects how the child died.
int runRejectionChild(unsigned int target_percent, unsigned int staged_percent)
{
	unsigned int result = FTL::ComputeBackgroundOccupancyPercent(target_percent, staged_percent, /*stream_id*/ 0);
	// Not unreachable here: unlike the other fork-based tests in this suite,
	// BOTH outcomes (diagnosed-and-exited vs. returned normally) are expected,
	// in different scenarios below. _exit() skips stdio flushing (unlike
	// exit(), which PRINT_ERROR itself uses), so this printf needs an explicit
	// flush or the parent reads an empty pipe for every scenario that reaches
	// this line.
	std::printf("REACHED_SUCCESS result=%u\n", result);
	std::fflush(stdout);
	return 0;
}

// Runs ComputeBackgroundOccupancyPercent in a forked child with /dev/null on
// stdin, and reports whether it diagnosed-and-exited (PRINT_ERROR) or returned
// normally, plus its stdout.
struct ChildOutcome
{
	bool diagnosed = false;
	std::string stdout_text;
};

ChildOutcome runInChild(unsigned int target_percent, unsigned int staged_percent)
{
	int pipefd[2];
	if (pipe(pipefd) != 0) {
		check(false, "pipe()");
		return {};
	}
	pid_t pid = fork();
	if (pid == 0) {
		::close(pipefd[0]);
		::dup2(pipefd[1], STDOUT_FILENO);
		::dup2(pipefd[1], STDERR_FILENO);
		FILE* devnull = std::freopen("/dev/null", "r", stdin);
		(void)devnull;
		_exit(runRejectionChild(target_percent, staged_percent));
	}
	::close(pipefd[1]);
	std::string out;
	char buf[4096];
	ssize_t n;
	while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
	::close(pipefd[0]);
	int status = 0;
	::waitpid(pid, &status, 0);

	ChildOutcome outcome;
	outcome.stdout_text = out;
	const bool exited_nonzero = WIFEXITED(status) != 0 && WEXITSTATUS(status) != 0;
	const bool reached_success = out.find("REACHED_SUCCESS") != std::string::npos;
	outcome.diagnosed = exited_nonzero && !reached_success;
	return outcome;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;

	// Staged exactly 0: background equals the full target, for every target --
	// this is the ONLY case every current production caller ever exercises.
	for (unsigned int target : {0u, 5u, 50u, 100u}) {
		check(FTL::ComputeBackgroundOccupancyPercent(target, /*staged*/ 0, /*stream_id*/ 0) == target,
			"staged 0%: background equals the full " + std::to_string(target) + "% target");
	}

	// Staged strictly less than target: background is the documented remainder.
	check(FTL::ComputeBackgroundOccupancyPercent(50, 20, 0) == 30,
		"staged 20% of a 50% target: background is exactly the 30% remainder");
	check(FTL::ComputeBackgroundOccupancyPercent(100, 1, 0) == 99,
		"staged 1% of a 100% target: background is exactly the 99% remainder");

	// Staged state exactly equal to target: background is exactly zero, and
	// this is NOT a rejection -- fully-staged-with-nothing-left-for-background
	// is a legitimate, supported configuration (REQUIRED TARGETED TESTS:
	// "Staged state exactly equal to target").
	{
		ChildOutcome o = runInChild(40, 40);
		check(!o.diagnosed, "staged == target (40% == 40%) is accepted, not rejected");
		check(o.stdout_text.find("result=0") != std::string::npos,
			"staged == target: the computed background occupancy is exactly 0%, "
			"detail: " + o.stdout_text);
	}
	{
		ChildOutcome o = runInChild(0, 0);
		check(!o.diagnosed, "staged == target at the zero/zero boundary is accepted");
		check(o.stdout_text.find("result=0") != std::string::npos,
			"0% staged of a 0% target: background is 0%, detail: " + o.stdout_text);
	}

	// Staged application state greater than target: REJECTED with a diagnostic,
	// never silently clamped (REQUIRED TARGETED TESTS: "Staged application
	// state greater than target").
	{
		ChildOutcome o = runInChild(30, 31);
		check(o.diagnosed,
			"staged 31% exceeding a 30% target is rejected with a diagnostic, not clamped, "
			"detail: " + o.stdout_text);
	}
	{
		ChildOutcome o = runInChild(0, 1);
		check(o.diagnosed,
			"staged 1% of a 0% target (fully background, zero staging room) is rejected, "
			"detail: " + o.stdout_text);
	}
	{
		ChildOutcome o = runInChild(50, 100);
		check(o.diagnosed,
			"staged 100% of a 50% target is rejected -- not double-counted, not overfilled, "
			"detail: " + o.stdout_text);
	}

	if (failures) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	} else {
		std::cout << "RESULT: PASS" << std::endl;
	}
	return failures ? 1 : 0;
}
