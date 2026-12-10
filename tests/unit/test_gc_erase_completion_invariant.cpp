// An erase completion for an untracked block must fail loudly, not silently.
//
// N-44's crash was the second of two completions for one block reaching
//
//     Ongoing_erase_operations.erase(Ongoing_erase_operations.find(block))
//
// with find() == end().  erase(end()) is undefined; libc++ walked the tree
// sentinel and faulted at address 0x1, two subsystems away from the mistake.
//
// Stage 6B.14 fixed the cause -- the wrong address was being marked, so a second
// erase was created for a block already erasing -- and added a completion-side
// guard as defence in depth.  The stage's own regression asserts that guard
// never fires in valid execution, which proves the cause is gone but says
// nothing about whether the guard works.  This test is the other half: it
// deliberately constructs the violation and proves the guard turns it into a
// controlled, diagnosable stop rather than undefined behaviour.
//
// HOW IT REACHES THE PRODUCTION PATH.  GCAndWLUnitBase::handleTransactionServiced-
// SignalFromPHY is a protected static member, so a derived probe can name it;
// nothing is reimplemented and no helper is substituted.  The probe is
// constructed with a real FlashBlockManagerMultiStream so the handler's first
// action -- indexing plane_manager by the transaction's address -- is genuine.
// SetupTriggers() is deliberately not called: that is where the PHY signal is
// connected, and this test invokes the handler directly rather than through a
// simulated completion.
//
// WHY A SUBPROCESS.  The repository's PRINT_ERROR writes to stderr and calls
// exit(1), so the guard firing ends the process by design.  The parent re-execs
// this binary with --violate, then asserts on how the child died: it must exit
// normally with status 1 and the invariant message, and must NOT be killed by a
// signal.  "Not signalled" is the assertion that distinguishes a controlled
// failure from the segfault the old code produced -- checking only for a
// non-zero exit would pass on a crash too.
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "GCAndWLUnitBase.h"
#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerBase.h"
#include "NVMTransactionFlashER.h"
#include "PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::GCAndWLUnitBase;
using SSD_Components::NVMTransactionFlashER;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER GCAndWLUnitBase::handleTransactionServicedSignalFromPHY "
	"untracked_erase_completion_fails_explicitly";

// A phrase from the production diagnostic, not from this test.
const char* const kExpectedDiagnostic = "no erase was recorded as being in flight";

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

const unsigned int kChannels = 1;
const unsigned int kChips = 1;
const unsigned int kDies = 1;
const unsigned int kPlanes = 2;
const unsigned int kBlocks = 64;
const unsigned int kPages = 16;

// Exposes the protected static completion handler so the real production
// function is the one under test.
class GcProbe : public GCAndWLUnitBase
{
public:
	GcProbe(SSD_Components::FlashBlockManagerBase* fbm, SSD_Components::DeviceStats& stats)
		: GCAndWLUnitBase("gc.erase.invariant", nullptr, fbm, nullptr, nullptr,
		                  GC_Block_Selection_Policy_Type::GREEDY,
		                  /*gc_threshold*/ 0.05, /*preemptible_gc_enabled*/ false,
		                  /*gc_hard_threshold*/ 0.005,
		                  kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		                  /*sector_no_per_page*/ 8, /*use_copyback*/ false,
		                  /*rho*/ 0.0, /*max_ongoing_gc_reqs_per_plane*/ 1,
		                  /*dynamic_wearleveling_enabled*/ false,
		                  /*static_wearleveling_enabled*/ false,
		                  /*static_wearleveling_threshold*/ 100, /*seed*/ 1,
		                  stats) {}

	using GCAndWLUnitBase::handleTransactionServicedSignalFromPHY;

	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override {}
};

// The child half: build the violation and hand it to the production handler.
int runViolation()
{
	SSD_Components::DeviceStats stats;
	SSD_Components::FlashBlockManagerMultiStream fbm(
		/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
		/*total_concurrent_streams_no*/ 1,
		kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
	GcProbe probe(&fbm, stats);

	// A block on a non-zero plane that no erase was ever registered for.  The
	// set starts empty, so membership is absent by construction rather than by
	// having been removed -- the same state the second of two completions saw.
	PhysicalPageAddress untracked(/*channel*/ 0, /*chip*/ 0, /*die*/ 0,
	                              /*plane*/ 1, /*block*/ 9, /*page*/ 0);
	NVMTransactionFlashER erase(Transaction_Source_Type::GC_WL, /*stream*/ 0, untracked);

	GcProbe::handleTransactionServicedSignalFromPHY(&probe, &erase);

	// Only reachable if the guard did not fire.  Distinct exit code so the
	// parent can tell "guard missing" from "guard fired".
	std::cerr << "GUARD-DID-NOT-FIRE" << std::endl;
	return 3;
}

}  // namespace

int main(int argc, char** argv)
{
	if (argc > 1 && std::strcmp(argv[1], "--violate") == 0) {
		return runViolation();
	}

	std::cout << kTrigger << std::endl;
	std::cout.flush();

	int err_pipe[2];
	if (pipe(err_pipe) != 0) {
		std::cout << "  FAIL  could not create a pipe for the child's stderr" << std::endl;
		std::cout << "RESULT: FAIL" << std::endl;
		return 1;
	}

	const pid_t pid = fork();
	if (pid < 0) {
		std::cout << "  FAIL  could not fork the violation child" << std::endl;
		std::cout << "RESULT: FAIL" << std::endl;
		return 1;
	}

	if (pid == 0) {
		// PRINT_ERROR performs a std::cin.get() before exiting, so the child
		// must see EOF on stdin or it would block forever.
		const int devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0) { dup2(devnull, STDIN_FILENO); }
		dup2(err_pipe[1], STDERR_FILENO);
		close(err_pipe[0]);
		close(err_pipe[1]);
		execl(argv[0], argv[0], "--violate", static_cast<char*>(nullptr));
		_exit(127);
	}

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
		"the untracked completion does NOT kill the process with a signal -- this is "
		"the assertion that separates a controlled failure from the SIGSEGV the "
		"unguarded erase(end()) produced",
		WIFSIGNALED(status) ? ("killed by signal " + std::to_string(WTERMSIG(status))) : "");

	check(WIFEXITED(status),
		"the child exits normally rather than terminating abnormally");

	check(WIFEXITED(status) && WEXITSTATUS(status) != 127,
		"the violation child actually ran (exec succeeded)");

	check(WIFEXITED(status) && WEXITSTATUS(status) != 3,
		"the guard fired -- execution did not fall through past the membership "
		"check into the rest of the erase-completion path",
		captured.find("GUARD-DID-NOT-FIRE") != std::string::npos
			? "the handler returned normally instead of failing" : "");

	check(WIFEXITED(status) && WEXITSTATUS(status) == 1,
		"the child fails with the repository's error exit status 1",
		WIFEXITED(status) ? ("exit " + std::to_string(WEXITSTATUS(status))) : "");

	check(captured.find("ERROR:") != std::string::npos,
		"the failure is reported through the repository's own error mechanism");

	check(captured.find(kExpectedDiagnostic) != std::string::npos,
		"the diagnostic names the invariant that was violated, so the failure is "
		"attributable rather than generic",
		captured.substr(0, 300));

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
