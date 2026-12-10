// Focused compile-only test: the host software request queues are keyed by a
// command identifier, not by a time.
//
// THE DEFECT (N-07).  Both host-side queues of outstanding requests were
// declared as
//
//     std::unordered_map<sim_time_type, HostIORequest*>
//
// -- `IOFlowBase::nvme_software_request_queue` and the SATA
// `NCQControlStructure::queue`.  Neither is keyed by a time.  Both are indexed
// by the command identifier the request was submitted under: a `uint16_t` taken
// from that flow's `available_command_ids` set and echoed back by the device in
// `CompletionQueueEntry::Command_Identifier`.
//
// `sim_time_type` is `uint64_t`, so every identifier round-tripped through the
// key exactly and nothing was ever lost, merged or reordered -- the defect was
// never data loss.  What it was is a coupling: the identity dimension of the
// host queues was spelled with the simulator's time scalar, in files where real
// time arithmetic happens a few lines away, and the three lookup and erase sites
// had to write `(sim_time_type)` casts over identifiers to say so.  Any future
// change to how simulated time is represented would have reached straight into
// the key type of a map that has nothing to do with time.
//
// WHAT IS ASSERTED.  Not a literal spelling -- that would only pin today's
// choice.  Each queue's key type is required to BE the command-identifier type,
// stated three independent ways: the type the request carries
// (`HostIORequest::IO_queue_info`), the type the device completes with
// (`CompletionQueueEntry::Command_Identifier`), and the type of the free-
// identifier set the key is drawn from.  A fourth assertion states the
// separation directly: the key is not the simulation-time type.
//
// The queues are `protected` / private members, so each is reached through a
// declared-but-never-instantiated probe: a `using` declaration in a derived
// class for the flow, and a qualified-id for the SATA control structure, which
// is a plain struct.  Nothing is constructed and nothing is linked -- every
// assertion is answered by the compiler.

#include <cstdint>
#include <set>
#include <type_traits>
#include <unordered_map>

#include "IOFlowBase.h"
#include "SATAHBA.h"
#include "HostIORequest.h"
#include "Host_Interface_Defs.h"
#include "Sim_Defs.h"

namespace
{
	// Abstract, declared only so the protected members can be named.  Never
	// instantiated: IOFlowBase's pure virtuals are deliberately not overridden.
	struct QueueProbe : Host_Components::IOFlowBase
	{
		using IOFlowBase::nvme_software_request_queue;
		using IOFlowBase::available_command_ids;
	};

	using NvmeQueue = decltype(QueueProbe::nvme_software_request_queue);
	using NvmeIdSet = decltype(QueueProbe::available_command_ids);
	using SataQueue = decltype(Host_Components::NCQControlStructure::queue);

	using RequestIdField = decltype(Host_Components::HostIORequest::IO_queue_info);
	using CompletionIdField = decltype(CompletionQueueEntry::Command_Identifier);

	// -- the NVMe software request queue -----------------------------------

	static_assert(std::is_same<NvmeQueue::key_type, RequestIdField>::value,
	              "IOFlowBase::nvme_software_request_queue must be keyed by the command "
	              "identifier the request carries, not by the simulation-time type");

	static_assert(std::is_same<NvmeQueue::key_type, CompletionIdField>::value,
	              "IOFlowBase::nvme_software_request_queue must be keyed by the command "
	              "identifier the device completes with, not by the simulation-time type");

	static_assert(std::is_same<NvmeQueue::key_type, NvmeIdSet::key_type>::value,
	              "IOFlowBase::nvme_software_request_queue must be keyed by the type its "
	              "keys are actually drawn from, not by the simulation-time type");

	static_assert(!std::is_same<NvmeQueue::key_type, sim_time_type>::value,
	              "IOFlowBase::nvme_software_request_queue holds command identities, so its "
	              "key must not be the simulation-time type (N-07)");

	static_assert(std::is_same<NvmeQueue::mapped_type, Host_Components::HostIORequest*>::value,
	              "the NVMe software request queue maps an identifier to the outstanding request");

	// -- the SATA native command queue -------------------------------------

	static_assert(std::is_same<SataQueue::key_type, RequestIdField>::value,
	              "NCQControlStructure::queue must be keyed by the command identifier the "
	              "request carries, not by the simulation-time type");

	static_assert(std::is_same<SataQueue::key_type, CompletionIdField>::value,
	              "NCQControlStructure::queue must be keyed by the command identifier the "
	              "device completes with, not by the simulation-time type");

	static_assert(!std::is_same<SataQueue::key_type, sim_time_type>::value,
	              "NCQControlStructure::queue holds command identities, so its key must not "
	              "be the simulation-time type (N-07)");

	static_assert(std::is_same<SataQueue::mapped_type, Host_Components::HostIORequest*>::value,
	              "the SATA native command queue maps an identifier to the outstanding request");

	// -- the two queues agree with each other, and with the named type -----

	static_assert(std::is_same<NvmeQueue::key_type, SataQueue::key_type>::value,
	              "both host software request queues identify a command the same way");

	static_assert(std::is_same<NvmeQueue::key_type, host_command_identifier_type>::value,
	              "host_command_identifier_type is the name this key type is given");
}
