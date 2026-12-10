#ifndef IOFLOWTRACEBASED_H
#define IOFLOWTRACEBASED_H

#include <string>
#include <iostream>
#include <fstream>
#include "IOFlowBase.h"
#include "ASCII_Trace_Definition.h"
#include "../../storage_subsystem/StreamParameterSet.h"

namespace Host_Components
{
class IOFlowTraceBased : public IOFlowBase
{
public:
	IOFlowTraceBased(const sim_object_id_type &name, uint16_t flow_id, LHA_type start_lsa_on_device, LHA_type end_lsa_on_device, uint16_t io_queue_id,
						uint16_t nvme_submission_queue_size, uint16_t nvme_completion_queue_size, IOFlowPriorityClass::Priority priority_class, double initial_occupancy_ratio,
						std::string trace_file_path, Trace_Time_Unit time_unit, unsigned int total_replay_count, unsigned int percentage_to_be_simulated,
						HostInterface_Types SSD_device_type, Communication_Components::PCIeRootComplex *pcie_root_complex, SATAHBA *sata_hba,
						bool enabled_logging, sim_time_type logging_period, std::string logging_file_path, uint16_t fdpReclaimGroupIdentifier,
		uint16_t fdpPlacementHandle,
		int printPlaceHolder, 
		ConsolePrint* consolePrint,
		Host_Completion_Check_Mode host_completion_check_mode = Host_Completion_Check_Mode::POLLING,
		sim_time_type host_completion_check_delay = 0,
		sim_time_type host_request_submission_delay = 0);
	~IOFlowTraceBased();
	HostIORequest *GenerateNextRequest();
	void StartSimulation();
	void ValidateSimulationConfig();
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent *);
	void GetStatistics(Utils::WorkloadStatistics &stats);
private:
	/* Confirmed write-only -- this flow's own ASCII trace format
	 * carries no per-line timestamp column at all (GenerateNextRequest
	 * reads only type/size/address; Arrival_time comes from
	 * time_offset + Simulator->Time(), not anything parsed from the
	 * trace), so there is nothing for a time unit to scale. */
	unsigned int percentage_to_be_simulated;
	std::string trace_file_path;
	std::ifstream trace_file;
	unsigned int total_replay_no, replay_counter;
	unsigned int total_requests_in_file;
	std::vector<std::string> current_trace_line;
	sim_time_type time_offset;

	void nvmeConsumeIoRequest(CompletionQueueEntry*);
	void sataConsumeIoRequest(HostIORequest*);
};
} // namespace Host_Components

#endif // !IOFLOWTRACEBASED_H
