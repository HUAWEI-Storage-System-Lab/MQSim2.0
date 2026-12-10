#ifndef IOFLOWMULTIPRODUCERSYNTHETIC_H
#define IOFLOWMULTIPRODUCERSYNTHETIC_H

#include <cstddef>
#include <string>
#include <vector>
#include <unordered_map>
#include "IOFlowBase.h"
#include "IOFlowParameterSetMultiProducerSynthetic.h"
#include "../../utils/RandomGenerator.h"
#include "../../utils/DistributionTypes.h"
#include "../../sim/Engine.h"

namespace SSD_Components { class FTL; class DataCacheManagerBase; }

namespace Host_Components
{
	/* P2.4 FDP multi-producer generator, Stage A.
	 *
	 * Represents multiple independent logical workload producers inside ONE
	 * physical MQSim stream, with per-request FDP placement -- the accepted
	 * architecture from the FDP experimental-contract design phase. This is the
	 * SMALLEST additive implementation of that architecture: a new, opt-in flow
	 * type, leaving IOFlowSynthetic, FlashBlockManagerFDP, AddressMappingUnitPageLevel
	 * and GC policy completely untouched. Every producer's request is still an
	 * ordinary HostIORequest flowing through the existing, unmodified host-to-flash
	 * path (HostInterfaceNVMe::segmentUserRequest, AddressMappingUnitPageLevel,
	 * FlashBlockManagerFDP/FlashBlockManagerMultiStream) -- nothing downstream of
	 * request generation needs to know a request came from a multi-producer flow.
	 *
	 * STAGE A SCOPE, STATED EXPLICITLY (not an oversight):
	 *   - Write-only. Every generated request is a WRITE; there is no read-ratio
	 *     knob. Figure 5's eventual read-side validation is out of scope here.
	 *   - STREAMING and RANDOM_UNIFORM address distributions only. RANDOM_HOTCOLD
	 *     is not implemented for a multi-producer flow in this stage.
	 *   - FIXED and NORMAL request-size distributions (mirroring IOFlowSynthetic).
	 *   - QUEUE_DEPTH generator type only -- no BANDWIDTH/inter-arrival-time model.
	 *   - Working_Set_Percentage is not supported: a producer's own LBA_Range_*
	 *     fields are the only address-scoping knob. The full flow window (as
	 *     partitioned by LogicalAddressPartitioningUnit, exactly like every other
	 *     flow type) is what producer ranges are validated against.
	 *   - Initial_Occupancy_Percentage is not specially handled; this flow's own
	 *     GetStatistics reports initial_occupancy_ratio, same as any other flow,
	 *     but Stage A's own test fixtures keep it at 0% throughout -- preconditioning
	 *     a multi-producer flow's individual producers correctly (so that initial
	 *     occupancy reflects each producer's own address/placement distribution,
	 *     not funneling to one RUH) is explicitly a LATER stage's work, per the
	 *     accepted experimental contract's Part E.
	 *   - SATA host interface is not supported (sataConsumeIoRequest is not
	 *     overridden, so a multi-producer flow under SATA gets no per-producer
	 *     serviced/byte accounting -- NVMe only for Stage A).
	 *
	 * SCHEDULING.  pickProducer() is a deterministic, static-weighted round robin
	 * (the classic smooth/nginx algorithm): each producer's EFFECTIVE weight is
	 * its own fixed Request_Quota, accumulated every pick and reset by subtracting
	 * the current total active weight when chosen. This requires O(producer count)
	 * memory and O(producer count) time per pick -- no full-run, in-memory shuffled
	 * request list, regardless of how large the total request count is. It needs
	 * NO random-number generator of its own: producer SELECTION is a pure function
	 * of the static quotas and how many picks have already happened, so it is
	 * exactly reproducible without a fourth seed role. Placement (rgi, ruh) is
	 * read from whichever producer was already chosen; it never feeds back into
	 * selection, address generation or size generation -- changing ONLY the
	 * placement handles across two otherwise-identical configurations therefore
	 * cannot change the generated sequence of producer identifiers, addresses or
	 * sizes (see tests/unit/test_fdp_multi_producer_scheduler.cpp).
	 *
	 * QUOTA CONSISTENCY.  Every producer's Request_Quota is EXACT: this class
	 * never renormalizes a quota to fit some other configured total (there is no
	 * other configured total -- see IOFlowParameterSetMultiProducerSynthetic's
	 * own comment). A producer's quota is rejected (PRINT_ERROR, at construction)
	 * if it is zero; a flow with zero producers is rejected the same way, already
	 * enforced by the parameter set's own DeserializeFromXml.
	 *
	 * CLOSED-LOOP TIMING.  Under QUEUE_DEPTH, a completed request's slot
	 * immediately triggers the next GenerateNextRequest() call (identical
	 * mechanism to IOFlowSynthetic's own nvmeConsumeIoRequest override) -- so
	 * WHEN request N is generated is placement-dependent (different RUH
	 * assignments change GC pressure, hence completion latency, hence slot-free
	 * timing), but WHICH producer/address/size request N carries is not: the
	 * scheduler and every producer's own generator read only their own counters
	 * and their own independent RandomGenerator streams, never simulated time or
	 * completion order. */
	/* Stage B2 physical-quiescence barrier.  See this class's own
	 * CheckAndRelease/pickProducer for the mechanism; summarized here:
	 * a producer's Phase now gates not only WHEN it may be picked (Stage
	 * B1, unchanged) but, for phase > 0, ALSO requires the device to have
	 * reached genuine physical quiescence -- not merely that every lower-
	 * phase host request has been serviced -- before its first request is
	 * generated. This flow registers itself as the engine's single
	 * PhaseBarrierObserver only while such a wait is outstanding, and only
	 * when more than one Phase is actually configured (see barrier_active_);
	 * with every producer at the default Phase 0, as in every Stage A/B1
	 * fixture, this is entirely inert and behaviour is byte-identical to
	 * before this change. */
	class IOFlowMultiProducerSynthetic : public IOFlowBase, public MQSimEngine::PhaseBarrierObserver
	{
	public:
		/* Stage B2 same-run phase-boundary measurement snapshot. Captured
		 * exactly once per confirmed boundary (every phase transition, plus
		 * one terminal snapshot after the last phase's own physical drain --
		 * see CheckAndRelease). All Issued-program and occupancy fields are
		 * reused, unchanged, existing counters (FTL::Statistics(),
		 * FlashBlockManagerBase::GetDeviceOccupancySummary()) -- nothing new
		 * is tracked to produce them. Per-RUH frontier state is deliberately
		 * NOT captured here: exposing it without modifying
		 * FlashBlockManagerFDP (explicitly out of scope for this change)
		 * would need a new public accessor on that class, which this change
		 * does not add. */
		struct PhaseBoundarySnapshot
		{
			unsigned int phase_from{ 0 };
			unsigned int phase_to{ 0 };
			bool terminal{ false };
			sim_time_type boundary_time{ 0 };
			uint64_t issued_user_program{ 0 };
			uint64_t issued_gc_program{ 0 };
			uint64_t issued_mapping_program{ 0 };
			uint64_t total_valid_pages{ 0 };
			uint64_t total_invalid_pages{ 0 };
			uint64_t total_free_blocks{ 0 };
			bool outstanding_work_zero{ false };
		};

		IOFlowMultiProducerSynthetic(
			const sim_object_id_type& name,
			uint16_t flow_id,
			LHA_type start_lsa_on_device,
			LHA_type end_lsa_on_device,
			uint16_t io_queue_id,
			uint16_t nvme_submission_queue_size,
			uint16_t nvme_completion_queue_size,
			IOFlowPriorityClass::Priority priority_class,
			Utils::Request_Generator_Type generator_type,
			unsigned int average_number_of_enqueued_requests,
			sim_time_type stop_time,
			unsigned int total_req_count,
			const std::vector<MultiProducerSpec>& producer_specs,
			HostInterface_Types SSD_device_type,
			Communication_Components::PCIeRootComplex* pcie_root_complex,
			SATAHBA* sata_hba,
			bool enabled_logging,
			sim_time_type logging_period,
			std::string logging_file_path,
			int printPlaceHolder,
			ConsolePrint* consolePrint,
			Host_Completion_Check_Mode host_completion_check_mode = Host_Completion_Check_Mode::POLLING,
			sim_time_type host_completion_check_delay = 0,
			sim_time_type host_request_submission_delay = 0);
		~IOFlowMultiProducerSynthetic() override;

		HostIORequest* GenerateNextRequest() override;
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
		void GetStatistics(Utils::WorkloadStatistics& stats) override;
		void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;

		// Read-only diagnostics, used directly by tests (no XML round-trip needed
		// to check scheduler/accounting correctness in-process).
		size_t ProducerCount() const noexcept { return producers_.size(); }
		const std::string& ProducerId(size_t index) const { return producers_[index].spec.Producer_Id; }
		unsigned int ProducerGeneratedCount(size_t index) const { return producers_[index].generated_count; }
		unsigned int ProducerServicedCount(size_t index) const { return producers_[index].serviced_count; }
		uint64_t ProducerWrittenBytesGenerated(size_t index) const { return producers_[index].written_bytes_generated; }
		uint64_t ProducerWrittenBytesServiced(size_t index) const { return producers_[index].written_bytes_serviced; }

		/* Stage B2 physical-quiescence barrier wiring.  Set once, after both
		 * this flow and the device exist (HostSystem::AttachStorageSubsystem,
		 * mirroring IOFlowZNS::SetZoneManager's own established pattern) --
		 * never at construction time, since the device is not built yet.
		 * Validates the device against the approved initial support
		 * envelope (Ideal_Mapping_Table=true, one-shot programming
		 * disabled, pSLC disabled, Device_Level_Data_Caching_Mode=TURNED_OFF
		 * for THIS flow's own stream) WHENEVER this flow configures more
		 * than one Phase -- PRINT_ERRORs with an explicit diagnostic rather
		 * than silently wiring a barrier that cannot correctly observe
		 * quiescence under an unsupported configuration. A flow with every
		 * producer at the default Phase 0 is unaffected: wiring is accepted
		 * unconditionally, since the barrier never engages for it anyway.
		 * `cache_manager` is the device's own single cache manager (one per
		 * device, confirmed in DataCacheManagerBase.h's own comment) --
		 * required (not optional) for a phased flow so the caching-mode
		 * check cannot be bypassed by omitting it; HostSystem::
		 * AttachStorageSubsystem's one call site always has a real one. */
		void SetFtlForPhaseBarrier(SSD_Components::FTL* ftl, SSD_Components::DataCacheManagerBase* cache_manager);

		/* MQSimEngine::PhaseBarrierObserver override -- see this class's own
		 * top comment and pickProducer for the full mechanism. */
		void CheckAndRelease() override;

		// Read-only diagnostics for the barrier/snapshot mechanism, used
		// directly by tests.
		size_t PhaseSnapshotCount() const noexcept { return phase_snapshots_.size(); }
		const PhaseBoundarySnapshot& PhaseSnapshot(size_t index) const { return phase_snapshots_[index]; }

	protected:
		void nvmeConsumeIoRequest(CompletionQueueEntry*) override;

	private:
		struct ProducerRuntime
		{
			MultiProducerSpec spec;
			LHA_type range_start{ 0 };
			LHA_type range_end_inclusive{ 0 };     // inclusive, matching IOFlowSynthetic's own convention
			LHA_type streaming_next_address{ 0 };  // only meaningful for STREAMING
			Utils::RandomGenerator* address_rng{ nullptr };
			Utils::RandomGenerator* size_rng{ nullptr }; // only constructed for NORMAL size distribution
			unsigned int remaining_quota{ 0 };
			int64_t wrr_current_weight{ 0 };
			unsigned int generated_count{ 0 };
			unsigned int serviced_count{ 0 };
			uint64_t written_bytes_generated{ 0 };
			uint64_t written_bytes_serviced{ 0 };
		};

		std::vector<ProducerRuntime> producers_;
		int64_t wrr_total_weight_{ 0 };
		Utils::Request_Generator_Type generator_type_;
		unsigned int average_number_of_enqueued_requests_;

		// Populated in GenerateNextRequest, consulted (and erased) in
		// nvmeConsumeIoRequest, so a completing request's producer can be
		// identified without re-deriving it from address/placement, which would
		// be ambiguous whenever producers share a RUH or an LBA range by design.
		std::unordered_map<HostIORequest*, size_t> request_producer_index_;

		// The deterministic scheduler itself -- see this class's own file
		// comment for the algorithm. Returns -1 once every producer's quota is
		// exhausted (the flow's own termination condition).
		int pickProducer();

		/* Stage B2 physical-quiescence barrier state. */
		SSD_Components::FTL* ftl_for_phase_barrier_{ nullptr };
		// True iff more than one distinct Phase is configured -- computed
		// once, in the constructor, from producer_specs. False for every
		// existing Stage A/B1 fixture (all Phase 0), making every method
		// below an immediate no-op in that case.
		bool barrier_active_{ false };
		unsigned int max_configured_phase_{ 0 };
		// Index 0 is unused (phase 0 is never gated); phase_released_[p] is
		// true once the barrier has confirmed quiescence for the transition
		// INTO phase p.
		std::vector<bool> phase_released_;
		bool barrier_registered_{ false };
		unsigned int pending_release_phase_{ 0 };
		bool pending_release_is_terminal_{ false };
		bool terminal_snapshot_captured_{ false };
		// The highest phase whose transition has already been released;
		// 0 initially (phase 0 needs no release). Used only to label each
		// snapshot's own phase_from/phase_to -- never consulted by the
		// barrier/eligibility logic itself, which reads phase_released_.
		unsigned int last_released_phase_{ 0 };
		std::vector<PhaseBoundarySnapshot> phase_snapshots_;

		// Shared by StartSimulation's own initial fill and by CheckAndRelease's
		// active resumption of the next phase -- see the critical requirement
		// in this stage's own design report: a released phase boundary must
		// not depend on a future host-completion event it will never receive once
		// every producer below it is already fully drained.
		void seedQueue(unsigned int count);
		// Idempotent: a second call while already registered is a no-op.
		// PRINT_ERRORs if barrier_active_ but ftl_for_phase_barrier_ was
		// never wired (a construction defect, not a workload error).
		void registerBarrierIfNeeded(unsigned int phase, bool terminal);
		void captureSnapshot(unsigned int phase_to, bool terminal);
	};
}

#endif // !IOFLOWMULTIPRODUCERSYNTHETIC_H
