#include <cstdint>
#include <stdexcept>
#include <cmath>
#include <vector>
#include <random>
#include <map>
#include <set>
#include <limits>
#include <utility>
#include <functional>
#include <iterator>
#include "../sim/Sim_Defs.h"
#include "../utils/DistributionTypes.h"
#include "../utils/HelperFunctions.h"
#include "FTL.h"
#include "AddressMappingUnitBase.h"
#include "FlashBlockManagerBase.h"
#include "TSUBase.h"
#include "NVMPHYONFI.h"
#include "GCAndWLUnitBase.h"
#include "PreconditioningSelector.h"
#include "Stats.h"

namespace SSD_Components
{
	FTL::FTL(const sim_object_id_type& id, DataCacheManagerBase* data_cache_manager,
		unsigned int channel_no, unsigned int chipsPerChannel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
		unsigned int block_no_per_plane, unsigned int page_no_per_block, unsigned int page_size_in_sectors, 
		sim_time_type avg_flash_read_latency, sim_time_type avg_flash_program_latency, 
		double over_provisioning_ratio, unsigned int max_allowed_block_erase_count, int seed,
		DeviceStats& device_stats) :
		NVMFirmware(id, data_cache_manager),
		Address_Mapping_Unit(nullptr), BlockManager(nullptr), TSU(nullptr), PHY(nullptr),
		block_no_per_plane(block_no_per_plane), page_no_per_block(page_no_per_block), page_size_in_sectors(page_size_in_sectors),
		preconditioning_seed(seed), random_generator(seed),
		erase_histogram_(channel_no, chipsPerChannel, die_no_per_chip, plane_no_per_die,
			block_no_per_plane, page_no_per_block, max_allowed_block_erase_count),
		device_stats_(device_stats),
		over_provisioning_ratio(over_provisioning_ratio),
		avg_flash_read_latency(avg_flash_read_latency), avg_flash_program_latency(avg_flash_program_latency)
	{
		// No statistics reset here any more.  A DeviceStats is zero at
		// construction and belongs to one device, whereas the old
		// device_stats_.InitStats zeroed process-wide counters, so constructing a
		// second FTL discarded everything the first had already recorded.
	}

	FTL::~FTL()
	{
		// Nothing to release: the erase histogram is a member, and the counters
		// live in the DeviceStats owned by this FTL's SSDDevice.
	}

	void FTL::ValidateSimulationConfig()
	{
		NVMFirmware::ValidateSimulationConfig();
		if (this->Data_cache_manager == nullptr)
			throw std::logic_error("The cache manager is not set for FTL!");
		if (this->Address_Mapping_Unit == nullptr)
			throw std::logic_error("The mapping module is not set for FTL!");
		if (this->BlockManager == nullptr)
			throw std::logic_error("The block manager is not set for FTL!");
		if (this->GC_and_WL_Unit == nullptr)
			throw std::logic_error("The garbage collector is not set for FTL!");
	}


	/* Turn a solver outcome into either a usable distribution or an explicit,
	 * diagnosable stop.  Preconditioning runs before the simulation, so failing
	 * here costs nothing and substituting a different distribution -- the
	 * analytic mean, the binomial initial condition, anything -- would quietly
	 * hand the maintainer a different model from the one they configured. */
	static void requireSteadyStateSolution(const Utils::SteadyStateSolverReport& report,
		double rho, unsigned int b, int d, double occupancy_ratio)
	{
		if (report.Status == Utils::SteadyStateSolverStatus::Converged) {
			return;
		}
		PRINT_ERROR("The steady-state block-status solver failed: "
			<< Utils::ToCString(report.Status)
			<< ". rho=" << rho << " (from " << (occupancy_ratio * 100.0) << "% occupancy)"
			<< ", pages_per_block=" << b << ", d=" << d
			<< ", step=" << report.Step << ", iterations=" << report.Iterations
			<< ", residual=" << report.Residual << ", mass=" << report.Sum
			<< ". The initial device state cannot be constructed from a solution that "
			<< "does not exist; no substitute distribution is used because that would "
			<< "silently model a different device.")
	}

	/* Computes and validates the RANDOM/RANDOM_P steady-state PMF
	 * (Equation 15) in one call, shared by every call site that needs it
	 * (direct-attached preconditioning's two decision_dist_type branches, and
	 * the DPU/JBOF enclosure path), exactly mirroring how
	 * requireSteadyStateSolution above is the single enforcement point for
	 * the Euler-estimated policies. Fills `out` and returns only on success;
	 * on any failure it PRINT_ERRORs with full diagnostic context and does
	 * not return, so a caller may treat this as always succeeding. */
	static void requireValidRandomGcDistribution(unsigned int b, double rho, std::vector<double>& out, const char* context)
	{
		const Utils::RandomGcPmfStatus compute_status = Utils::ComputeRandomGcSteadyStateDistribution(b, rho, out);
		if (compute_status != Utils::RandomGcPmfStatus::Ok) {
			PRINT_ERROR("Cannot build the RANDOM/RANDOM_P steady-state distribution for " << context
				<< ": " << Utils::ToCString(compute_status) << ". rho=" << rho << ", pages_per_block=" << b
				<< ". The initial device state cannot be constructed from a model whose inputs are outside "
				<< "its valid domain.")
		}

		const Utils::RandomGcPmfValidationReport validation = Utils::ValidateRandomGcSteadyStateDistribution(out, b, rho);
		if (validation.Status != Utils::RandomGcPmfValidationStatus::Ok) {
			PRINT_ERROR("The RANDOM/RANDOM_P steady-state distribution for " << context << " failed validation: "
				<< Utils::ToCString(validation.Status) << ". rho=" << rho << ", pages_per_block=" << b
				<< ", mass=" << validation.Mass << ", mean=" << validation.Mean
				<< ", expected_mean=" << validation.ExpectedMean
				<< ". The initial device state cannot be constructed from a distribution that does not "
				<< "satisfy its own model's invariants; no substitute distribution is used because that "
				<< "would silently model a different device.")
		}
	}

	/* The common, policy-agnostic enforcement point every final
	 * preconditioning PMF must pass before Address_Mapping_Unit->
	 * AllocateAddressPreconditioning ever sees it -- regardless of which
	 * model produced it (GREEDY/FIFO/RGA's Euler solution, RANDOM/RANDOM_P's
	 * exact PMF and any subsequent hot/cold warp, RANDOM_PP's closed-form
	 * solve, or STREAMING's direct construction) and regardless of whether
	 * the call came from the direct-attached path or the DPU/JBOF enclosure
	 * path. This does not replace requireValidRandomGcDistribution's own,
	 * stricter check above -- that one verifies an invariant (mean == b*rho)
	 * that is only true of the RANDOM/RANDOM_P PMF at the point it is first
	 * computed, before any warp; this one verifies only what is true of
	 * every valid distribution, at the point it is actually about to be
	 * used. */
	static void requireValidBlockStatusDistribution(unsigned int b, const std::vector<double>& out,
		GC_Block_Selection_Policy_Type policy, const char* context)
	{
		const Utils::GenericDistributionValidationReport validation = Utils::ValidateBlockStatusDistribution(out, b);
		if (validation.Status != Utils::GenericDistributionValidationStatus::Ok) {
			PRINT_ERROR("The steady-state block-status distribution for " << context
				<< " (GC policy " << ToCString(policy) << ") failed validation: "
				<< Utils::ToCString(validation.Status) << ". pages_per_block=" << b
				<< ", distribution_size=" << out.size() << ", sum=" << validation.Sum
				<< (validation.OffendingIndex >= 0 ? (", offending_index=" + std::to_string(validation.OffendingIndex)) : std::string())
				<< ". The initial device state cannot be constructed from a distribution that is not "
				<< "a valid probability distribution; no substitute distribution is used because that "
				<< "would silently model a different device.")
		}
	}

	void FTL::buildSteadyStateBlockStatusDistribution(PreconditioningStrategy strategy,
		double occupancy_ratio, std::vector<double>& out) const
	{
		/* Same model as the workload-driven Step 2, same references.  rho is the
		 * fraction of a block's pages that are valid once the device has settled;
		 * the garbage-collection reserve is divided out because those blocks are not
		 * available to hold data. */
		const double rho = occupancy_ratio * (1 - over_provisioning_ratio)
			/ (1 - double(GC_and_WL_Unit->GetMinimumNumberOfFreeBlocksBeforeGC()) / block_no_per_plane);

		if (strategy == PreconditioningStrategy::STREAMING) {
			// Van Houdt, SIGMETRICS 2013: a purely sequential writer leaves blocks
			// either wholly valid or wholly invalid.
			for (unsigned int i = 0; i <= page_no_per_block; i++) {
				if (i == 0) {
					out.push_back(1 - rho);
				} else if (i == page_no_per_block) {
					out.push_back(rho);
				} else {
					out.push_back(0);
				}
			}
		} else {
			switch (GC_and_WL_Unit->GetGcPolicy()) {
			case GC_Block_Selection_Policy_Type::GREEDY:
			case GC_Block_Selection_Policy_Type::FIFO:
				for (unsigned int i = 0; i <= page_no_per_block; i++) {
					out.push_back(Utils::BinomialProbability(page_no_per_block, i, rho));
				}
				requireSteadyStateSolution(
					Utils::Euler_estimation(out, page_no_per_block, rho, 30, 0.001, 0.0000000001,
						Utils::kSteadyStateMaxIterations),
					rho, page_no_per_block, 30, occupancy_ratio);
				break;
			case GC_Block_Selection_Policy_Type::RGA:
				for (unsigned int i = 0; i <= page_no_per_block; i++) {
					out.push_back(Utils::BinomialProbability(page_no_per_block, i, rho));
				}
				requireSteadyStateSolution(
					Utils::Euler_estimation(out, page_no_per_block, rho,
						GC_and_WL_Unit->GetGCPolicySpecificParameter(), 0.001, 0.0000000001,
						Utils::kSteadyStateMaxIterations),
					rho, page_no_per_block, GC_and_WL_Unit->GetGCPolicySpecificParameter(), occupancy_ratio);
				break;
			case GC_Block_Selection_Policy_Type::RANDOM:
			case GC_Block_Selection_Policy_Type::RANDOM_P:
				requireValidRandomGcDistribution(page_no_per_block, rho, out,
					"the DPU/JBOF enclosure preconditioning plan");
				break;
			case GC_Block_Selection_Policy_Type::RANDOM_PP:
			default:
			{
				for (unsigned int i = 0; i <= page_no_per_block; i++) {
					out.push_back(0);
				}
				const double rho_pp = occupancy_ratio * (1 - over_provisioning_ratio);
				double S_rho_b = 0;
				for (unsigned int j = GC_and_WL_Unit->GetGCPolicySpecificParameter() + 1; j <= page_no_per_block; j++) {
					S_rho_b += 1.0 / double(j);
				}
				const double a_r = page_no_per_block - GC_and_WL_Unit->GetGCPolicySpecificParameter()
					- page_no_per_block * S_rho_b;
				const double b_r = rho_pp * S_rho_b + 1 - rho_pp;
				const double c_r = -1 * rho_pp / page_no_per_block;
				const double mu_b = (-1 * b_r + std::sqrt(b_r * b_r - 4 * a_r * c_r)) / (2 * a_r);
				for (int i = page_no_per_block; i >= 0; i--) {
					if (i <= int(GC_and_WL_Unit->GetGCPolicySpecificParameter())) {
						out[i] = ((i + 1) * out[i + 1])
							/ (i + (rho_pp / (1 - rho_pp - mu_b * (page_no_per_block * S_rho_b
								- page_no_per_block + GC_and_WL_Unit->GetGCPolicySpecificParameter()))));
					} else if (i < int(page_no_per_block)) {
						out[i] = double(page_no_per_block * mu_b) / double(i);
					} else {
						out[i] = mu_b;
					}
				}
				break;
			}
			}
		}

		/* The single common enforcement point for this function:
		 * every strategy/policy combination above converges here before
		 * returning, so none can reach FTL::PreconditionFromPlan's caller
		 * (and from there, AllocateAddressPreconditioning) unvalidated --
		 * STREAMING included, which previously returned early and bypassed
		 * every check in this function. */
		requireValidBlockStatusDistribution(page_no_per_block, out, GC_and_WL_Unit->GetGcPolicy(),
			"the DPU/JBOF enclosure preconditioning plan");
	}

	bool FTL::SupportsPreconditioning() const
	{
		return Address_Mapping_Unit->SupportsPreconditioning();
	}

	LPA_type FTL::PreconditioningUnitPages() const
	{
		return Address_Mapping_Unit->PreconditioningUnitPages();
	}

	PreconditioningResult FTL::PreconditionFromPlan(stream_id_type stream_id,
		const PreconditioningPlan& plan,
		std::map<LPA_type, page_status_type>& pages)
	{
		PreconditioningResult result;
		result.Usable_logical_pages = Address_Mapping_Unit->GetAvailableLogicalPageNo(stream_id);

		if (!Address_Mapping_Unit->SupportsPreconditioning()) {
			if (plan.Target_pages > 0) {
				PRINT_ERROR("An enclosure asked this device to populate " << plan.Target_pages
					<< " logical pages, but preconditioning is not implemented for its configured "
					<< "address mapping unit.")
			}
			return result;
		}

		if (pages.size() != plan.Target_pages) {
			PRINT_ERROR("The preconditioning plan for stream " << stream_id << " names "
				<< plan.Target_pages << " logical pages but " << pages.size() << " were delivered.")
		}
		if (plan.Target_pages == 0) {
			return result;
		}
		if (plan.Target_pages > result.Usable_logical_pages) {
			PRINT_ERROR("The preconditioning plan asks for " << plan.Target_pages
				<< " logical pages from a device that exposes only " << result.Usable_logical_pages << ".")
		}

		/* The steady-state block-status distribution, exactly as the workload-driven
		 * path derives it: this device decides how densely its own blocks sit, from
		 * its own occupancy and its own configured GC policy.  The enclosure has no
		 * say in it, which is the point of the split. */
		const double occupancy_ratio = double(plan.Target_pages) / double(result.Usable_logical_pages);
		std::vector<double> steadystate_block_status_probability;
		buildSteadyStateBlockStatusDistribution(plan.Strategy, occupancy_ratio,
			steadystate_block_status_probability);

		Address_Mapping_Unit->AllocateAddressPreconditioning(stream_id, pages,
			steadystate_block_status_probability, plan.Placement_hint, (int)plan.Seed);

		result.Populated_logical_pages =
			(LHA_type)Address_Mapping_Unit->VerifyPreconditionedState(stream_id, plan.Target_pages);
		Address_Mapping_Unit->ReportPreconditionedZones(result.Zones_written,
			result.Zones_partially_written);
		return result;
	}

	void FTL::selectPreconditioningLpasUniformly(Utils::WorkloadStatistics* stat,
		LPA_type usable_logical_page_capacity, LPA_type target_pages,
		std::map<LPA_type, page_status_type>& lpa_set_for_preconditioning)
	{
		/* N-23: a bounded-memory permutation, not a sampler that must remember what
		 * it drew.  See PreconditioningSelector.
		 *
		 * Selection is over PLACEMENT UNITS, not pages.  For a page-mapped device the
		 * unit is one page.  For ZNS the unit is a whole zone, so the permutation
		 * scatters zones and each chosen zone is filled sequentially -- see
		 * ExpandPreconditioningSelection. */
		const LPA_type unit_capacity_pages = Address_Mapping_Unit->PreconditioningUnitPages();
		const LPA_type unit_stride_pages = Address_Mapping_Unit->PreconditioningUnitStridePages();
		/* usable_logical_page_capacity is now stream-scoped for ZNS too (see
		 * AddressMappingUnitZNS::GetAvailableLogicalPageNo), so usable_units
		 * below is already this stream's own unit count, not the device's. */
		const LPA_type usable_units = usable_logical_page_capacity / unit_capacity_pages;
		const LPA_type target_units = (target_pages + unit_capacity_pages - 1) / unit_capacity_pages;
		if (target_units > usable_units) {
			PRINT_ERROR("Stream " << stat->Stream_id << " requests "
				<< target_pages << " pages, which needs "
				<< target_units << " placement units of " << unit_capacity_pages
				<< " pages, but only " << usable_units << " whole units are addressable.")
		}
		/* GLOBAL ADDRESS CORRECTNESS (Option A, approved repair).  The selector's
		 * own unit indices are 0-based, relative to THIS stream's own unit count
		 * (usable_units, above) -- ExpandPreconditioningSelection must still land
		 * them at this stream's own starting unit, not unit 0, exactly as the
		 * STREAMING branch above corrects for the identical reason. Gated to ZNS
		 * specifically: for every non-ZNS stream the existing 0-based convention
		 * is already correct (segmentUserRequest's own rebase makes it so), and
		 * must stay exactly 0 -- stat->Min_LHA is nonzero there too (each
		 * non-ZNS stream's own partitioned range), but it is not an offset into
		 * this stream's own LPA space the way it is for ZNS. */
		LPA_type unit_offset = 0;
		if (Address_Mapping_Unit->UsesGlobalLogicalAddressSpace() && unit_stride_pages > 0) {
			unit_offset = (LPA_type)(stat->Min_LHA / page_size_in_sectors) / unit_stride_pages;
		}
		const PreconditioningSelector selector(usable_units, target_units,
			PreconditioningStrategy::RANDOM, (uint64_t)(preconditioning_seed++));
		ExpandPreconditioningSelection(selector, unit_capacity_pages, unit_stride_pages, unit_offset,
			target_pages, lpa_set_for_preconditioning);
		stat->First_Accessed_Address = 0;
	}

	unsigned int FTL::ComputeBackgroundOccupancyPercent(unsigned int target_percent,
		unsigned int staged_percent, stream_id_type stream_id)
	{
		if (staged_percent > target_percent) {
			PRINT_ERROR("Stream " << stream_id << " stages " << staged_percent
				<< "% application occupancy, which exceeds its own " << target_percent
				<< "% target total occupancy. Staged application state cannot be larger "
				<< "than the total occupancy it is part of.")
		}
		return target_percent - staged_percent;
	}

	double FTL::ComputeWorkloadRate(const Utils::WorkloadStatistics* stat) const
	{
		if (stat->Type == Utils::Workload_Type::SYNTHETIC)
		{
			switch (stat->generator_type)
			{
			case Utils::Request_Generator_Type::BANDWIDTH:
				return 1.0 / double(stat->Average_inter_arrival_time_nano_sec) * SIM_TIME_TO_SECONDS_COEFF * stat->Average_request_size_sector;
			case Utils::Request_Generator_Type::QUEUE_DEPTH:
			{
				sim_time_type max_arrival_time = sim_time_type(stat->Read_ratio * double(avg_flash_read_latency) + (1 - stat->Read_ratio) * double(avg_flash_program_latency));
				double avg_arrival_time = double(max_arrival_time) / double(stat->Request_queue_depth);
				return 1.0 / avg_arrival_time * SIM_TIME_TO_SECONDS_COEFF * stat->Average_request_size_sector;
			}
			default:
				PRINT_ERROR("Unknown request type generator in the FTL preconditioning function.")
			}
		}
		return 1.0 / double(stat->Average_inter_arrival_time_nano_sec) * SIM_TIME_TO_SECONDS_COEFF * stat->Average_request_size_sector;
	}

	void FTL::PerformPrecondition(std::vector<Utils::WorkloadStatistics*> workload_stats)
	{
		Address_Mapping_Unit->StoreMappingTableOnFlashAtStart();

		double overall_rate = 0;
		for (auto const &stat : workload_stats)
		{
			overall_rate += ComputeWorkloadRate(stat);
		}


		for (auto &stat : workload_stats)
		{
			/* LOCKED OCCUPANCY SEMANTICS (Stage 6B.3).
			 * X% occupancy means X% of the device's usable logical address space is
			 * populated before the workload runs.  It is NOT X% of the workload's
			 * working set, and it does not depend on Working_Set_Percentage, on the
			 * workload's access locality, or on whether the workload will ever touch
			 * a preconditioned LPA.  Initial device state and workload generation are
			 * separate concerns.
			 *
			 * Rounding is half-up on exact integer arithmetic, not truncation of a
			 * double product: `(capacity * percent + 50) / 100`.  Truncation silently
			 * undershoots -- 99% of 101 pages gave 99, not 100 -- and the locked
			 * policy forbids silent undershoot.  The percentage is recovered by
			 * llround() from the ratio the host divided by 100.0, which is exact for
			 * every integer percentage. */
			const LPA_type usable_logical_page_capacity = Address_Mapping_Unit->GetAvailableLogicalPageNo(stat->Stream_id);
			const long long occupancy_percent_signed = std::llround(stat->Initial_occupancy_ratio * 100.0);
			if (occupancy_percent_signed < 0 || occupancy_percent_signed > 100) {
				PRINT_ERROR("Initial occupancy must be between 0% and 100%, but stream " << stat->Stream_id
					<< " requested " << occupancy_percent_signed << "%.")
			}
			const LPA_type target_occupancy_percent = (LPA_type)occupancy_percent_signed;

			/* A5.5 P5-1.  target_occupancy_percent is the DESIRED TOTAL occupied
			 * logical capacity; the BACKGROUND share this device actually
			 * preconditions generically is what remains after subtracting whatever
			 * this stream already staged as explicit application state -- see
			 * Staged_application_occupancy_ratio's declaration (WorkloadStatistics.h)
			 * and ComputeBackgroundOccupancyPercent's (FTL.h). No current workload
			 * type stages anything, so this is `target_occupancy_percent - 0` for
			 * every supported configuration today -- identical to before this
			 * existed. */
			const long long staged_percent_signed = std::llround(stat->Staged_application_occupancy_ratio * 100.0);
			if (staged_percent_signed < 0 || staged_percent_signed > 100) {
				PRINT_ERROR("Staged application occupancy must be between 0% and 100%, but stream "
					<< stat->Stream_id << " staged " << staged_percent_signed << "%.")
			}
			const LPA_type occupancy_percent = (LPA_type)ComputeBackgroundOccupancyPercent(
				(unsigned int)target_occupancy_percent, (unsigned int)staged_percent_signed, stat->Stream_id);

			if (occupancy_percent != 0 && usable_logical_page_capacity > (std::numeric_limits<LPA_type>::max() - 50) / occupancy_percent) {
				PRINT_ERROR("Usable logical capacity " << usable_logical_page_capacity
					<< " overflows the occupancy computation for stream " << stat->Stream_id << ".")
			}
			const LPA_type no_of_logical_pages_in_steadystate =
				(usable_logical_page_capacity * occupancy_percent + 50) / 100;

			/* N-21.  A mapping unit whose preconditioning entry points are empty
			 * bodies cannot build the requested state.  It used to run Steps 1 and 2
			 * in full -- the expensive part -- discard the result into an empty
			 * function, and report preconditioning complete having populated nothing.
			 * Zero occupancy is still a normal, supported startup: there is nothing
			 * to populate, so there is nothing to be unable to do. */
			if (no_of_logical_pages_in_steadystate > 0 && !Address_Mapping_Unit->SupportsPreconditioning()) {
				PRINT_ERROR("Stream " << stat->Stream_id << " requests " << occupancy_percent_signed
					<< "% initial occupancy, but preconditioning is not implemented for the configured address "
					<< "mapping unit. Set Initial_Occupancy_Percentage to 0 for this configuration. This is a "
					<< "current limitation, not a permanent one.")
			}

			//Step 1: select the LPAs that make up the initial device state
			Utils::Address_Distribution_Type decision_dist_type = stat->Address_distribution_type;
			std::map<LPA_type, page_status_type> lpa_set_for_preconditioning;//Stores the preconditioned LPAs
			std::multimap<int, LPA_type, std::greater<int>> trace_lpas_sorted_histogram;//drives the CMT warm-up in Step 4
			unsigned int hot_region_last_index_in_histogram = 0;//only meaningful for trace workloads
			LHA_type min_lha = stat->Min_LHA;
			LHA_type max_lha = stat->Max_LHA - 1;
			if (stat->generate_aligned_addresses)
			{
				if (min_lha % stat->alignment_value != 0)
					min_lha += stat->alignment_value - (min_lha % stat->alignment_value);
				if (max_lha % stat->alignment_value != 0)
					max_lha -= min_lha % stat->alignment_value;
			}

			if (stat->Type == Utils::Workload_Type::SYNTHETIC)
			{
				/* This branch used to replay the flow's own address generator until the
				 * set of distinct LPAs reached the target -- sampling with replacement
				 * from the working set.  That is defect N-17: the working set bounds the
				 * reachable LPAs, so any target at or above it never terminated, and
				 * targets just below it paid the coupon-collector cost
				 * -W*N*ln(1 - O/W).  A 20% request hung at a 10% working set and
				 * completed at a 50% one -- the same occupancy, two outcomes.
				 *
				 * Selection is now direct, from the usable logical domain [0, capacity),
				 * and costs exactly `target` draws.  There is no retry loop to bound. */
				if (stat->Address_distribution_type == Utils::Address_Distribution_Type::RANDOM_HOTCOLD)//treat a workload with very low hot/cold values as a uniform random workload
					if (stat->Ratio_of_hot_addresses_to_whole_working_set > 0.3)
						decision_dist_type = Utils::Address_Distribution_Type::RANDOM_UNIFORM;

				if (decision_dist_type == Utils::Address_Distribution_Type::STREAMING)
				{
					/* STREAMING models a sequential writer that has filled the logical
					 * space from the bottom and now stands at the write frontier.  The
					 * range is [0, target): contiguous, starting at LPA 0, and identical
					 * for every working-set size -- which is what Part 8 of the stage
					 * requires and what the old generator could not provide, because it
					 * anchored the range at a random address drawn from the working set.
					 * It uses no randomness at all, so it is unaffected by the seed.
					 *
					 * GLOBAL ADDRESS CORRECTNESS (Option A, approved repair).  "LPA 0" above
					 * is this stream's own LPA 0 for every non-ZNS configuration -- unchanged,
					 * since segmentUserRequest's own rebase makes every non-ZNS stream's flash
					 * LPA space start at its own zero regardless of where its host LBA window
					 * sits. A ZNS stream's flash LPA space, in contrast, IS the device's one
					 * global space (segmentUserRequest no longer rebases it either), so "the
					 * bottom" here must be this stream's own global starting zone, not zone 0
					 * -- and each zone contributes only its CAPACITY of pages, with successive
					 * zones' bases STRIDE pages apart (ZoneSizeSectors() >= ZoneCapacitySectors(),
					 * padded to a host-required power of two), matching
					 * FlashBlockManagerZNS::getAddressFromLPA's own zone_id recovery exactly. */
					LPA_type last_lpa_written = 0;
					if (Address_Mapping_Unit->UsesGlobalLogicalAddressSpace()) {
						const LPA_type capacity_pages = Address_Mapping_Unit->PreconditioningUnitPages();
						const LPA_type stride_pages = Address_Mapping_Unit->PreconditioningUnitStridePages();
						const LPA_type zone_offset = (stride_pages > 0)
							? (LPA_type)(stat->Min_LHA / page_size_in_sectors) / stride_pages
							: 0;
						LPA_type remaining = no_of_logical_pages_in_steadystate;
						LPA_type zone_idx = 0;
						while (remaining > 0) {
							const LPA_type pages_here = (remaining < capacity_pages) ? remaining : capacity_pages;
							const LPA_type base = (zone_offset + zone_idx) * stride_pages;
							for (LPA_type k = 0; k < pages_here; k++) {
								lpa_set_for_preconditioning[base + k] = FULL_PROGRAMMED_PAGE;
								last_lpa_written = base + k;
							}
							remaining -= pages_here;
							zone_idx++;
						}
					} else {
						for (LPA_type lpa = 0; lpa < no_of_logical_pages_in_steadystate; lpa++) {
							lpa_set_for_preconditioning[lpa] = FULL_PROGRAMMED_PAGE;
						}
						last_lpa_written = (no_of_logical_pages_in_steadystate == 0)
							? 0 : (no_of_logical_pages_in_steadystate - 1);
					}
					/* The frontier, for the Step 4 warm-up.  `First_Accessed_Address` is
					 * written and read only inside preconditioning -- no host flow sets
					 * it -- so it names the logical end the CMT should be warmed from,
					 * and Step 4 walks down from here through the most recently written
					 * entries. */
					stat->First_Accessed_Address = (no_of_logical_pages_in_steadystate == 0)
						? 0
						: (LHA_type)last_lpa_written * (LHA_type)page_size_in_sectors;
				}
				else
				{
					/* RANDOM_UNIFORM and RANDOM_HOTCOLD both select uniformly from the
					 * whole usable logical domain.  Hot/cold locality is a property of
					 * the workload, and the locked semantics state that occupancy does
					 * not depend on the workload's access locality; skewing the initial
					 * state toward the hot region would reintroduce exactly the
					 * dependency the lock removes.  The consequence -- preconditioned
					 * pages are no longer correlated with the hot region, which changes
					 * the GC victim mix a hot/cold workload meets -- is recorded as N-22
					 * for the maintainer rather than decided here. */
					/* N-23: a bounded-memory permutation, not a sampler that must
					 * remember what it drew.  See PreconditioningSelector.
					 *
					 * Selection is over PLACEMENT UNITS, not pages.  For a page-mapped
					 * device the unit is one page and this is exactly the old behaviour.
					 * For ZNS the unit is a whole zone, so the permutation scatters
					 * zones and each chosen zone is filled sequentially -- see
					 * ExpandPreconditioningSelection. */
					selectPreconditioningLpasUniformly(stat, usable_logical_page_capacity,
						no_of_logical_pages_in_steadystate, lpa_set_for_preconditioning);
				}

				/* Step 4 walks this histogram for the hot/cold warm-up.  A synthetic
				 * flow has no access counts, so every preconditioned LPA carries the
				 * same weight and no hot prefix is declared.  Leaving it empty would
				 * dereference end() in Step 4. */
				for (auto const &entry : lpa_set_for_preconditioning) {
					trace_lpas_sorted_histogram.insert(std::pair<int, LPA_type>(1, entry.first));
				}
				hot_region_last_index_in_histogram = 0;
			} else {
				/* N-37.  Step 1 selects the INITIAL DEVICE STATE, and the locked 6B.3 rule
				 * is that it is X% of the usable logical address space, chosen without
				 * reference to the workload's access pattern.
				 *
				 * This path used to select from the trace's own accessed LPAs instead --
				 * first the addresses it both reads and writes, then the rest of its reads,
				 * then its writes, stopping when the target count was reached.  Two
				 * consequences, both wrong under the locked rule.  The initial state was a
				 * function of the trace's access locality, which is exactly the coupling
				 * 6B.3 removes; and it disagreed with the enclosure, whose
				 * `DPUDevice::PerformPreconditioning` already selects uniformly over the
				 * aggregate namespace -- so the same trace produced one initial state on a
				 * standalone SSD and a different one in an enclosure.  A trace shorter than
				 * the target also silently populated fewer pages than asked for, because
				 * the loops simply ran out of addresses.
				 *
				 * Selection is now the same helper the synthetic path uses, so both obey
				 * one implementation of the rule.  The TRACE HISTOGRAM below is unchanged
				 * and still built from the trace: it drives the Step 4 CMT warm-up and the
				 * Step 1-3 distribution classification, which are properties of the
				 * workload and legitimately read its access counts. */
				selectPreconditioningLpasUniformly(stat, usable_logical_page_capacity,
					no_of_logical_pages_in_steadystate, lpa_set_for_preconditioning);

				for (auto itr = stat->Write_address_access_pattern.begin(); itr != stat->Write_address_access_pattern.end(); itr++) {
					std::pair<int, LPA_type> entry((*itr).second.Access_count, (*itr).first);
					trace_lpas_sorted_histogram.insert(entry);
				}

				//Step 1-3: Determine the address distribution type of the input trace
				stat->Address_distribution_type = Utils::Address_Distribution_Type::RANDOM_HOTCOLD;//Initially assume that the trace has hot/cold access pattern
				
				//First check if there are enough number of write requests in the workload to make a statistically correct decision, if not, MQSim assumes the workload has a uniform access pattern
				if (stat->Write_address_access_pattern.size() > STATISTICALLY_SUFFICIENT_WRITES_FOR_PRECONDITIONING) {
					int hot_region_write_count = 0;
					double f_temp = 0;
					double r_temp = 0;
					double step = 0.01;
					double next_milestone = 0.01;
					double prev_r = 0.0;
					for (auto itr = trace_lpas_sorted_histogram.begin(); itr != trace_lpas_sorted_histogram.end(); itr++) {
						hot_region_last_index_in_histogram++;
						hot_region_write_count += (*itr).first;

						f_temp = double(hot_region_last_index_in_histogram) / double(trace_lpas_sorted_histogram.size());
						r_temp = double(hot_region_write_count) / double(stat->Total_accessed_lbas);

						if (f_temp >= next_milestone) {
							if ((r_temp - prev_r) < step) {
								r_temp = prev_r;
								f_temp = next_milestone - step;
								break;
							}
							prev_r = r_temp;
							next_milestone += step;
						}
						/* A `prev_value = (*itr).first;` update used to sit
						 * here, tracking the histogram's own per-position access
						 * count. Confirmed dead: nothing in this loop's own
						 * break/continue decision (driven entirely by r_temp/
						 * prev_r/f_temp/next_milestone) ever reads it, and this
						 * algorithm's own stopping condition is already complete
						 * without it. Removed along with its declaration. */
					}

					if ((r_temp > MIN_HOT_REGION_TRAFFIC_RATIO) && ((r_temp / f_temp) > HOT_REGION_METRIC)) {
						stat->Ratio_of_hot_addresses_to_whole_working_set = f_temp;
						stat->Ratio_of_traffic_accessing_hot_region = r_temp;
					} else {
						stat->Address_distribution_type = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
					}
				} else {
					stat->Address_distribution_type = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
				}

				/* Step 1-4: top up to the requested occupancy from the usable logical
				 * domain.  The trace decides WHICH addresses are preferred -- read
				 * before written, in Steps 1-1 and 1-2 above -- but it cannot decide
				 * HOW MANY: under the locked semantics the count comes from logical
				 * capacity alone, so a trace that touches too few distinct LPAs must
				 * not silently undershoot.  This used to redraw random addresses from
				 * the trace's own LHA range until the target was met, which is the
				 * trace-side instance of N-17 and had the same non-termination.
				 *
				 * A seeded start position keeps it from always topping up from LPA 0,
				 * and the scan visits each LPA of the domain at most once, so it
				 * terminates in O(capacity) and always reaches the target -- the target
				 * never exceeds the capacity. */
				if (lpa_set_for_preconditioning.size() < no_of_logical_pages_in_steadystate) {
					Utils::RandomGenerator topup_generator(preconditioning_seed++);
					LPA_type cursor = (LPA_type)topup_generator.UniformUlong(0, usable_logical_page_capacity - 1);
					for (LPA_type examined = 0;
						examined < usable_logical_page_capacity
							&& lpa_set_for_preconditioning.size() < no_of_logical_pages_in_steadystate;
						examined++) {
						if (lpa_set_for_preconditioning.find(cursor) == lpa_set_for_preconditioning.end()) {
							lpa_set_for_preconditioning[cursor] = FULL_PROGRAMMED_PAGE;
						}
						cursor = (cursor + 1) % usable_logical_page_capacity;
					}
				}
				/* Step 1-3 above classifies the trace's access pattern and writes the
				 * answer back to stat->Address_distribution_type.  The local copy was
				 * taken before that, so Step 2 and Step 4 went on using whatever the
				 * flow was constructed with -- for a trace flow, a value neither of
				 * their switches handles, which aborted the run with "Unhandled address
				 * distribution type in FTL's preconditioning function." the moment a
				 * trace workload was preconditioned at all. */
				decision_dist_type = stat->Address_distribution_type;
			}//else of if (stat->Type == Utils::Workload_Type::SYNTHETIC)

			if (lpa_set_for_preconditioning.size() != no_of_logical_pages_in_steadystate) {
				PRINT_ERROR("Preconditioning selected " << lpa_set_for_preconditioning.size()
					<< " logical pages for stream " << stat->Stream_id << " but the requested occupancy of "
					<< occupancy_percent_signed << "% of " << usable_logical_page_capacity
					<< " usable logical pages requires exactly " << no_of_logical_pages_in_steadystate
					<< ". Silent degradation of requested occupancy is not allowed.")
			}
			
			//Step 2: Determine the probability distribution function of valid pages in blocks, in the steady-state.
			//Note: if hot/cold separation is required, then the following estimations should be changed according to Van Houtd's paper in Performance Evaluation 2014.
			std::vector<double> steadystate_block_status_probability;//The probability distribution function of the number of valid pages in a block in the steadystate
			double rho = stat->Initial_occupancy_ratio * (1 - over_provisioning_ratio) / (1 - double(GC_and_WL_Unit->GetMinimumNumberOfFreeBlocksBeforeGC()) / block_no_per_plane);
			switch (decision_dist_type) {
			case Utils::Address_Distribution_Type::RANDOM_HOTCOLD://Estimate the steady-state of the hot/cold traffic based on the steady-state of the uniform traffic
			{
				double r_to_f_ratio = std::sqrt(double(stat->Ratio_of_traffic_accessing_hot_region) / double(stat->Ratio_of_hot_addresses_to_whole_working_set));
				switch (GC_and_WL_Unit->GetGcPolicy()) {
					case GC_Block_Selection_Policy_Type::GREEDY://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					case GC_Block_Selection_Policy_Type::FIFO://Could be estimated with greedy for large page_no_per_block values, as mentioned in //Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						for (unsigned int i = 0; i <= page_no_per_block; i++) {
                            steadystate_block_status_probability.push_back(Utils::BinomialProbability(page_no_per_block, i, rho));
						}
						requireSteadyStateSolution(
							Utils::Euler_estimation(steadystate_block_status_probability, page_no_per_block, rho, 30,
								0.001, 0.0000000001, Utils::kSteadyStateMaxIterations),
							rho, page_no_per_block, 30, stat->Initial_occupancy_ratio);//As specified in the SIGMETRICS 2013 paper, a larger value for d-choices (the name of RGA in Van Houdt's paper) will lead to results close to greedy. We use d=30 to estimate steady-state of the greedy policy with that of d-chioces.
						break;
					}
					case GC_Block_Selection_Policy_Type::RGA://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						for (unsigned int i = 0; i <= page_no_per_block; i++) {
							steadystate_block_status_probability.push_back(Utils::BinomialProbability(page_no_per_block, i, rho));
						}
						requireSteadyStateSolution(
							Utils::Euler_estimation(steadystate_block_status_probability, page_no_per_block, rho,
								GC_and_WL_Unit->GetGCPolicySpecificParameter(), 0.001, 0.0000000001,
								Utils::kSteadyStateMaxIterations),
							rho, page_no_per_block, GC_and_WL_Unit->GetGCPolicySpecificParameter(),
							stat->Initial_occupancy_ratio);
						break;
					}
					case GC_Block_Selection_Policy_Type::RANDOM:
					case GC_Block_Selection_Policy_Type::RANDOM_P://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						requireValidRandomGcDistribution(page_no_per_block, rho, steadystate_block_status_probability,
							"stream preconditioning (RANDOM_HOTCOLD base distribution, before hot/cold warping)");
						break;
					}
					case GC_Block_Selection_Policy_Type::RANDOM_PP://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						//initialize the pdf values 
						for (unsigned int i = 0; i <= page_no_per_block; i++) {
							steadystate_block_status_probability.push_back(0);
						}

						double rho = stat->Initial_occupancy_ratio * (1 - over_provisioning_ratio);
						double S_rho_b = 0;
						for (unsigned int j = GC_and_WL_Unit->GetGCPolicySpecificParameter() + 1; j <= page_no_per_block; j++) {
							S_rho_b += 1.0 / double(j);
						}
						double a_r = page_no_per_block - GC_and_WL_Unit->GetGCPolicySpecificParameter() - page_no_per_block * S_rho_b;
						double b_r = rho * S_rho_b + 1 - rho;
						double c_r = -1 * rho / page_no_per_block;
						double mu_b = (-1 * b_r + std::sqrt(b_r * b_r - 4 * a_r * c_r)) / (2 * a_r);//assume always rho < 1 - 1/b
						for (int i = page_no_per_block; i >= 0; i--) {
							if (i <= int(GC_and_WL_Unit->GetGCPolicySpecificParameter())) {
								steadystate_block_status_probability[i] = ((i + 1) * steadystate_block_status_probability[i + 1])
									/ (i + (rho / (1 - rho - mu_b * (page_no_per_block * S_rho_b - page_no_per_block + GC_and_WL_Unit->GetGCPolicySpecificParameter()))));
							}
							else if (i < int(page_no_per_block)) {
								steadystate_block_status_probability[i] = double(page_no_per_block * mu_b) / double(i);
							} else {
								steadystate_block_status_probability[i] = mu_b;
							}
						}
						break;
					}
				}

				double average_page_no_per_block = 0;

				std::vector<double> steadystate_block_status_probability_temp;
				for (int i = 0; i < int(page_no_per_block) + 1; i++) {
					steadystate_block_status_probability_temp.push_back(steadystate_block_status_probability[i]);
					average_page_no_per_block += steadystate_block_status_probability[i] * i;
				}

				for (int i = 0; i < int(page_no_per_block) + 1; i++) {
					int phi_index = int((double(i) - average_page_no_per_block) * r_to_f_ratio);
					if (phi_index < 0 || phi_index >= int(page_no_per_block)) {
						steadystate_block_status_probability[i] = 0;
					}
					else {
						steadystate_block_status_probability[i] = r_to_f_ratio * steadystate_block_status_probability_temp[phi_index];
					}
				}
				double sum = 0;
				for (unsigned int i = 0; i <= page_no_per_block; i++) {
					sum += steadystate_block_status_probability[i];
				}
				for (unsigned int i = 0; i <= page_no_per_block; i++) {
					steadystate_block_status_probability[i] /= sum;
				}

				break;
			}
			case Utils::Address_Distribution_Type::STREAMING://A simple estimation based on: "Stochastic Modeling of Large-Scale Solid-State Storage Systems: Analysis, Design Tradeoffs and Optimization", SIGMETRICS 2013
				for (unsigned int i = 0; i <= page_no_per_block; i++) {
					if( i == 0) {
						steadystate_block_status_probability.push_back(1 - rho);
					} else if(i == page_no_per_block) {
						steadystate_block_status_probability.push_back(rho);
					} else {
						steadystate_block_status_probability.push_back(0);
					}
				}

				//None of the GC policies change the the status of blocks in the steady state assuming over-provisioning ratio is always greater than 0
				switch (GC_and_WL_Unit->GetGcPolicy()) {
					case GC_Block_Selection_Policy_Type::GREEDY:
					case GC_Block_Selection_Policy_Type::RANDOM_PP:
					case GC_Block_Selection_Policy_Type::RGA:
					case GC_Block_Selection_Policy_Type::FIFO:
					case GC_Block_Selection_Policy_Type::RANDOM:
					case GC_Block_Selection_Policy_Type::RANDOM_P:
						break;
				}
				break;
			case Utils::Address_Distribution_Type::RANDOM_UNIFORM:
			{
				switch (GC_and_WL_Unit->GetGcPolicy()) {
					case GC_Block_Selection_Policy_Type::GREEDY://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					case GC_Block_Selection_Policy_Type::FIFO://Could be estimated with greedy for large page_no_per_block values, as mentioned in //Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						for (unsigned int i = 0; i <= page_no_per_block; i++) {
							steadystate_block_status_probability.push_back(Utils::BinomialProbability(page_no_per_block, i, rho));
						}
						requireSteadyStateSolution(
							Utils::Euler_estimation(steadystate_block_status_probability, page_no_per_block, rho, 30,
								0.001, 0.0000000001, Utils::kSteadyStateMaxIterations),
							rho, page_no_per_block, 30, stat->Initial_occupancy_ratio);//As specified in the SIGMETRICS 2013 paper, a larger value for d-choices (the name of RGA in Van Houdt's paper) will lead to results close to greedy. We use d=30 to estimate steady-state of the greedy policy with that of d-chioces.
						break;
					}
					case GC_Block_Selection_Policy_Type::RGA://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						for (unsigned int i = 0; i <= page_no_per_block; i++) {
                            steadystate_block_status_probability.push_back(Utils::BinomialProbability(page_no_per_block, i, rho));
                        }
						requireSteadyStateSolution(
							Utils::Euler_estimation(steadystate_block_status_probability, page_no_per_block, rho,
								GC_and_WL_Unit->GetGCPolicySpecificParameter(), 0.001, 0.0000000001,
								Utils::kSteadyStateMaxIterations),
							rho, page_no_per_block, GC_and_WL_Unit->GetGCPolicySpecificParameter(),
							stat->Initial_occupancy_ratio);
						break;
					}
					case GC_Block_Selection_Policy_Type::RANDOM:
					case GC_Block_Selection_Policy_Type::RANDOM_P://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						requireValidRandomGcDistribution(page_no_per_block, rho, steadystate_block_status_probability,
							"stream preconditioning (RANDOM_UNIFORM distribution)");
						break;
					}
					case GC_Block_Selection_Policy_Type::RANDOM_PP://Based on: B. Van Houdt, "A mean field model for a class of garbage collection algorithms in flash-based solid state drives", SIGMETRICS 2013.
					{
						//initialize the pdf values 
						for (unsigned int i = 0; i <= page_no_per_block; i++) {
							steadystate_block_status_probability.push_back(0);
						}
						
						double rho = stat->Initial_occupancy_ratio * (1 - over_provisioning_ratio);
						double S_rho_b = 0;
						for (unsigned int j = GC_and_WL_Unit->GetGCPolicySpecificParameter() + 1; j <= page_no_per_block; j++) {
							S_rho_b += 1.0 / double(j);
						}
						double a_r = page_no_per_block - GC_and_WL_Unit->GetGCPolicySpecificParameter() - page_no_per_block * S_rho_b;
						double b_r = rho * S_rho_b + 1 - rho;
						double c_r = -1 * rho / page_no_per_block;
						double mu_b = (-1 * b_r + std::sqrt(b_r * b_r - 4 * a_r * c_r)) / (2 * a_r);//assume always rho < 1 - 1/b
						for (int i = page_no_per_block; i >= 0 ; i--) {
							if (i <= int(GC_and_WL_Unit->GetGCPolicySpecificParameter())) {
								steadystate_block_status_probability[i] = ((i + 1) * steadystate_block_status_probability[i + 1])
									/ (i + (rho / (1 - rho - mu_b * (page_no_per_block * S_rho_b - page_no_per_block + GC_and_WL_Unit->GetGCPolicySpecificParameter()))));
							}
							else if (i < int(page_no_per_block)) {
								steadystate_block_status_probability[i] = double(page_no_per_block * mu_b) / double(i);
							} else {
								steadystate_block_status_probability[i] = mu_b;
							}
						}
						break;
					}
				}
				break;
			}
			case Utils::Address_Distribution_Type::MIXED_STREAMING_RANDOM:
				/* Falls through to the identical default body below --
				 * exhaustiveness only, no behavior change. This value is
				 * WorkloadStatistics::Address_distribution_type's own
				 * default, reachable here if preconditioning ever runs
				 * before a real distribution type is set; refusing loudly,
				 * exactly as every other unhandled value already does, is
				 * correct, not a gap to silently paper over. */
			default:
				PRINT_ERROR("Unhandled address distribution type in FTL's preconditioning function.")
			}

			//Step 3: Distribute LPAs over the entire flash space
			//MQSim assigns PPAs to LPAs based on the estimated steadystate status of blocks, assuming that there is no hot/cold data separation.
			/* The single common enforcement point for this
			 * function: every decision_dist_type/policy combination above
			 * (including the hot/cold-warped and STREAMING distributions)
			 * converges here before AllocateAddressPreconditioning is ever
			 * called, immediately below. Replaces the former bare inline
			 * sum check with the same [0.99, 1.001] tolerance, now shared
			 * with FTL::buildSteadyStateBlockStatusDistribution's own
			 * identical final check via one common validator. */
			requireValidBlockStatusDistribution(page_no_per_block, steadystate_block_status_probability,
				GC_and_WL_Unit->GetGcPolicy(), "stream preconditioning");
			Address_Mapping_Unit->AllocateAddressPreconditioning(stat->Stream_id, lpa_set_for_preconditioning,
				steadystate_block_status_probability, stat->Fdp_placement_identifier, preconditioning_seed++);

			//Step 4: Touch the LPAs and bring them to CMT to warmup address mapping unit
			if (!Address_Mapping_Unit->isIdealMappingTable()) {
				//Step 4-1: Determine how much share of the entire CMT should be filled based on the flow arrival rate and access pattern
				unsigned int no_of_entries_in_cmt = 0;
				LPA_type min_LPA = LBAToLPA(stat->Min_LHA);
				LPA_type max_LPA = LBAToLPA(stat->Max_LHA);

				switch (Address_Mapping_Unit->getCmtSharingMode()) {
					case CMT_Sharing_Mode::SHARED: {
						double flow_rate = ComputeWorkloadRate(stat);

						/* A5.5 P5-8 (A4STAT-02).  flow_rate and overall_rate are both
						 * 1/Average_inter_arrival_time_nano_sec terms (or an equivalent
						 * QUEUE_DEPTH expression): zero denominator gives +inf, and inf
						 * multiplied by a zero Average_request_size_sector gives NaN.
						 * KvGen and MoE's GetStatistics never set either field (they have
						 * no notion of a fixed inter-arrival rate), so this fired on every
						 * KvGen/MoE stream sharing a CMT under this mode -- not a rare edge
						 * case. Casting a non-finite double to unsigned int is undefined
						 * behavior, so this is checked before the cast, not after.
						 *
						 * The fallback is EQUAL_SIZE_PARTITIONING's own formula, reused
						 * verbatim: a workload this FTL cannot rate is given an equal share
						 * of the CMT rather than an undefined one, which is the "legitimate
						 * documented empty-workload behavior" the requirement calls for,
						 * not a new invented policy. */
						if (!std::isfinite(flow_rate) || !std::isfinite(overall_rate) || overall_rate <= 0.0) {
							no_of_entries_in_cmt = (unsigned int)(1.0 / double(workload_stats.size()) * Address_Mapping_Unit->getCmtCapacity());
							if (max_LPA - min_LPA + 1 < LPA_type(no_of_entries_in_cmt)) {
								no_of_entries_in_cmt = (unsigned int)(max_LPA - min_LPA + 1);
							}
						} else {
							no_of_entries_in_cmt = (unsigned int)(flow_rate / overall_rate * Address_Mapping_Unit->getCmtCapacity());
						}
						break;
					}
					case CMT_Sharing_Mode::EQUAL_SIZE_PARTITIONING:
						no_of_entries_in_cmt = (unsigned int)(1.0 / double(workload_stats.size()) * Address_Mapping_Unit->getCmtCapacity());
						if (max_LPA - min_LPA + 1 < LPA_type(no_of_entries_in_cmt)) {
							no_of_entries_in_cmt = (unsigned int)(max_LPA - min_LPA + 1);
						}
						break;
					default:
						PRINT_ERROR("Unknown mapping table sharing mode in the FTL preconditioning function.")
				}

				if (max_LPA - min_LPA + 1 < LPA_type(trace_lpas_sorted_histogram.size())) {
					no_of_entries_in_cmt = (unsigned int)(trace_lpas_sorted_histogram.size());
				}

				//Step 4-2: Bring the LPAs into CMT based on the flow access pattern
				switch (decision_dist_type) {
					case Utils::Address_Distribution_Type::RANDOM_HOTCOLD:
					{
						//First bring hot addresses to CMT
						unsigned int required_no_of_hot_cmt_entries = (unsigned int)(stat->Ratio_of_hot_addresses_to_whole_working_set * no_of_entries_in_cmt);
						unsigned int entries_to_bring_into_cmt = required_no_of_hot_cmt_entries;
						if (required_no_of_hot_cmt_entries > hot_region_last_index_in_histogram) {
							entries_to_bring_into_cmt = hot_region_last_index_in_histogram;
						}
						/* Both walks are bounded by the histogram, not only by the CMT
						 * target.  They were not: the first ran while the CMT had room and
						 * dereferenced the iterator unconditionally, and the second
						 * dereferenced before testing for end().  A histogram shorter than
						 * the CMT share -- which a synthetic flow now always has when the
						 * requested occupancy is small -- walked off the end of the map. */
						auto itr = trace_lpas_sorted_histogram.begin();
						while (itr != trace_lpas_sorted_histogram.end()
							&& Address_Mapping_Unit->GetCmtUsage(stat->Stream_id) < entries_to_bring_into_cmt) {
							Address_Mapping_Unit->LoadCMTPreconditioning(stat->Stream_id, (*itr).second);
							trace_lpas_sorted_histogram.erase(itr++);
						}

						//If there is free space in the CMT, then bring the remaining addresses to CMT
						no_of_entries_in_cmt -= entries_to_bring_into_cmt;
						auto itr2 = trace_lpas_sorted_histogram.begin();
						if (hot_region_last_index_in_histogram < trace_lpas_sorted_histogram.size()) {
							std::advance(itr2, hot_region_last_index_in_histogram);
						} else {
							itr2 = trace_lpas_sorted_histogram.end();
						}
						while (itr2 != trace_lpas_sorted_histogram.end()
							&& Address_Mapping_Unit->GetCmtUsage(stat->Stream_id) < no_of_entries_in_cmt) {
							Address_Mapping_Unit->LoadCMTPreconditioning(stat->Stream_id, (*itr2++).second);
						}
						break;
					}
					case Utils::Address_Distribution_Type::STREAMING:
					{
						/* Start the CMT warm-up at the first address the flow actually touches.
						 * This read an uninitialized `lpa` while first_lpa_streaming -- the value it
						 * plainly wanted -- was computed here and never used anywhere in the file.
						 * find() on an indeterminate key returns end() in all but a vanishing case,
						 * so the warm-up then began at the HIGHEST preconditioned LPA and walked
						 * down -- the opposite end of the address space from where a streaming flow
						 * begins reading. */
						/* Warm the CMT from the write frontier downwards -- the entries a
						 * sequential writer touched most recently.  Step 1 sets
						 * First_Accessed_Address to the frontier and guarantees it is in
						 * the set, so lower_bound lands on it exactly; the clamp below
						 * only matters if that guarantee is ever broken.
						 *
						 * An empty set means zero occupancy was requested, in which case
						 * there is nothing to warm and the loop must not run at all -- it
						 * previously dereferenced end() on an empty map. */
						if (!lpa_set_for_preconditioning.empty()) {
							const LPA_type first_lpa_streaming = LBAToLPA(stat->First_Accessed_Address);
							auto itr = lpa_set_for_preconditioning.lower_bound(first_lpa_streaming);
							if (itr == lpa_set_for_preconditioning.end()) {
								itr = std::prev(lpa_set_for_preconditioning.end());
							}
							/* At most one pass over the set.  The walk wraps, so once every
							 * preconditioned LPA is in the CMT the usage stops rising and the
							 * CMT-usage condition alone never becomes false -- a CMT share
							 * larger than the preconditioned set spun forever. */
							for (std::size_t loaded = 0;
								loaded < lpa_set_for_preconditioning.size()
									&& Address_Mapping_Unit->GetCmtUsage(stat->Stream_id) < no_of_entries_in_cmt;
								loaded++) {
								Address_Mapping_Unit->LoadCMTPreconditioning(stat->Stream_id, (*itr).first);
								if (itr == lpa_set_for_preconditioning.begin()) {
									itr = std::prev(lpa_set_for_preconditioning.end());
								} else {
									itr--;
								}
							}
						}
						break;
					}
					case Utils::Address_Distribution_Type::RANDOM_UNIFORM:
					{
						/* Spread the warm-up across the address space by walking the
						 * histogram at a stride, rather than filling the CMT from one end.
						 *
						 * The previous walk had four unbounded edges and crashed on the
						 * first configuration that reached it with a small histogram --
						 * 0% occupancy with a non-ideal mapping table, EXC_BAD_ACCESS
						 * inside LoadCMTPreconditioning.  `size() - 2` underflows for a
						 * histogram of 0 or 1; `size() / no_of_entries_in_cmt` divides by
						 * zero when the stream's CMT share rounds to nothing;
						 * `std::advance` was applied with no bound and walked off the end;
						 * and the loop's only exit was the CMT filling up, which cannot
						 * happen once the histogram is exhausted.
						 *
						 * Every edge is now bounded: at most one visit per histogram entry,
						 * a stride of at least one, and no walk without entries to walk. */
						if (!trace_lpas_sorted_histogram.empty() && no_of_entries_in_cmt > 0) {
							const std::size_t histogram_size = trace_lpas_sorted_histogram.size();
							std::size_t stride = histogram_size / no_of_entries_in_cmt;
							if (stride == 0) {
								stride = 1;
							}
							auto itr = trace_lpas_sorted_histogram.begin();
							std::advance(itr, (std::size_t)random_generator.UniformUint(0, (uint32_t)(histogram_size - 1)));
							for (std::size_t visited = 0;
								visited < histogram_size
									&& Address_Mapping_Unit->GetCmtUsage(stat->Stream_id) < no_of_entries_in_cmt;
								visited++) {
								Address_Mapping_Unit->LoadCMTPreconditioning(stat->Stream_id, (*itr).second);
								for (std::size_t stepped = 0; stepped < stride; stepped++) {
									if (++itr == trace_lpas_sorted_histogram.end()) {
										itr = trace_lpas_sorted_histogram.begin();
									}
								}
							}
						}
						break;
					}
					case Utils::Address_Distribution_Type::MIXED_STREAMING_RANDOM:
						/* Exhaustiveness only -- this step (bringing LPAs
						 * into the CMT for a specific access pattern) already
						 * had no case and no default for this value, i.e.
						 * no-op for it; this preserves that exactly. */
						break;
				}
			}

			/* Prove the constructed state before any host request can meet it, and
			 * report what was built.  Both only happen when preconditioning is
			 * enabled, which no frozen workload baseline turns on. */
			const PPA_type valid_user_pages = Address_Mapping_Unit->VerifyPreconditionedState(
				stat->Stream_id, no_of_logical_pages_in_steadystate);

			/* FNV-1a over the selected LPAs in ascending order.  Counts alone cannot
			 * tell whether two runs chose the SAME pages, which is what the seed
			 * contract and the working-set-independence contract are about, and the
			 * sets are far too large to print.  Being order-independent in practice
			 * (a std::map is already ordered) it is a stable identity for the set. */
			uint64_t selected_digest = 1469598103934665603ULL;
			for (auto const &entry : lpa_set_for_preconditioning) {
				uint64_t key = (uint64_t)entry.first;
				for (int byte_index = 0; byte_index < 8; byte_index++) {
					selected_digest ^= (key >> (byte_index * 8)) & 0xffULL;
					selected_digest *= 1099511628211ULL;
				}
			}
			PRINT_MESSAGE("Preconditioned stream " << stat->Stream_id
				<< ": requested " << occupancy_percent_signed << "% of " << usable_logical_page_capacity
				<< " usable logical pages, target " << no_of_logical_pages_in_steadystate
				<< ", selected " << lpa_set_for_preconditioning.size()
				<< ", mapped " << valid_user_pages
				<< ", distribution " << (decision_dist_type == Utils::Address_Distribution_Type::STREAMING ? "STREAMING" : "RANDOM")
				<< ", digest 0x" << std::hex << selected_digest << std::dec)

			/* A5.6 P6-8.  Everything the PRINT_MESSAGE above just reported, kept so
			 * ReportResultsInXML can publish it as structured, machine-readable
			 * output instead of console-only text. */
			WorkloadPreconditioningRecord &record = workload_preconditioning_records_[stat->Stream_id];
			record.Requested_total_occupancy_percent = (unsigned int)target_occupancy_percent;
			record.Staged_application_occupancy_percent = (unsigned int)staged_percent_signed;
			record.Background_occupancy_percent = (unsigned int)occupancy_percent;
			record.Usable_logical_page_capacity = usable_logical_page_capacity;
			record.Target_pages = no_of_logical_pages_in_steadystate;
			record.Selected_pages = (LPA_type)lpa_set_for_preconditioning.size();
			record.Mapped_pages = valid_user_pages;
		}
	}
	
	void FTL::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
	{
		std::string tmp = name_prefix + ".FTL";
		xmlwriter.WriteStartElementTag(tmp);

        std::string attr = "Issued_UserIO_Flash_Read_Transaction";
        std::string val = std::to_string(device_stats_.IssuedUserIOReadTransaction);
        xmlwriter.WriteAttributeStringInline(attr, val);

        attr = "Issued_Mapping_Flash_Read_Transaction";
        val = std::to_string(device_stats_.IssuedMappingReadTransaction);
        xmlwriter.WriteAttributeStringInline(attr, val);

        attr = "Issued_GC_Flash_Read_Transaction";
        val = std::to_string(device_stats_.IssuedGCReadTransaction);
        xmlwriter.WriteAttributeStringInline(attr, val);

        attr = "Issued_Single_Flash_Read_CMD";
        val = std::to_string(device_stats_.IssuedSingleReadCMD);
        xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Interleaved_Read_CMD";
		val = std::to_string(device_stats_.IssuedInterleaveReadCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Multiplane_Read_CMD";
		val = std::to_string(device_stats_.IssuedMultiplaneReadCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Copyback_Read_CMD";
		val = std::to_string(device_stats_.IssuedCopybackReadCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Multiplane_Copyback_Read_CMD";
		val = std::to_string(device_stats_.IssuedMultiplaneCopybackReadCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

        attr = "Issued_UserIO_Flash_Program_Transaction";
        val = std::to_string(device_stats_.IssuedUserIOProgramTransaction);
        xmlwriter.WriteAttributeStringInline(attr, val);

        attr = "Issued_Mapping_Flash_Program_Transaction";
        val = std::to_string(device_stats_.IssuedMappingProgramTransaction);
        xmlwriter.WriteAttributeStringInline(attr, val);

        attr = "Issued_GC_Flash_Program_Transaction";
        val = std::to_string(device_stats_.IssuedGCProgramTransaction);
        xmlwriter.WriteAttributeStringInline(attr, val);

        attr = "Issued_Single_Flash_Program_CMD";
        val = std::to_string(device_stats_.IssuedSingleProgramCMD);
        xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Interleaved_Program_CMD";
		val = std::to_string(device_stats_.IssuedInterleaveProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Multiplane_Program_CMD";
		val = std::to_string(device_stats_.IssuedMultiplaneProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Interleaved_Multiplane_Program_CMD";
		val = std::to_string(device_stats_.IssuedInterleaveMultiplaneProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Copyback_Program_CMD";
		val = std::to_string(device_stats_.IssuedCopybackProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Multiplane_Copyback_Program_CMD";
		val = std::to_string(device_stats_.IssuedMultiplaneCopybackProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		/* The one-shot program commands, at the end of the program-command group so
		 * that every field before them keeps its position (Q-12). */
		attr = "Issued_Single_Plane_One_Shot_Program_CMD";
		val = std::to_string(device_stats_.IssuedSinglePlaneOneShotProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Multiplane_One_Shot_Program_CMD";
		val = std::to_string(device_stats_.IssuedMultiplaneOneShotProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Erase_CMD";
		val = std::to_string(device_stats_.IssuedEraseCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Interleaved_Erase_CMD";
		val = std::to_string(device_stats_.IssuedInterleaveEraseCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Multiplane_Erase_CMD";
		val = std::to_string(device_stats_.IssuedMultiplaneEraseCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Interleaved_Multiplane_Erase_CMD";
		val = std::to_string(device_stats_.IssuedInterleaveMultiplaneEraseCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Suspend_Program_CMD";
		val = std::to_string(device_stats_.IssuedSuspendProgramCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Suspend_Erase_CMD";
		val = std::to_string(device_stats_.IssuedSuspendEraseCMD);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Read_CMD_For_Mapping";
		val = std::to_string(device_stats_.Total_flash_reads_for_mapping);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Issued_Flash_Program_CMD_For_Mapping";
		val = std::to_string(device_stats_.Total_flash_writes_for_mapping);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "CMT_Hits";
		val = std::to_string(device_stats_.CMT_hits);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "CMT_Hits_For_Read";
		val = std::to_string(device_stats_.readTR_CMT_hits);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "CMT_Hits_For_Write";
		val = std::to_string(device_stats_.writeTR_CMT_hits);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "CMT_Misses";
		val = std::to_string(device_stats_.CMT_miss);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "CMT_Misses_For_Read";
		val = std::to_string(device_stats_.readTR_CMT_miss);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "CMT_Misses_For_Write";
		val = std::to_string(device_stats_.writeTR_CMT_miss);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Total_CMT_Queries";
		val = std::to_string(device_stats_.total_CMT_queries);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Total_CMT_Queries_For_Reads";
		val = std::to_string(device_stats_.total_readTR_CMT_queries);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Total_CMT_Queries_For_Writes";
		val = std::to_string(device_stats_.total_writeTR_CMT_queries);
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Total_GC_Executions";
		val = std::to_string(device_stats_.Total_gc_executions);
		xmlwriter.WriteAttributeStringInline(attr, val);

		/* GC page copies broken down by the reclaim unit handle of the block cleaned.  Emitted
		 * per device, inside this device's own FTL element, so two devices never share a figure.
		 *
		 * Only handles that actually saw a copy appear, because the handle space is sparse and
		 * listing every value a uint16_t can take would be noise.  A run that collected garbage
		 * out of blocks with no FDP identity - every MULTI_STREAM and ZNS configuration - reports
		 * GC_Copies_No_RUH instead, rather than reporting nothing at all and reading as though no
		 * copying happened.
		 *
		 * Invariant: these values plus GC_Copies_No_RUH sum to Total_page_movements_for_gc.
		 * DeviceStats::RecordGcPageCopy maintains both sides together, so the equality is
		 * structural. It does NOT extend to Issued_GC_Flash_Program_Transaction, which also
		 * counts wear-levelling programs; see docs/stabilization/ruh_stats.md. */
		for (uint16_t h = 0; h < FDPPlacementIdentifierType::HANDLE_COUNT; h++) {
			if (device_stats_.GC_page_copies_per_ruh[h] == 0) {
				continue;
			}
			attr = "GC_Copies_RUH_" + std::to_string(h);
			val = std::to_string(device_stats_.GC_page_copies_per_ruh[h]);
			xmlwriter.WriteAttributeStringInline(attr, val);
		}
		if (device_stats_.GC_page_copies_with_no_ruh != 0) {
			attr = "GC_Copies_No_RUH";
			val = std::to_string(device_stats_.GC_page_copies_with_no_ruh);
			xmlwriter.WriteAttributeStringInline(attr, val);
		}
		if (device_stats_.GC_page_copies_with_unknown_ruh != 0) {
			attr = "GC_Copies_Unknown_RUH";
			val = std::to_string(device_stats_.GC_page_copies_with_unknown_ruh);
			xmlwriter.WriteAttributeStringInline(attr, val);
		}

		/* An average over zero executions has no value to report, and this
		 * repository's convention for that is a numeric zero: every guarded average
		 * in IOFlowBase and HostInterfaceBase returns 0 on an empty denominator, and
		 * no field here is ever omitted to mean "no data" -- the one omission in this
		 * block, the sparse GC_Copies_RUH_* list above, records that reporting
		 * nothing was the rejected alternative.  Unguarded, this division emitted a
		 * literal `nan` into a numeric attribute on every run that collected no
		 * garbage, which any consumer parsing the result document trips on (Q-05).
		 *
		 * The two denominators are guarded independently because they are independent
		 * facts: a run can collect garbage without wear levelling, and the reverse.
		 * The division is untouched whenever its denominator is non-zero.
		 *
		 * This says nothing about either NUMERATOR.  Total_page_movements_for_wl
		 * still has no writer anywhere in the tree, so once wear levelling does
		 * execute the WL average below reports a wrong finite 0 over a non-zero
		 * count.  This is a known, open issue, and a zero guard neither causes
		 * nor cures it. */
		attr = "Average_Page_Movement_For_GC";
		val = std::to_string(device_stats_.Total_gc_executions == 0
			? 0.0
			: double(device_stats_.Total_page_movements_for_gc) / double(device_stats_.Total_gc_executions));
		xmlwriter.WriteAttributeStringInline(attr, val);

		attr = "Total_WL_Executions";
		val = std::to_string(device_stats_.Total_wl_executions);
		xmlwriter.WriteAttributeStringInline(attr, val);

		// Guarded on its own count, for the reasons given above.
		attr = "Average_Page_Movement_For_WL";
		val = std::to_string(device_stats_.Total_wl_executions == 0
			? 0.0
			: double(device_stats_.Total_page_movements_for_wl) / double(device_stats_.Total_wl_executions));
		xmlwriter.WriteAttributeStringInline(attr, val);

		/* M2.5 Checkpoint 4 (Stage 9).  pSLC fold-back statistics, gated on
		 * BlockManager->PslcEnabled() so a device that never configured pSLC
		 * reports none of these attributes at all -- mirroring the GC_Copies_*
		 * sparse-reporting convention above, and keeping every pre-Checkpoint-4
		 * result document byte-identical. Total_foldback_pages_written is
		 * fold-back's own internal write amplification numerator; Total_
		 * pslc_host_writes is the denominator a consumer divides by to get the
		 * ratio, reported separately rather than pre-divided so a run with zero
		 * host writes (pSLC configured but never actually used) does not need
		 * a guarded zero here too -- the same Q-05 guarded-average convention
		 * applies only where this file computes the ratio itself, and this
		 * block deliberately leaves that division to the document's own
		 * consumer instead of introducing a new one. */
		/* Null-checked: unlike every other BlockManager-> use in this file's
		 * own real construction path, ReportResultsInXML is also called
		 * directly against a minimally-constructed FTL by several existing
		 * unit tests (test_device_stats_ownership.cpp,
		 * test_q05_zero_execution_page_movement_average.cpp) that never set
		 * BlockManager at all -- confirmed by both segfaulting here the first
		 * time this block was added, rather than reporting their own, unrelated
		 * assertion outcome. A null BlockManager cannot have pSLC enabled. */
		if (BlockManager != nullptr && BlockManager->PslcEnabled()) {
			attr = "PSLC_Host_Writes";
			val = std::to_string(device_stats_.Total_pslc_host_writes);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "PSLC_Native_Bypass_Writes";
			val = std::to_string(device_stats_.Total_pslc_native_bypass_writes);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "PSLC_Max_Occupancy_Percent";
			val = std::to_string(device_stats_.Max_pslc_occupancy_percent);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Foldback_Victims";
			val = std::to_string(device_stats_.Total_foldback_victims);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Foldback_Pages_Read";
			val = std::to_string(device_stats_.Total_foldback_pages_read);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Foldback_Pages_Written";
			val = std::to_string(device_stats_.Total_foldback_pages_written);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "PSLC_Blocks_Reclaimed";
			val = std::to_string(device_stats_.Total_pslc_blocks_reclaimed);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "PSLC_Erase_Count";
			val = std::to_string(device_stats_.Total_pslc_erase_count);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "PSLC_Blocks_Retired";
			val = std::to_string(BlockManager->GetPslcBlocksRetired());
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Foldback_Reservation_Denied";
			val = std::to_string(device_stats_.Total_foldback_reservation_denied);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Foldback_Max_Pages_In_Flight";
			val = std::to_string(device_stats_.Max_foldback_pages_in_flight);
			xmlwriter.WriteAttributeStringInline(attr, val);
		}

		/* A5.6 P6-8.  Requested/background/staged occupancy and the actual
		 * selected/mapped page counts PerformPrecondition computed, published here
		 * as structured output rather than console-only (the PRINT_MESSAGE in
		 * PerformPrecondition stays, unchanged, for log-reading tooling that
		 * already depends on it). One element per stream PerformPrecondition
		 * actually touched; a stream it never reached (preconditioning disabled,
		 * or this device's mapping unit does not support it at 0% -- N-21) has no
		 * element, which is distinct from an element reporting all-zero fields.
		 * Deliberately NOT folded into workload throughput/IOPS/bandwidth: this is
		 * initialization state, not serviced requests (P6-8's isolation
		 * requirement -- preconditioning never goes through the transaction path
		 * those counters total, so there is nothing here that could leak in).
		 *
		 * The enclosing <...FTL> element is still mid-start-tag here (its own
		 * attributes end at Average_Page_Movement_For_WL above). Any child
		 * element must promote it to a container first -- the same
		 * EndStartTagAsContainer()/WriteCloseTag() pairing ZoneManager.cpp uses
		 * for <SSDDevice.ZNS>'s Zone_State_Histogram child -- and only when a
		 * child actually follows, so a run with nothing to report here keeps
		 * emitting a self-closing <...FTL .../> exactly as before. */
		const bool has_preconditioning_records = !workload_preconditioning_records_.empty();
		if (has_preconditioning_records) {
			xmlwriter.EndStartTagAsContainer();
		}
		for (auto const &entry : workload_preconditioning_records_) {
			const WorkloadPreconditioningRecord &record = entry.second;
			tmp = name_prefix + ".FTL.Preconditioning";
			xmlwriter.WriteStartElementTag(tmp);

			attr = "Stream_ID";
			val = std::to_string(entry.first);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Requested_Total_Occupancy_Percent";
			val = std::to_string(record.Requested_total_occupancy_percent);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Staged_Application_Occupancy_Percent";
			val = std::to_string(record.Staged_application_occupancy_percent);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Background_Occupancy_Percent";
			val = std::to_string(record.Background_occupancy_percent);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Usable_Logical_Page_Capacity";
			val = std::to_string(record.Usable_logical_page_capacity);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Target_Pages";
			val = std::to_string(record.Target_pages);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Selected_Pages";
			val = std::to_string(record.Selected_pages);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Mapped_Pages";
			val = std::to_string(record.Mapped_pages);
			xmlwriter.WriteAttributeStringInline(attr, val);

			xmlwriter.WriteEndElementTag();
		}

		// Mirror the open above: a promoted container closes with
		// WriteCloseTag(), a still-self-closing element with
		// WriteEndElementTag() against the un-promoted start tag.
		if (has_preconditioning_records) {
			xmlwriter.WriteCloseTag();
		} else {
			xmlwriter.WriteEndElementTag();
		}
	}

	void FTL::StartSimulation()
	{
	}

	void FTL::ExecuteSimulatorEvent(MQSimEngine::SimEvent*)
	{
	}

	LPA_type FTL::LBAToLPA(LHA_type lha)
	{
		return lha / page_size_in_sectors;
	}

	page_status_type FTL::PageAccessBitmap(LHA_type lha)
	{
		return ((page_status_type)~(0xffffffffffffffff << (int)1)) << (int)(lha % page_size_in_sectors);
	}

	bool FTL::HasOutstandingPhysicalWork() const
	{
		return TSU->HasOutstandingTransactions()
			|| PHY->HasOutstandingPhysicalCommands()
			|| BlockManager->HasOutstandingGcOrFoldbackWork()
			|| Address_Mapping_Unit->HasAnyOverfullPendingTransactions()
			|| Address_Mapping_Unit->TotalBarrierAndCmtWaiterCount() > 0;
	}
}
