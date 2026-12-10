#include "IOFlowZNS.h"

#include "../../sim/Engine.h"
#include "IOFlowParameterSet.h"
#include "../../ssd/ZoneManager.h"
#include "../../ssd/FTL.h"
#include "../../ssd/FlashBlockManagerBase.h"
#include "../../ssd/DataCacheManagerBase.h"

namespace Host_Components
{
	IOFlowZNS::IOFlowZNS(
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
		Host_Completion_Check_Mode host_completion_check_mode,
		sim_time_type host_completion_check_delay,
		sim_time_type host_request_submission_delay)
		: IOFlowSynthetic(
			name,
			flow_id,
			start_lsa_on_device,
			end_lsa_on_device,
			working_set_ratio,
			io_queue_id,
			nvme_submission_queue_size,
			nvme_completion_queue_size,
			priority_class,
			read_ratio,
			address_distribution,
			hot_address_ratio,
			request_size_distribution,
			average_request_size,
			variance_request_size,
			generator_type,
			average_inter_arrival_time_nano_sec,
			average_number_of_enqueued_requests,
			generate_aligned_addresses,
			alignment_value,
			seed,
			stop_time,
			initial_occupancy_ratio,
			total_req_count,
			ssd_device_type,
			pcie_root_complex,
			sata_hba,
			enabled_logging,
			logging_period,
			logging_file_path,
			fdpReclaimGroupIdentifier,
			fdpPlacementHandle,
			printPlaceHolder,
			consolePrint,
			host_completion_check_mode,
			host_completion_check_delay,
			host_request_submission_delay)
	{
	}

	void IOFlowZNS::ApplyParameterSet(const IOFlowParameterSetZNS& params)
	{
		if (params.Streaming_Start_LBA_Override_Set) {
			streaming_start_override_set_ = true;
			streaming_start_override_ = static_cast<LHA_type>(params.Streaming_Start_LBA_Override);
		}
		zns_script_ = params.Zone_Mgmt_Script;
		preconditioning_distribution_ = params.ZNS_Preconditioning_Distribution;
		script_physical_writes_ = params.Zone_Mgmt_Script_Physical_Writes;
	}

	void IOFlowZNS::SetFtlForPhaseBarrier(SSD_Components::FTL* ftl, SSD_Components::DataCacheManagerBase* cache_manager)
	{
		if (script_physical_writes_) {
			/* See this method's own declaration in IOFlowZNS.h for why only the
			 * caching-mode and pSLC checks are reused from
			 * IOFlowMultiProducerSynthetic::SetFtlForPhaseBarrier, not its
			 * Ideal_Mapping_Table/One_Shot_Programming_Enabled checks. */
			if (cache_manager == nullptr) {
				PRINT_ERROR("IOFlowZNS '" << ID() << "': Zone_Mgmt_Script_Physical_Writes=true "
					"requires its device's cache manager to be wired for caching-mode validation, "
					"but none was provided. This is a construction/wiring defect, not a workload-"
					"configuration error -- refused rather than silently skipping the check.")
			}
			if (ftl->BlockManager->PslcEnabled()) {
				PRINT_ERROR("IOFlowZNS '" << ID() << "': Zone_Mgmt_Script_Physical_Writes=true "
					"requires pSLC disabled -- the physical-quiescence predicate has not been "
					"exercised against a ZNS+pSLC combination and is withheld from the approved "
					"support envelope until it is.")
			}
			const stream_id_type stream_id = (stream_id_type)(io_queue_id - 1);
			const SSD_Components::Caching_Mode mode = cache_manager->GetCachingMode(stream_id);
			if (mode != SSD_Components::Caching_Mode::TURNED_OFF) {
				PRINT_ERROR("IOFlowZNS '" << ID() << "': Zone_Mgmt_Script_Physical_Writes=true "
					"requires Device_Level_Data_Caching_Mode=TURNED_OFF for this flow's own stream "
					"(stream_id=" << stream_id << "), but it is configured with write caching enabled "
					"(Caching_Mode=" << (int)mode << ", not TURNED_OFF). The physical-quiescence "
					"predicate does not account for dirty, not-yet-written-back cache slots.")
			}
		}
		ftl_for_phase_barrier_ = ftl;
	}

	void IOFlowZNS::initializeStreamingStart()
	{
		if (address_distribution != Utils::Address_Distribution_Type::STREAMING) {
			return;
		}
		if (streaming_start_override_set_) {
			streaming_next_address = streaming_start_override_;
			if (streaming_next_address < GetStartLsaOnDevice()) {
				streaming_next_address = GetStartLsaOnDevice();
			}
			if (streaming_next_address > GetEndLsaAddressOnDevice()) {
				streaming_next_address = GetEndLsaAddressOnDevice();
			}
		} else if (random_address_generator != nullptr) {
			streaming_next_address = random_address_generator->UniformUlong(
				GetStartLsaOnDevice(), GetEndLsaAddressOnDevice());
		}
		if (generate_aligned_addresses) {
			streaming_next_address -= streaming_next_address % alignment_value;
		}
	}

	void IOFlowZNS::StartSimulation()
	{
		IOFlowBase::StartSimulation();
		initializeStreamingStart();

		if (generator_type == Utils::Request_Generator_Type::BANDWIDTH) {
			Simulator->RegisterSimEvent(
				(sim_time_type)random_time_interval_generator->Exponential((double)Average_inter_arrival_time_nano_sec),
				this, 0, 0);
		} else {
			Simulator->RegisterSimEvent((sim_time_type)1, this, 0, 0);
		}

		replayZnsScript();
	}

	void IOFlowZNS::replayZnsScript()
	{
		if (zns_script_.empty() || zone_manager_ == nullptr) {
			return;
		}

		if (script_physical_writes_ && submitPhysicalWriteRunFrom(0)) {
			return; // remainder of the script resumes from CheckAndRelease
		}

		replayZnsScriptFrom(0);
	}

	bool IOFlowZNS::submitPhysicalWriteRunFrom(size_t from_index)
	{
		/* Submits the maximal contiguous run of WRITE ops starting at
		 * from_index as real HostIORequests, and arranges for the barrier
		 * machinery (nvmeConsumeIoRequest / CheckAndRelease) to resume the
		 * script, via replayZnsScriptFrom, once every one of them has
		 * actually completed in NAND. Called both for the script's own
		 * leading run (from replayZnsScript) and for any later run
		 * replayZnsScriptFrom discovers after an intervening non-WRITE op
		 * (e.g. a RESET) -- see this class's own header comment for the
		 * full contract. Returns false, submitting nothing, if from_index
		 * is not itself a WRITE op (nothing to do; the caller falls back
		 * to ordinary virtual script processing starting there). */
		size_t write_run_end = from_index;
		while (write_run_end < zns_script_.size()
			&& zns_script_[write_run_end].kind == ZnsScriptOpKind::WRITE) {
			write_run_end++;
		}
		if (write_run_end == from_index) {
			return false;
		}
		script_resume_index_ = write_run_end;
		expected_write_completions_ = (unsigned int)(write_run_end - from_index);
		observed_write_completions_ = 0;
		for (size_t i = from_index; i < write_run_end; i++) {
			const auto& op = zns_script_[i];
			/* AdmitAndCommitNativeUserWrite (reached via submitIoRequest ->
			 * ... -> HostInterfaceNVMe::segmentUserRequest) is the single
			 * authoritative admission/write-pointer-update point for a real
			 * ZNS write -- confirmed distinct from ZoneManager::OnUserWrite
			 * (P2-R3.4d.2/d.3). Calling OnUserWrite here too, for the same
			 * op, would advance the write pointer twice for one physical
			 * write; it must not be called in this branch. */
			HostIORequest* req = new HostIORequest;
			req->Source_flow_id = flow_id;
			req->Type = Host_IO_Request_Type::WRITE;
			req->Start_LBA = op.lba_or_slba;
			req->LBA_count = op.sectors;
			req->Arrival_time = Simulator->Time();
			outstanding_script_write_requests_.insert(req);
			submitIoRequest(req);
		}
		return true;
	}

	void IOFlowZNS::replayZnsScriptFrom(size_t from_index)
	{
		auto* zm = zone_manager_;
		for (size_t idx = from_index; idx < zns_script_.size(); idx++) {
			const auto& op = zns_script_[idx];
			switch (op.kind) {
				case ZnsScriptOpKind::WRITE:
					/* A WRITE encountered here -- i.e. not
					 * part of the leading run replayZnsScript already handled
					 * -- gets the SAME real, physical treatment when
					 * script_physical_writes_ is true, not bookkeeping-only.
					 * This generalizes the original single-leading-run
					 * restriction (which left every later WRITE run, and any
					 * script not starting with WRITE, permanently virtual-
					 * only even with the flag set) to every maximal WRITE run
					 * wherever it occurs; CheckAndRelease's own ordering
					 * comment already anticipated exactly this case. Hand off
					 * to the barrier machinery and stop this virtual loop
					 * immediately -- the script resumes again from
					 * CheckAndRelease once this run physically quiesces. */
					if (script_physical_writes_ && submitPhysicalWriteRunFrom(idx)) {
						return;
					}
					zm->OnUserWrite(flow_id, op.lba_or_slba, op.sectors);
					break;
				case ZnsScriptOpKind::READ: {
					zm->OnUserRead(flow_id, op.lba_or_slba, op.sectors);
					HostIORequest* req = new HostIORequest;
					req->Source_flow_id = flow_id;
					req->Type = Host_IO_Request_Type::READ;
					req->Start_LBA = op.lba_or_slba;
					req->LBA_count = op.sectors;
					req->Arrival_time = Simulator->Time();
					submitIoRequest(req);
					break;
				}
				case ZnsScriptOpKind::ZONE_MGMT_SEND: {
					const unsigned int zone_id = zm->ZoneIdForLBA(op.lba_or_slba);
					switch (op.action) {
						case ZnsScriptAction::OPEN:   zm->OnZoneOpen(zone_id);   break;
						case ZnsScriptAction::CLOSE:  zm->OnZoneClose(zone_id);  break;
						case ZnsScriptAction::FINISH: zm->OnZoneFinish(zone_id); break;
						case ZnsScriptAction::RESET:  zm->OnZoneReset(zone_id);  break;
						default:
							PRINT_MESSAGE("[ZNS] Zone_Mgmt_Script: ZONE_MGMT_SEND with no/unsupported action; skipping.");
							break;
					}
					break;
				}
				case ZnsScriptOpKind::ZONE_MGMT_RECV:
					if (op.action == ZnsScriptAction::REPORT_ZONES) {
						zm->OnReportZones();
					} else {
						PRINT_MESSAGE("[ZNS] Zone_Mgmt_Script: ZONE_MGMT_RECV with no/unsupported action; skipping.");
					}
					break;
				case ZnsScriptOpKind::ZONE_APPEND: {
					const unsigned int zone_id = zm->ZoneIdForLBA(op.lba_or_slba);
					zm->OnZoneAppend(zone_id, op.sectors);
					break;
				}
			}
		}
	}

	void IOFlowZNS::nvmeConsumeIoRequest(CompletionQueueEntry* cqe)
	{
		/* Must run BEFORE IOFlowBase::nvmeConsumeIoRequest, which deletes the
		 * HostIORequest this completion names -- see IOFlowMultiProducerSynthetic::
		 * nvmeConsumeIoRequest's own identical comment/precedent. findOutstandingRequest
		 * is the non-destructive lookup; it does not touch or race with anything
		 * the base class's own call below still does unconditionally. */
		if (script_physical_writes_ && !outstanding_script_write_requests_.empty()) {
			HostIORequest* request = findOutstandingRequest(cqe->Command_Identifier);
			if (request != nullptr) {
				auto it = outstanding_script_write_requests_.find(request);
				if (it != outstanding_script_write_requests_.end()) {
					outstanding_script_write_requests_.erase(it);
					observed_write_completions_++;
				}
			}
		}

		IOFlowSynthetic::nvmeConsumeIoRequest(cqe);

		/* Register the barrier only once every expected script write has been
		 * independently OBSERVED complete (not merely submitted) -- counted by
		 * completion, not inferred from "the Nth submission completed", since
		 * completions can arrive out of submission order. Registration itself
		 * does not release anything; CheckAndRelease still requires physical
		 * quiescence on top of this count.
		 *
		 * expected_write_completions_ is reset to 0 the instant this fires, so
		 * the condition can only ever be true once per leading WRITE run: without
		 * this, "observed == expected" stays true forever once reached, and the
		 * NEXT completion this override sees -- the first script READ's own
		 * completion, since every script completion passes through this same
		 * function -- would satisfy it again, re-registering the barrier and
		 * re-running replayZnsScriptFrom(script_resume_index_) from the top on
		 * every single later completion. That is a genuine livelock (confirmed:
		 * reproduced it while first implementing this), not merely redundant
		 * work -- each re-entry resubmits the whole remaining script again,
		 * compounding without bound. */
		if (script_physical_writes_ && expected_write_completions_ > 0
			&& observed_write_completions_ == expected_write_completions_
			&& !barrier_registered_) {
			if (Simulator->HasPhaseBarrierObserver()) {
				PRINT_ERROR("IOFlowZNS '" << ID() << "': cannot register the ZNS scripted-write "
					"physical-quiescence barrier -- the engine's single PhaseBarrierObserver slot "
					"is already occupied by another flow. At most one phased flow is supported per "
					"simulation (see Engine::PhaseBarrierObserver's own comment).")
			}
			expected_write_completions_ = 0;
			barrier_registered_ = true;
			Simulator->RegisterPhaseBarrierObserver(this);
		}
	}

	void IOFlowZNS::CheckAndRelease()
	{
		/* Runs after every simulated event while registered (Engine::StartSimulation's
		 * post-event hook) -- purely event-driven, never polled, and never gated on an
		 * arbitrary simulated-time delay. See FTL::HasOutstandingPhysicalWork for what
		 * this aggregates for a ZNS device specifically: TSU transaction-queue
		 * occupancy and PHY channel/chip busy state are the two checks that can
		 * actually be nonzero here; GC/fold-back, CMT-waiter and overfull-pending
		 * state are all structurally always false/0 for FlashBlockManagerZNS /
		 * AddressMappingUnitZNS (confirmed from source, see SetFtlForPhaseBarrier's
		 * own comment), so this predicate reduces to "nothing is still physically
		 * in flight" exactly as intended. */
		if (ftl_for_phase_barrier_->HasOutstandingPhysicalWork()) {
			return; // not yet quiescent
		}

		/* Deregister BEFORE resuming script replay: the remainder of the script
		 * may itself reach a later WRITE run (now genuinely
		 * resubmitted as physical, not merely anticipated) that re-registers
		 * this same observer for a subsequent boundary, and the engine must
		 * never see a registration this call is about to make get silently
		 * cleared out from under it. */
		barrier_registered_ = false;
		Simulator->ClearPhaseBarrierObserver();

		replayZnsScriptFrom(script_resume_index_);
	}
}
