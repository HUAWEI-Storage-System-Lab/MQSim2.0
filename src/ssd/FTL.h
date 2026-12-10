#ifndef FTL_H
#define FTL_H

#include "../sim/SimReporter.h"
#include "../utils/RandomGenerator.h"
#include "NVMFirmware.h"
#include "NVMPHYONFI.h"
#include "Stats.h"
#include "PreconditioningPlan.h"
/* M6 closure.  TSUBase.h/AddressMappingUnitBase.h/FlashBlockManagerBase.h/
 * GCAndWLUnitBase.h are deliberately NOT included here -- this header
 * only ever holds each as a raw pointer member (never calls one of their
 * methods or uses one by value), and the forward declarations just below
 * are already sufficient for that. Each of those four headers already
 * includes this one (FTL.h) for the same reason, which is exactly what
 * made the four-way include cycle this comment replaces: including them
 * back here bought nothing FTL.h's own body needed, and every .cpp that
 * actually calls into one of these types already includes it directly
 * for its own use, unaffected by this. */

namespace SSD_Components
{
	enum class SimulationMode { STANDALONE, FULL_SYSTEM };

	class FlashBlockManagerBase;
	class AddressMappingUnitBase;
	class GCAndWLUnitBase;
	class TSUBase;

	class FTL : public NVMFirmware
	{
	public:
		FTL(const sim_object_id_type& id, DataCacheManagerBase* data_cache, 
			unsigned int channel_no, unsigned int chipsPerChannel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
			unsigned int block_no_per_plane, unsigned int page_no_per_block, unsigned int page_size_in_sectors, 
			sim_time_type avg_flash_read_latency, sim_time_type avg_flash_program_latency, double over_provisioning_ratio, unsigned int max_allowed_block_erase_count, int seed,
			DeviceStats& device_stats);
		~FTL() override;
		void PerformPrecondition(std::vector<Utils::WorkloadStatistics*> workload_stats) override;

		/* A5.5 P5-1.  Initial_Occupancy_Percentage is the desired TOTAL occupied
		 * logical capacity at workload start, not additional background filler on
		 * top of application state a workload has already staged (see
		 * Utils::WorkloadStatistics::Staged_application_occupancy_ratio). This is
		 * the one place that arithmetic happens: background_percent =
		 * target_percent - staged_percent, rejecting (PRINT_ERROR, not a silent
		 * clamp) a configuration that stages more than its own target. Public and
		 * static -- a pure function of its two arguments, callable directly from
		 * a test without constructing an FTL -- so the contract has one tested
		 * implementation rather than being restated inline at its sole caller
		 * (PerformPrecondition) with no way to exercise it in isolation.
		 * `stream_id` is only for the diagnostic; it does not affect the result. */
		static unsigned int ComputeBackgroundOccupancyPercent(unsigned int target_percent,
			unsigned int staged_percent, stream_id_type stream_id);

		/* Plan-driven preconditioning, used when something above this device -- an
		 * enclosure -- has already decided WHICH of this device's logical pages to
		 * populate.  `pages` is that selection, in the canonical order the
		 * enclosure produced it; this device owns everything below it: the
		 * steady-state block-status model, physical placement, valid/free/invalid
		 * bookkeeping, and its placement-handle behaviour.
		 *
		 * Non-timed.  It enqueues no command, advances no simulated time, produces
		 * no host completion and increments no workload statistic. */
		PreconditioningResult PreconditionFromPlan(stream_id_type stream_id,
			const PreconditioningPlan& plan,
			std::map<LPA_type, page_status_type>& pages);
		bool SupportsPreconditioning() const;
		// The indivisible placement unit this device's mapping imposes, in logical
		// pages: 1 for a page-mapped device, a whole zone for ZNS.  The enclosure
		// needs it to size its own aggregate selection.
		LPA_type PreconditioningUnitPages() const;

	private:
		/* The steady-state block-status distribution for a given occupancy, factored
		 * out of the workload-driven Step 2 so the plan-driven path derives it the
		 * same way rather than reimplementing the model.  Only the two strategies
		 * this stage supports; HOT_COLD is deliberately absent (N-22). */
		void buildSteadyStateBlockStatusDistribution(PreconditioningStrategy strategy,
			double occupancy_ratio, std::vector<double>& out) const;
	public:
		void ValidateSimulationConfig() override;
		void StartSimulation() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
		LPA_type LBAToLPA(LHA_type lha) override;
		page_status_type PageAccessBitmap(LHA_type lha) override;
		AddressMappingUnitBase* Address_Mapping_Unit;
		FlashBlockManagerBase* BlockManager;
		/* Defaulted (unlike its neighbors) so a null check against it is reliable:
		 * production always overwrites this via StorageSubsystemBuilder before any
		 * request flows, but a unit test constructing a bare FTL to exercise one
		 * component in isolation may legitimately never set it, and an
		 * uninitialized raw pointer read as the FALSE side of that check only looks
		 * safe until the garbage it holds happens to be non-null. */
		GCAndWLUnitBase* GC_and_WL_Unit = nullptr;
		TSUBase * TSU;
		NVMPHYONFI* PHY;
		void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;
		// The seed this FTL preconditions from.  Exposed so a test can hold the
		// initialisation to account without running a preconditioning pass.
		int PreconditioningSeed() const { return preconditioning_seed; }
		/* Consumes one value from this device's preconditioning counter, which is
		 * what selectPreconditioningLpasUniformly does for a standalone selection.
		 * An enclosure's global selection is the same decision taken one level up,
		 * so it draws from the same counter rather than from a second authority
		 * (N-38).  Observing without consuming stays available above. */
		int NextPreconditioningSeed() { return preconditioning_seed++; }
		// This device's block erase histogram.  The FTL owns it; the block
		// manager is handed a non-owning pointer to it by the builder and is the
		// only writer.  Per device, never shared: see BlockEraseHistogram.
		// This device's counters, owned by its SSDDevice.  ReportResultsInXML
		// emits them into this FTL's own result block, and nothing outside this
		// device writes them.
		DeviceStats& Statistics() { return device_stats_; }
		const DeviceStats& Statistics() const { return device_stats_; }
		BlockEraseHistogram& EraseHistogram() { return erase_histogram_; }
		const BlockEraseHistogram& EraseHistogram() const { return erase_histogram_; }
		/* Stage B2 physical-quiescence barrier.  True iff this device has ANY
		 * outstanding physical work: a queued TSU transaction, a busy or
		 * suspended PHY channel/chip, an admitted GC/fold-back episode, or a
		 * parked overfull write. Read-only; combines four already-existing
		 * (as of this change) read-only aggregators, one per owned
		 * subsystem -- adds no new state of its own and makes no scheduling
		 * decision. See IOFlowMultiProducerSynthetic for the one caller. */
		bool HasOutstandingPhysicalWork() const;
	private:
		// The geometry the FTL still reads for itself.  channel_no,
		// chipsPerChannel, die_no_per_chip, plane_no_per_die and
		// max_allowed_block_erase_count used to be kept here too, for the sole
		// purpose of handing them to the former Stats::InitStats and Stats::ClearStats in the
		// constructor and destructor.  The erase histogram those sized is now a
		// member that takes the geometry from the constructor's parameters
		// directly, so keeping a second copy of it here would be dead weight.
		unsigned int block_no_per_plane, page_no_per_block, page_size_in_sectors;
		// Seeds the address generators PerformPrecondition builds, one per
		// preconditioned stream, by post-increment.  It is set from this FTL's own
		// device seed - the constructor's `seed`, which the builder hands out as
		// DeviceParameterSet::Seed++ so that each device differs.  It was previously
		// declared and never assigned, so preconditioning drew from whatever the
		// stack held; that was inert only because the generator ignored its seed.
		int preconditioning_seed;

		/* N-37.  The locked occupancy selection, in one place.  Both the synthetic
		 * and the trace paths call it, so "X% of the usable logical address space,
		 * chosen without reference to the workload's access pattern" has exactly one
		 * implementation rather than two that can drift apart. */
		void selectPreconditioningLpasUniformly(Utils::WorkloadStatistics* stat,
			LPA_type usable_logical_page_capacity, LPA_type target_pages,
			std::map<LPA_type, page_status_type>& lpa_set_for_preconditioning);

		/* A5.5 P5-8 (A4STAT-02).  The CMT-sharing rate PerformPrecondition computes
		 * for one workload -- used both to accumulate the aggregate rate across all
		 * streams and, per stream, to weight that stream's share of a SHARED CMT.
		 * Extracted to one place so the zero/non-finite guard added at both call
		 * sites (FTL.cpp) checks the output of a single expression, not two copies
		 * that could drift. Returns whatever the existing formula always returned
		 * for a well-formed workload; a workload with a zero rate input (e.g.
		 * Average_inter_arrival_time_nano_sec == 0, a field KvGen and MoE's
		 * GetStatistics never set) now returns +inf or NaN exactly as before --
		 * this function does not sanitize its own output; the caller does, since
		 * only the caller knows the legitimate fallback for its situation
		 * (aggregate sum vs. one stream's share). */
		double ComputeWorkloadRate(const Utils::WorkloadStatistics* stat) const;
		Utils::RandomGenerator random_generator;
		BlockEraseHistogram erase_histogram_;
		// Borrowed, never owned; the SSDDevice that holds it outlives this FTL.
		DeviceStats& device_stats_;
		double over_provisioning_ratio;
		sim_time_type avg_flash_read_latency;
		sim_time_type avg_flash_program_latency;

	public:
		/* A5.6 P6-8.  Everything PerformPrecondition's "Preconditioned stream N: ..."
		 * PRINT_MESSAGE already reports (FTL.cpp), kept past that one console line
		 * so ReportResultsInXML can publish it too. One entry per preconditioned
		 * stream; a stream PerformPrecondition never touches (0% occupancy, or
		 * preconditioning disabled) has no entry, which the XML distinguishes from
		 * a stream that was explicitly preconditioned to 0. */
		struct WorkloadPreconditioningRecord
		{
			unsigned int Requested_total_occupancy_percent = 0;   // Initial_Occupancy_Percentage, as configured
			unsigned int Staged_application_occupancy_percent = 0; // P5-1; 0 for every currently supported workload
			unsigned int Background_occupancy_percent = 0;        // requested - staged; what this stage actually populates generically
			LPA_type Usable_logical_page_capacity = 0;
			LPA_type Target_pages = 0;      // usable_capacity * background_percent, half-up
			LPA_type Selected_pages = 0;    // pages PreconditioningSelector actually chose (should equal Target_pages)
			LPA_type Mapped_pages = 0;      // pages VerifyPreconditionedState found valid afterward (should equal Selected_pages)
		};
		const std::map<stream_id_type, WorkloadPreconditioningRecord>& WorkloadPreconditioningRecords() const
			{ return workload_preconditioning_records_; }
	private:
		std::map<stream_id_type, WorkloadPreconditioningRecord> workload_preconditioning_records_;
	};
}

#endif // !FTL_H
