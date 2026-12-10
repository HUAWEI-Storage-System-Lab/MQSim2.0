#ifndef IOFLOWKVSESSION_H
#define IOFLOWKVSESSION_H

#include <deque>
#include <fstream>
#include <string>
#include <vector>

#include "IOFlowBase.h"
#include "../../storage_subsystem/StreamParameterSet.h"

namespace Host_Components
{
	// One persistent session slot for the prefix-KV restore experiment.
	//
	// The slot is the unit the simulator pays for: it owns one NVMe queue pair and
	// one queue-depth budget, and it is reused wave after wave for a new logical
	// session.  Concurrency N therefore means N of these objects, not N logical
	// sessions, which is what keeps a run measuring thousands of sessions without
	// thousands of queue pairs.
	//
	// Within a logical session the flow is closed loop: a layer's reads are issued
	// up to the per-session queue depth, refilled as completions arrive, and the
	// next layer does not start until every read of the current layer has completed
	// and a fixed compute interval has elapsed.  That is the one mechanism the rest
	// of the simulator did not have, and it is what makes completion times move
	// later issue times.
	//
	// Wave arrivals are exogenous by construction: each wave start is scheduled at
	// first_wave_start + k * wave_interval when the slot is created, and nothing in
	// the completion path can move it.  If a wave arrives while the slot is still
	// running the previous logical session the flow fails loudly rather than
	// delaying the wave, because a delayed wave would make arrivals depend on
	// completions and silently invalidate the experiment.
	class IOFlowKVSession : public IOFlowBase
	{
	public:
		IOFlowKVSession(const sim_object_id_type& name,
			uint16_t flow_id,
			LHA_type start_lsa_on_device,
			LHA_type end_lsa_on_device,
			uint16_t io_queue_id,
			uint16_t nvme_submission_queue_size,
			uint16_t nvme_completion_queue_size,
			IOFlowPriorityClass::Priority priority_class,
			double initial_occupancy_ratio,
			// experiment geometry
			unsigned int session_slot_index,
			unsigned int active_session_slots,
			unsigned int layers_per_session,
			unsigned int requests_per_layer,
			unsigned int request_size_sectors,
			unsigned int max_outstanding_requests,
			sim_time_type compute_interval_nano_sec,
			sim_time_type first_wave_start_nano_sec,
			sim_time_type wave_interval_nano_sec,
			unsigned int wave_count,
			unsigned int address_layout_seed,
			const std::string& record_path_prefix,
			const std::string& capture_path_prefix,
			// plumbing shared with every other flow
			HostInterface_Types SSD_device_type,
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
		~IOFlowKVSession();

		HostIORequest* GenerateNextRequest() override;
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
		void GetStatistics(Utils::WorkloadStatistics& stats) override;

		// --- addressing, exposed so a test and the capture tool agree with the flow ---

		// Sectors occupied by one logical session's prefix.
		static LHA_type PrefixSizeInSectors(unsigned int layers_per_session,
			unsigned int requests_per_layer, unsigned int request_size_sectors);
		// First sector of a logical session's prefix. Deterministic in the logical
		// session id alone, so every semantic mode and every physical model reads
		// exactly the same blocks for the same session.
		static LHA_type PrefixBaseLba(LHA_type range_start, LHA_type range_end,
			unsigned int logical_session_id, LHA_type prefix_sectors,
			unsigned int address_layout_seed = 0);

		// --- the address-layout seed ---------------------------------------------
		//
		// A seed here is an address-layout replica, not a sample of simulator noise:
		// the simulator is deterministic, so running one configuration five times
		// would produce five identical runs, not five samples.  What a seed varies
		// is which prefix region of the device each logical session lands on, and
		// nothing else — request count, layer structure, request size, compute
		// interval, wave arrivals, semantic mode and physical configuration are all
		// untouched.
		//
		// The mapping is an affine permutation of the prefix pool:
		//
		//     prefix_index(session, seed) = (a(seed) * session + b(seed)) mod P
		//
		// with gcd(a(seed), P) = 1, so the first P logical sessions occupy all P
		// prefixes exactly once before any reuse.  An ordinary random draw is not
		// usable here: it would collide, and two concurrent sessions sharing a
		// prefix would silently share blocks.
		//
		// Seed 0 is the identity layout (a = 1, b = 0), which is the sequential
		// mapping used before the seed existed.
		static unsigned int LayoutMultiplier(unsigned int address_layout_seed, unsigned int capacity);
		static unsigned int LayoutOffset(unsigned int address_layout_seed, unsigned int capacity);
		// Which prefix region of the pool a logical session occupies.
		static unsigned int PrefixIndex(unsigned int logical_session_id, unsigned int capacity,
			unsigned int address_layout_seed);
		// First sector of one request inside a prefix.
		static LHA_type RequestLba(LHA_type prefix_base, unsigned int layer_id,
			unsigned int request_id, unsigned int requests_per_layer,
			unsigned int request_size_sectors);
		// How many whole prefixes fit in a range; a run needs at least as many as
		// it has logical sessions.
		static unsigned int PrefixCapacity(LHA_type range_start, LHA_type range_end,
			LHA_type prefix_sectors);

		unsigned int AddressLayoutSeed() const { return address_layout_seed_; }
		unsigned int LogicalSessionId() const { return logical_session_id_; }
		unsigned int CurrentLayer() const { return layer_id_; }
		unsigned int OutstandingRequests() const { return outstanding_; }
		unsigned int CompletedInLayer() const { return completed_in_layer_; }
		bool SessionActive() const { return session_active_; }
		sim_time_type LastTtft() const { return last_ttft_; }

	protected:
		void nvmeConsumeIoRequest(CompletionQueueEntry*) override;
		void sataConsumeIoRequest(HostIORequest*) override;

	private:
		enum class KVEvent : int { WAVE_START = 1000, COMPUTE_DONE = 1001 };

		/* The tail shared by both completion entry points: the request-id lookup
		 * happens on each transport's own request object BEFORE the base class
		 * deletes it (findOutstandingRequest(cqe) for NVMe; the request pointer
		 * directly for SATA), so by the time this runs the fields it needs have
		 * already been captured into plain values -- it never touches `request`
		 * itself. */
		void finalizeCompletion(unsigned int request_id, LHA_type lba, unsigned int sectors, sim_time_type issued);

		// geometry
		unsigned int session_slot_index_;
		unsigned int active_session_slots_;
		unsigned int layers_per_session_;
		unsigned int requests_per_layer_;
		unsigned int request_size_sectors_;
		unsigned int max_outstanding_requests_;
		sim_time_type compute_interval_;
		sim_time_type first_wave_start_;
		sim_time_type wave_interval_;
		unsigned int wave_count_;
		unsigned int address_layout_seed_;

		// live session state
		bool session_active_;
		unsigned int wave_id_;
		unsigned int logical_session_id_;
		LHA_type prefix_base_;
		unsigned int layer_id_;
		unsigned int next_request_in_layer_;
		unsigned int completed_in_layer_;
		unsigned int outstanding_;
		bool waiting_for_compute_;
		sim_time_type session_arrival_;
		sim_time_type layer_issue_time_;
		sim_time_type layer_first_completion_;
		sim_time_type layer_last_completion_;
		sim_time_type compute_start_;
		sim_time_type last_ttft_;

		// issue bookkeeping: the request id a queued command belongs to, so a
		// completion can be attributed to its layer slot without a second lookup.
		std::unordered_map<HostIORequest*, unsigned int> request_ids_;

		// machine-readable output
		std::string record_path_prefix_;
		std::string capture_path_prefix_;
		std::ofstream request_records_;
		std::ofstream layer_records_;
		std::ofstream session_records_;
		std::ofstream capture_trace_;
		std::ofstream capture_sidecar_;

		void beginWave(unsigned int wave_id);
		/* A5.3 F-2.  The admission DECISION is separate from starting the session.
		 *
		 * Every WAVE_START is registered in StartSimulation, before the run begins, so at
		 * a shared timestamp it is processed before any completion or COMPUTE_DONE
		 * registered during the run -- the engine keeps one FIFO list per instant.  A wave
		 * arriving at exactly the instant its slot frees was therefore seen while the
		 * session was still active and refused, one nanosecond short: measured, interval
		 * 733,496 refused and 733,497 accepted on the same fixture.  The wave is now held
		 * locally instead, and the slot's release re-evaluates it at the same instant, so
		 * the outcome no longer depends on which of the two events the engine happens to
		 * deliver first.  A genuine overlap -- the slot still busy once time has moved past
		 * the arrival -- is still the hard failure it was. */
		void startSession(unsigned int wave_id);
		void admitPendingWave();
		void requirePendingWaveStillAdmissible();
		std::deque<std::pair<sim_time_type, unsigned int>> pending_waves_;
		void beginLayer();
		void fillLayerQueue();
		HostIORequest* makeLayerRequest(unsigned int request_id);
		void finishLayer();
		void finishSession();
		void openOutputs();
	};
}

#endif // !IOFLOWKVSESSION_H
