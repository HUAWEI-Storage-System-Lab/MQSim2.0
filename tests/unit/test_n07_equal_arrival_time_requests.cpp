// Requests that arrive at exactly the same simulated instant are distinct
// outstanding commands, and the host's software request queue keeps every one
// of them.
//
// WHY THIS TEST EXISTS (N-07).  `IOFlowBase::nvme_software_request_queue` used
// to be declared `std::unordered_map<sim_time_type, HostIORequest*>`.  Read
// literally -- a map from a time to a request -- that declaration says two
// requests arriving at the same instant cannot both be outstanding, because they
// would collide on one key.  The declaration was wrong about itself: the key was
// never a time.  It is the command identifier the request was submitted under,
// drawn from the flow's `available_command_ids` set and echoed back by the
// device in `CompletionQueueEntry::Command_Identifier`.
//
// So the repair was a type, not an algorithm, and this test is the behavioural
// half of the evidence: it pins what the queue must actually do with equal
// arrival times, so that the type can never drift back to one that claims
// otherwise.  `test_n07_request_queue_key_type.cpp` is the structural half and
// is the arm that discriminates against the parent revision; this one passes
// before and after, which is the point -- the repair changed no behaviour, and
// a behavioural difference here would itself be the defect.
//
// WHAT IS DRIVEN.  A real `IOFlowBase`, admitted through the submission-side
// bookkeeping and retired through `nvmeConsumeIoRequest`, the production
// completion entry point.  Nothing about the completion algorithm is restated.
//
// THE CONTRACT ESTABLISHED HERE
//   * Two legitimate requests CAN carry exactly the same arrival time, and both
//     must survive as separate outstanding commands.
//   * Identity comes from the command identifier, never from the arrival time.
//     Equal-time requests get distinct identifiers; the arrival time is carried
//     as data and is never a key.
//   * Order among equal-time requests is the order they were admitted, which is
//     the order identifiers are handed out -- lowest free identifier first, from
//     an ordered set.  The queue itself imposes no order: it is an identity map,
//     and completions may be delivered in any order.
//   * Each request is issued once and completed once.  Completing one member of
//     an equal-time group must leave its siblings outstanding and owned.

#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "IOFlowBase.h"
#include "../sim/Engine.h"
#include "Host_Interface_Defs.h"

using Host_Components::IOFlowBase;
using Host_Components::HostIORequest;
using Host_Components::Host_IO_Request_Type;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowBase equal_arrival_times_are_distinct_commands";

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

// Admits requests the way submitIoRequest does -- take the lowest free command
// identifier, record the request under it -- and delivers completions through
// the production entry point.  The arrival time is a parameter here precisely
// because it is the thing under test.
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
		// The completion path ends by announcing progress, and the first
		// milestone is reachable at zero.  Pushed out of range so the console
		// pointer, which is null here, is never called.  Completion logic itself
		// is untouched.
		next_progress_step = 1000;
	}

	HostIORequest* GenerateNextRequest() override { return nullptr; }
	void GetStatistics(Utils::WorkloadStatistics&) override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}

	host_command_identifier_type Admit(sim_time_type arrival_time,
	                                   Host_IO_Request_Type type, LHA_type lba)
	{
		const host_command_identifier_type command_identifier = *available_command_ids.begin();
		available_command_ids.erase(available_command_ids.begin());
		HostIORequest* request = new HostIORequest();
		request->Arrival_time = arrival_time;
		request->Enqueue_time = arrival_time;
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

	// nvmeConsumeIoRequest takes ownership of the entry and deletes it, exactly
	// as the NVMe path hands one over.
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

	std::size_t Outstanding() const { return nvme_software_request_queue.size(); }
	std::size_t FreeIdentifiers() const { return available_command_ids.size(); }
	unsigned int Serviced() const { return STAT_serviced_request_count; }
	bool IdentifierIsFree(host_command_identifier_type id) const
	{
		return available_command_ids.count(id) != 0;
	}
	HostIORequest* Peek(host_command_identifier_type id) const
	{
		return findOutstandingRequest(id);
	}
	sim_time_type ArrivalOf(host_command_identifier_type id) const
	{
		HostIORequest* r = findOutstandingRequest(id);
		return r == nullptr ? 0 : r->Arrival_time;
	}
};

std::string join(const std::vector<host_command_identifier_type>& v)
{
	std::string s;
	for (std::size_t i = 0; i < v.size(); ++i) {
		s += (i ? "," : "") + std::to_string(v[i]);
	}
	return s;
}

}  // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;

	const sim_time_type T = 1234567;

	// ---- 1. one request at T --------------------------------------------------
	{
		ProbeFlow flow;
		const host_command_identifier_type id = flow.Admit(T, Host_IO_Request_Type::READ, 0);
		check(flow.Outstanding() == 1, "one request at T: it is outstanding");
		check(flow.ArrivalOf(id) == T, "one request at T: its arrival time is carried unchanged");
		flow.Deliver(id);
		check(flow.Outstanding() == 0, "one request at T: it retires on its completion");
		check(flow.Serviced() == 1, "one request at T: serviced exactly once");
	}

	// ---- 2. two requests at exactly T -----------------------------------------
	{
		ProbeFlow flow;
		const host_command_identifier_type a = flow.Admit(T, Host_IO_Request_Type::READ, 0);
		const host_command_identifier_type b = flow.Admit(T, Host_IO_Request_Type::WRITE, 64);
		check(a != b, "two at T: they are given distinct command identifiers",
		      "a=" + std::to_string(a) + " b=" + std::to_string(b));
		check(flow.Outstanding() == 2, "two at T: BOTH survive as outstanding commands");
		check(flow.ArrivalOf(a) == T && flow.ArrivalOf(b) == T,
		      "two at T: both carry the same arrival time, which is data and not a key");
		HostIORequest* const b_request = flow.Peek(b);
		flow.Deliver(a);
		check(flow.Outstanding() == 1, "two at T: completing one retires only that one");
		check(flow.Peek(b) == b_request,
		      "two at T: the sibling is untouched and still owned by the queue");
		check(flow.Peek(a) == nullptr, "two at T: the completed one is gone");
		check(flow.IdentifierIsFree(a) && !flow.IdentifierIsFree(b),
		      "two at T: only the completed identifier returns to the free set");
		flow.Deliver(b);
		check(flow.Outstanding() == 0 && flow.Serviced() == 2,
		      "two at T: each is serviced exactly once");
	}

	// ---- 3. eight requests at exactly T ---------------------------------------
	{
		ProbeFlow flow;
		const std::size_t free_before = flow.FreeIdentifiers();
		std::vector<host_command_identifier_type> ids;
		for (int i = 0; i < 8; ++i) {
			ids.push_back(flow.Admit(T, i % 2 ? Host_IO_Request_Type::WRITE
			                                  : Host_IO_Request_Type::READ, i * 64));
		}
		check(std::set<host_command_identifier_type>(ids.begin(), ids.end()).size() == ids.size(),
		      "eight at T: every identifier is distinct", join(ids));
		check(flow.Outstanding() == 8, "eight at T: all eight are outstanding at once",
		      "outstanding=" + std::to_string(flow.Outstanding()));

		// Ownership: eight slots, eight different requests.  One request reachable
		// from two slots would be a double free the moment both retire.
		std::set<const HostIORequest*> owned;
		for (std::size_t i = 0; i < ids.size(); ++i) {
			owned.insert(flow.Peek(ids[i]));
		}
		check(owned.size() == ids.size() && owned.count(nullptr) == 0,
		      "eight at T: each slot owns a different live request, none shared and none null",
		      "distinct requests=" + std::to_string(owned.size()));

		// The admission order is the identifier order: lowest free identifier
		// first, out of an ordered set.  That is the whole of the equal-time
		// order contract -- the queue itself imposes none.
		bool ascending = true;
		for (std::size_t i = 1; i < ids.size(); ++i) {
			ascending = ascending && ids[i - 1] < ids[i];
		}
		check(ascending, "eight at T: identifiers are handed out in admission order", join(ids));

		// Retire them in an order unrelated to admission: the queue is an identity
		// map and must not care.
		const std::size_t order[8] = {5, 0, 7, 2, 6, 1, 4, 3};
		for (std::size_t k = 0; k < 8; ++k) {
			const host_command_identifier_type id = ids[order[k]];
			HostIORequest* const before = flow.Peek(id);
			check(before != nullptr, "eight at T: request " + std::to_string(id)
			      + " is still owned when its completion arrives");
			flow.Deliver(id);
			check(flow.Outstanding() == 7 - k,
			      "eight at T: exactly one request retires per completion",
			      "after " + std::to_string(k + 1) + " completions, outstanding="
			      + std::to_string(flow.Outstanding()));
		}
		check(flow.Serviced() == 8, "eight at T: eight serviced, none twice and none lost");
		check(flow.Outstanding() == 0, "eight at T: the queue is empty, so nothing is still owned");
		check(flow.FreeIdentifiers() == free_before,
		      "eight at T: every identifier came back exactly once, so no slot leaked and none "
		      "was returned twice",
		      "free before=" + std::to_string(free_before)
		      + " after=" + std::to_string(flow.FreeIdentifiers()));
	}

	// ---- 4. T, T, T+1 ---------------------------------------------------------
	{
		ProbeFlow flow;
		const host_command_identifier_type a = flow.Admit(T, Host_IO_Request_Type::READ, 0);
		const host_command_identifier_type b = flow.Admit(T, Host_IO_Request_Type::READ, 64);
		const host_command_identifier_type c = flow.Admit(T + 1, Host_IO_Request_Type::WRITE, 128);
		check(flow.Outstanding() == 3, "T,T,T+1: a tie and a later arrival coexist");
		check(flow.ArrivalOf(a) == T && flow.ArrivalOf(b) == T && flow.ArrivalOf(c) == T + 1,
		      "T,T,T+1: each arrival time is preserved exactly, with no nudge to separate keys");
		flow.Deliver(c);
		check(flow.Outstanding() == 2,
		      "T,T,T+1: retiring the later arrival leaves the tied pair intact");
		flow.Deliver(b);
		flow.Deliver(a);
		check(flow.Outstanding() == 0 && flow.Serviced() == 3,
		      "T,T,T+1: all three serviced exactly once");
	}

	// ---- 5. equal-time requests in two different flows ------------------------
	{
		ProbeFlow first;
		ProbeFlow second;
		const host_command_identifier_type a = first.Admit(T, Host_IO_Request_Type::READ, 0);
		const host_command_identifier_type b = second.Admit(T, Host_IO_Request_Type::READ, 0);
		check(a == b, "two flows: each flow allocates identifiers from its own set, so the "
		              "same identifier is live in both at once",
		      "a=" + std::to_string(a) + " b=" + std::to_string(b));
		check(first.Outstanding() == 1 && second.Outstanding() == 1,
		      "two flows: one queue per flow, so neither can shadow the other");
		HostIORequest* const b_request = second.Peek(b);
		first.Deliver(a);
		check(first.Outstanding() == 0 && second.Outstanding() == 1,
		      "two flows: completing in one flow does not retire the other flow's request");
		check(second.Peek(b) == b_request, "two flows: the other flow still owns its own request");
		second.Deliver(b);
		check(first.Serviced() == 1 && second.Serviced() == 1,
		      "two flows: each flow services exactly its own request");
	}

	// ---- 6. the arrival time is never consulted as an identity ----------------
	{
		ProbeFlow flow;
		const host_command_identifier_type a = flow.Admit(T, Host_IO_Request_Type::READ, 0);
		// A second request whose arrival time equals the FIRST request's
		// identifier, and a third whose arrival time is zero.  If anything on the
		// path confused the two dimensions, one of these would collide.
		const host_command_identifier_type b =
			flow.Admit((sim_time_type)a, Host_IO_Request_Type::READ, 64);
		const host_command_identifier_type c = flow.Admit(0, Host_IO_Request_Type::WRITE, 128);
		check(flow.Outstanding() == 3,
		      "time/identity separation: arrival times that collide with identifier values "
		      "change nothing");
		flow.Deliver(b);
		check(flow.Peek(a) != nullptr && flow.Peek(c) != nullptr,
		      "time/identity separation: the other two are untouched");
		flow.Deliver(a);
		flow.Deliver(c);
		check(flow.Outstanding() == 0 && flow.Serviced() == 3,
		      "time/identity separation: all three serviced exactly once");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
