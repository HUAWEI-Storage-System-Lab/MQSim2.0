#ifndef IOFLOWSYNTHETIC_H

#define IOFLOWSYNTHETIC_H



#include <string>

#include "IOFlowBase.h"

#include "../../storage_subsystem/StreamParameterSet.h"

#include "../../utils/RandomGenerator.h"

#include "../../utils/DistributionTypes.h"



namespace Host_Components

{

class IOFlowSynthetic : public IOFlowBase

{

public:

	IOFlowSynthetic(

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

		double hot_address_ratio,

		Utils::Request_Size_Distribution_Type request_size_distribution,

		unsigned int average_request_size,

		unsigned int variance_request_size,

		Utils::Request_Generator_Type generator_type,

		sim_time_type Average_inter_arrival_time_nano_sec,

		unsigned int average_number_of_enqueued_requests,

		bool generate_aligned_addresses,

		unsigned int alignment_value,

		int seed,

		sim_time_type stop_time,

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

		Host_Completion_Check_Mode host_completion_check_mode = Host_Completion_Check_Mode::POLLING,

		sim_time_type host_completion_check_delay = 0,

		sim_time_type host_request_submission_delay = 0);

	~IOFlowSynthetic() override;

	HostIORequest *GenerateNextRequest() override;

	void StartSimulation() override;

	void ValidateSimulationConfig() override;

	void ExecuteSimulatorEvent(MQSimEngine::SimEvent *) override;

	void GetStatistics(Utils::WorkloadStatistics &stats) override;



protected:

	double read_ratio;

	double working_set_ratio;

	Utils::RandomGenerator *random_request_type_generator{ nullptr };

	int random_request_type_generator_seed{ 0 };

	Utils::Address_Distribution_Type address_distribution;

	double hot_region_ratio;

	Utils::RandomGenerator *random_address_generator{ nullptr };

	int random_address_generator_seed{ 0 };

	Utils::RandomGenerator *random_hot_cold_generator{ nullptr };

	int random_hot_cold_generator_seed{ 0 };

	Utils::RandomGenerator *random_hot_address_generator{ nullptr };

	int random_hot_address_generator_seed{ 0 };

	LHA_type hot_region_end_lsa;

	LHA_type streaming_next_address;

	Utils::Request_Size_Distribution_Type request_size_distribution;

	unsigned int average_request_size;

	unsigned int variance_request_size;

	Utils::RandomGenerator *random_request_size_generator{ nullptr };

	int random_request_size_generator_seed{ 0 };

	Utils::Request_Generator_Type generator_type;

	Utils::RandomGenerator *random_time_interval_generator{ nullptr };

	int random_time_interval_generator_seed{ 0 };

	sim_time_type Average_inter_arrival_time_nano_sec;

	unsigned int average_number_of_enqueued_requests;

	bool generate_aligned_addresses;

	unsigned int alignment_value;

	int seed;

	

	void nvmeConsumeIoRequest(CompletionQueueEntry*) override;

	void sataConsumeIoRequest(HostIORequest*) override;

};

} // namespace Host_Components



#endif // !IOFLOWSYNTHETIC_H
