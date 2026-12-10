#ifndef WORKLOAD_STATISTICS_H
#define WORKLOAD_STATISTICS_H

#include <map>
#include <vector>
#include <set>
#include <cstdint>
#include "../sim/Sim_Defs.h"
#include "../ssd/SSD_Defs.h"
#include "../ssd/FDPPlacementIdentifierType.h"
#include "../utils/DistributionTypes.h"

namespace Utils
{
#define MAX_REQSIZE_HISTOGRAM_ITEMS 1024
#define MAX_ARRIVAL_TIME_HISTOGRAM (1000000)
#define MIN_HOT_REGION_TRAFFIC_RATIO 0.5
#define HOT_REGION_METRIC 2.5
#define STATISTICALLY_SUFFICIENT_WRITES_FOR_PRECONDITIONING 10000

	struct AddressHistogramUnit
	{
		int Access_count = 0;
		uint64_t Accessed_sub_units = 0;
	};

	/* EVERY SCALAR HERE IS DEFAULT-INITIALISED, and that is a correctness requirement
	 * rather than tidiness.
	 *
	 * HostSystem::getWorkloadsStatistics does `new Utils::WorkloadStatistics` -- without
	 * `()`, so the POD members were left INDETERMINATE -- and hands the object to each
	 * flow's GetStatistics() to fill, then passes the result to
	 * SSDDevice::PerformPreconditioning, FTL::PerformPrecondition and the cache managers'
	 * DoWarmup. No flow fills all of these fields: IOFlowKvGen sets six scalars and the
	 * four histograms, IOFlowKVSession similar, and IOFlowMoe's GetStatistics was
	 * `(void)stats;` -- so a MoE run handed preconditioning a structure of indeterminate
	 * values, which is undefined behaviour and not reproducible between builds.
	 *
	 * Defaults are the zero / not-applicable reading of each field, and the first
	 * enumerator where the type is an enum, so an unfilled field is deterministic and
	 * inert rather than arbitrary. This cannot change the behaviour of a flow that sets a
	 * field; it only replaces indeterminate values with defined ones. Recorded in Stage
	 * 5F as defect D-01.
	 *
	 * Parameters defined in: B. Van Houdt, "On the necessity of hot and cold data
	 * identification to reduce the write amplification in flash-based SSDs", Perf. Eval.,
	 * 2014. */
	struct WorkloadStatistics
	{
		Utils::Workload_Type Type = Utils::Workload_Type::TRACE_BASED;
		stream_id_type Stream_id = 0;
		/* The FDP placement intent this flow is configured with -- the same reclaim
		 * group and placement handle its host writes would carry.  Preconditioning
		 * propagates it so a populated page lands where the workload's own writes
		 * would have put it.  The SSD still owns the handle-to-reclaim-unit
		 * decision; nothing above it constructs a reclaim unit. */
		FDPPlacementIdentifierType Fdp_placement_identifier;
		bool Has_fdp_placement_identifier = false;

		double Initial_occupancy_ratio = 0.0;//Ratio of the logical storage space that is fill with data in steady-state
		/* A5.5 P5-1.  Initial_occupancy_ratio above is the DESIRED TOTAL occupied
		 * logical capacity at workload start -- not additional background filler
		 * on top of whatever explicitly-modeled application state a workload has
		 * already staged. This is that staged portion, as a fraction of the same
		 * stream's logical capacity: FTL::PerformPrecondition subtracts it from
		 * Initial_occupancy_ratio to get the BACKGROUND share it actually
		 * preconditions generically, and rejects the configuration outright if
		 * this exceeds the target rather than silently clamping or overfilling.
		 * No currently supported workload type (Synthetic, TraceBased, KvGen,
		 * MoE, KV-session) stages application-level data at configuration time --
		 * every GetStatistics override leaves this at its default of 0.0, so
		 * background occupancy equals the configured target for every one of
		 * them today, exactly as before this field existed. It is defined now so
		 * the subtraction-and-rejection contract is a real, tested code path
		 * (FTL::ComputeBackgroundOccupancyPercent) rather than a promise with
		 * nothing behind it, ready for a future workload type that does stage
		 * application state without a second occupancy architecture. */
		double Staged_application_occupancy_ratio = 0.0;
		unsigned int Replay_no = 0;
		unsigned int Total_generated_requests = 0;

		int random_request_type_generator_seed = 0;
		double Read_ratio = 0.0;
		std::vector<sim_time_type> Write_arrival_time, Read_arrival_time;//Histogram with 1us resolution

		Utils::Address_Distribution_Type Address_distribution_type = Utils::Address_Distribution_Type::MIXED_STREAMING_RANDOM;
		double Working_set_ratio = 0.0;
		unsigned int Total_accessed_lbas = 0;
		/*Rosenblum hot/cold model: 
		- M. Rosenblum and J. K. Ousterhout, "The design and implementation of a log-structured file system", ACM CSUR, 1992.
		A fraction f of the complete address space corresponds to hot data and the remaining fraction to cold data. The fraction
		of write operations to the hot data is denoted as r*/
		double Ratio_of_hot_addresses_to_whole_working_set = 0.0;//The f parameter in the Rosenblum hot/cold model
		double Ratio_of_traffic_accessing_hot_region = 0.0;//The r parameter in the Rosenblum hot/cold model
		int random_address_generator_seed = 0;
		int random_hot_cold_generator_seed = 0;
		int random_hot_address_generator_seed = 0;
		std::map<LPA_type, AddressHistogramUnit> Write_address_access_pattern, Read_address_access_pattern;
		std::set<LPA_type> Write_read_shared_addresses;
		LHA_type First_Accessed_Address = 0, Last_Accessed_Address = 0, Min_LHA = 0, Max_LHA = 0;
		LHA_type hot_region_end_lsa = 0;
		LHA_type streaming_next_address = 0;
		bool generate_aligned_addresses = false;
		unsigned int alignment_value = 0;

		Utils::Request_Generator_Type generator_type = Utils::Request_Generator_Type::BANDWIDTH;
		unsigned int Request_queue_depth = 0;
		int random_time_interval_generator_seed = 0;
		sim_time_type Average_inter_arrival_time_nano_sec = 0;

		Utils::Request_Size_Distribution_Type Request_size_distribution_type = Utils::Request_Size_Distribution_Type::FIXED;
		int random_request_size_generator_seed = 0;
		unsigned int Average_request_size_sector = 0;
		unsigned int STDEV_reuqest_size = 0;
		std::vector<unsigned int> Write_size_histogram, Read_size_histogram;//Histogram with 1 sector resolution
	};
}

#endif// !WORKLOAD_STATISTICS_H
