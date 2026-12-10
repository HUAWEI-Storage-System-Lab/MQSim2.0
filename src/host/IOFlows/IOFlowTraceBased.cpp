#include "IOFlowTraceBased.h"
#include "ASCII_Trace_Definition.h"
#include "../../utils/StringTools.h"
#include "../../utils/DistributionTypes.h"
#include "../../sim/Engine.h"

namespace Host_Components
{
IOFlowTraceBased::IOFlowTraceBased(const sim_object_id_type &name, uint16_t flow_id, LHA_type start_lsa_on_device, LHA_type end_lsa_on_device, uint16_t io_queue_id,
										 uint16_t nvme_submission_queue_size, uint16_t nvme_completion_queue_size, IOFlowPriorityClass::Priority priority_class, double initial_occupancy_ratio,
										 std::string trace_file_path, Trace_Time_Unit, unsigned int total_replay_count, unsigned int percentage_to_be_simulated,
										 HostInterface_Types SSD_device_type, Communication_Components::PCIeRootComplex *pcie_root_complex, SATAHBA *sata_hba,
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
		end_lsa_on_device,
		io_queue_id,
		nvme_submission_queue_size,
		nvme_completion_queue_size,
		priority_class,
		0,
		initial_occupancy_ratio,
		0,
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
	percentage_to_be_simulated(percentage_to_be_simulated), trace_file_path(trace_file_path), total_replay_no(total_replay_count), total_requests_in_file(0), time_offset(0)
{
	if (percentage_to_be_simulated > 100)
	{
		percentage_to_be_simulated = 100;
		PRINT_MESSAGE("Bad value for percentage of trace file! It is set to 100 % ");
	}
}

IOFlowTraceBased::~IOFlowTraceBased()
{
	if (trace_file.is_open()) {
		trace_file.close();
	}
}

HostIORequest *IOFlowTraceBased::GenerateNextRequest()
{
	if (current_trace_line.size() == 0 || STAT_generated_request_count >= total_requests_to_be_generated)
	{
		return nullptr;
	}

	HostIORequest *request = new HostIORequest;
	/* Every sibling IOFlow (Synthetic, MultiProducerSynthetic,
	 * KvGen, Moe, KVSession) sets Placement_Identifier right after
	 * construction, from this same flow's own configured
	 * fdpReclaimGroupIdentifier_/fdpPlacementHandle_ (IOFlowBase members,
	 * parsed from this flow's own <FDPReclaimGroupIdentifier>/
	 * <FDPPlacementHandle> config exactly like every other flow type).
	 * This flow never did, for any of the three request types it builds
	 * below -- `new HostIORequest` (no parens) default-initializes
	 * Placement_Identifier's two uint16_t members to an INDETERMINATE
	 * value (HostIORequest.h's PlacementIdentifierType has no default
	 * member initializer and HostIORequest has no constructor), so every
	 * request this flow ever generated carried whatever bits happened to
	 * occupy that heap allocation. On an FDP-enabled device this reaches
	 * FlashBlockManagerFDP::validateFDPInfo's host-facing bounds check for
	 * every WRITE (the only request type whose placement identifier is
	 * actually read downstream -- see IOFlowBase::NVMeGetSQEntry's WRITE
	 * branch) -- confirmed to fail exactly as this bug's own report
	 * describes ("The specified RUH or RGI..."/"The RUH value is out of
	 * the allocated handle range!") once that memory is poisoned instead
	 * of happening to read back as zero (reproduced directly with macOS's
	 * MallocPreScribble/MallocScribble). Set
	 * unconditionally, for all three request types alike (matching every
	 * sibling flow's own unconditional pattern, and avoiding a type-
	 * specific special case the architecture does not otherwise have) --
	 * TRIM's own copy of this field is not currently read by anything
	 * downstream, but leaving it deterministic costs nothing and removes
	 * one more indeterminate value from this flow's request objects. */
	request->Placement_Identifier.Reclaim_Group_Identifier = fdpReclaimGroupIdentifier_;
	request->Placement_Identifier.placementHandle = fdpPlacementHandle_;
	if (current_trace_line[ASCIITraceTypeColumn].compare(ASCIITraceWriteCode) == 0)
	{
		request->Type = Host_IO_Request_Type::WRITE;
		STAT_generated_write_request_count++;
	}
	else if (current_trace_line[ASCIITraceTypeColumn].compare(ASCIITraceTrimCode) == 0)
	{
		/* Deallocate. Counted in neither the read nor the write counter: it transfers no data,
		 * so putting it in either would corrupt that direction's byte and latency statistics.
		 * It is still counted in STAT_generated_request_count below, so generated == serviced
		 * continues to hold. */
		request->Type = Host_IO_Request_Type::TRIM;
	}
	else
	{
		request->Type = Host_IO_Request_Type::READ;
		STAT_generated_read_request_count++;
	}

	char *pEnd;
	request->LBA_count = std::strtoul(current_trace_line[ASCIITraceSizeColumn].c_str(), &pEnd, 0);

	request->Start_LBA = std::strtoull(current_trace_line[ASCIITraceAddressColumn].c_str(), &pEnd, 0);
	if (request->Start_LBA <= (end_lsa_on_device - start_lsa_on_device))
	{
		request->Start_LBA += start_lsa_on_device;
	}
	else if (request->Type == Host_IO_Request_Type::TRIM)
	{
		/* NEVER fold a deallocate. Folding an out-of-range READ or WRITE is this flow's
		 * long-standing behaviour and is harmless enough in a simulator - it reads or writes
		 * some other address. Folding a DEALLOCATE would destroy data at an address the host
		 * never named, which is a silent wrong mutation. The address is left out of range and
		 * the device refuses the command. */
		request->Start_LBA += start_lsa_on_device;
	}
	else
	{
		request->Start_LBA = start_lsa_on_device + request->Start_LBA % (end_lsa_on_device - start_lsa_on_device);
	}

	request->Arrival_time = time_offset + Simulator->Time();
	STAT_generated_request_count++;

	return request;
}

void IOFlowTraceBased::nvmeConsumeIoRequest(CompletionQueueEntry *io_request)
{
	IOFlowBase::nvmeConsumeIoRequest(io_request);
	IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail();
}

void IOFlowTraceBased::sataConsumeIoRequest(HostIORequest *io_request)
{
	IOFlowBase::sataConsumeIoRequest(io_request);
}

void IOFlowTraceBased::StartSimulation()
{
	IOFlowBase::StartSimulation();
	std::string trace_line;
	char *pEnd;

	trace_file.open(trace_file_path, std::ios::in);
	if (!trace_file.is_open())
	{
		PRINT_ERROR("Error while opening input trace file: " << trace_file_path)
	}
	PRINT_MESSAGE("Investigating input trace file: " << trace_file_path);

	sim_time_type last_request_arrival_time = 0;
	while (std::getline(trace_file, trace_line))
	{
		Utils::HelperFunctions::RemoveCr(trace_line);
		current_trace_line.clear();
		Utils::HelperFunctions::Tokenize(trace_line, ASCIILineDelimiter, current_trace_line);
		if (current_trace_line.size() != ASCIIItemsPerLine)
		{
			break;
		}
		total_requests_in_file++;
		sim_time_type prev_time = last_request_arrival_time;
		last_request_arrival_time = std::strtoll(current_trace_line[ASCIITraceTimeColumn].c_str(), &pEnd, 10);
		if (last_request_arrival_time < prev_time)
		{
			PRINT_ERROR("Unexpected request arrival time: " << last_request_arrival_time << "\nMQSim expects request arrival times to be monotonically increasing in the input trace!")
		}
	}

	trace_file.close();
	PRINT_MESSAGE("Trace file: " << trace_file_path << " seems healthy");

	if (total_replay_no == 1)
	{
		total_requests_to_be_generated = (int)(((double)percentage_to_be_simulated / 100) * total_requests_in_file);
	}
	else
	{
		total_requests_to_be_generated = total_requests_in_file * total_replay_no;
	}

	trace_file.open(trace_file_path);
	current_trace_line.clear();
	std::getline(trace_file, trace_line);
	Utils::HelperFunctions::RemoveCr(trace_line);
	Utils::HelperFunctions::Tokenize(trace_line, ASCIILineDelimiter, current_trace_line);
	Simulator->RegisterSimEvent(std::strtoll(current_trace_line[ASCIITraceTimeColumn].c_str(), &pEnd, 10), this);
}

void IOFlowTraceBased::ValidateSimulationConfig()
{
}

void IOFlowTraceBased::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
{
	IOFlowEventTypes eventType = static_cast<IOFlowEventTypes>(event->Type);
	
	switch (eventType) {
	case IOFlowEventTypes::GENERATE_REQUEST:
	{
		HostIORequest* request = GenerateNextRequest();
		if (request != nullptr)
		{
			submitIoRequest(request);
		}

		if (STAT_generated_request_count < total_requests_to_be_generated)
		{
			std::string trace_line;
			if (std::getline(trace_file, trace_line))
			{
				Utils::HelperFunctions::RemoveCr(trace_line);
				current_trace_line.clear();
				Utils::HelperFunctions::Tokenize(trace_line, ASCIILineDelimiter, current_trace_line);
			}
			else
			{
				trace_file.close();
				trace_file.open(trace_file_path);
				replay_counter++;
				time_offset = Simulator->Time();
				std::getline(trace_file, trace_line);
				Utils::HelperFunctions::RemoveCr(trace_line);
				current_trace_line.clear();
				Utils::HelperFunctions::Tokenize(trace_line, ASCIILineDelimiter, current_trace_line);
				PRINT_MESSAGE("* Replay round " << replay_counter << "of " << total_replay_no << " started  for" << ID())
			}
			char* pEnd;
			Simulator->RegisterSimEvent(time_offset + std::strtoll(current_trace_line[ASCIITraceTimeColumn].c_str(), &pEnd, 10), this);
		}
		break;
	}
	case IOFlowEventTypes::DELAYED_REQUEST_READY:
		HandleDelayedSubmit(event);
		break;
	case IOFlowEventTypes::DELAYED_COMPLETION_READY:
		HandleDelayedCompletion(event);
		break;
	}
}

void IOFlowTraceBased::GetStatistics(Utils::WorkloadStatistics &stats)
{
	stats.Type = Utils::Workload_Type::TRACE_BASED;
	stats.Stream_id = io_queue_id - 1; //In MQSim, there is a simple relation between stream id and the io_queue_id of NVMe
	stats.Min_LHA = start_lsa_on_device;
	stats.Max_LHA = end_lsa_on_device;
	for (int i = 0; i < MAX_ARRIVAL_TIME_HISTOGRAM + 1; i++)
	{
		stats.Write_arrival_time.push_back(0);
		stats.Read_arrival_time.push_back(0);
	}
	for (int i = 0; i < MAX_REQSIZE_HISTOGRAM_ITEMS + 1; i++)
	{
		stats.Write_size_histogram.push_back(0);
		stats.Read_size_histogram.push_back(0);
	}
	stats.Total_generated_requests = 0;
	stats.Total_accessed_lbas = 0;

	std::ifstream trace_file_temp;
	trace_file_temp.open(trace_file_path, std::ios::in);
	if (!trace_file_temp.is_open())
	{
		PRINT_ERROR("Error while opening the input trace file!")
	}

	std::string trace_line;
	char *pEnd;
	sim_time_type last_request_arrival_time = 0;
	sim_time_type sum_inter_arrival = 0;
	uint64_t sum_request_size = 0;
	std::vector<std::string> line_splitted;
	while (std::getline(trace_file_temp, trace_line))
	{
		Utils::HelperFunctions::RemoveCr(trace_line);
		line_splitted.clear();
		Utils::HelperFunctions::Tokenize(trace_line, ASCIILineDelimiter, line_splitted);
		if (line_splitted.size() != ASCIIItemsPerLine)
		{
			break;
		}
		sim_time_type prev_time = last_request_arrival_time;
		last_request_arrival_time = std::strtoull(line_splitted[ASCIITraceTimeColumn].c_str(), &pEnd, 10);
		if (last_request_arrival_time < prev_time)
		{
			PRINT_ERROR("Unexpected request arrival time: " << last_request_arrival_time << "\nMQSim expects request arrival times to be monotonic increasing in the input trace!")
		}
		sim_time_type diff = (last_request_arrival_time - prev_time) / 1000; //The arrival rate histogram is stored in the microsecond unit
		sum_inter_arrival += last_request_arrival_time - prev_time;

		unsigned int LBA_count = std::strtoul(line_splitted[ASCIITraceSizeColumn].c_str(), &pEnd, 0);
		sum_request_size += LBA_count;
		LHA_type start_LBA = std::strtoull(line_splitted[ASCIITraceAddressColumn].c_str(), &pEnd, 0);
		if (start_LBA <= (end_lsa_on_device - start_lsa_on_device))
		{
			start_LBA += start_lsa_on_device;
		}
		else
		{
			start_LBA = start_lsa_on_device + start_LBA % (end_lsa_on_device - start_lsa_on_device);
		}
		LHA_type end_LBA = start_LBA + LBA_count - 1;
		if (end_LBA > end_lsa_on_device)
		{
			end_LBA = start_lsa_on_device + (end_LBA - end_lsa_on_device) - 1;
		}

		//Request size statistics
		if (line_splitted[ASCIITraceTypeColumn].compare(ASCIITraceWriteCode) == 0)
		{
			if (diff < MAX_ARRIVAL_TIME_HISTOGRAM)
			{
				stats.Write_arrival_time[diff]++;
			}
			else
			{
				stats.Write_arrival_time[MAX_ARRIVAL_TIME_HISTOGRAM]++;
			}

			if (LBA_count < MAX_REQSIZE_HISTOGRAM_ITEMS)
			{
				stats.Write_size_histogram[LBA_count]++;
			}
			else
			{
				stats.Write_size_histogram[MAX_REQSIZE_HISTOGRAM_ITEMS]++;
			}
		}
		else
		{
			if (diff < MAX_ARRIVAL_TIME_HISTOGRAM)
			{
				stats.Read_arrival_time[diff]++;
			}
			else
			{
				stats.Read_arrival_time[MAX_ARRIVAL_TIME_HISTOGRAM]++;
			}

			if (LBA_count < MAX_REQSIZE_HISTOGRAM_ITEMS)
			{
				stats.Read_size_histogram[LBA_count]++;
			}
			else
			{
				stats.Read_size_histogram[(unsigned int)MAX_REQSIZE_HISTOGRAM_ITEMS]++;
			}
		}
		stats.Total_generated_requests++;
	}
	trace_file_temp.close();
	stats.Average_request_size_sector = (unsigned int)(sum_request_size / stats.Total_generated_requests);
	stats.Average_inter_arrival_time_nano_sec = sum_inter_arrival / stats.Total_generated_requests;

	stats.Initial_occupancy_ratio = initial_occupancy_ratio;
	stats.Replay_no = total_replay_no;
}
} // namespace Host_Components