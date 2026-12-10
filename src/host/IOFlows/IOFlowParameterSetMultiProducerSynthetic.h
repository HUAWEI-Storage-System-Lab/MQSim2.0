#ifndef IOFLOWPARAMETERSETMULTIPRODUCERSYNTHETIC_H
#define IOFLOWPARAMETERSETMULTIPRODUCERSYNTHETIC_H

#include <cstdint>
#include <string>
#include <vector>
#include "IOFlowParameterSet.h"
#include "../../utils/DistributionTypes.h"

namespace Host_Components
{
	/* One logical producer inside a MultiProducer_Synthetic flow's single, shared
	 * physical stream (P2.4 FDP multi-producer generator, Stage A).
	 *
	 * Producers are NOT required to be disjoint: LBA_Range_Start_Offset/
	 * LBA_Range_Length_Sectors are a configuration convenience (so a producer can
	 * be declared as "the sequential region" or "the random region"), not an
	 * enforced non-overlap invariant -- the accepted architecture explicitly
	 * requires overlapping ranges to remain expressible, for the Figure-5-style
	 * overwrite/invalidation foundation this stage lays (see
	 * IOFlowMultiProducerSynthetic's own file comment for what Stage A does and
	 * does not yet exercise).
	 *
	 * Request_Quota is an EXACT count, not a probabilistic weight: the scheduler
	 * (IOFlowMultiProducerSynthetic::pickProducer) is a deterministic, static
	 * weighted round-robin keyed on this value, so a producer with quota 90 is
	 * picked exactly 90 times over the flow's life, never approximately. */
	struct MultiProducerSpec
	{
		std::string Producer_Id;                  // stable diagnostic label, e.g. "seq", "rnd"

		// Relative to the OWNING FLOW's own [Start,End) logical window -- never an
		// absolute device LBA. Resolved to absolute LHA once in
		// IOFlowMultiProducerSynthetic's constructor, where it is also validated to
		// fit entirely inside that window (PRINT_ERROR, not silently clamped).
		uint64_t LBA_Range_Start_Offset{ 0 };
		uint64_t LBA_Range_Length_Sectors{ 0 };    // 0 is invalid and rejected

		Utils::Address_Distribution_Type Address_Distribution{ Utils::Address_Distribution_Type::RANDOM_UNIFORM };
		Utils::Request_Size_Distribution_Type Request_Size_Distribution{ Utils::Request_Size_Distribution_Type::FIXED };
		unsigned int Average_Request_Size{ 0 };    // sectors
		unsigned int Variance_Request_Size{ 0 };   // sectors; only consulted for NORMAL
		bool Generated_Aligned_Addresses{ false };
		unsigned int Address_Alignment_Unit{ 1 };

		// Three independent seed roles per the accepted experimental contract: this
		// producer's own address-generation seed and its own size-generation seed.
		// The scheduler's own producer-selection sequencing needs no seed at all --
		// it is a deterministic, weight-driven algorithm, not a random draw (see
		// pickProducer's own comment) -- so there is no fourth, scheduler-level seed
		// field here.
		int Address_Seed{ 0 };
		int Size_Seed{ 0 };

		unsigned int Request_Quota{ 0 };           // EXACT request-count budget; 0 is invalid

		// A valid USERIO placement handle in [0, MAXPIDS_] for FDP-enabled devices
		// (confirmed via FlashBlockManagerFDP::validateFDPInfo, never re-validated
		// here -- this flow does not duplicate that check, it relies on the
		// existing one firing if a producer is misconfigured). For a conventional
		// (NoFDP) device these two fields are parsed but never read by any block
		// manager, matching FlashBlockManagerMultiStream's own lack of any RUH
		// concept.
		uint16_t FDP_Reclaim_Group_Identifier{ 0 };
		uint16_t FDP_Placement_Handle{ 0 };

		// Preparation/measurement ordering (Stage B1), NOT a scheduling weight.
		// Default 0 means "every producer is in the same phase", which is
		// exactly Stage A's behaviour and every existing Stage A fixture (no
		// <Phase> element parses to 0 here) -- so this field is purely additive.
		// A producer in phase P+1 is never picked by the scheduler until every
		// producer in phase <=P has both exhausted its quota and fully drained
		// (every one of its generated requests has been serviced); see
		// IOFlowMultiProducerSynthetic::pickProducer for the exact gate.
		unsigned int Phase{ 0 };
	};
}

class IOFlowParameterSetMultiProducerSynthetic : public IOFlowParameterSet
{
public:
	IOFlowParameterSetMultiProducerSynthetic() { this->Type = Flow_Type::MULTI_PRODUCER_SYNTHETIC; }

	Utils::Request_Generator_Type Synthetic_Generator_Type{ Utils::Request_Generator_Type::QUEUE_DEPTH };
	unsigned int Average_No_of_Reqs_in_Queue{ 1 };
	sim_time_type Stop_Time{ 0 };

	/* Deliberately NOT a separately-configured field: Total_Requests_To_Generate
	 * is computed as the sum of every producer's own Request_Quota, once, in
	 * DeserializeFromXml, and used as the single source of truth everywhere else
	 * (IOFlowBase's own total_requests_to_be_generated, progress reporting).
	 * Per the accepted contract ("reject inconsistent producer quotas instead of
	 * silently renormalizing them"), there is no second, independently-configured
	 * total for this one to disagree with -- the two numbers cannot drift apart
	 * because only one of them is ever read from the workload file. */
	unsigned int Total_Requests_To_Generate{ 0 };

	std::vector<Host_Components::MultiProducerSpec> Producers;

	void DeserializeFromXml(rapidxml::xml_node<>* node);
};

#endif // !IOFLOWPARAMETERSETMULTIPRODUCERSYNTHETIC_H
