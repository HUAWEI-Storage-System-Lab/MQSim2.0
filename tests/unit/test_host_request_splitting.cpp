// A5.1 / Phase 3: oversized host requests are split in the common host layer, and
// the logical parent completes exactly once, after every physical child settles.
//
// THE DEFECT.  Both host encoders write the transfer length as
// ((uint16_t)LBA_count) & 0xffff and both device decoders use that value DIRECTLY
// as sizeInSectors, so a 70,000-sector request encoded as 70000 & 0xffff = 4464
// and the device serviced 4,464 sectors while the host reported 35.84 MB.  The
// field is the actual sector count, NOT NVMe's zero-based NLB, so the largest
// expressible transfer is 65535 -- 65536 encodes as zero.
//
// WHAT THIS TEST DRIVES.  Two things, at the two levels where they can be checked
// honestly:
//
//   IOFlowBase::SplitExtents    -- a pure function of (start, count, ceiling), so
//     the extent arithmetic needs no simulator at all and every boundary is
//     checkable directly.
//   IOFlowBase::deliverNvmeCompletion -- the real completion funnel, on a real
//     IOFlowBase, through a test-only subclass that admits children the way
//     submission does and hands back completion entries.  No production access
//     level is widened and no part of the completion algorithm is restated.
//
// FAULT INJECTION.  MQSim's completion entry carries a phase tag and no status, so
// there is no device failure to read.  childCompletionFailed() is the seam the
// aggregator consults; the probe overrides it to fail a chosen command, which is a
// TEST DOUBLE and not an invented device error mechanism.
//
// WHY fork().  A failed logical request cannot be expressed through the
// host-to-generator contract, so the aggregator ends the simulation through
// PRINT_ERROR rather than reporting success.  That case therefore runs in a forked
// child and the parent inspects how it died, with stdin from /dev/null because
// PRINT_ERROR calls std::cin.get() before exit().

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "IOFlowBase.h"
#include "PCIeLink.h"
#include "PCIeRootComplex.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowBase;
using Host_Components::HostIORequest;
using Host_Components::Host_IO_Request_Type;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowBase oversized_request_splitting_and_aggregation";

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

// Admits children the way submission does, records what the generator was told,
// and can be asked to fail one chosen command.
/* A real root complex: settling a non-last child advances the completion-queue head,
 * which rings a doorbell through it.  Nothing is read back here -- the probe drives the
 * completion path directly -- but the pointer must be live, as it always is in a
 * simulation. */
Communication_Components::PCIeRootComplex* MakeRootComplex()
{
	Communication_Components::PCIeLink* link = new Communication_Components::PCIeLink(
		"probe.link", nullptr, nullptr);
	Communication_Components::PCIeRootComplex* rc = new Communication_Components::PCIeRootComplex(
		link, HostInterface_Types::NVME, std::vector<Communication_Components::PCIeNode*>());
	return rc;
}

class ProbeFlow : public IOFlowBase
{
public:
	ProbeFlow()
		: IOFlowBase("probe.flow", /*flow_id*/ 0, /*start_lsa*/ 0, /*end_lsa*/ 1u << 22,
			/*io_queue_id*/ 1, /*sq_size*/ 64, /*cq_size*/ 64,
			IOFlowPriorityClass::HIGH, /*stop_time*/ 0,
			/*initial_occupancy_ratio*/ 0.0, /*total_requests_to_be_generated*/ 0,
			HostInterface_Types::NVME, MakeRootComplex(), /*sata_hba*/ nullptr,
			/*enabled_logging*/ false, /*logging_period*/ 0, /*logging_file_path*/ "",
			/*fdpReclaimGroupIdentifier*/ 0, /*fdpPlacementHandle*/ 0,
			/*printPlaceHolder*/ 0, /*consolePrint*/ nullptr)
	{
		// As in test_completion_identifier_validation: keep the progress display,
		// which would call through the null console pointer, out of the way.
		next_progress_step = 1000;
	}

	HostIORequest* GenerateNextRequest() override { return nullptr; }
	void GetStatistics(Utils::WorkloadStatistics&) override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}

	// What the generator sees. Real flows look their request up before delegating,
	// so this does exactly that and records the pointer it was handed.
	void nvmeConsumeIoRequest(CompletionQueueEntry* cqe) override
	{
		notified_pointers.push_back(findOutstandingRequest(cqe->Command_Identifier));
		IOFlowBase::nvmeConsumeIoRequest(cqe);
	}

	bool childCompletionFailed(const CompletionQueueEntry* cqe) const override
	{
		return fail_command_valid && cqe->Command_Identifier == fail_command;
	}

	/* Build a split parent exactly as splitAndSubmitIoRequest does -- extents from
	 * the production function, parent state before any child can settle -- and admit
	 * each child into the software queue under its own identifier.  The parent is
	 * NOT admitted: it never goes to the device. */
	HostIORequest* StartSplit(Host_IO_Request_Type type, LHA_type lba, unsigned int sectors,
		std::vector<uint16_t>& child_ids_out)
	{
		HostIORequest* parent = new HostIORequest();
		parent->Arrival_time = 0;
		parent->Enqueue_time = 0;
		parent->Start_LBA = lba;
		parent->LBA_count = sectors;
		parent->Type = type;
		parent->IO_queue_info = 0;
		parent->Source_flow_id = 0;
		parent->Placement_Identifier.Reclaim_Group_Identifier = 0;
		parent->Placement_Identifier.placementHandle = 0;

		const std::vector<std::pair<LHA_type, unsigned int> > extents =
			IOFlowBase::SplitExtents(lba, sectors, IOFlowBase::kMaxSectorsPerHostCommand);
		SplitParentState& state = split_parents_[parent];
		state.children_total = (unsigned int)extents.size();
		state.children_outstanding = (unsigned int)extents.size();

		for (size_t i = 0; i < extents.size(); ++i) {
			HostIORequest* child = new HostIORequest();
			*child = *parent;
			child->Start_LBA = extents[i].first;
			child->LBA_count = extents[i].second;
			const uint16_t id = *available_command_ids.begin();
			available_command_ids.erase(available_command_ids.begin());
			child->IO_queue_info = id;
			child->Enqueue_time = (sim_time_type)(100 + i);   //distinct admissions
			child_to_parent_[child] = parent;
			nvme_software_request_queue.insert({(sim_time_type)id, child});
			child_ids_out.push_back(id);
		}
		return parent;
	}

	/* A request small enough for one command, recorded the way submission records
	 * it -- and with no parent/child state, which is the point of the fast path. */
	void AdmitUnsplit(HostIORequest* request, uint16_t id)
	{
		available_command_ids.erase(id);
		request->IO_queue_info = id;
		nvme_software_request_queue.insert({(sim_time_type)id, request});
	}

	// The production funnel, through a heap entry it takes ownership of.
	void Deliver(uint16_t command_identifier)
	{
		CompletionQueueEntry* cqe = new CompletionQueueEntry();
		cqe->Command_specific = 0;
		cqe->Reserved = 0;
		cqe->Command_Identifier = command_identifier;
		cqe->SQ_Head = nvme_queue_pair.Submission_queue_head;
		cqe->SQ_ID = io_queue_id;
		cqe->SF_P = 0;
		deliverNvmeCompletion(cqe);
	}

	/* The refusals happen before any child is submitted, so they can be driven
	 * directly without a PCIe root complex. */
	void Split(HostIORequest* parent) { splitAndSubmitIoRequest(parent); }

	/* The REAL entry point every generator calls.  Phase 3 closure item 1: a
	 * zero-sector READ/WRITE must be refused HERE, before submitIoRequest decides
	 * between the fast path and the split path -- not only inside
	 * splitAndSubmitIoRequest, which a zero-sector request (0 <= 65535) never reaches
	 * on its own. */
	void SubmitFastPath(HostIORequest* request) { submitIoRequest(request); }

	std::vector<HostIORequest*> notified_pointers;
	uint16_t fail_command = 0;
	bool fail_command_valid = false;

	std::size_t Outstanding() const { return nvme_software_request_queue.size(); }
	std::size_t TrackedChildren() const { return child_to_parent_.size(); }
	std::size_t TrackedParents() const { return split_parents_.size(); }
	unsigned int Serviced() const { return STAT_serviced_request_count; }
	uint64_t ChildrenGenerated() const { return STAT_child_commands_generated_; }
	uint64_t ChildrenCompleted() const { return STAT_child_commands_completed_; }
	bool IdentifierIsFree(uint16_t id) const { return available_command_ids.count(id) != 0; }
};

// ---- extent arithmetic -----------------------------------------------------

typedef std::vector<std::pair<LHA_type, unsigned int> > Extents;

bool coversExactly(const Extents& e, LHA_type start, unsigned int sectors)
{
	if (e.empty()) return false;
	unsigned long long total = 0;
	LHA_type cursor = start;
	for (size_t i = 0; i < e.size(); ++i) {
		if (e[i].first != cursor) return false;      //gap, overlap or misorder
		if (e[i].second == 0) return false;
		cursor += e[i].second;
		total += e[i].second;
	}
	return total == (unsigned long long)sectors;     //no truncation, no duplication
}

bool ascendingAndCapped(const Extents& e, unsigned int cap)
{
	for (size_t i = 0; i < e.size(); ++i) {
		if (e[i].second > cap) return false;
		if (i > 0 && !(e[i].first > e[i - 1].first)) return false;
	}
	//Maximum-sized chunks then the remainder: only the LAST may be short.
	for (size_t i = 0; i + 1 < e.size(); ++i) {
		if (e[i].second != cap) return false;
	}
	return true;
}

void extentCases()
{
	const unsigned int cap = IOFlowBase::kMaxSectorsPerHostCommand;
	check(cap == 65535u, "the command ceiling is 65535 sectors, not 65536");

	const unsigned int sizes[] = { 1u, 65534u, 65535u, 65536u, 70000u, 131070u, 150000u };
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
		const unsigned int n = sizes[i];
		const Extents e = IOFlowBase::SplitExtents(1000, n, cap);
		const bool exact = coversExactly(e, 1000, n);
		const bool shaped = ascendingAndCapped(e, cap);
		const unsigned int want_children = (n + cap - 1) / cap;
		check(exact && shaped && e.size() == want_children,
			std::to_string(n) + " sectors -> " + std::to_string(e.size())
			+ " child(ren), covering the range exactly, ascending, max-then-remainder");
	}

	// The two examples the approved design states verbatim.
	const Extents a = IOFlowBase::SplitExtents(1000, 70000, cap);
	check(a.size() == 2 && a[0].first == 1000 && a[0].second == 65535
		&& a[1].first == 66535 && a[1].second == 4465,
		"70000 at LBA 1000 -> (1000, 65535) and (66535, 4465)");
	const Extents b = IOFlowBase::SplitExtents(1000, 150000, cap);
	check(b.size() == 3 && b[0].first == 1000 && b[0].second == 65535
		&& b[1].first == 66535 && b[1].second == 65535
		&& b[2].first == 132070 && b[2].second == 18930,
		"150000 at LBA 1000 -> (1000, 65535), (66535, 65535) and (132070, 18930)");

	// A single-command request is one extent: the fast path never consults this.
	const Extents one = IOFlowBase::SplitExtents(7, 65535, cap);
	check(one.size() == 1 && one[0].first == 7 && one[0].second == 65535,
		"a request exactly at the limit is a single extent");
	check(IOFlowBase::SplitExtents(0, 0, cap).empty(),
		"zero sectors yields no extents at all");
}

// ---- aggregation -----------------------------------------------------------

void aggregationInOrder()
{
	ProbeFlow flow;
	std::vector<uint16_t> ids;
	HostIORequest* parent = flow.StartSplit(Host_IO_Request_Type::READ, 1000, 150000, ids);
	check(ids.size() == 3, "a 150000-sector read is carried by three physical children");
	check(flow.Outstanding() == 3 && flow.TrackedParents() == 1,
		"three children are outstanding and one logical parent is tracked");

	flow.Deliver(ids[0]);
	check(flow.notified_pointers.empty(), "the first child does NOT complete the parent");
	flow.Deliver(ids[1]);
	check(flow.notified_pointers.empty(), "nor does the second");
	flow.Deliver(ids[2]);
	check(flow.notified_pointers.size() == 1,
		"the LAST child completes the parent, exactly once");
	check(flow.notified_pointers.size() == 1 && flow.notified_pointers[0] == parent,
		"and the generator is handed the ORIGINAL HostIORequest pointer it submitted");
	check(flow.Serviced() == 1, "the logical request counts once, not three times");
	check(flow.Outstanding() == 0 && flow.TrackedChildren() == 0 && flow.TrackedParents() == 0,
		"no child, parent state or queue entry is left behind");
	for (size_t i = 0; i < ids.size(); ++i) {
		check(flow.IdentifierIsFree(ids[i]),
			"command identifier " + std::to_string(ids[i]) + " was recycled exactly once");
	}
}

void aggregationOutOfOrder()
{
	ProbeFlow flow;
	std::vector<uint16_t> ids;
	HostIORequest* parent = flow.StartSplit(Host_IO_Request_Type::WRITE, 2048, 131070, ids);
	check(ids.size() == 2, "a 131070-sector write is carried by two children");
	// Last child first: completion order is independent of submission order.
	flow.Deliver(ids[1]);
	check(flow.notified_pointers.empty(),
		"completing the LAST child first does not complete the parent");
	flow.Deliver(ids[0]);
	check(flow.notified_pointers.size() == 1 && flow.notified_pointers[0] == parent,
		"out-of-order children still produce exactly one parent completion, same pointer");
	check(flow.Serviced() == 1, "and still one logical request");
}

void multipleParentsInterleaved()
{
	ProbeFlow flow;
	std::vector<uint16_t> a_ids, b_ids;
	HostIORequest* a = flow.StartSplit(Host_IO_Request_Type::READ, 1000, 70000, a_ids);
	HostIORequest* b = flow.StartSplit(Host_IO_Request_Type::READ, 500000, 70000, b_ids);
	check(flow.TrackedParents() == 2, "two split parents are in flight at once");
	// Interleave their children.
	flow.Deliver(a_ids[0]);
	flow.Deliver(b_ids[0]);
	check(flow.notified_pointers.empty(), "neither parent completes on its first child");
	flow.Deliver(b_ids[1]);
	check(flow.notified_pointers.size() == 1 && flow.notified_pointers[0] == b,
		"the parent whose children all settled completes first, by its own pointer");
	flow.Deliver(a_ids[1]);
	check(flow.notified_pointers.size() == 2 && flow.notified_pointers[1] == a,
		"and the other completes independently, with its own pointer");
	check(flow.Serviced() == 2, "two logical requests, four physical commands");
}

void unsplitFastPath()
{
	ProbeFlow flow;
	// Admitted directly, with no parent/child state: the pre-splitting route.
	HostIORequest* request = new HostIORequest();
	request->Arrival_time = 0; request->Enqueue_time = 0;
	request->Start_LBA = 64; request->LBA_count = 8;
	request->Type = Host_IO_Request_Type::READ;
	request->Source_flow_id = 0;
	request->Placement_Identifier.Reclaim_Group_Identifier = 0;
	request->Placement_Identifier.placementHandle = 0;
	const uint16_t id = 5;
	request->IO_queue_info = id;
	flow.AdmitUnsplit(request, id);
	flow.Deliver(id);
	check(flow.notified_pointers.size() == 1 && flow.notified_pointers[0] == request,
		"an unsplit request completes through the original path, with its own pointer");
	check(flow.TrackedParents() == 0 && flow.TrackedChildren() == 0,
		"and allocates no parent/child aggregation state");
	check(flow.ChildrenGenerated() == 0, "no physical child command is counted for it");
}

int runFailureChild(bool write, unsigned int which_fails)
{
	ProbeFlow flow;
	std::vector<uint16_t> ids;
	flow.StartSplit(write ? Host_IO_Request_Type::WRITE : Host_IO_Request_Type::READ,
		1000, 150000, ids);
	flow.fail_command = ids[which_fails];
	flow.fail_command_valid = true;
	// Every child is delivered, including those after the failure: none is cancelled.
	for (size_t i = 0; i < ids.size(); ++i) {
		flow.Deliver(ids[i]);
	}
	// Unreachable: the aggregator must not report a failed request as success.
	std::printf("REACHED_SUCCESS children_completed=%llu notified=%zu\n",
		(unsigned long long)flow.ChildrenCompleted(), flow.notified_pointers.size());
	return 0;
}

void failureCases()
{
	// A failed child must not become a silent success. The aggregator ends the
	// simulation, so the case is observed through a forked child.
	for (int write = 0; write < 2; ++write) {
		int pipefd[2];
		if (pipe(pipefd) != 0) { check(false, "pipe()"); return; }
		pid_t pid = fork();
		if (pid == 0) {
			::close(pipefd[0]);
			::dup2(pipefd[1], STDOUT_FILENO);
			::dup2(pipefd[1], STDERR_FILENO);
			FILE* devnull = std::freopen("/dev/null", "r", stdin);
			(void)devnull;
			_exit(runFailureChild(write != 0, /*which_fails*/ 1));
		}
		::close(pipefd[1]);
		std::string out;
		char buf[4096];
		ssize_t n;
		while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
		::close(pipefd[0]);
		int status = 0;
		::waitpid(pid, &status, 0);

		const bool exited = WIFEXITED(status) != 0;
		const bool silent_success = out.find("REACHED_SUCCESS") != std::string::npos;
		const std::string kind = write ? "WRITE" : "READ";
		check(exited && WEXITSTATUS(status) == 1 && !silent_success,
			"a failed child fails the logical " + kind
			+ ": the run stops with a diagnostic instead of reporting success");
		check(out.find("physical commands failed") != std::string::npos,
			"the " + kind + " diagnostic names the failed physical command count");
		// Every child was delivered before the aggregate verdict was reached.
		check(out.find("3 physical commands") != std::string::npos
			|| out.find("of 3 physical") != std::string::npos
			|| out.find("1 of 3") != std::string::npos,
			"the " + kind + " diagnostic shows all three children settled, none cancelled");
		if (write) {
			check(out.find("PARTIALLY MODIFIED") != std::string::npos,
				"a partially failed multi-child WRITE is reported as partially modified, "
				"with no rollback implied");
		}
	}
}

int runRefusalChild(Host_IO_Request_Type type, LHA_type lba, unsigned int sectors)
{
	ProbeFlow flow;
	HostIORequest* r = new HostIORequest();
	r->Arrival_time = 0; r->Enqueue_time = 0;
	r->Start_LBA = lba; r->LBA_count = sectors; r->Type = type;
	r->IO_queue_info = 0; r->Source_flow_id = 0;
	r->Placement_Identifier.Reclaim_Group_Identifier = 0;
	r->Placement_Identifier.placementHandle = 0;
	flow.Split(r);
	//Unreachable: each of these must be refused before a child is submitted.
	std::printf("REACHED_SUBMISSION children=%llu\n",
		(unsigned long long)flow.ChildrenGenerated());
	return 0;
}

void refusalCases()
{
	struct Case {
		const char* what;
		Host_IO_Request_Type type;
		LHA_type lba;
		unsigned int sectors;
		const char* expect;
	};
	// end_lsa_on_device is 1<<22 for the probe.
	const Case cases[] = {
		{ "an oversized TRIM is refused rather than split or truncated",
		  Host_IO_Request_Type::TRIM, 1000, 70000, "Only READ and WRITE are split" },
		{ "a zero-sector request on the splitting path is refused",
		  Host_IO_Request_Type::READ, 1000, 0, "zero sectors" },
		{ "a request whose last sector overflows the address space is refused",
		  Host_IO_Request_Type::READ, std::numeric_limits<LHA_type>::max() - 10, 70000,
		  "overflows the logical address space" },
		{ "a request reaching past the flow's address range is refused",
		  Host_IO_Request_Type::WRITE, (1u << 22) - 100, 70000,
		  "leaves the address range available to this flow" },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int pipefd[2];
		if (pipe(pipefd) != 0) { check(false, "pipe()"); return; }
		pid_t pid = fork();
		if (pid == 0) {
			::close(pipefd[0]);
			::dup2(pipefd[1], STDOUT_FILENO);
			::dup2(pipefd[1], STDERR_FILENO);
			FILE* devnull = std::freopen("/dev/null", "r", stdin);
			(void)devnull;
			_exit(runRefusalChild(cases[i].type, cases[i].lba, cases[i].sectors));
		}
		::close(pipefd[1]);
		std::string out;
		char buf[4096];
		ssize_t n;
		while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
		::close(pipefd[0]);
		int status = 0;
		::waitpid(pid, &status, 0);
		const bool refused = WIFEXITED(status) && WEXITSTATUS(status) == 1
			&& out.find("REACHED_SUBMISSION") == std::string::npos
			&& out.find(cases[i].expect) != std::string::npos;
		check(refused, cases[i].what);
	}
}

int runZeroSectorFastPathChild(Host_IO_Request_Type type)
{
	ProbeFlow flow;
	HostIORequest* r = new HostIORequest();
	r->Arrival_time = 0; r->Enqueue_time = 0;
	r->Start_LBA = 1000; r->LBA_count = 0; r->Type = type;
	r->IO_queue_info = 0; r->Source_flow_id = 0;
	r->Placement_Identifier.Reclaim_Group_Identifier = 0;
	r->Placement_Identifier.placementHandle = 0;
	// THE REAL ENTRY POINT, not Split(): 0 <= kMaxSectorsPerHostCommand, so this is
	// exactly the call every generator makes and exactly the path that let a
	// zero-sector request through unexamined before the Phase 3 closure fix.
	flow.SubmitFastPath(r);
	// Unreachable: must be refused before device submission (no queue slot taken, no
	// doorbell rung, no Enqueue_time stamped).
	std::printf("REACHED_SUBMISSION queued=%zu\n", flow.Outstanding());
	return 0;
}

void zeroSectorFastPathCases()
{
	// Phase 3 closure item 1.  Both READ and WRITE, driven through submitIoRequest
	// itself -- the dispatcher that chooses between the fast and split paths -- so
	// the test fails if the guard is ever moved back inside splitAndSubmitIoRequest
	// only, which a zero-sector request never reaches on its own.
	const struct { const char* what; Host_IO_Request_Type type; } cases[] = {
		{ "a zero-sector READ is refused on the fast-path dispatcher, before device submission",
		  Host_IO_Request_Type::READ },
		{ "a zero-sector WRITE is refused on the fast-path dispatcher, before device submission",
		  Host_IO_Request_Type::WRITE },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		int pipefd[2];
		if (pipe(pipefd) != 0) { check(false, "pipe()"); return; }
		pid_t pid = fork();
		if (pid == 0) {
			::close(pipefd[0]);
			::dup2(pipefd[1], STDOUT_FILENO);
			::dup2(pipefd[1], STDERR_FILENO);
			FILE* devnull = std::freopen("/dev/null", "r", stdin);
			(void)devnull;
			_exit(runZeroSectorFastPathChild(cases[i].type));
		}
		::close(pipefd[1]);
		std::string out;
		char buf[4096];
		ssize_t n;
		while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
		::close(pipefd[0]);
		int status = 0;
		::waitpid(pid, &status, 0);
		const bool refused_before_submission = WIFEXITED(status) && WEXITSTATUS(status) == 1
			&& out.find("REACHED_SUBMISSION") == std::string::npos
			&& out.find("transfers nothing and cannot be submitted") != std::string::npos;
		check(refused_before_submission, cases[i].what);
	}
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	extentCases();
	aggregationInOrder();
	aggregationOutOfOrder();
	multipleParentsInterleaved();
	unsplitFastPath();
	refusalCases();
	zeroSectorFastPathCases();
	failureCases();
	if (failures) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	} else {
		std::cout << "RESULT: PASS" << std::endl;
	}
	return failures ? 1 : 0;
}
