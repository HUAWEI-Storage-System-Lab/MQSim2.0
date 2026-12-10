#include <cmath>
#include <stdexcept>

#include "../../sim/Engine.h"
#include "../../ssd/FTL.h"
#include "../../ssd/FlashBlockManagerBase.h"
#include "../../ssd/DataCacheManagerBase.h"
#include "../../ssd/DeviceParameterSet.h"
#include "../../nvm_chip/FlashMemory/FlashParameterSet.h"
#include "IOFlowMultiProducerSynthetic.h"

namespace Host_Components
{
	IOFlowMultiProducerSynthetic::IOFlowMultiProducerSynthetic(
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
		Host_Completion_Check_Mode host_completion_check_mode,
		sim_time_type host_completion_check_delay,
		sim_time_type host_request_submission_delay)
		: IOFlowBase(
			name,
			flow_id,
			start_lsa_on_device,
			end_lsa_on_device,
			io_queue_id,
			nvme_submission_queue_size,
			nvme_completion_queue_size,
			priority_class,
			stop_time,
			/*initial_occupancy_ratio=*/0.0,
			total_req_count,
			SSD_device_type,
			pcie_root_complex,
			sata_hba,
			enabled_logging,
			logging_period,
			logging_file_path,
			/*fdpReclaimGroupIdentifier=*/0,
			/*fdpPlacementHandle=*/0,
			printPlaceHolder,
			consolePrint,
			host_completion_check_mode,
			host_completion_check_delay,
			host_request_submission_delay),
		  generator_type_(generator_type),
		  average_number_of_enqueued_requests_(average_number_of_enqueued_requests)
	{
		if (generator_type_ != Utils::Request_Generator_Type::QUEUE_DEPTH) {
			PRINT_ERROR("IOFlowMultiProducerSynthetic: Stage A supports only "
				"Synthetic_Generator_Type=QUEUE_DEPTH.")
		}
		if (producer_specs.empty()) {
			PRINT_ERROR("IOFlowMultiProducerSynthetic '" << name << "': no producers were given. "
				"A multi-producer flow needs at least one.")
		}

		int next_seed_salt = 1; // only used to keep two producers' RNG streams
		                         // distinct if they are (mis)configured with the
		                         // same base seed; does not replace either seed.
		for (auto const& spec : producer_specs) {
			if (spec.Request_Quota == 0) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << name << "': producer '"
					<< spec.Producer_Id << "' has a zero Request_Quota. Every producer needs an "
					"EXACT, nonzero request-count budget; quotas are never silently renormalized.")
			}
			if (spec.LBA_Range_Length_Sectors == 0) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << name << "': producer '"
					<< spec.Producer_Id << "' has a zero LBA_Range_Length_Sectors.")
			}

			ProducerRuntime pr;
			pr.spec = spec;
			pr.range_start = start_lsa_on_device + (LHA_type)spec.LBA_Range_Start_Offset;
			pr.range_end_inclusive = pr.range_start + (LHA_type)spec.LBA_Range_Length_Sectors - 1;

			/* Producer ranges may overlap EACH OTHER (the accepted architecture's
			 * explicit requirement, for the Figure-5-style overwrite foundation),
			 * but every producer's own range must still fit inside THIS FLOW's own
			 * [start_lsa_on_device, end_lsa_on_device] window -- the same window
			 * LogicalAddressPartitioningUnit already assigned this flow among its
			 * siblings. A producer range escaping that window would silently reach
			 * into another flow's own address space, exactly the kind of
			 * cross-stream aliasing the ZNS global-address-correctness repair
			 * (5c9a40c) existed to close for a different code path; refused here,
			 * not clamped. */
			if (pr.range_start < start_lsa_on_device || pr.range_end_inclusive > end_lsa_on_device) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << name << "': producer '"
					<< spec.Producer_Id << "' range [" << pr.range_start << ", "
					<< pr.range_end_inclusive << "] does not fit inside this flow's own window ["
					<< start_lsa_on_device << ", " << end_lsa_on_device << "]. Refused, not "
					"clamped: a range escaping this flow's own window would reach into another "
					"flow's address space.")
			}

			pr.streaming_next_address = pr.range_start;
			pr.address_rng = new Utils::RandomGenerator(spec.Address_Seed + next_seed_salt);
			if (spec.Request_Size_Distribution == Utils::Request_Size_Distribution_Type::NORMAL) {
				pr.size_rng = new Utils::RandomGenerator(spec.Size_Seed + next_seed_salt);
			}
			next_seed_salt++;

			pr.remaining_quota = spec.Request_Quota;
			wrr_total_weight_ += (int64_t)spec.Request_Quota;

			producers_.push_back(pr);

			if (spec.Phase > max_configured_phase_) {
				max_configured_phase_ = spec.Phase;
			}
		}

		/* Stage B2 physical-quiescence barrier: inert unless more than one
		 * Phase is actually configured. Every existing Stage A/B1 fixture has
		 * every producer at the default Phase 0, so max_configured_phase_==0
		 * and barrier_active_ stays false -- nothing below this point in the
		 * class (CheckAndRelease, registerBarrierIfNeeded, the snapshot/
		 * terminal-drain checks in pickProducer) is ever reached in that
		 * case, matching Stage A/B1's own byte-identical behaviour. */
		barrier_active_ = max_configured_phase_ > 0;
		phase_released_.assign((size_t)max_configured_phase_ + 1, false);
		phase_released_[0] = true; // phase 0 is never gated
	}

	IOFlowMultiProducerSynthetic::~IOFlowMultiProducerSynthetic()
	{
		for (auto& p : producers_) {
			delete p.address_rng;
			delete p.size_rng;
		}
	}

	int IOFlowMultiProducerSynthetic::pickProducer()
	{
		/* PHASE GATING (Stage B1).  A producer's Phase is a preparation/
		 * measurement ordering, not a scheduling weight: no producer in phase
		 * P+1 is ever picked until EVERY producer in phase P is both out of
		 * quota AND fully drained (every one of its generated requests has
		 * already been serviced) -- not merely out of quota, which Stage A's
		 * own scheduler already tracked but never gated on. This is what makes
		 * "SEQ populates its region, THEN INV/RND start" a genuine phase
		 * boundary instead of "SEQ's last request happened to be submitted
		 * first": under QD>1, several of SEQ's own requests can still be
		 * in-flight (generated, not yet serviced) after its quota reaches
		 * zero, and none of them may have completed -- let alone been
		 * physically programmed -- when a naive quota-only gate would already
		 * let phase 1 start. Determined every call, from each producer's own
		 * already-tracked remaining_quota/generated_count/serviced_count --
		 * no new state, no engine change, no new concept beyond "drained".
		 *
		 * With every producer at the default Phase 0 (every Stage A fixture,
		 * unchanged), there is exactly one phase, so this gate is always
		 * trivially open and behaviour is byte-identical to Stage A's
		 * ungated scheduler -- confirmed by Stage A's own regression suite
		 * passing unchanged against this file. */
		unsigned int eligible_phase = 0;
		bool have_eligible_phase = false;
		for (auto const& p : producers_) {
			const bool has_quota = p.remaining_quota > 0;
			const bool has_outstanding = p.generated_count > p.serviced_count;
			if (!has_quota && !has_outstanding) {
				continue; // this producer is fully done -- not a gate on anything
			}
			if (!have_eligible_phase || p.spec.Phase < eligible_phase) {
				eligible_phase = p.spec.Phase;
				have_eligible_phase = true;
			}
		}
		/* Stage B2 physical-quiescence barrier is OPT-IN via wiring, not
		 * merely via configuring Phase>0: it engages only once
		 * SetFtlForPhaseBarrier has actually been called (ftl_for_phase_
		 * barrier_ != nullptr), which happens only for a flow constructed
		 * through HostSystem::AttachStorageSubsystem's real, production
		 * device-attachment path. A flow with Phase>0 constructed directly
		 * (bypassing HostSystem -- e.g. an existing Stage B1 unit test that
		 * hand-drives completions and has no live TSU/PHY state for any
		 * barrier to ever observe draining) is left running EXACTLY Stage
		 * B1's own original host-level-only phase gate: this check is
		 * skipped entirely, never a construction error. The support-
		 * envelope validation that DOES reject an unsupported configuration
		 * with an explicit diagnostic runs at wiring time, inside
		 * SetFtlForPhaseBarrier itself -- see its own comment. */
		const bool barrier_wired = barrier_active_ && ftl_for_phase_barrier_ != nullptr;

		if (!have_eligible_phase) {
			/* Stage B2 terminal physical drain.  Every producer, in every
			 * configured phase, is now host-level done. For a phased
			 * experiment, this is NOT yet the end: the final phase's own
			 * physical work (TSU/PHY/GC/overfull) may still be draining, so
			 * one more quiescence wait is registered here, exactly once,
			 * before the experiment may be considered complete -- see
			 * CheckAndRelease's terminal branch and captureSnapshot. */
			if (barrier_wired && !terminal_snapshot_captured_) {
				registerBarrierIfNeeded(max_configured_phase_, /*terminal=*/true);
			}
			return -1; // every producer is fully done (quota exhausted AND drained)
		}

		/* Stage B2 phase-transition barrier.  eligible_phase>0 and not yet
		 * released means every producer in a lower phase is host-level
		 * drained, but physical quiescence has not yet been confirmed --
		 * hold this phase back exactly like an ineligible-phase producer
		 * already was, and register the wait (idempotent) so the engine's
		 * own post-event hook re-checks it after every subsequent event. */
		if (barrier_wired && eligible_phase > 0 && !phase_released_[eligible_phase]) {
			registerBarrierIfNeeded(eligible_phase, /*terminal=*/false);
			return -1;
		}

		/* Deterministic, static-weighted round robin (the classic smooth/nginx
		 * algorithm) -- see this class's header comment for why this needs no
		 * random-number generator of its own and no O(total requests) memory.
		 * Restricted to the one eligible phase found above: a producer in a
		 * LATER phase is skipped here even if it has quota, exactly like an
		 * exhausted producer already was in Stage A -- the only new condition
		 * is phase membership. A producer in the eligible phase that is itself
		 * merely draining (no quota left, only outstanding completions) is
		 * also skipped from the WRR pick itself: there is nothing left for it
		 * to generate, only something left for its OWN prior requests to
		 * finish, which happens via their own already-scheduled completion
		 * events, not via another call to this function. */
		int best = -1;
		int64_t best_weight = 0;
		bool found_active = false;
		for (size_t i = 0; i < producers_.size(); i++) {
			ProducerRuntime& p = producers_[i];
			if (p.remaining_quota == 0 || p.spec.Phase != eligible_phase) {
				continue;
			}
			p.wrr_current_weight += (int64_t)p.spec.Request_Quota;
			if (!found_active || p.wrr_current_weight > best_weight) {
				best_weight = p.wrr_current_weight;
				best = (int)i;
				found_active = true;
			}
		}
		if (best < 0) {
			return -1; // the eligible phase is draining but has no quota left to generate
		}
		producers_[best].wrr_current_weight -= wrr_total_weight_;
		return best;
	}

	HostIORequest* IOFlowMultiProducerSynthetic::GenerateNextRequest()
	{
		if (stop_time > 0 && Simulator->Time() > stop_time) {
			return nullptr;
		}

		int idx = pickProducer();
		if (idx < 0) {
			return nullptr;
		}
		ProducerRuntime& p = producers_[idx];

		unsigned int size_sectors;
		switch (p.spec.Request_Size_Distribution) {
		case Utils::Request_Size_Distribution_Type::FIXED:
			size_sectors = p.spec.Average_Request_Size;
			break;
		case Utils::Request_Size_Distribution_Type::NORMAL: {
			double v = p.size_rng->Normal((double)p.spec.Average_Request_Size, (double)p.spec.Variance_Request_Size);
			size_sectors = (unsigned int)ceil(v);
			if (size_sectors == 0) {
				size_sectors = 1;
			}
			break;
		}
		default:
			throw std::invalid_argument("IOFlowMultiProducerSynthetic: unknown request size distribution.");
		}
		if (size_sectors == 0) {
			PRINT_ERROR("IOFlowMultiProducerSynthetic: producer '" << p.spec.Producer_Id
				<< "' has Average_Request_Size=0.")
		}

		LHA_type addr;
		switch (p.spec.Address_Distribution) {
		case Utils::Address_Distribution_Type::STREAMING: {
			addr = p.streaming_next_address;
			if (addr + (LHA_type)size_sectors - 1 > p.range_end_inclusive) {
				addr = p.range_start;
			}
			p.streaming_next_address = addr + size_sectors;
			if (p.streaming_next_address > p.range_end_inclusive) {
				p.streaming_next_address = p.range_start;
			}
			if (p.spec.Generated_Aligned_Addresses && p.spec.Address_Alignment_Unit > 0) {
				if (p.streaming_next_address % p.spec.Address_Alignment_Unit != 0) {
					p.streaming_next_address += p.spec.Address_Alignment_Unit
						- (p.streaming_next_address % p.spec.Address_Alignment_Unit);
				}
			}
			break;
		}
		case Utils::Address_Distribution_Type::RANDOM_UNIFORM: {
			addr = p.address_rng->UniformUlong(p.range_start, p.range_end_inclusive);
			if (addr + (LHA_type)size_sectors - 1 > p.range_end_inclusive) {
				addr = p.range_start;
			}
			break;
		}
		default:
			throw std::invalid_argument("IOFlowMultiProducerSynthetic: unknown address distribution.");
		}
		if (p.spec.Generated_Aligned_Addresses && p.spec.Address_Alignment_Unit > 0) {
			addr -= addr % p.spec.Address_Alignment_Unit;
		}

		HostIORequest* request = new HostIORequest;
		request->Type = Host_IO_Request_Type::WRITE; // Stage A is write-only, see class comment
		request->Start_LBA = addr;
		request->LBA_count = size_sectors;
		request->Placement_Identifier.Reclaim_Group_Identifier = p.spec.FDP_Reclaim_Group_Identifier;
		request->Placement_Identifier.placementHandle = p.spec.FDP_Placement_Handle;
		request->Arrival_time = Simulator->Time();

		p.remaining_quota--;
		if (p.remaining_quota == 0) {
			wrr_total_weight_ -= (int64_t)p.spec.Request_Quota;
		}
		p.generated_count++;
		p.written_bytes_generated += (uint64_t)size_sectors * SECTOR_SIZE_IN_BYTE;

		STAT_generated_request_count++;
		STAT_generated_write_request_count++;

		request_producer_index_[request] = (size_t)idx;

		return request;
	}

	void IOFlowMultiProducerSynthetic::StartSimulation()
	{
		IOFlowBase::StartSimulation();
		/* Deliberately NOT randomized, unlike IOFlowSynthetic's own STREAMING
		 * start: each producer's streaming cursor already starts at its own
		 * range_start (set in the constructor), a known, reproducible value the
		 * physical-placement and overlapping-address proofs this stage exists to
		 * support depend on being able to predict exactly. */
		seedQueue(average_number_of_enqueued_requests_);
	}

	void IOFlowMultiProducerSynthetic::seedQueue(unsigned int count)
	{
		for (unsigned int i = 0; i < count; i++) {
			HostIORequest* req = GenerateNextRequest();
			if (req != nullptr) {
				submitIoRequest(req);
			}
		}
	}

	void IOFlowMultiProducerSynthetic::SetFtlForPhaseBarrier(SSD_Components::FTL* ftl,
		SSD_Components::DataCacheManagerBase* cache_manager)
	{
		if (barrier_active_) {
			/* Stage B2 initial support envelope: validated once, here, at
			 * wiring time -- the first point a real device exists to check
			 * against. Checked only for a genuinely phased flow (more than
			 * one Phase configured); an unphased flow is wired unconditionally,
			 * since the barrier never engages for it regardless of device
			 * configuration. `cache_manager` is a REQUIRED parameter (no
			 * default), specifically so this check cannot be bypassed by a
			 * caller omitting it -- a null value here, for a phased flow, is
			 * itself treated as an unsupported-configuration failure, not a
			 * silently-skipped check. */
			if (!DeviceParameterSet::Ideal_Mapping_Table) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << ID() << "': a phased experiment "
					"(more than one producer Phase configured) requires Ideal_Mapping_Table=true. "
					"The physical-quiescence barrier's predicate assumes CMT-eviction-driven mapping "
					"writeback is unreachable, which is only true under ideal mapping -- see "
					"AddressMappingUnitPageLevel::MappingEntryAccessible.")
			}
			if (FlashParameterSet::One_Shot_Programming_Enabled) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << ID() << "': a phased experiment "
					"requires One_Shot_Programming_Enabled=false. One-shot wordline buffers "
					"(TSUBase's own wordlineWriteBuffers/preparedOneShotBundles) are not yet "
					"accounted for in the physical-quiescence predicate.")
			}
			if (ftl->BlockManager->PslcEnabled()) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << ID() << "': a phased experiment "
					"requires pSLC disabled. (Fold-back state IS covered by the quiescence predicate "
					"today -- FlashBlockManagerBase::HasOutstandingGcOrFoldbackWork already checks "
					"FoldbackBlocksReserved/PslcFoldbackAwaitingProgramCompletion -- but pSLC has not "
					"yet been exercised end to end against this barrier and is withheld from the "
					"initial support envelope until it is.)")
			}
			if (cache_manager == nullptr) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << ID() << "': a phased experiment "
					"requires its device's cache manager to be wired for caching-mode validation, but "
					"none was provided. This is a construction/wiring defect (HostSystem::"
					"AttachStorageSubsystem should always pass one), not a workload-configuration "
					"error -- refused rather than silently skipping the Device_Level_Data_Caching_Mode "
					"check below.")
			}
			/* Device_Level_Data_Caching_Mode=TURNED_OFF, for THIS flow's own
			 * stream specifically (io_queue_id - 1, the same stream-id
			 * computation GetStatistics already uses) -- the cache manager
			 * is one per device but tracks a caching mode PER STREAM, so a
			 * sibling flow's own TURNED_OFF configuration does not establish
			 * this one's. DataCacheManagerBase::GetCachingMode is a plain
			 * read of its own already-existing, per-stream
			 * caching_mode_per_input_stream -- no new cache-manager state,
			 * no draining behaviour added. */
			const stream_id_type stream_id = (stream_id_type)(io_queue_id - 1);
			const SSD_Components::Caching_Mode mode = cache_manager->GetCachingMode(stream_id);
			if (mode != SSD_Components::Caching_Mode::TURNED_OFF) {
				PRINT_ERROR("IOFlowMultiProducerSynthetic '" << ID() << "': a phased experiment "
					"requires Device_Level_Data_Caching_Mode=TURNED_OFF for this flow's own stream "
					"(stream_id=" << stream_id << "), but it is configured with write caching enabled "
					"(Caching_Mode=" << (int)mode << ", not TURNED_OFF). The physical-quiescence "
					"predicate does not yet account for dirty, not-yet-written-back cache slots or "
					"back-pressure buffer depth -- draining the cache is explicitly out of scope for "
					"this barrier; disable write caching for a phased flow's own stream instead.")
			}
		}
		ftl_for_phase_barrier_ = ftl;
	}

	void IOFlowMultiProducerSynthetic::registerBarrierIfNeeded(unsigned int phase, bool terminal)
	{
		/* Only ever called (see pickProducer's barrier_wired guard) once
		 * SetFtlForPhaseBarrier has actually been set, so ftl_for_phase_
		 * barrier_ is guaranteed non-null here. */
		if (barrier_registered_) {
			return; // idempotent -- already waiting
		}
		pending_release_phase_ = phase;
		pending_release_is_terminal_ = terminal;
		barrier_registered_ = true;
		Simulator->RegisterPhaseBarrierObserver(this);
	}

	void IOFlowMultiProducerSynthetic::CheckAndRelease()
	{
		/* Runs after every event while registered (Engine::StartSimulation's
		 * own post-event hook) -- cheap, read-only in the common "not yet"
		 * case. See FTL::HasOutstandingPhysicalWork for exactly what this
		 * aggregates: TSU queue occupancy, PHY channel/chip busy-or-suspended
		 * state, admitted GC/fold-back episodes, and parked overfull writes. */
		if (ftl_for_phase_barrier_->HasOutstandingPhysicalWork()) {
			return; // not yet quiescent
		}

		const bool was_terminal = pending_release_is_terminal_;
		const unsigned int phase = pending_release_phase_;

		/* Clear the engine's registration BEFORE any possible re-entrant
		 * re-registration below (seedQueue -> GenerateNextRequest ->
		 * pickProducer can itself call registerBarrierIfNeeded again, for
		 * the NEXT boundary or the terminal drain) -- this is exactly why
		 * the observer, not the engine, owns deregistration: the engine
		 * must never blindly null a pointer that a nested call already
		 * repointed at a fresh wait. */
		barrier_registered_ = false;
		Simulator->ClearPhaseBarrierObserver();

		captureSnapshot(phase, was_terminal);

		if (was_terminal) {
			terminal_snapshot_captured_ = true;
			return;
		}

		phase_released_[phase] = true;
		last_released_phase_ = phase;

		/* Critical requirement: active phase resumption. Every producer
		 * below `phase` is, by construction, host-level drained with no
		 * outstanding completion ever coming to re-invoke GenerateNextRequest
		 * -- so the next phase's own first request(s) must be generated and
		 * submitted HERE, synchronously, exactly once, not left to a future
		 * event that will never arrive. Re-seeds the same count StartSimulation
		 * itself used for the very first fill, so a QD4 configuration
		 * correctly has 4 outstanding phase-(phase) requests from the start
		 * of that phase, not just 1. */
		seedQueue(average_number_of_enqueued_requests_);
	}

	void IOFlowMultiProducerSynthetic::captureSnapshot(unsigned int phase_to, bool terminal)
	{
		PhaseBoundarySnapshot snap;
		snap.phase_from = last_released_phase_;
		snap.phase_to = phase_to;
		snap.terminal = terminal;
		snap.boundary_time = Simulator->Time();
		snap.outstanding_work_zero = !ftl_for_phase_barrier_->HasOutstandingPhysicalWork();

		const auto& stats = ftl_for_phase_barrier_->Statistics();
		snap.issued_user_program = stats.IssuedUserIOProgramTransaction;
		snap.issued_gc_program = stats.IssuedGCProgramTransaction;
		snap.issued_mapping_program = stats.IssuedMappingProgramTransaction;

		const auto occupancy = ftl_for_phase_barrier_->BlockManager->GetDeviceOccupancySummary();
		snap.total_valid_pages = occupancy.total_valid_pages;
		snap.total_invalid_pages = occupancy.total_invalid_pages;
		snap.total_free_blocks = occupancy.total_free_blocks;

		phase_snapshots_.push_back(snap);
	}

	void IOFlowMultiProducerSynthetic::ValidateSimulationConfig()
	{
	}

	void IOFlowMultiProducerSynthetic::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		// Stage A supports QUEUE_DEPTH only: the initial fill already happened in
		// StartSimulation, and every subsequent request comes from the
		// completion-driven closed loop in nvmeConsumeIoRequest below. The
		// GENERATE_REQUEST event type this switch would otherwise handle is a
		// BANDWIDTH-generator concept (an independent inter-arrival clock), which
		// this flow does not implement -- so only the two delayed-event types
		// (host software noticing a submission or a completion later than the
		// device's own perspective of it) are meaningful here.
		IOFlowEventTypes eventType = static_cast<IOFlowEventTypes>(event->Type);
		switch (eventType) {
		case IOFlowEventTypes::GENERATE_REQUEST:
			break;
		case IOFlowEventTypes::DELAYED_REQUEST_READY:
			HandleDelayedSubmit(event);
			break;
		case IOFlowEventTypes::DELAYED_COMPLETION_READY:
			HandleDelayedCompletion(event);
			break;
		}
	}

	void IOFlowMultiProducerSynthetic::nvmeConsumeIoRequest(CompletionQueueEntry* cqe)
	{
		/* Per-producer serviced/byte accounting runs BEFORE the base class's own
		 * completion handling, which deletes the HostIORequest before returning --
		 * so this is the only safe place to read it. findOutstandingRequest is the
		 * non-destructive lookup (returns nullptr without touching the map, unlike
		 * requireOutstandingRequest, which the base's own call below still performs
		 * identically and unconditionally) -- this does not change, duplicate or
		 * race with anything the base class does. */
		HostIORequest* request = findOutstandingRequest(cqe->Command_Identifier);
		if (request != nullptr) {
			auto it = request_producer_index_.find(request);
			if (it != request_producer_index_.end()) {
				ProducerRuntime& p = producers_[it->second];
				p.serviced_count++;
				p.written_bytes_serviced += (uint64_t)request->LBA_count * SECTOR_SIZE_IN_BYTE;
				request_producer_index_.erase(it);
			}
		}

		IOFlowBase::nvmeConsumeIoRequest(cqe);
		IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail();

		if (generator_type_ == Utils::Request_Generator_Type::QUEUE_DEPTH) {
			HostIORequest* next = GenerateNextRequest();
			if (next != nullptr) {
				submitIoRequest(next);
			}
		}
	}

	void IOFlowMultiProducerSynthetic::GetStatistics(Utils::WorkloadStatistics& stats)
	{
		stats.Type = Utils::Workload_Type::SYNTHETIC;
		stats.generator_type = generator_type_;
		stats.Stream_id = io_queue_id - 1;
		stats.Initial_occupancy_ratio = initial_occupancy_ratio;
		stats.Working_set_ratio = 1.0;
		stats.Min_LHA = start_lsa_on_device;
		stats.Max_LHA = end_lsa_on_device;
	}

	void IOFlowMultiProducerSynthetic::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
	{
		IOFlowBase::ReportResultsInXML(name_prefix, xmlwriter);

		std::string tag = name_prefix + ".MultiProducer";
		xmlwriter.WriteStartElementTag(tag);
		xmlwriter.EndStartTagAsContainer();
		for (auto const& p : producers_) {
			xmlwriter.WriteStartElementTag("Producer");
			xmlwriter.WriteAttributeStringInline("Id", p.spec.Producer_Id);
			xmlwriter.WriteAttributeStringInline("Generated", std::to_string(p.generated_count));
			xmlwriter.WriteAttributeStringInline("Serviced", std::to_string(p.serviced_count));
			xmlwriter.WriteAttributeStringInline("Written_Bytes_Generated", std::to_string(p.written_bytes_generated));
			xmlwriter.WriteAttributeStringInline("Written_Bytes_Serviced", std::to_string(p.written_bytes_serviced));
			xmlwriter.WriteAttributeStringInline("FDP_Reclaim_Group_Identifier",
				std::to_string(p.spec.FDP_Reclaim_Group_Identifier));
			xmlwriter.WriteAttributeStringInline("FDP_Placement_Handle",
				std::to_string(p.spec.FDP_Placement_Handle));
			xmlwriter.WriteEndElementTag();
		}
		xmlwriter.WriteCloseTag();

		/* Stage B2 same-run phase-boundary reporting. Additive: absent
		 * entirely when barrier_active_ is false (every existing Stage A/B1
		 * fixture), so no existing XML consumer sees a new, unexpected tag. */
		if (!phase_snapshots_.empty()) {
			std::string boundary_tag = name_prefix + ".MultiProducer.PhaseBoundary";
			for (auto const& snap : phase_snapshots_) {
				xmlwriter.WriteStartElementTag(boundary_tag);
				xmlwriter.WriteAttributeStringInline("Phase_From", std::to_string(snap.phase_from));
				xmlwriter.WriteAttributeStringInline("Phase_To", std::to_string(snap.phase_to));
				xmlwriter.WriteAttributeStringInline("Terminal", snap.terminal ? "true" : "false");
				xmlwriter.WriteAttributeStringInline("Boundary_Time", std::to_string(snap.boundary_time));
				xmlwriter.WriteAttributeStringInline("Issued_UserIO_Program", std::to_string(snap.issued_user_program));
				xmlwriter.WriteAttributeStringInline("Issued_GC_Program", std::to_string(snap.issued_gc_program));
				xmlwriter.WriteAttributeStringInline("Issued_Mapping_Program", std::to_string(snap.issued_mapping_program));
				xmlwriter.WriteAttributeStringInline("Total_Valid_Pages", std::to_string(snap.total_valid_pages));
				xmlwriter.WriteAttributeStringInline("Total_Invalid_Pages", std::to_string(snap.total_invalid_pages));
				xmlwriter.WriteAttributeStringInline("Total_Free_Blocks", std::to_string(snap.total_free_blocks));
				xmlwriter.WriteAttributeStringInline("Outstanding_Work_Zero", snap.outstanding_work_zero ? "true" : "false");
				xmlwriter.WriteEndElementTag();
			}
		}
	}
}
