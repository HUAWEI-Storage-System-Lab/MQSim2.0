#ifndef DPUREQUESTENGINE_H
#define DPUREQUESTENGINE_H

#include <vector>

#include "HostFTLBase.h"
#include "DpuPageSplitter.h"
#include "DpuPlacementPolicy.h"
#include "../utils/XMLWriter.h"

namespace SSD_Components { class HostInterfaceBase; }

namespace SplitFTLComponents
{
	class DeviceManager;

	/* The DPU request engine that every placement policy runs on.
	 *
	 * It cuts a host command at every logical-page boundary, asks the policy where
	 * each page belongs, builds one backend child per fragment, dispatches them all
	 * before returning so none waits on another, and emits the host completion when
	 * the last one returns.
	 *
	 * The split of responsibility is the point of Stage 6B.7 and is locked:
	 *
	 *   this class   page decomposition, offset and length preservation,
	 *                parent/child lifetime, child construction, concurrent
	 *                eligibility, backend queue interaction, completion
	 *                association, join, shared validation, namespace bounds
	 *   the policy   which backend and which backend page ONE system page goes to
	 *
	 * Both shipped modes -- external `JBOF` and external `SplitFTLSimple` -- use
	 * this one engine on one physical construction path, and differ only by which
	 * policy object they are given.
	 *
	 * The optional data cache is a physical component of the DPU, not part of the
	 * policy.  When one is attached the host acknowledgement goes through it, so
	 * its DRAM timing and its write-back early-ACK behaviour are preserved exactly
	 * as before; when there is none the engine acknowledges directly.  See
	 * jbof_splitftl_parity.md for why the two modes currently differ here and why
	 * that is recorded rather than decided.
	 */
	/* M3 DPU/HostFTL execution model.  See DPUParameterSet::DPU_Core_Count's
	 * own comment: this event fires when one fragment's own simulated
	 * HostFTL compute time (split + placement-policy Resolve(), already
	 * done synchronously before this is scheduled) has finished occupying
	 * its assigned core, at which point the fragment is finally dispatched
	 * to the backend. Nothing else in this class uses the engine's own
	 * event channel today; the type is still checked explicitly so an
	 * unrelated event can never be mistaken for it. */
	enum class DpuRequestEngine_EventType : int { FRAGMENT_COMPUTE_FINISHED = 1 };

	class DpuRequestEngine : public HostFTLBase
	{
	public:
		DpuRequestEngine(const sim_object_id_type& id,
			unsigned int backend_count,
			unsigned int blocks_per_page,
			LHA_type backend_capacity_in_blocks,
			DpuPlacementPolicy* policy,
			DeviceManager* device_manager,
			SSD_Components::HostInterfaceBase* host_interface,
			DataCacheBase* data_cache,
			unsigned int core_count = 0,
			sim_time_type processing_time_per_fragment_ns = 0,
			unsigned int pages_per_stripe_unit = 1);
		~DpuRequestEngine() override;

		void ValidateSimulationConfig() override;
		void StartSimulation() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;
		void SetupTriggers() override;

		// Entry from the host interface.  Goes through the cache when one exists,
		// which calls back into OnRequestReadyToBackend.
		void HandleUserRequest(SSD_Components::UserRequest* request) override;
		// Split, resolve and dispatch.  Every fragment is eligible before this
		// returns.
		void OnRequestReadyToBackend(SSD_Components::UserRequest* request) override;
		// One fragment came back.  Retires it and, when it was the last, completes
		// the parent exactly once.
		void OnRequestCompleted(SSD_Components::UserRequest* request) override;

		unsigned int BlocksPerPage() const { return blocks_per_page_; }
		unsigned int BackendCount() const { return backend_count_; }
		const DpuPlacementPolicy* Policy() const { return policy_; }
		DpuPlacementPolicy* MutablePolicy() { return policy_; }
		LHA_type BackendCapacityInBlocks() const { return backend_capacity_in_blocks_; }
		/* Pages per stripe unit; 1 for the default per-page stripe. */
		unsigned int PagesPerStripeUnit() const { return pages_per_stripe_unit_; }
		/* Backend capacity rounded down to whole stripe units. */
		LHA_type StripedBackendCapacityInBlocks() const
		{
			const LHA_type unit = (LHA_type)blocks_per_page_ * (LHA_type)pages_per_stripe_unit_;
			return unit == 0 ? 0 : (backend_capacity_in_blocks_ / unit) * unit;
		}

		/* Test seam.  Counts what the engine did, so a test can show that two
		 * externally different modes ran through this same code rather than
		 * inferring it from the source.  Off the data path: two counters
		 * incremented per request, no allocation, no output, and nothing reads
		 * them in production. */
		struct Counters
		{
			unsigned long long Host_requests = 0;
			unsigned long long Fragments = 0;
			unsigned long long Parent_completions = 0;
			/* M3 DPU/HostFTL execution model. Incremented only on the
			 * core_count_>0 path, once per fragment whose dispatch was
			 * actually delayed past Simulator->Time() by core contention
			 * (i.e. its assigned core was not already free) -- direct,
			 * observable evidence that contention occurred, not merely that
			 * the model is configured. Always 0 when DPU_Core_Count==0. */
			unsigned long long Fragments_queued_for_core = 0;
		};
		const Counters& EngineCounters() const { return counters_; }
		/* Emitted into the result document by DPUDevice, for both external modes.
		 * It is the evidence that they share this engine: only this class writes
		 * this element, so its presence and its fragment count for a given request
		 * pattern is an observation rather than an inference from the source. */
		void ReportEngineCountersInXML(Utils::XmlWriter& xmlwriter) const;

		unsigned int CoreCount() const { return core_count_; }
		sim_time_type ProcessingTimePerFragmentNs() const { return processing_time_per_fragment_ns_; }

	private:
		unsigned int backend_count_;
		unsigned int blocks_per_page_;
		unsigned int pages_per_stripe_unit_;
		LHA_type backend_capacity_in_blocks_;
		DpuPlacementPolicy* policy_;                         // borrowed
		DeviceManager* device_manager_;                      // borrowed
		SSD_Components::HostInterfaceBase* host_interface_;  // borrowed
		Counters counters_;

		/* M3 DPU/HostFTL execution model -- see DPUParameterSet::DPU_Core_Count's
		 * own comment. core_count_==0 (the default) means core_next_free_ is
		 * never populated and DispatchFragment is called synchronously, in the
		 * same loop iteration that builds the fragment -- the EXACT, unchanged
		 * code path every configuration before this milestone already runs. */
		unsigned int core_count_;
		sim_time_type processing_time_per_fragment_ns_;
		std::vector<sim_time_type> core_next_free_;  // one entry per core; empty when disabled

		// Builds one fragment's child request and destination (shared by both
		// the disabled and the core-contention path), without dispatching it.
		SSD_Components::UserRequest* BuildFragmentChild(SSD_Components::UserRequest* request,
			const DpuPageFragment& fragment, unsigned int& destination_out);
		// Hands one already-built child to the backend. The only call site that
		// ever invokes device_manager_->HandleUserRequest for a fragment.
		void DispatchFragment(SSD_Components::UserRequest* child, unsigned int destination);
		// Picks the core with the smallest Expected_finish_time-style next-free
		// timestamp (the same pattern NVM::FlashMemory::Die uses for NAND dies),
		// reserves it through `finish`, and returns that finish time.
		// `was_queued_out` is set true when the chosen core was not already
		// free at Simulator->Time() -- i.e. this fragment's start was pushed
		// back by another fragment's own compute, not merely given its own
		// processing duration.
		sim_time_type ReserveSoonestFreeCore(bool& was_queued_out);
	};
}

#endif // !DPUREQUESTENGINE_H
