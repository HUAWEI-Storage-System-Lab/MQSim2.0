#ifndef HOSTIOREQUEST_H
#define HOSTIOREQUEST_H

#include <cstdint>

#include "../sim/Sim_Defs.h"
#include "../communication/CommunicationDefinitions.h"
#include "../ssd/SSD_Defs.h"

namespace Host_Components
{
	/* TRIM is a single-range logical deallocation, NOT the full NVMe Dataset Management
	 * range-list command: one contiguous (start, length) carried in the same command dwords
	 * a read uses. See docs and the stage artifact for exactly what is and is not modelled. */
	enum class Host_IO_Request_Type { READ, WRITE, TRIM };

	/* 0/0 is this project's own existing, established
	 * convention for "no FDP placement requested", not an arbitrary
	 * default picked to silence an uninitialized-read diagnostic:
	 * IOFlowParameterSet.h's own FDPReclaimGroupIdentifier/FDPPlacementHandle
	 * already default to exactly this (`{ 0 }`), and IOFlowKVSession's own
	 * construction path already writes this literal pair explicitly for
	 * "not using FDP". Every OTHER IOFlow construction site sets both
	 * fields explicitly from its own configured FDP identifiers, so this
	 * default is only ever actually used by a flow that never does --
	 * which was previously exactly IOFlowZNS (see IOFlowZNS.cpp's
	 * own request construction): an
	 * indeterminate value there was reachable in principle even though
	 * FDP validation never reads it for a ZNS device (ZNS and FDP are
	 * mutually exclusive block-allocation schemes), and IOFlowTraceBased
	 * had the same gap until a prior fix set it explicitly instead.
	 * This default closes the gap structurally, for any current or future
	 * construction site that omits it, rather than relying on every one
	 * of them to remember to. */
	struct PlacementIdentifierType
	{
		uint16_t Reclaim_Group_Identifier = 0;
		uint16_t placementHandle = 0;
	};

	/* Every member below except Placement_Identifier (see its
	 * own type's comment) is intentionally left with NO default member
	 * initializer -- confirmed, by tracing every construction site across
	 * every IOFlow (conventional, synthetic, trace-based, ZNS, FDP, KV,
	 * MoE, multi-producer) and every consumer, to already be one of:
	 *
	 *   - ALWAYS explicitly set by the flow that constructs this request,
	 *     before it is ever returned or submitted (Arrival_time, Start_LBA,
	 *     LBA_count, Type). None of these has a safe default: zero is a
	 *     legitimate LBA/timestamp/count in the abstract, but would be
	 *     semantically WRONG (a fabricated arrival time, a fabricated
	 *     address) if a caller ever forgot to set it -- exactly the kind
	 *     of silent, hard-to-notice bug a default would hide rather than
	 *     surface. These remain the caller's own explicit responsibility.
	 *
	 *   - ALWAYS set by the single shared submission path
	 *     (IOFlowBase::submitIoRequestImmediate, and its own
	 *     waiting-queue drain counterpart) before the ONE place each is
	 *     ever read (IO_queue_info, Enqueue_time for every NVMe-routed
	 *     request; Source_flow_id, read only by SATAHBA.cpp per this
	 *     field's own comment, for every SATA-routed request) --
	 *     confirmed by tracing every read site. A per-flow construction
	 *     site may also set one of these early (IOFlowZNS/IOFlowKVSession
	 *     both set Source_flow_id at construction); that is redundant,
	 *     not required, and harmless either way. */
	class HostIORequest
	{
	public:
		sim_time_type Arrival_time;//The time that the request has been generated
		sim_time_type Enqueue_time;//The time that the request enqueued into the I/O queue
		LHA_type Start_LBA;
		unsigned int LBA_count;
		Host_IO_Request_Type Type;
		uint16_t IO_queue_info;
		uint16_t Source_flow_id;//Only used in SATA host interface
		PlacementIdentifierType Placement_Identifier;
	};
}

#endif // !HOSTIOREQUEST_H
