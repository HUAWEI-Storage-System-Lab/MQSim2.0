#include "DpuRequestEngine.h"

#include "DataCache.h"
#include "DeviceManager.h"
#include "../sim/Engine.h"
#include "../ssd/HostInterfaceBase.h"
#include "../ssd/UserRequest.h"

namespace SplitFTLComponents
{
	DpuRequestEngine::DpuRequestEngine(const sim_object_id_type& id,
		unsigned int backend_count,
		unsigned int blocks_per_page,
		LHA_type backend_capacity_in_blocks,
		DpuPlacementPolicy* policy,
		DeviceManager* device_manager,
		SSD_Components::HostInterfaceBase* host_interface,
		DataCacheBase* data_cache,
		unsigned int core_count,
		sim_time_type processing_time_per_fragment_ns,
		unsigned int pages_per_stripe_unit)
		: HostFTLBase(id, data_cache),
		  backend_count_(backend_count),
		  blocks_per_page_(blocks_per_page),
		  pages_per_stripe_unit_(pages_per_stripe_unit),
		  backend_capacity_in_blocks_(backend_capacity_in_blocks),
		  policy_(policy),
		  device_manager_(device_manager),
		  host_interface_(host_interface),
		  core_count_(core_count),
		  processing_time_per_fragment_ns_(processing_time_per_fragment_ns),
		  core_next_free_(core_count, 0)
	{
	}

	DpuRequestEngine::~DpuRequestEngine() { delete policy_; }

	void DpuRequestEngine::ValidateSimulationConfig()
	{
		/* The builder refuses an impossible configuration before constructing
		 * anything, so these cannot fire from a built subsystem.  They are stated
		 * because a division by either would otherwise be silent, and because this
		 * object is reachable from a test that did not go through the builder. */
		if (backend_count_ == 0) {
			PRINT_ERROR("DPU request engine " << ID() << " was given zero backend SSDs.")
		}
		if (blocks_per_page_ == 0) {
			PRINT_ERROR("DPU request engine " << ID() << " was given a logical page of zero blocks.")
		}
		if (pages_per_stripe_unit_ == 0) {
			PRINT_ERROR("DPU request engine " << ID() << " was given a stripe unit of zero pages.")
		}
		if (policy_ == nullptr || device_manager_ == nullptr || host_interface_ == nullptr) {
			PRINT_ERROR("DPU request engine " << ID() << " is missing its policy, device manager or "
				<< "host interface.")
		}
	}

	void DpuRequestEngine::StartSimulation() {}

	void DpuRequestEngine::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		if (event->Type == static_cast<int>(DpuRequestEngine_EventType::FRAGMENT_COMPUTE_FINISHED)) {
			/* The fragment's own compute time (already charged against its core
			 * in ReserveSoonestFreeCore, at the time this event was scheduled)
			 * has finished. Dispatch it now -- the same, single call site
			 * DispatchFragment uses for the core_count_==0 path, so a fragment
			 * is dispatched exactly once either way. */
			SSD_Components::UserRequest* child = (SSD_Components::UserRequest*)event->Parameters;
			DispatchFragment(child, (unsigned int)child->backendTargetSsdId);
		}
	}

	sim_time_type DpuRequestEngine::ReserveSoonestFreeCore(bool& was_queued_out)
	{
		/* Soonest-free-server selection: optimal for N identical, nonpreemptive
		 * parallel machines processing equal-duration jobs (every fragment costs
		 * the same processing_time_per_fragment_ns_) -- the same
		 * Expected_finish_time pattern NVM::FlashMemory::Die already uses for
		 * NAND die availability, generalized from one resource to core_count_. */
		std::size_t best = 0;
		for (std::size_t i = 1; i < core_next_free_.size(); i++) {
			if (core_next_free_[i] < core_next_free_[best]) {
				best = i;
			}
		}
		const sim_time_type now = Simulator->Time();
		was_queued_out = core_next_free_[best] > now;
		const sim_time_type start = was_queued_out ? core_next_free_[best] : now;
		const sim_time_type finish = start + processing_time_per_fragment_ns_;
		core_next_free_[best] = finish;
		return finish;
	}

	void DpuRequestEngine::DispatchFragment(SSD_Components::UserRequest* child, unsigned int destination)
	{
		device_manager_->HandleUserRequest(child, destination);
	}

	void DpuRequestEngine::SetupTriggers()
	{
		if (Data_cache) {
			((DataCache*)Data_cache)->SetReadyToBackendTarget(this);
		}
		if (device_manager_ != nullptr) {
			device_manager_->SetRequestCompletedTarget(this);
		}
		MQSimEngine::SimObject::SetupTriggers();
	}

	void DpuRequestEngine::HandleUserRequest(SSD_Components::UserRequest* request)
	{
		counters_.Host_requests++;
		if (Data_cache) {
			/* The cache decides when the request is ready for the backend and calls
			 * back into OnRequestReadyToBackend.  Its timing and its write-back
			 * early-ACK behaviour are unchanged by this stage. */
			Data_cache->HandleUserRequest(request);
		} else {
			OnRequestReadyToBackend(request);
		}
	}

	void DpuRequestEngine::OnRequestReadyToBackend(SSD_Components::UserRequest* request)
	{
		if (request->sizeInSectors == 0) {
			PRINT_ERROR("The DPU received a zero-length request from stream " << request->streamId
				<< ". A command that names no logical blocks must not reach the page splitter.")
		}

		std::vector<DpuPageFragment> fragments;
		DpuPageSplitter::Split(request->Start_LBA, (LHA_type)request->sizeInSectors,
			blocks_per_page_, backend_count_, fragments, pages_per_stripe_unit_);

		/* Build every child before dispatching any of them.  The outstanding count
		 * has to be complete before the first completion can arrive: a backend
		 * completion delivered during the dispatch loop could otherwise drive a
		 * partially-populated count to zero and complete the parent while fragments
		 * were still being created. */
		request->jbofChildCount = (unsigned int)fragments.size();
		request->jbofOutstandingChildren = (unsigned int)fragments.size();

		std::vector<SSD_Components::UserRequest*> children;
		std::vector<unsigned int> destinations;
		children.reserve(fragments.size());
		destinations.reserve(fragments.size());

		for (auto const& fragment : fragments) {
			unsigned int destination = 0;
			children.push_back(BuildFragmentChild(request, fragment, destination));
			destinations.push_back(destination);
		}

		counters_.Fragments += fragments.size();

		/* Dispatch.  core_count_==0 (the default): one loop, so no fragment
		 * waits on another -- two fragments bound for different backends are
		 * outstanding at the same time, exactly as before this milestone. What
		 * throttles them is the backend queue depth, the available command
		 * identifiers and the PCIe fabric -- this layer adds no ordering of its
		 * own.
		 *
		 * core_count_>0: each fragment's own HostFTL compute time is charged
		 * against the soonest-free of core_count_ DPU cores (nonpreemptive,
		 * assigned in this same loop's order) BEFORE it is handed to the
		 * backend -- fragments competing for the same core queue behind each
		 * other here; fragments on different cores (or, when idle, the same
		 * core at different times) still dispatch independently. Once
		 * dispatched, a fragment proceeds exactly as the disabled path does --
		 * this stage adds no backend-side ordering either way. */
		for (std::size_t i = 0; i < children.size(); i++) {
			if (core_count_ == 0) {
				DispatchFragment(children[i], destinations[i]);
			} else {
				children[i]->backendTargetSsdId = destinations[i];
				bool was_queued = false;
				const sim_time_type finish = ReserveSoonestFreeCore(was_queued);
				if (was_queued) {
					counters_.Fragments_queued_for_core++;
				}
				Simulator->RegisterSimEvent(finish, this, children[i],
					static_cast<int>(DpuRequestEngine_EventType::FRAGMENT_COMPUTE_FINISHED));
			}
		}
	}

	SSD_Components::UserRequest* DpuRequestEngine::BuildFragmentChild(
		SSD_Components::UserRequest* request, const DpuPageFragment& fragment, unsigned int& destination_out)
	{
		/* EVERY page is resolved independently.  The first page's destination
		 * never implicitly decides where a later page goes -- which is exactly
		 * what the pre-6B.7 SplitFTL path did, routing a whole multi-page
		 * request by the page its first sector fell in. */
		DpuPlacementRequest placement;
		placement.System_lpa = DpuPageSplitter::SystemLpaFor(fragment.Host_LBA, blocks_per_page_);
		placement.Operation = request->type;
		placement.Offset_in_page = (unsigned int)(fragment.Host_LBA % (LHA_type)blocks_per_page_);
		placement.Length = fragment.Length;
		placement.Stream_id = request->streamId;
		placement.Placement_hint = request->fdpPlacementIdentifier;

		const DpuPlacementDecision decision = policy_->Resolve(placement);

		if (decision.Backend_ssd_id >= backend_count_) {
			PRINT_ERROR("Placement policy " << policy_->Name() << " sent system page "
				<< placement.System_lpa << " to backend " << decision.Backend_ssd_id
				<< ", but there are only " << backend_count_ << " backends.")
		}
		/* The engine, not the policy, turns a backend PAGE into a backend block
		 * address.  A policy never has to reason about partial pages. */
		const LHA_type backend_lba = decision.Backend_lpa * (LHA_type)blocks_per_page_
			+ (LHA_type)placement.Offset_in_page;
		if (backend_lba + (LHA_type)fragment.Length > backend_capacity_in_blocks_) {
			PRINT_ERROR("Placement policy " << policy_->Name() << " sent system page "
				<< placement.System_lpa << " to backend block " << backend_lba << " + "
				<< fragment.Length << " blocks, past the " << backend_capacity_in_blocks_
				<< "-block namespace of backend " << decision.Backend_ssd_id << ".")
		}

		SSD_Components::UserRequest* child = new SSD_Components::UserRequest();
		child->priorityClass = request->priorityClass;
		child->Start_LBA = backend_lba;
		child->sizeInSectors = fragment.Length;
		/* A deallocate moves no data, so it carries no bytes -- the convention
		 * the NVMe host interface uses when it decodes one. */
		child->sizeInByte = request->type == SSD_Components::UserRequestType::TRIM
			? 0
			: fragment.Length * SECTOR_SIZE_IN_BYTE;
		child->type = request->type;
		child->streamId = request->streamId;
		child->fdpPlacementIdentifier = request->fdpPlacementIdentifier;
		child->statInitiationTime = Simulator->Time();
		/* No host command info and no host data buffer: those belong to the
		 * parent, and copying the pointers would free them once per fragment. */
		child->ioCommandInfo = nullptr;
		child->data = nullptr;
		child->jbofParent = request;
		destination_out = decision.Backend_ssd_id;
		return child;
	}

	void DpuRequestEngine::OnRequestCompleted(SSD_Components::UserRequest* request)
	{
		SSD_Components::UserRequest* parent = request->jbofParent;
		if (parent == nullptr) {
			PRINT_ERROR("The DPU received a backend completion for a request that is not a fragment "
				<< "of any host command. Every request this engine dispatches is a fragment.")
		}
		if (parent->jbofOutstandingChildren == 0) {
			PRINT_ERROR("The DPU received a completion for a fragment of a host command that already "
				<< "has none outstanding. The fragment was completed twice, or its parent was "
				<< "completed early.")
		}

		/* Tell the policy this page landed, before the child is destroyed.  A
		 * stateless policy ignores it. */
		DpuPlacementRequest placement;
		placement.System_lpa = request->Start_LBA / (LHA_type)blocks_per_page_;
		placement.Operation = request->type;
		placement.Offset_in_page = (unsigned int)(request->Start_LBA % (LHA_type)blocks_per_page_);
		placement.Length = request->sizeInSectors;
		placement.Stream_id = request->streamId;
		placement.Placement_hint = request->fdpPlacementIdentifier;
		DpuPlacementDecision decision;
		decision.Backend_ssd_id = (unsigned int)request->backendTargetSsdId;
		decision.Backend_lpa = placement.System_lpa;
		policy_->OnComplete(placement, decision);

		for (auto transaction : request->transactionList) {
			delete transaction;
		}
		/* LeakSanitizer finding, confirmed via run_sanitizer.sh cell F.
		 * This fragment's own `data` starts null (set explicitly where the
		 * fragment is created, a few lines above this function, specifically
		 * so copying the PARENT's own data pointer here could never double-
		 * free it) -- but DeviceManagerBackendQueuePair::ReadMessagePayload
		 * lazily allocates a NEW buffer directly on whichever UserRequest it
		 * is handed once the backend actually DMAs this fragment's own write
		 * payload, and that is always this child, never the parent (the
		 * parent is never registered in pending_write_data_requests_).  The
		 * conditional free below mirrors DELETE_REQUEST_NVME's own `data`
		 * check exactly (src/ssd/HostInterfaceBase.h) -- never a problem
		 * for a fragment whose payload stayed in flight with the backend
		 * and was never locally re-staged. */
		if (request->data != nullptr) {
			delete[] (char*)request->data;
			request->data = nullptr;
		}
		delete request;

		parent->jbofOutstandingChildren--;
		if (parent->jbofOutstandingChildren > 0) {
			return;
		}

		/* Last fragment.  This is the only place a host command is completed: no
		 * fragment ever produces a host completion of its own. */
		counters_.Parent_completions++;
		if (Data_cache) {
			((DataCache*)Data_cache)->CompleteBackendRequest(parent);
		} else {
			host_interface_->NotifyUserRequestServiced(parent);
		}
	}
}

namespace SplitFTLComponents
{
	void DpuRequestEngine::ReportEngineCountersInXML(Utils::XmlWriter& xmlwriter) const
	{
		std::string tag = "DPU.RequestEngine";
		xmlwriter.WriteStartElementTag(tag);
		std::string attr = "Policy";
		std::string val = policy_ != nullptr ? policy_->Name() : std::string("none");
		xmlwriter.WriteAttributeStringInline(attr, val);
		attr = "Blocks_Per_Page";
		val = std::to_string(blocks_per_page_);
		xmlwriter.WriteAttributeStringInline(attr, val);
		/* Only when wider than a page, so per-page result files are unchanged. */
		if (pages_per_stripe_unit_ > 1) {
			attr = "Stripe_Unit_Sectors";
			val = std::to_string((unsigned long long)pages_per_stripe_unit_ * blocks_per_page_);
			xmlwriter.WriteAttributeStringInline(attr, val);
		}
		attr = "Host_Requests";
		val = std::to_string(counters_.Host_requests);
		xmlwriter.WriteAttributeStringInline(attr, val);
		attr = "Fragments";
		val = std::to_string(counters_.Fragments);
		xmlwriter.WriteAttributeStringInline(attr, val);
		attr = "Parent_Completions";
		val = std::to_string(counters_.Parent_completions);
		xmlwriter.WriteAttributeStringInline(attr, val);
		attr = "DPU_Core_Count";
		val = std::to_string(core_count_);
		xmlwriter.WriteAttributeStringInline(attr, val);
		attr = "Fragments_Queued_For_Core";
		val = std::to_string(counters_.Fragments_queued_for_core);
		xmlwriter.WriteAttributeStringInline(attr, val);
		xmlwriter.WriteEndElementTag();
	}
}
