#include <math.h>

#include <stdexcept>

#include "../../sim/Engine.h"

#include "IOFlowSynthetic.h"



namespace Host_Components

{

IOFlowSynthetic::IOFlowSynthetic(

	const sim_object_id_type &name,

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

	double hot_region_ratio,

	Utils::Request_Size_Distribution_Type request_size_distribution,

	unsigned int average_request_size,

	unsigned int variance_request_size,

	Utils::Request_Generator_Type generator_type,

	sim_time_type Average_inter_arrival_time_nano_sec,

	unsigned int average_number_of_enqueued_requests,

	bool generate_aligned_addresses,

	unsigned int alignment_value,

	int seed, sim_time_type stop_time,

	double initial_occupancy_ratio,

	unsigned int total_req_count,

	HostInterface_Types SSD_device_type,

	Communication_Components::PCIeRootComplex *pcie_root_complex,

	SATAHBA *sata_hba,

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

	: IOFlowBase(

		name,

		flow_id,

		start_lsa_on_device,

		LHA_type(start_lsa_on_device + (end_lsa_on_device - start_lsa_on_device) * working_set_ratio),

		io_queue_id,

		nvme_submission_queue_size,

		nvme_completion_queue_size,

		priority_class, stop_time,

		initial_occupancy_ratio,

		total_req_count,

		SSD_device_type,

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

		host_request_submission_delay),

	read_ratio(read_ratio),

	working_set_ratio(working_set_ratio),

	address_distribution(address_distribution),

	hot_region_ratio(hot_region_ratio),

	request_size_distribution(request_size_distribution),

	average_request_size(average_request_size),

	variance_request_size(variance_request_size),

	generator_type(generator_type),

	Average_inter_arrival_time_nano_sec(Average_inter_arrival_time_nano_sec),

	average_number_of_enqueued_requests(average_number_of_enqueued_requests),

	generate_aligned_addresses(generate_aligned_addresses), 

	alignment_value(alignment_value),

	seed(seed)

{

	//If read ratio is 0, then we change its value to a negative one so that in request generation we never generate a read request

	if (this->read_ratio == 0.0)

	{

		this->read_ratio = -1.0;

	}

	random_request_type_generator_seed = seed++;

	random_request_type_generator = new Utils::RandomGenerator(random_request_type_generator_seed);

	random_address_generator_seed = seed++;

	random_address_generator = new Utils::RandomGenerator(random_address_generator_seed);

	if (this->start_lsa_on_device > this->end_lsa_on_device)

	{

		throw std::logic_error("Problem in IO Flow Synthetic, the start LBA address is greater than the end LBA address");

	}



	if (address_distribution == Utils::Address_Distribution_Type::RANDOM_HOTCOLD)

	{

		random_hot_address_generator_seed = seed++;

		random_hot_address_generator = new Utils::RandomGenerator(random_hot_address_generator_seed);

		random_hot_cold_generator_seed = seed++;

		random_hot_cold_generator = new Utils::RandomGenerator(random_hot_cold_generator_seed);

		hot_region_end_lsa = this->start_lsa_on_device + (LHA_type)((double)(this->end_lsa_on_device - this->start_lsa_on_device) * hot_region_ratio);

	}



	if (request_size_distribution == Utils::Request_Size_Distribution_Type::NORMAL)

	{

		random_request_size_generator_seed = seed++;

		random_request_size_generator = new Utils::RandomGenerator(random_request_size_generator_seed);

	}



	if (generator_type == Utils::Request_Generator_Type::BANDWIDTH)

	{

		random_time_interval_generator_seed = seed++;

		random_time_interval_generator = new Utils::RandomGenerator(random_time_interval_generator_seed);

	}



	if (this->working_set_ratio == 0)

	{

		PRINT_ERROR("The working set ratio is set to zero for workload " << name)

	}

	}



	IOFlowSynthetic::~IOFlowSynthetic()

	{

		delete random_request_type_generator;

		delete random_address_generator;

		delete random_hot_cold_generator;

		delete random_hot_address_generator;

		delete random_request_size_generator;

		delete random_time_interval_generator;

	}



	HostIORequest* IOFlowSynthetic::GenerateNextRequest()

	{

		if (stop_time > 0) {

			if (Simulator->Time() > stop_time) {

				return nullptr;

			}

		} else if (STAT_generated_request_count >= total_requests_to_be_generated) {

			return nullptr;

		}

		

		HostIORequest* request = new HostIORequest;

		if (random_request_type_generator->Uniform(0, 1) <= read_ratio) {

			request->Type = Host_IO_Request_Type::READ;

			STAT_generated_read_request_count++;

		} else {

			request->Type = Host_IO_Request_Type::WRITE;

			STAT_generated_write_request_count++;

		}



		switch (request_size_distribution) {

			case Utils::Request_Size_Distribution_Type::FIXED:

				request->LBA_count = average_request_size;

				break;

			case Utils::Request_Size_Distribution_Type::NORMAL:

			{

				double temp_request_size = random_request_size_generator->Normal(average_request_size, variance_request_size);

				request->LBA_count = (unsigned int)(ceil(temp_request_size));

				if (request->LBA_count <= 0) {

					request->LBA_count = 1;

				}

				break;

			}

			default:

				throw std::invalid_argument("Uknown distribution type for requset size.");

		}



		switch (address_distribution) {

			case Utils::Address_Distribution_Type::STREAMING:

				request->Start_LBA = streaming_next_address;

				if (request->Start_LBA + request->LBA_count > end_lsa_on_device) {

					request->Start_LBA = start_lsa_on_device;

				}

				streaming_next_address += request->LBA_count;

				if (streaming_next_address > end_lsa_on_device) {

					streaming_next_address = start_lsa_on_device;

				}

				if (generate_aligned_addresses) {

					if(streaming_next_address % alignment_value != 0) {

						streaming_next_address += alignment_value - (streaming_next_address % alignment_value);

					}

				}

				if(streaming_next_address == request->Start_LBA) {

					PRINT_MESSAGE("Synthetic Message Generator: The same address is always repeated due to configuration parameters!")

				}

				break;

			case Utils::Address_Distribution_Type::RANDOM_HOTCOLD:

				// (100-hot)% of requests going to hot% of the address space

				if (random_hot_cold_generator->Uniform(0, 1) < hot_region_ratio) {

					request->Start_LBA = random_hot_address_generator->UniformUlong(hot_region_end_lsa + 1, end_lsa_on_device);

					if (request->Start_LBA < hot_region_end_lsa + 1 || request->Start_LBA > end_lsa_on_device) {

						PRINT_ERROR("Out of range address is generated in IOFlowSynthetic!\n")

						if (request->Start_LBA + request->LBA_count > end_lsa_on_device) {

							request->Start_LBA = hot_region_end_lsa + 1;

						}

					}

				} else {

					request->Start_LBA = random_hot_address_generator->UniformUlong(start_lsa_on_device, hot_region_end_lsa);

					if (request->Start_LBA < start_lsa_on_device || request->Start_LBA > hot_region_end_lsa) {

						PRINT_ERROR("Out of range address is generated in IOFlowSynthetic!\n")

					}

				}

				break;

			case Utils::Address_Distribution_Type::RANDOM_UNIFORM:

				request->Start_LBA = random_address_generator->UniformUlong(start_lsa_on_device, end_lsa_on_device);

				if (request->Start_LBA < start_lsa_on_device || request->Start_LBA > end_lsa_on_device) {

					PRINT_ERROR("Out of range address is generated in IOFlowSynthetic!\n")

				}

				if (request->Start_LBA + request->LBA_count > end_lsa_on_device) {

					request->Start_LBA = start_lsa_on_device;

				}

				break;

			default:

				PRINT_ERROR("Unknown address distribution type!\n")

		}



		if (generate_aligned_addresses) {

			request->Start_LBA -= request->Start_LBA % alignment_value;

		}

		STAT_generated_request_count++;

		request->Arrival_time = Simulator->Time();

		DEBUG("* Host: Request generated - " << (request->Type == Host_IO_Request_Type::READ ? "Read, " : "Write, ") << "LBA:" << request->Start_LBA << ", Size_in_bytes:" << request->LBA_count << "")





		//Allocate FDP identifiers

		request->Placement_Identifier.Reclaim_Group_Identifier = fdpReclaimGroupIdentifier_;

		request->Placement_Identifier.placementHandle = fdpPlacementHandle_;



		return request;

	}



	void IOFlowSynthetic::nvmeConsumeIoRequest(CompletionQueueEntry* io_request)

	{

		IOFlowBase::nvmeConsumeIoRequest(io_request);

		IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail();

		if (generator_type == Utils::Request_Generator_Type::QUEUE_DEPTH) {

			HostIORequest* request = GenerateNextRequest();

			

			/* In the demand based execution mode, the GenerateNextRequest() function may return nullptr

			* if 1) the simulation stop is met, or 2) the number of generated I/O requests reaches its threshold.*/

			if (request != nullptr) {

				submitIoRequest(request);

			}

		}

	}



	void IOFlowSynthetic::sataConsumeIoRequest(HostIORequest* io_request)

	{

		IOFlowBase::sataConsumeIoRequest(io_request);

		if (generator_type == Utils::Request_Generator_Type::QUEUE_DEPTH) {

			HostIORequest* request = GenerateNextRequest();

			/* In the demand based execution mode, the GenerateNextRequest() function may return nullptr

			* if 1) the simulation stop is met, or 2) the number of generated I/O requests reaches its threshold.*/

			if (request != nullptr) {

				submitIoRequest(request);

			}

		}

	}



	void IOFlowSynthetic::StartSimulation() 

	{

		IOFlowBase::StartSimulation();



		if (address_distribution == Utils::Address_Distribution_Type::STREAMING) {

			streaming_next_address = random_address_generator->UniformUlong(start_lsa_on_device, end_lsa_on_device);

			if (generate_aligned_addresses) {

				streaming_next_address -= streaming_next_address % alignment_value;

			}

		}



		if (generator_type == Utils::Request_Generator_Type::BANDWIDTH) {

			Simulator->RegisterSimEvent((sim_time_type)random_time_interval_generator->Exponential((double)Average_inter_arrival_time_nano_sec), this, 0, 0);

		} else {

			Simulator->RegisterSimEvent((sim_time_type)1, this, 0, 0);

		}

	}



	void IOFlowSynthetic::ValidateSimulationConfig()

	{

	}



	void IOFlowSynthetic::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)

	{

		IOFlowEventTypes eventType = static_cast<IOFlowEventTypes>(event->Type);



		switch (eventType) {

		case IOFlowEventTypes::GENERATE_REQUEST:

			if (generator_type == Utils::Request_Generator_Type::BANDWIDTH) {

				HostIORequest* req = GenerateNextRequest();

				if (req != nullptr) {

					submitIoRequest(req);

					Simulator->RegisterSimEvent(Simulator->Time() + (sim_time_type)random_time_interval_generator->Exponential((double)Average_inter_arrival_time_nano_sec), this, 0, 0);

				}

			}

			else {

				for (unsigned int i = 0; i < average_number_of_enqueued_requests; i++) {

					submitIoRequest(GenerateNextRequest());

				}

			}

			break;

		case IOFlowEventTypes::DELAYED_REQUEST_READY:

			HandleDelayedSubmit(event);

			break;

		case IOFlowEventTypes::DELAYED_COMPLETION_READY:

			HandleDelayedCompletion(event);

			break;

		}

	}



	void IOFlowSynthetic::GetStatistics(Utils::WorkloadStatistics& stats)

	{

		stats.Type = Utils::Workload_Type::SYNTHETIC;

		stats.generator_type = generator_type;

		stats.Stream_id = io_queue_id - 1;

		stats.Initial_occupancy_ratio = initial_occupancy_ratio;

		stats.Working_set_ratio = working_set_ratio;

		stats.Read_ratio = read_ratio;

		stats.random_request_type_generator_seed = random_request_type_generator_seed;

		stats.Address_distribution_type = address_distribution;

		stats.Ratio_of_hot_addresses_to_whole_working_set = hot_region_ratio;

		stats.Ratio_of_traffic_accessing_hot_region = 1 - hot_region_ratio;

		stats.random_address_generator_seed = random_address_generator_seed;

		stats.random_hot_address_generator_seed = random_hot_address_generator_seed;

		stats.random_hot_cold_generator_seed = random_hot_cold_generator_seed;

		stats.generate_aligned_addresses = generate_aligned_addresses;

		stats.alignment_value = alignment_value;

		stats.Request_size_distribution_type = request_size_distribution;

		stats.Average_request_size_sector = average_request_size;

		stats.STDEV_reuqest_size = variance_request_size;

		stats.random_request_size_generator_seed = random_request_size_generator_seed;

		stats.Request_queue_depth = average_number_of_enqueued_requests;

		stats.random_time_interval_generator_seed = random_time_interval_generator_seed;

		stats.Average_inter_arrival_time_nano_sec = Average_inter_arrival_time_nano_sec;

		stats.Min_LHA = start_lsa_on_device;

		stats.Max_LHA = end_lsa_on_device;

	}

}

