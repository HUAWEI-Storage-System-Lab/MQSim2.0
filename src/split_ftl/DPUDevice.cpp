#include "DPUDevice.h"

#include <algorithm>
#include <numeric>
#include <set>
#include "../ssd/FTL.h"
#include "../ssd/SSDDevice.h"
#include "DpuRequestEngine.h"
#include "DeviceManager.h"
#include "DataCacheBase.h"

#include <cmath>



namespace SplitFTLComponents
{
	DPUDevice::DPUDevice(sim_object_id_type simulationId, Communication_Components::RDMANIC* nic)
		: StorageSubsystem(simulationId), nic_(nic)
	{
	}

	/* Ownership/teardown repair.
	 *
	 * Before this repair every object below was allocated by
	 * StorageSubsystemBuilder::buildDpuStorageSubsystem and handed to this
	 * device (or to one of its subsystems) only as a non-owning wiring
	 * pointer -- nothing in the simulator ever freed any of them.
	 * Engine::Reset()'s object registry is explicitly a
	 * non-owning registry (see Engine.cpp) and stays that way -- this
	 * destructor, not the engine, is what now frees them.
	 *
	 * Destruction order follows the REVERSE of construction/wiring order in
	 * buildDpuStorageSubsystem: the request-processing logic that USES the
	 * other subsystems is torn down first, the backend devices and PCIe/RDMA
	 * fabric those subsystems route through come last. This is not load-
	 * bearing by itself -- every class deleted here has either an empty body
	 * (DataCache, DeviceManager's new destructor only frees its OWN internal
	 * arrays) or an implicit/default destructor with no member that is
	 * dereferenced during its own teardown (DeviceManagerBackendQueuePair,
	 * PCIeRootComplex, PCIeLink, PCIeSwitch, RDMANIC, RDMANetwork: all
	 * verified by inspection), so no step below reads through a pointer this
	 * destructor has already invalidated -- but the order is kept dependency-
	 * respecting rather than relying on that triviality persisting.
	 *
	 * None of this performs a NAND drain or runs additional simulated events:
	 * by the time main.cpp's scenario loop reaches `delete storageSubsystem`,
	 * Simulator->StartSimulation() has already returned with an empty event
	 * queue (Engine::StartSimulation's own exit condition), so no pending
	 * SimEvent can reference an object freed here. */
	DPUDevice::~DPUDevice()
	{
		delete _firmware;
		_firmware = nullptr;

		delete data_cache_;
		data_cache_ = nullptr;

		delete device_manager_;
		device_manager_ = nullptr;

		for (auto* pcie_switch : backend_pcie_switches_) {
			delete pcie_switch;
		}
		backend_pcie_switches_.clear();

		for (auto* pcie_link : backend_pcie_links_) {
			delete pcie_link;
		}
		backend_pcie_links_.clear();

		for (unsigned int i = 0; i < backend_ssd_count_; i++) {
			delete backend_ssds_[i];
		}
		delete[] backend_ssds_;
		backend_ssds_ = nullptr;
		backend_ssd_count_ = 0;

		delete host_nic_;
		host_nic_ = nullptr;

		delete nic_;
		nic_ = nullptr;

		delete rdma_network_;
		rdma_network_ = nullptr;
	}

	void DPUDevice::SetDataCache(SplitFTLComponents::DataCacheBase* data_cache)
	{
		data_cache_ = data_cache;
	}

	void DPUDevice::SetDeviceManager(SplitFTLComponents::DeviceManager* device_manager)
	{
		device_manager_ = device_manager;
	}

	void DPUDevice::SetFabric(Communication_Components::RDMANetwork* rdma_network,
		Communication_Components::RDMANIC* host_nic,
		std::vector<Communication_Components::PCIeLink*> backend_pcie_links,
		std::vector<Communication_Components::PCIeSwitch*> backend_pcie_switches)
	{
		rdma_network_ = rdma_network;
		host_nic_ = host_nic;
		backend_pcie_links_ = std::move(backend_pcie_links);
		backend_pcie_switches_ = std::move(backend_pcie_switches);
	}

	void DPUDevice::AttachToNic(SplitFTLComponents::DPUHostInterface* host_interface)
	{
		nic_->ConnectToMessageReceivedSignal(SplitFTLComponents::DPUHostInterface::MessageFromHostWrapper, host_interface);
	}

	void DPUDevice::SetBackendSSDs(SSDDevice** ssds, unsigned int count)
	{
		backend_ssds_ = ssds;
		backend_ssd_count_ = count;
	}

	void DPUDevice::AttachToHost(Communication_Components::PCIeSwitch*, uint16_t)
	{
		// This function may not be directly used in the SplitFTL model
		// as the DPU connects via RDMA, not directly to the host's PCIe switch.
	}

	void DPUDevice::PerformPreconditioning(std::vector<Utils::WorkloadStatistics*> workloadStats)
	{
		/* Aggregate preconditioning for the enclosure (N-20).
		 *
		 * The rule this implements, and the reason it lives here rather than in the
		 * backends: SELECTION IS GLOBAL AND HAPPENS FIRST.  Handing each backend an
		 * occupancy percentage and letting it choose its own pages would give an
		 * aggregate occupancy that is only approximately right, and would make the
		 * result depend on how many backends there happen to be rather than on what
		 * the workload asked for.
		 *
		 *   aggregate namespace -> exact target -> global selection
		 *     -> placement policy -> per-backend plans -> backend realization
		 *     -> verification
		 *
		 * Nothing here is timed.  No command is enqueued, no simulated time passes,
		 * no host completion is produced and no workload statistic moves; this
		 * writes the metadata a populated device would already have.
		 *
		 * It initializes LOGICAL OCCUPANCY.  It does not synthesize an aged device:
		 * there is no fabricated erase history, no historical garbage collection and
		 * no invented fragmentation.  N-25 covers that and remains open. */
		auto* engine = dynamic_cast<DpuRequestEngine*>(_firmware);
		if (engine == nullptr) {
			PRINT_ERROR("The DPU cannot precondition without its request engine.")
		}
		const unsigned int backend_count = backend_ssd_count_;
		if (backend_count == 0 || backend_ssds_ == nullptr) {
			PRINT_ERROR("The DPU cannot precondition with no backend SSDs.")
		}

		for (auto const& stat : workloadStats) {
			if (stat == nullptr) {
				continue;
			}
			const long long occupancy_percent = std::llround(stat->Initial_occupancy_ratio * 100.0);
			if (occupancy_percent < 0 || occupancy_percent > 100) {
				PRINT_ERROR("Initial occupancy must be between 0% and 100%, but stream "
					<< stat->Stream_id << " requested " << occupancy_percent << "%.")
			}

			/* HOT_COLD is deliberately NOT accepted here and is NOT quietly treated
			 * as RANDOM, which would silently give the maintainer a different
			 * experiment from the one they configured.  N-22 remains open. */
			SSD_Components::PreconditioningStrategy strategy =
				SSD_Components::PreconditioningStrategy::RANDOM;
			if (stat->Type != Utils::Workload_Type::SYNTHETIC) {
				/* A trace or replay workload has no synthetic address generator, so it
				 * has no address distribution to read: WorkloadStatistics leaves the
				 * field at its struct default and it means nothing here.  Selection is
				 * uniform over the aggregate namespace, which is the locked occupancy
				 * rule applied literally -- X% of the usable logical address space,
				 * independent of the workload's access locality.
				 *
				 * The standalone path agrees.  N-37 aligned it on this same rule, so a
				 * trace now builds the same initial state on a single SSD as it does
				 * here; see FTL::selectPreconditioningLpasUniformly. */
				strategy = SSD_Components::PreconditioningStrategy::RANDOM;
			} else
			switch (stat->Address_distribution_type) {
			case Utils::Address_Distribution_Type::STREAMING:
				strategy = SSD_Components::PreconditioningStrategy::STREAMING;
				break;
			case Utils::Address_Distribution_Type::RANDOM_UNIFORM:
				strategy = SSD_Components::PreconditioningStrategy::RANDOM;
				break;
			default:
				if (occupancy_percent > 0) {
					PRINT_ERROR("Preconditioning an enclosure supports STREAMING and RANDOM_UNIFORM "
						<< "address distributions only. The hot/cold distributions are not "
						<< "implemented and are not silently treated as uniform; see N-22. This is a "
						<< "current limitation, not a permanent one.")
				}
				break;
			}

			/* The aggregate namespace the workload sees, and the exact target.  Same
			 * half-up integer arithmetic the single-device path locked in 6B.3 -- no
			 * approximation, and no silent reduction. */
			const LHA_type backend_capacity = engine->BackendCapacityInBlocks()
				/ (LHA_type)engine->BlocksPerPage();
			/* Only whole stripe units of each backend are in the namespace (see the builder). */
			const LPA_type stripe_unit_pages = (LPA_type)engine->PagesPerStripeUnit();
			const LHA_type striped_backend_pages = engine->StripedBackendCapacityInBlocks()
				/ (LHA_type)engine->BlocksPerPage();
			const LHA_type aggregate_pages = striped_backend_pages * (LHA_type)backend_count;
			const LHA_type target_pages =
				(aggregate_pages * (LHA_type)occupancy_percent + 50) / 100;

			if (target_pages == 0) {
				continue;
			}
			for (unsigned int i = 0; i < backend_count; i++) {
				if (!backend_ssds_[i]->SupportsPreconditioning()) {
					PRINT_ERROR("Stream " << stat->Stream_id << " requests " << occupancy_percent
						<< "% initial occupancy, but backend " << i << " uses an address mapping unit "
						<< "for which preconditioning is not implemented. Set "
						<< "Initial_Occupancy_Percentage to 0 for this configuration. This is a "
						<< "current limitation, not a permanent one.")
				}
			}

			/* ONE authoritative seed drives the global selection.  Per-backend seeds
			 * are derived from it and the backend index, so the outcome cannot depend
			 * on the order backends are stored or visited in.
			 *
			 * N-38: that seed is the DEVICE's preconditioning counter, not the flow's
			 * address-generator seed this used to read.  The 6B.3 RNG contract gives
			 * preconditioning one seed and one counter -- FTL::preconditioning_seed,
			 * taken from the device seed, with every generator preconditioning needs
			 * drawn from `preconditioning_seed++`.  The flow's
			 * random_address_generator_seed is a WORKLOAD generator's seed in that
			 * same contract, and a second authority for one decision made a standalone
			 * SSD and a one-backend enclosure select differently for one
			 * configuration.  It was not even a seed for every workload: only
			 * IOFlowSynthetic ever writes that field, so a trace or replay enclosure
			 * selected from the struct default 0 no matter what the configuration
			 * said, and no setting could change it.
			 *
			 * Drawn from backend 0 because the backends are built from one
			 * DeviceParameterSet and backend 0's counter is the one a standalone
			 * device of the same configuration would consume.  One draw per stream,
			 * exactly as the standalone path consumes one per selection. */
			auto* seed_owner = dynamic_cast<SSD_Components::FTL*>(backend_ssds_[0]->GetFirmware());
			if (seed_owner == nullptr) {
				PRINT_ERROR("Backend 0 has no FTL to take the preconditioning seed from.")
			}
			const uint64_t global_seed = (uint64_t)seed_owner->NextPreconditioningSeed();

			/* LOCKED PLACEMENT GRANULARITY, lifted to the enclosure.
			 *
			 * A backend may refuse to place single pages: ZNS places whole zones,
			 * because a zone can hold a sequential prefix but never a set with holes.
			 * The stripe map sends system page H to backend H % N at backend page
			 * H / N, so a contiguous run of N * unit system pages -- starting on a
			 * multiple of N * unit -- lands as exactly one whole unit on EVERY
			 * backend.  That run is therefore the enclosure's own placement unit, and
			 * selecting over it keeps the global-selection-first rule intact while
			 * still respecting what each backend can physically place.
			 *
			 * Truncating the last such unit preserves the prefix property on every
			 * backend: within a run beginning on a multiple of N, backend b receives
			 * backend pages base/N, base/N + 1, ... contiguously, so a short run
			 * leaves each backend a prefix, never a hole.  With a stripe unit of P pages
			 * the run is lcm(unit, P) * N pages, which keeps the same property; P = 1
			 * gives unit * N. */
			LPA_type backend_unit_pages = backend_ssds_[0]->PreconditioningUnitPages();
			for (unsigned int i = 1; i < backend_count; i++) {
				const LPA_type other = backend_ssds_[i]->PreconditioningUnitPages();
				if (other != backend_unit_pages) {
					PRINT_ERROR("Backend 0 places preconditioning in units of " << backend_unit_pages
						<< " pages but backend " << i << " uses " << other << ". A striped enclosure "
						<< "cannot hold a mixed placement granularity, because one system-page run "
						<< "would be a whole unit on one backend and a fragment on another.")
				}
			}
			if (backend_unit_pages == 0) {
				PRINT_ERROR("A backend reported a preconditioning placement unit of zero pages.")
			}
			const LPA_type stripe_lcm_pages = std::lcm(backend_unit_pages, stripe_unit_pages);
			const LPA_type aggregate_unit_pages = stripe_lcm_pages * (LPA_type)backend_count;
			const LPA_type usable_units = aggregate_pages / aggregate_unit_pages;
			const LPA_type target_units =
				(target_pages + aggregate_unit_pages - 1) / aggregate_unit_pages;
			if (target_units > usable_units) {
				PRINT_ERROR("Stream " << stat->Stream_id << " requests " << target_pages
					<< " aggregate pages, which needs " << target_units << " placement units of "
					<< aggregate_unit_pages << " pages, but only " << usable_units
					<< " whole units are addressable across " << backend_count << " backends.")
			}
			const SSD_Components::PreconditioningSelector selector(usable_units, target_units,
				strategy, global_seed);

			/* Walk the selection in canonical order and ask the policy where each
			 * page belongs.  Canonical order matters: a future stateful policy sees
			 * the pages in a defined sequence, never in whatever order a container
			 * happened to iterate. */
			std::vector<std::map<LPA_type, page_status_type>> per_backend(backend_count);
			/* The selected set itself, in ascending order, for the digest below.  The
			 * per-backend maps cannot stand in for it: they hold BACKEND pages after
			 * the placement policy has run, so two different global selections can
			 * produce the same per-backend key sets under a different policy. */
			std::set<LHA_type> selected_system_lpas;
			LHA_type placed_pages = 0;
			for (LHA_type u = 0; u < selector.Count() && placed_pages < target_pages; u++) {
			  const LHA_type unit_base = selector.At(u) * aggregate_unit_pages;
			  const LHA_type pages_here =
				  std::min<LHA_type>(aggregate_unit_pages, target_pages - placed_pages);
			  for (LHA_type k = 0; k < pages_here; k++) {
				const LHA_type system_lpa = unit_base + k;
				selected_system_lpas.insert(system_lpa);
				placed_pages++;

				DpuPlacementRequest placement;
				placement.System_lpa = system_lpa;
				placement.Operation = SSD_Components::UserRequestType::WRITE;
				placement.Offset_in_page = 0;
				placement.Length = engine->BlocksPerPage();
				placement.Stream_id = stat->Stream_id;
				placement.Placement_hint = stat->Fdp_placement_identifier;

				const DpuPlacementDecision decision = engine->MutablePolicy()->Precondition(placement);
				if (decision.Backend_ssd_id >= backend_count) {
					PRINT_ERROR("Placement policy " << engine->Policy()->Name() << " sent system page "
						<< system_lpa << " to backend " << decision.Backend_ssd_id << " during "
						<< "preconditioning, but there are only " << backend_count << " backends.")
				}
				if (decision.Backend_lpa >= backend_capacity) {
					PRINT_ERROR("Placement policy " << engine->Policy()->Name() << " sent system page "
						<< system_lpa << " to backend page " << decision.Backend_lpa
						<< ", past the " << backend_capacity << "-page namespace of backend "
						<< decision.Backend_ssd_id << ".")
				}
				if (!per_backend[decision.Backend_ssd_id]
						.insert({decision.Backend_lpa, FULL_PROGRAMMED_PAGE}).second) {
					PRINT_ERROR("Placement policy " << engine->Policy()->Name() << " sent two system "
						<< "pages to backend " << decision.Backend_ssd_id << " page "
						<< decision.Backend_lpa << ". A preconditioning placement must be injective.")
				}
			  }
			}
			if (placed_pages != target_pages) {
				PRINT_ERROR("Global selection placed " << placed_pages << " of the " << target_pages
					<< " pages the exact target requires.")
			}

			/* Realize, backend by backend.  Each owns its own FTL structures, its own
			 * valid/free/invalid bookkeeping and its own placement-handle behaviour;
			 * the enclosure manufactures none of that. */
			LHA_type populated_total = 0;
			for (unsigned int i = 0; i < backend_count; i++) {
				SSD_Components::PreconditioningPlan plan;
				plan.Usable_logical_pages = backend_capacity;
				plan.Target_pages = (LHA_type)per_backend[i].size();
				plan.Strategy = strategy;
				plan.Seed = SSD_Components::DerivePreconditioningSeed(global_seed, i);
				plan.Placement_hint = stat->Fdp_placement_identifier;
				plan.Has_placement_hint = stat->Has_fdp_placement_identifier;

				const SSD_Components::PreconditioningResult result =
					backend_ssds_[i]->PreconditionFromPlan(stat->Stream_id, plan, per_backend[i]);

				if (result.Populated_logical_pages != plan.Target_pages) {
					PRINT_ERROR("Backend " << i << " was asked to populate " << plan.Target_pages
						<< " logical pages and reported " << result.Populated_logical_pages
						<< ". Silent substitution is not allowed.")
				}
				populated_total += result.Populated_logical_pages;
			}

			if (populated_total != target_pages) {
				PRINT_ERROR("The enclosure asked for " << target_pages << " logical pages across "
					<< backend_count << " backends and " << populated_total << " were populated.")
			}

			/* The same FNV-1a over the selected set, in ascending order, that the
			 * standalone banner prints -- here over the SYSTEM LPAs the global
			 * selection chose, which is the enclosure's selected set.  Without it the
			 * seed contract is unfalsifiable on this path: a count cannot tell
			 * whether two seeds chose the same pages, and the enclosure banner
			 * reported only counts.  Emitted only when preconditioning is enabled,
			 * which no frozen workload baseline turns on, and to the console rather
			 * than to the result document. */
			uint64_t selected_digest = 1469598103934665603ULL;
			for (auto const& key : selected_system_lpas) {
				for (int byte_index = 0; byte_index < 8; byte_index++) {
					selected_digest ^= ((uint64_t)key >> (byte_index * 8)) & 0xffULL;
					selected_digest *= 1099511628211ULL;
				}
			}

			PRINT_MESSAGE("Preconditioned enclosure stream " << stat->Stream_id << ": requested "
				<< occupancy_percent << "% of " << aggregate_pages << " aggregate logical pages, "
				<< "target " << target_pages << ", populated " << populated_total << ", strategy "
				<< (strategy == SSD_Components::PreconditioningStrategy::STREAMING ? "STREAMING" : "RANDOM")
				<< ", policy " << engine->Policy()->Name()
				<< ", digest 0x" << std::hex << selected_digest << std::dec)
		}
	}


	void DPUDevice::StartSimulation()
	{
	}

	void DPUDevice::ValidateSimulationConfig()
	{
	}

	void DPUDevice::ExecuteSimulatorEvent(MQSimEngine::SimEvent*)
	{
	}

	void DPUDevice::SetFirmware(SplitFTLComponents::HostFTLBase* firmware)
	{
		this->_firmware = firmware;
	}

	void DPUDevice::ReportResults(std::string, Utils::XmlWriter&)
	{
	}

	void DPUDevice::ReportResultsInXML(std::string, Utils::XmlWriter& xmlwriter)
	{
		std::string tmp = ID();
		xmlwriter.WriteOpenTag(tmp);

		if (GetHostInterface() != nullptr) {
			GetHostInterface()->ReportResultsInXML(ID(), xmlwriter);
		}

		if (_firmware != nullptr) {
			((DpuRequestEngine*)_firmware)->ReportEngineCountersInXML(xmlwriter);
		}

		for (unsigned int i = 0; i < backend_ssd_count_ && backend_ssds_ != nullptr; i++) {
			backend_ssds_[i]->ReportResultsInXML(backend_ssds_[i]->ID(), xmlwriter);
		}

		xmlwriter.WriteCloseTag();
	}

	unsigned int DPUDevice::GetNoOfLHAsInAnNVMWriteUnit()
	{
		return 0;
	}
}