#ifndef IOFLOWZNS_H
#define IOFLOWZNS_H

#include <vector>
#include <unordered_set>
#include "IOFlowSynthetic.h"
#include "IOFlowParameterSet.h"
#include "ZnsScriptOp.h"
#include "../../sim/Engine.h"

namespace SSD_Components
{
	class ZoneManager;
	class FTL;
	class DataCacheManagerBase;
}

namespace Host_Components
{
	/* A Zone_Mgmt_Script WRITE op is, by
	 * default (Zone_Mgmt_Script_Physical_Writes=false), ZoneManager
	 * bookkeeping only (see replayZnsScriptFrom): it updates the zone's write
	 * pointer and state but never constructs a HostIORequest, so no flash
	 * transaction and no physical NAND program ever happens for it. This was
	 * confirmed to be the root cause of a prior regression:
	 * tests/zns/F01_read_written_lba read pages its own script never actually
	 * wrote, and only "passed" because of a separate, now-fixed defect that
	 * let a read silently allocate the physical block it expected to find.
	 *
	 * Zone_Mgmt_Script_Physical_Writes is the opt-in flag (default false,
	 * preserving every existing script fixture's behavior unchanged) that
	 * fixes this. When true, EVERY maximal contiguous run of WRITE ops in the
	 * script -- not only a leading one -- is submitted as real HostIORequests
	 * through the ordinary host-to-flash path
	 * (ZoneManager::AdmitAndCommitNativeUserWrite via
	 * HostInterfaceNVMe::segmentUserRequest -- the same path every other ZNS
	 * write, scripted or not, already uses outside Zone_Mgmt_Script), and the
	 * rest of the script is deferred behind a physical-quiescence barrier
	 * until every one of that run's writes has actually completed and no
	 * physical work remains outstanding, at which point script replay
	 * resumes (CheckAndRelease) and the next op -- including a further
	 * non-WRITE op, or the start of another WRITE run -- is processed in
	 * turn. This ordering is what makes a write/reset/rewrite sequence
	 * physically meaningful: a RESET between two WRITE runs is only ever
	 * processed once the first run's physical writes have fully drained
	 * (see CheckAndRelease's own ordering comment), so a reset can never race
	 * a write still in flight to the same zone.
	 *
	 * This originally restricted this to the script's own leading
	 * WRITE run only, with every later WRITE op -- including one following a
	 * RESET -- silently remaining bookkeeping-only even with the flag set.
	 * That restriction was itself a defect, not an intentional scope limit
	 * meant to persist: confirmed by CheckAndRelease's own pre-existing
	 * ordering comment, written to be correct for "a later WRITE run" before
	 * one was ever actually possible. tests/zns/
	 * G03_physical_writes_write_reset_write_is_physical generalizes
	 * submission to every run, not only the first; see
	 * submitPhysicalWriteRunFrom. This remains narrower than Zone_Mgmt_Script's
	 * other op kinds: READ, ZONE_MGMT_SEND/RECV, and ZONE_APPEND are
	 * unaffected and keep their own existing semantics (READ already submits
	 * a real request unconditionally; the others are logical/management
	 * operations with no physical-write analog to begin with). */
	class IOFlowZNS : public IOFlowSynthetic, public MQSimEngine::PhaseBarrierObserver
	{
	public:
		IOFlowZNS(
			const sim_object_id_type& name,
			uint16_t flow_id,
			LHA_type start_lsa_on_device,
			LHA_type end_lsa_on_device,
			double working_set_ratio,
			uint16_t io_queue_id,
			uint16_t nvme_submission_queue_size,
			uint16_t nvme_completion_queue_size,
			IOFlowPriorityClass::Priority priority_class,
			double read_ratio,
			Utils::Address_Distribution_Type address_distribution,
			double hot_address_ratio,
			Utils::Request_Size_Distribution_Type request_size_distribution,
			unsigned int average_request_size,
			unsigned int variance_request_size,
			Utils::Request_Generator_Type generator_type,
			sim_time_type average_inter_arrival_time_nano_sec,
			unsigned int average_number_of_enqueued_requests,
			bool generate_aligned_addresses,
			unsigned int alignment_value,
			int seed,
			sim_time_type stop_time,
			double initial_occupancy_ratio,
			unsigned int total_req_count,
			HostInterface_Types ssd_device_type,
			Communication_Components::PCIeRootComplex* pcie_root_complex,
			SATAHBA* sata_hba,
			bool enabled_logging,
			sim_time_type logging_period,
			std::string logging_file_path,
			uint16_t fdpReclaimGroupIdentifier,
			uint16_t fdpPlacementHandle,
			int printPlaceHolder,
			ConsolePrint* consolePrint,
			Host_Completion_Check_Mode host_completion_check_mode = Host_Completion_Check_Mode::POLLING,
			sim_time_type host_completion_check_delay = 0,
			sim_time_type host_request_submission_delay = 0);

		void StartSimulation() override;

		void ApplyParameterSet(const IOFlowParameterSetZNS& params);
		void SetZoneManager(SSD_Components::ZoneManager* zm) noexcept { zone_manager_ = zm; }

		/* Wired once, after both this flow and the device exist (same timing as
		 * IOFlowMultiProducerSynthetic::SetFtlForPhaseBarrier, which this mirrors).
		 * Harmless to call when Zone_Mgmt_Script_Physical_Writes is false -- the
		 * barrier never engages and this pointer is only read from CheckAndRelease,
		 * which is only ever registered when the flag is true. When the flag IS
		 * true, validates the one precondition the physical-quiescence predicate
		 * (FTL::HasOutstandingPhysicalWork) actually depends on for ZNS specifically:
		 * write caching must be off for this flow's own stream, or a "completed"
		 * write could still be sitting in a dirty cache slot the predicate does not
		 * see. (IOFlowMultiProducerSynthetic's own guard additionally requires
		 * Ideal_Mapping_Table=true and One_Shot_Programming_Enabled=false, but both
		 * conditions exist there to cover CMT-eviction-driven mapping writeback and
		 * one-shot wordline buffers -- page-level-FTL concerns that structurally do
		 * not exist for ZNS: AddressMappingUnitZNS::TotalBarrierAndCmtWaiterCount()
		 * and ::OverfullPendingTransactionCounts() are both hard-coded to 0/empty,
		 * confirmed from source, so HasAnyOverfullPendingTransactions() and the CMT
		 * waiter count are always false/0 for a ZNS device regardless of these two
		 * settings -- reusing them verbatim here would check something this FTL
		 * stack cannot violate. pSLC is checked anyway, since FlashBlockManagerBase::
		 * PslcEnabled() is a real, cheap, always-false-for-ZNS check and matches the
		 * precedent exactly.) */
		void SetFtlForPhaseBarrier(SSD_Components::FTL* ftl, SSD_Components::DataCacheManagerBase* cache_manager);

		/* MQSimEngine::PhaseBarrierObserver override. Runs after every simulated
		 * event while registered; releases the write->read barrier once every
		 * expected script write has completed AND no physical work remains
		 * outstanding (see replayZnsScriptFrom / nvmeConsumeIoRequest). */
		void CheckAndRelease() override;

		/* Which zones preconditioning populates.  Distinct from the host address
		 * distribution, which is pinned to STREAMING for a ZNS flow because host
		 * writes must be sequential within a zone. */
		void SetPreconditioningDistribution(Utils::Address_Distribution_Type d) noexcept
		{
			preconditioning_distribution_ = d;
		}

		void GetStatistics(Utils::WorkloadStatistics& stats) override
		{
			IOFlowSynthetic::GetStatistics(stats);
			stats.Address_distribution_type = preconditioning_distribution_;
		}

	protected:
		/* Only overridden to observe a script physical-write's own completion
		 * BEFORE IOFlowBase::nvmeConsumeIoRequest deletes the HostIORequest --
		 * see this function's own definition for why the lookup must happen
		 * first, not after. */
		void nvmeConsumeIoRequest(CompletionQueueEntry*) override;

	private:
		bool streaming_start_override_set_{ false };
		LHA_type streaming_start_override_{ 0 };
		std::vector<ZnsScriptOp> zns_script_;
		SSD_Components::ZoneManager* zone_manager_{ nullptr };
		bool script_physical_writes_{ false };

		/* Physical-quiescence barrier state (P2-R3.4d.4). ftl_for_phase_barrier_
		 * is only ever dereferenced from CheckAndRelease, which is only ever
		 * registered while script_physical_writes_ is true and a leading WRITE
		 * run is genuinely in flight -- so a null value here when the flag is
		 * false (SetFtlForPhaseBarrier never called, e.g. a non-ZNS-aware test
		 * rig) is never a problem. */
		SSD_Components::FTL* ftl_for_phase_barrier_{ nullptr };
		bool barrier_registered_{ false };
		std::unordered_set<HostIORequest*> outstanding_script_write_requests_;
		unsigned int expected_write_completions_{ 0 };
		unsigned int observed_write_completions_{ 0 };
		size_t script_resume_index_{ 0 };

		void replayZnsScript();
		/* Submits the maximal contiguous WRITE run starting at from_index as
		 * real HostIORequests when script_physical_writes_ is true; returns
		 * false (submitting nothing) if from_index is not itself a WRITE op.
		 * See its own definition and this class's header comment for the
		 * full contract. */
		bool submitPhysicalWriteRunFrom(size_t from_index);
		/* Processes zns_script_ starting at `from_index` for every op kind.
		 * WRITE is ZoneManager::OnUserWrite bookkeeping only when
		 * script_physical_writes_ is false; when true, a WRITE encountered
		 * here hands off to submitPhysicalWriteRunFrom instead and this loop
		 * returns immediately, to be resumed later from CheckAndRelease.
		 * Called with from_index=0 for the flag-false case (or the flag-true
		 * case when the script does not start with a WRITE), and with
		 * from_index=script_resume_index_ once a physical-write barrier
		 * releases. */
		void replayZnsScriptFrom(size_t from_index);
		void initializeStreamingStart();
	private:
		Utils::Address_Distribution_Type preconditioning_distribution_{
			Utils::Address_Distribution_Type::STREAMING };
	};
}

#endif
