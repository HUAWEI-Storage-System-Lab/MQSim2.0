#include "IOFlowBase.h"
#include <cstddef>
#include <unordered_set>
#include "../SATAHBA.h"
#include "../../ssd/Host_Interface_Defs.h"
#include "../../sim/Engine.h"
#include "../../storage_subsystem/StreamParameterSet.h"
#include "../../communication/PCIeMessage.h"

namespace Host_Components
{
	//unsigned int InputStreamBase::lastId_ = 0;
IOFlowBase::IOFlowBase(
	const sim_object_id_type &name,
	uint16_t flow_id,
	LHA_type start_lsa_on_device,
	LHA_type end_lsa_on_device,
	uint16_t io_queue_id,
	uint16_t nvme_submission_queue_size,
	uint16_t nvme_completion_queue_size,
	IOFlowPriorityClass::Priority priority_class,
	sim_time_type stop_time,
	double initial_occupancy_ratio,
	unsigned int total_requets_to_be_generated,
	HostInterface_Types SSD_device_type,
	Communication_Components::PCIeRootComplex * pcieRootComplex,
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
	: MQSimEngine::SimObject(name),
	  flow_id(flow_id),
	  initial_occupancy_ratio(initial_occupancy_ratio),
	  stop_time(stop_time),
	  total_requests_to_be_generated(total_requets_to_be_generated),
	  SSD_device_type(SSD_device_type),
	  pcieRootComplex_(pcieRootComplex),
	  sata_hba(sata_hba),
	  start_lsa_on_device(start_lsa_on_device),
	  end_lsa_on_device(end_lsa_on_device),
	  priority_class(priority_class),
	  io_queue_id(io_queue_id),
	  STAT_generated_request_count(0),
	  STAT_generated_read_request_count(0),
	  STAT_generated_write_request_count(0),
	  STAT_ignored_request_count(0),
	  STAT_serviced_request_count(0),
	  STAT_serviced_read_request_count(0), 
	  STAT_serviced_write_request_count(0),
	  STAT_sum_device_response_time(0), 
	  STAT_sum_device_response_time_read(0),
	  STAT_sum_device_response_time_write(0),
	  STAT_min_device_response_time(MAXIMUM_TIME),
	  STAT_min_device_response_time_read(MAXIMUM_TIME),
	  STAT_min_device_response_time_write(MAXIMUM_TIME),
	  STAT_max_device_response_time(0),
	  STAT_max_device_response_time_read(0),
	  STAT_max_device_response_time_write(0),
	  STAT_sum_request_delay(0),
	  STAT_sum_request_delay_read(0),
	  STAT_sum_request_delay_write(0),
	  STAT_min_request_delay(MAXIMUM_TIME),
	  STAT_min_request_delay_read(MAXIMUM_TIME),
	  STAT_min_request_delay_write(MAXIMUM_TIME),
	  STAT_max_request_delay(0),
	  STAT_max_request_delay_read(0),
	  STAT_max_request_delay_write(0),
	  STAT_transferred_bytes_total(0),
	  STAT_transferred_bytes_read(0),
	  STAT_transferred_bytes_write(0),
	  progress(0),
	  next_progress_step(0),
	  enabled_logging(enabled_logging),
	  logging_period(logging_period),
	  logging_file_path(logging_file_path),
	  fdpReclaimGroupIdentifier_(fdpReclaimGroupIdentifier),
	  fdpPlacementHandle_(fdpPlacementHandle),
	  printPlaceHolder_(printPlaceHolder),
	  consolePrint_(consolePrint),
	  host_completion_check_mode_(host_completion_check_mode),
	  host_completion_check_delay_(host_completion_check_delay),
	  host_request_submission_delay_(host_request_submission_delay)
{
	HostIORequest *t = nullptr;

	switch (SSD_device_type)
	{
	case HostInterface_Types::NVME:
		for (uint16_t cmdid = 0; cmdid < (uint16_t)(0xffffffff); cmdid++)
		{
			available_command_ids.insert(cmdid);
		}
		for (uint16_t cmdid = 0; cmdid < nvme_submission_queue_size; cmdid++)
		{
			request_queue_in_memory.push_back(t);
		}
		nvme_queue_pair.Submission_queue_size = nvme_submission_queue_size;
		nvme_queue_pair.Submission_queue_head = 0;
		nvme_queue_pair.Submission_queue_tail = 0;
		nvme_queue_pair.Completion_queue_size = nvme_completion_queue_size;
		nvme_queue_pair.Completion_queue_head = 0;
		nvme_queue_pair.Completion_queue_tail = 0;

		/* Queue addresses are computed, not tabulated.  Identical to the nine
		 * cases this replaces for every queue they covered, and defined for the
		 * rest of the operable range instead of leaving the queue pair silently
		 * unset -- the old `default: break;` did exactly that, so a ninth flow
		 * got a queue with address zero and no diagnostic. */
		if (io_queue_id == NVME_ADMIN_QUEUE_ID) {
			throw std::logic_error("I/O queue id 0 is reserved for NVMe admin queues and should not be used for I/O flows");
		}
		if (io_queue_id > NVME_MAX_IO_QUEUE_ID) {
			throw std::logic_error("I/O queue id " + std::to_string(io_queue_id)
				+ " exceeds the largest queue this build can operate ("
				+ std::to_string(NVME_MAX_IO_QUEUE_ID) + "); see NVME_MAX_IO_QUEUE_ID.");
		}
		nvme_queue_pair.Submission_queue_memory_base_address = NVMeSubmissionQueueMemoryBase(io_queue_id);
		nvme_queue_pair.Submission_tail_register_address_on_device = NVMeSubmissionTailRegister(io_queue_id);
		nvme_queue_pair.Completion_queue_memory_base_address = NVMeCompletionQueueMemoryBase(io_queue_id);
		nvme_queue_pair.Completion_head_register_address_on_device = NVMeCompletionHeadRegister(io_queue_id);
		break;
	default:
		break;
	}
	}
	
	IOFlowBase::~IOFlowBase()
	{
		log_file.close();
		per_request_log.close();
		for(auto &req : waiting_requests) {
			if (req) {
				delete req;
			}
		}

		switch (SSD_device_type) {
			case HostInterface_Types::NVME:
				for (auto &req : nvme_software_request_queue) {
					if (req.second) {
						delete req.second;
					}
				}
				break;
			case HostInterface_Types::SATA:
				break;
			default:
				PRINT_ERROR("Unsupported host interface type in IOFlowBase!")
		}

	}

	void IOFlowBase::StartSimulation()
	{
		next_logging_milestone = logging_period;
		if (enabled_logging) {
			log_file.open(logging_file_path, std::ofstream::out);
		}
		if (per_request_logging_enabled_) {
			/* NOT ID(): a trace flow's ID carries the trace file's full path, so the name
			 * derived from it contains separators and the open silently fails. The flow index
			 * is stable and safe. Relative to the working directory unless a logging path was
			 * configured, so nothing is written outside it. */
			const std::string base = logging_file_path.empty() ? std::string("mqsim") : logging_file_path;
			per_request_log.open(base + ".flow" + std::to_string(flow_id) + ".requests.csv",
				std::ofstream::out);
			per_request_log << "arrival_ns,enqueue_ns,completion_ns,device_response_ns,"
				<< "end_to_end_ns,lba,sectors,type" << std::endl;
		}
		log_file << "SimulationTime(us)\t" << "ReponseTime(us)\t" << "EndToEndDelay(us)"<< std::endl;
		STAT_sum_device_response_time_short_term = 0;
		/* Zeroed here with its two siblings. It was the only one of the three left out,
		 * and the first period then accumulated onto an indeterminate value: the member is
		 * not in the constructor's initialiser list either, and the reset at the first
		 * logging milestone comes too late to help the period before it. */
		STAT_sum_request_delay_short_term = 0;
		STAT_serviced_request_count_short_term = 0;
	}

	void IOFlowBase::ConsumePcieMessage(Communication_Components::PCIeMessage* message)
	{
		// SATA messages are routed through SATAHBA, not IOFlowBase
		if (SSD_device_type != HostInterface_Types::NVME) {
			return;
		}

		/* The completion entry is VISIBLE now -- it has crossed the link and been
		 * written to host memory.  Host software has not yet looked at it, and
		 * Host_Completion_Check_Delay is how long that takes: detecting the entry,
		 * reading it and running the completion path.  So the entry waits here,
		 * and nothing downstream moves until it is picked up: the command
		 * identifier, the submission-queue credit and the next request all follow
		 * from consumption, not from arrival.
		 *
		 * This is a deterministic stand-in for detection latency, NOT a periodic
		 * poller: there is no polling interval, and an entry never waits for the
		 * next tick of anything.
		 *
		 * With no delay configured the entry is consumed in place, on the original
		 * call path with no event at all, so the event order at a given timestamp
		 * is exactly what it was before this existed.
		 *
		 * The entry outlives this call either way.  PCIeMessage has no destructor,
		 * so deleting the message that carried it does not free it; it is freed by
		 * nvmeConsumeIoRequest, whenever that runs. */
		CompletionQueueEntry* cqe = (CompletionQueueEntry*)message->Payload;
		if (host_completion_check_delay_ == 0) {
			deliverNvmeCompletion(cqe);
			return;
		}
		Simulator->RegisterSimEvent(Simulator->Time() + host_completion_check_delay_, this, cqe,
			static_cast<int>(IOFlowEventTypes::DELAYED_COMPLETION_READY));
	}

	void* IOFlowBase::ReadMessagePayload(uint64_t address)
	{
		if (address >= DATA_MEMORY_REGION) {
			auto buffer = pending_write_data_buffers_.find(address);
			if (buffer == pending_write_data_buffers_.end()) {
				throw std::invalid_argument(this->ID()
					+ ": Write-data DMA has no buffer for host address "
					+ std::to_string(address) + ".");
			}
			return buffer->second.data();
		}
		return NVMeReadSqe(address);
	}

	void IOFlowBase::writePerRequestLogRow(const HostIORequest* request,
		sim_time_type device_response_time, sim_time_type request_delay)
	{
		/* Both completion paths call this. The period-averaged log_file above is emitted on
		 * the SATA path AND the NVMe path, so a per-request log that covered only one of them
		 * would disagree with it for no visible reason. */
		const char* type = "WRITE";
		if (request->Type == Host_IO_Request_Type::READ) {
			type = "READ";
		} else if (request->Type == Host_IO_Request_Type::TRIM) {
			/* Named, not folded into WRITE: a deallocate moves no data, and calling it a write
			 * here would contradict Read_Request_Count and Write_Request_Count, which count it
			 * as neither. */
			type = "TRIM";
		}
		per_request_log << request->Arrival_time << "," << request->Enqueue_time << ","
			<< Simulator->Time() << "," << device_response_time << ","
			<< request_delay << "," << request->Start_LBA << ","
			<< request->LBA_count << "," << type << "\n";
	}

	uint64_t IOFlowBase::RegisterSataWriteDataBuffer(HostIORequest* request)
	{
		const uint64_t write_data_address = NVMeWriteDataAddress(flow_id, request->IO_queue_info);
		const size_t write_bytes = request->LBA_count * SECTOR_SIZE_IN_BYTE;
		auto inserted = pending_write_data_buffers_.emplace(
			write_data_address, std::vector<char>(write_bytes));
		if (!inserted.second) {
			throw std::logic_error(this->ID()
				+ ": Duplicate write-data buffer for command identifier "
				+ std::to_string(request->IO_queue_info) + ".");
		}
		return write_data_address;
	}

	void IOFlowBase::sataConsumeIoRequest(HostIORequest* request)
	{
		/* Simulator->Time() is already the moment host software consumed this
		 * request, Host_Completion_Check_Delay included, because it waited that
		 * long in ConsumeSataCompletion (or, for a split request's children,
		 * waited once per child before deliverSataCompletion's aggregation ever
		 * ran). Adding the delay again here would count it twice -- the same
		 * fix nvmeConsumeIoRequest's identical computation already carries,
		 * and for the same reason: this request_delay += host_completion_check_delay_
		 * line used to be the only thing standing in for a real wait, before
		 * ConsumeSataCompletion exists to actually produce one. */
		sim_time_type device_response_time = Simulator->Time() - request->Enqueue_time;
		sim_time_type request_delay = Simulator->Time() - request->Arrival_time;

		/* A5.6 P6-5.  SATA twin of nvmeConsumeIoRequest's hook -- see its comment. */
		noteWorkloadEventEnd(Simulator->Time());
		STAT_serviced_request_count++;
		STAT_serviced_request_count_short_term++;
		STAT_sum_device_response_time += device_response_time;
		STAT_sum_device_response_time_short_term += device_response_time;
		STAT_sum_request_delay += request_delay;
		STAT_sum_request_delay_short_term += request_delay;
		if (device_response_time > STAT_max_device_response_time) {
			STAT_max_device_response_time = device_response_time;
		}
		if (device_response_time < STAT_min_device_response_time) {
			STAT_min_device_response_time = device_response_time;
		}
		if (request_delay > STAT_max_request_delay) {
			STAT_max_request_delay = request_delay;
		}
		if (request_delay < STAT_min_request_delay) {
			STAT_min_request_delay = request_delay;
		}
		/* A deallocate names a range but moves no data, so it contributes nothing to the
		 * transferred-byte total, and therefore nothing to Bandwidth. Counting its range here
		 * inflated Bytes_Transferred by the trimmed sector count -- measured 94,208 B against the
		 * 36,864 B actually moved on a 14-request trace. */
		if (request->Type != Host_IO_Request_Type::TRIM) {
			STAT_transferred_bytes_total += request->LBA_count * SECTOR_SIZE_IN_BYTE;
		}

		if (request->Type == Host_IO_Request_Type::READ) {
			STAT_serviced_read_request_count++;
			STAT_sum_device_response_time_read += device_response_time;
			STAT_sum_request_delay_read += request_delay;
			if (device_response_time > STAT_max_device_response_time_read) {
				STAT_max_device_response_time_read = device_response_time;
			}
			if (device_response_time < STAT_min_device_response_time_read) {
				STAT_min_device_response_time_read = device_response_time;
			}
			if (request_delay > STAT_max_request_delay_read) {
				STAT_max_request_delay_read = request_delay;
			}
			if (request_delay < STAT_min_request_delay_read) {
				STAT_min_request_delay_read = request_delay;
			}
			STAT_transferred_bytes_read += request->LBA_count * SECTOR_SIZE_IN_BYTE;
		} else if (request->Type == Host_IO_Request_Type::WRITE) {
			/* A TRIM is deliberately in NEITHER branch: it transfers no data, so counting it as
			 * a write would corrupt Bytes_Transferred and the write-latency statistics. It IS
			 * counted in STAT_serviced_request_count above, so generated == serviced still
			 * holds. See trim_integration.md for the accounting contract. */
			STAT_serviced_write_request_count++;
			STAT_sum_device_response_time_write += device_response_time;
			STAT_sum_request_delay_write += request_delay;
			if (device_response_time > STAT_max_device_response_time_write) {
				STAT_max_device_response_time_write = device_response_time;
			}
			if (device_response_time < STAT_min_device_response_time_write) {
				STAT_min_device_response_time_write = device_response_time;
			}
			if (request_delay > STAT_max_request_delay_write) {
				STAT_max_request_delay_write = request_delay;
			}
			if (request_delay < STAT_min_request_delay_write) {
				STAT_min_request_delay_write = request_delay;
			}
			STAT_transferred_bytes_write += request->LBA_count * SECTOR_SIZE_IN_BYTE;
		}

		/* The write-data buffer, if any, is already gone: ConsumeSataCompletion
		 * released it, undelayed, before this (possibly delayed) call ever ran --
		 * see its comment for why that has to happen earlier than here. */

		/* One row per completed host request, when Enable_PerRequest_Logging is set. Written
		 * BEFORE the delete below, because every field comes off `request`. Times are
		 * nanoseconds, the simulator's own unit. */
		if (per_request_logging_enabled_) {
			writePerRequestLogRow(request, device_response_time, request_delay);
		}
		delete request;

		//Announce simulation progress
		if (stop_time > 0) {
			progress = int(Simulator->Time() / (double)stop_time * 100);
		} else {
			/* Only when the total is known. IOFlowKvGen passes stop_time 0 AND total 0 -- it
			 * ends when its generator is exhausted, which neither number expresses -- so this
			 * divided by zero and converted a non-finite double to int, which is undefined.
			 * With no total there is no percentage to compute; the bar keeps its initial 0.
			 * What such a flow SHOULD display is a separate question and is not decided here. */
			if (total_requests_to_be_generated > 0) {
				progress = int(STAT_serviced_request_count / (double)total_requests_to_be_generated * 100);
			}
		}
		if (progress >= next_progress_step) {
			std::string progress_bar;
			int barWidth = 100;
			progress_bar += "[";
			int pos = progress;
			for (int i = 0; i < barWidth; i += 5) {
				if (i < pos) {
					progress_bar += "=";
				} else if (i == pos) {
					progress_bar += ">";
				} else {
					progress_bar += " ";
				}
			}
			progress_bar += "] ";
			consolePrint_->Update(printPlaceHolder_, progress_bar + " " + std::to_string(progress) + "% progress in " + ID());
			next_progress_step += 5;
		}

		if (Simulator->Time() > next_logging_milestone) {
			log_file << Simulator->Time() / SIM_TIME_TO_MICROSECONDS_COEFF << "\t" << getDeviceResponseTimeShortTerm() << "\t" << getEndToEndRequestDelayShortTerm() << std::endl;
			STAT_sum_device_response_time_short_term = 0;
			STAT_sum_request_delay_short_term = 0;
			STAT_serviced_request_count_short_term = 0;
			next_logging_milestone = Simulator->Time() + logging_period;
		}
	}

	HostIORequest* IOFlowBase::findOutstandingRequest(host_command_identifier_type command_identifier) const
	{
		auto found = nvme_software_request_queue.find(command_identifier);
		return found == nvme_software_request_queue.end() ? nullptr : found->second;
	}

	HostIORequest* IOFlowBase::requireOutstandingRequest(host_command_identifier_type command_identifier)
	{
		auto found = nvme_software_request_queue.find(command_identifier);
		if (found == nvme_software_request_queue.end() || found->second == nullptr) {
			PRINT_ERROR("Completion for command identifier " << command_identifier
				<< " names no outstanding request in flow " << ID()
				<< " (flow id " << flow_id << ", I/O queue " << io_queue_id << "). "
				<< nvme_software_request_queue.size() << " request(s) outstanding"
				<< (found == nvme_software_request_queue.end()
					? ", and this identifier is not among them."
					: ", and this identifier holds a null entry.")
				<< " A completion that names no live request means the device completed a "
				<< "command the host never submitted, completed one twice, or corrupted the "
				<< "identifier. Continuing would complete the wrong request or dereference "
				<< "nothing.")
		}
		return found->second;
	}

	void IOFlowBase::nvmeConsumeIoRequest(CompletionQueueEntry* cqe)
	{
		//Find the request and update statistics
		HostIORequest* request = requireOutstandingRequest(cqe->Command_Identifier);
		nvme_software_request_queue.erase(cqe->Command_Identifier);
		available_command_ids.insert(cqe->Command_Identifier);
		/* Simulator->Time() is already the moment host software consumed this
		 * entry, Host_Completion_Check_Delay included, because the entry waited
		 * that long in ConsumePcieMessage.  Adding the delay again here would
		 * count it twice.  Before T6 the wait did not happen and this addition
		 * was the only thing standing in for it, so the end-to-end number is
		 * unchanged -- it is simply backed by simulated time now instead of being
		 * asserted after the fact, and the device response time and everything
		 * downstream of consumption move with it. */
		sim_time_type device_response_time = Simulator->Time() - request->Enqueue_time;
		sim_time_type request_delay = Simulator->Time() - request->Arrival_time;
		/* A5.6 P6-5.  Every logical completion -- split or not -- reaches here
		 * exactly once (see this function's callers), so this is the uniform
		 * "last workload event" hook, mirrored in sataConsumeIoRequest below. */
		noteWorkloadEventEnd(Simulator->Time());
		STAT_serviced_request_count++;
		STAT_serviced_request_count_short_term++;

		STAT_sum_device_response_time += device_response_time;
		STAT_sum_device_response_time_short_term += device_response_time;
		STAT_sum_request_delay += request_delay;
		STAT_sum_request_delay_short_term += request_delay;
		if (device_response_time > STAT_max_device_response_time) {
			STAT_max_device_response_time = device_response_time;
		}
		if (device_response_time < STAT_min_device_response_time) {
			STAT_min_device_response_time = device_response_time;
		}
		if (request_delay > STAT_max_request_delay) {
			STAT_max_request_delay = request_delay;
		}
		if (request_delay < STAT_min_request_delay) {
			STAT_min_request_delay = request_delay;
		}
		/* A deallocate names a range but moves no data, so it contributes nothing to the
		 * transferred-byte total, and therefore nothing to Bandwidth. Counting its range here
		 * inflated Bytes_Transferred by the trimmed sector count -- measured 94,208 B against the
		 * 36,864 B actually moved on a 14-request trace. */
		if (request->Type != Host_IO_Request_Type::TRIM) {
			STAT_transferred_bytes_total += request->LBA_count * SECTOR_SIZE_IN_BYTE;
		}
		
		if (request->Type == Host_IO_Request_Type::READ) {
			STAT_serviced_read_request_count++;
			STAT_sum_device_response_time_read += device_response_time;
			STAT_sum_request_delay_read += request_delay;
			if (device_response_time > STAT_max_device_response_time_read) {
				STAT_max_device_response_time_read = device_response_time;
			}
			if (device_response_time < STAT_min_device_response_time_read) {
				STAT_min_device_response_time_read = device_response_time;
			}
			if (request_delay > STAT_max_request_delay_read) {
				STAT_max_request_delay_read = request_delay;
			}
			if (request_delay < STAT_min_request_delay_read) {
				STAT_min_request_delay_read = request_delay;
			}
			STAT_transferred_bytes_read += request->LBA_count * SECTOR_SIZE_IN_BYTE;
		} else if (request->Type == Host_IO_Request_Type::WRITE) {
			/* A TRIM is deliberately in NEITHER branch: it transfers no data, so counting it as
			 * a write would corrupt Bytes_Transferred and the write-latency statistics. It IS
			 * counted in STAT_serviced_request_count above, so generated == serviced still
			 * holds. See trim_integration.md for the accounting contract. */
			STAT_serviced_write_request_count++;
			STAT_sum_device_response_time_write += device_response_time;
			STAT_sum_request_delay_write += request_delay;
			if (device_response_time > STAT_max_device_response_time_write) {
				STAT_max_device_response_time_write = device_response_time;
			}
			if (device_response_time < STAT_min_device_response_time_write) {
				STAT_min_device_response_time_write = device_response_time;
			}
			if (request_delay > STAT_max_request_delay_write) {
				STAT_max_request_delay_write = request_delay;
			}
			if (request_delay < STAT_min_request_delay_write) {
				STAT_min_request_delay_write = request_delay;
			}
			STAT_transferred_bytes_write += request->LBA_count * SECTOR_SIZE_IN_BYTE;
		}

		if (request->Type == Host_IO_Request_Type::WRITE) {
			pending_write_data_buffers_.erase(
				NVMeWriteDataAddress(flow_id, cqe->Command_Identifier));
		}
		/* One row per completed host request, when Enable_PerRequest_Logging is set. Written
		 * BEFORE the delete below, because every field comes off `request`. Times are
		 * nanoseconds, the simulator's own unit. */
		if (per_request_logging_enabled_) {
			writePerRequestLogRow(request, device_response_time, request_delay);
		}
		delete request;

		nvme_queue_pair.Submission_queue_head = cqe->SQ_Head;
		
		//MQSim always assumes that the request is processed correctly, so no need to check cqe->SF_P

		//If the submission queue is not full anymore, then enqueue waiting requests
		while(waiting_requests.size() > 0) {
			if (!NVME_SQ_FULL(nvme_queue_pair, nvme_software_request_queue) && available_command_ids.size() > 0) {
				HostIORequest* new_req = waiting_requests.front();
				waiting_requests.pop_front();
				if (nvme_software_request_queue[*available_command_ids.begin()] != nullptr) {
					PRINT_ERROR("Unexpteced situation in IOFlowBase! Overwriting a waiting I/O request in the queue!")
				} else {
					new_req->IO_queue_info = *available_command_ids.begin();
					nvme_software_request_queue[*available_command_ids.begin()] = new_req;
					available_command_ids.erase(available_command_ids.begin());
					request_queue_in_memory[nvme_queue_pair.Submission_queue_tail] = new_req;
					NVME_UPDATE_SQ_TAIL(nvme_queue_pair);
				}
				new_req->Enqueue_time = Simulator->Time();
				pcieRootComplex_->WriteToDevice(nvme_queue_pair.Submission_tail_register_address_on_device, nvme_queue_pair.Submission_queue_tail);//Based on NVMe protocol definition, the updated tail pointer should be informed to the device
			} else {
				break;
			}
		}

		delete cqe;

		//Announce simulation progress
		if (stop_time > 0) {
			progress = int(Simulator->Time() / (double)stop_time * 100);
		} else {
			/* Only when the total is known. IOFlowKvGen passes stop_time 0 AND total 0 -- it
			 * ends when its generator is exhausted, which neither number expresses -- so this
			 * divided by zero and converted a non-finite double to int, which is undefined.
			 * With no total there is no percentage to compute; the bar keeps its initial 0.
			 * What such a flow SHOULD display is a separate question and is not decided here. */
			if (total_requests_to_be_generated > 0) {
				progress = int(STAT_serviced_request_count / (double)total_requests_to_be_generated * 100);
			}
		}

		if (progress >= next_progress_step) {
			std::string progress_bar;
			int barWidth = 100;
			progress_bar += "[";
			int pos = progress;
			for (int i = 0; i < barWidth; i += 5) {
				if (i < pos) {
					progress_bar += "=";
				} else if (i == pos) {
					progress_bar += ">";
				} else {
					progress_bar += " ";
				}
			}
			progress_bar += "] ";
			consolePrint_->Update(printPlaceHolder_, progress_bar + " " + std::to_string(progress) + "% progress in " + ID());
			next_progress_step += 5;
		}

		if (Simulator->Time() > next_logging_milestone) {
			log_file << Simulator->Time() / SIM_TIME_TO_MICROSECONDS_COEFF << "\t" << getDeviceResponseTimeShortTerm() << "\t" << getEndToEndRequestDelayShortTerm() << std::endl;
			STAT_sum_device_response_time_short_term = 0;
			STAT_sum_request_delay_short_term = 0;
			STAT_serviced_request_count_short_term = 0;
			next_logging_milestone = Simulator->Time() + logging_period;
		}
	}
	
	SubmissionQueueEntry* IOFlowBase::NVMeReadSqe(uint64_t address)
	{
		SubmissionQueueEntry* sqe = new SubmissionQueueEntry;
		HostIORequest* request = request_queue_in_memory[(uint16_t)((address - nvme_queue_pair.Submission_queue_memory_base_address) / sizeof(SubmissionQueueEntry))];
		
		if (request == nullptr) {
			throw std::invalid_argument(this->ID() + ": Request to access a submission queue entry that does not exist.");
		}

		sqe->Command_Identifier = request->IO_queue_info;
		if (request->Type == Host_IO_Request_Type::READ) {
			sqe->Opcode = NVME_READ_OPCODE;
			sqe->Command_specific[0] = (uint32_t) request->Start_LBA;
			sqe->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			sqe->Command_specific[2] = ((uint32_t)((uint16_t)request->LBA_count)) & (uint32_t)(0x0000ffff);
			sqe->PRP_entry_1 = (DATA_MEMORY_REGION);//Dummy addresses, just to emulate data read/write access
			sqe->PRP_entry_2 = (DATA_MEMORY_REGION + 0x1000);//Dummy addresses
		} else if (request->Type == Host_IO_Request_Type::TRIM) {
			/* Deallocate. The range is carried exactly as a read's is -- start LBA in command
			 * dwords 10/11, sector count in dword 12 -- because this build models ONE contiguous
			 * range. The spec's DSM carries an NR count plus a PRP-addressed list of 16-byte
			 * range descriptors; that is deliberately NOT modelled, and no data phase occurs in
			 * either direction. */
			sqe->Opcode = NVME_DSM_OPCODE;
			sqe->Command_specific[0] = (uint32_t) request->Start_LBA;
			sqe->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			sqe->Command_specific[2] = ((uint32_t)((uint16_t)request->LBA_count)) & (uint32_t)(0x0000ffff);
			sqe->PRP_entry_1 = (DATA_MEMORY_REGION);
			sqe->PRP_entry_2 = (DATA_MEMORY_REGION + 0x1000);
		} else {
			const uint64_t write_data_address = NVMeWriteDataAddress(flow_id, request->IO_queue_info);
			const size_t write_bytes = request->LBA_count * SECTOR_SIZE_IN_BYTE;
			auto inserted = pending_write_data_buffers_.emplace(
				write_data_address, std::vector<char>(write_bytes));
			if (!inserted.second) {
				throw std::logic_error(this->ID()
					+ ": Duplicate write-data buffer for command identifier "
					+ std::to_string(request->IO_queue_info) + ".");
			}
			sqe->Opcode = NVME_WRITE_OPCODE;
			sqe->Command_specific[0] = (uint32_t)request->Start_LBA;
			sqe->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			sqe->Command_specific[2] = ((uint32_t)((uint16_t)request->LBA_count)) & (uint32_t)(0x0000ffff);
			sqe->Command_specific[4] = request->Placement_Identifier.Reclaim_Group_Identifier; //A hack to communicate FDP data
			sqe->Command_specific[5] = request->Placement_Identifier.placementHandle; //A hack to communicate FDP data
			sqe->PRP_entry_1 = write_data_address;//Dummy address uniquely identifies this write DMA
			sqe->PRP_entry_2 = write_data_address + 0x1000;//Dummy second PRP
		}

		return sqe;
	}

	std::vector<std::pair<LHA_type, unsigned int> > IOFlowBase::SplitExtents(
		LHA_type start_lba, unsigned int sectors, unsigned int max_sectors)
	{
		std::vector<std::pair<LHA_type, unsigned int> > extents;
		if (sectors == 0 || max_sectors == 0) {
			return extents;                 //the caller validates; nothing to cover
		}
		LHA_type cursor = start_lba;
		unsigned int remaining = sectors;
		while (remaining > 0) {
			const unsigned int take = remaining > max_sectors ? max_sectors : remaining;
			extents.push_back(std::make_pair(cursor, take));
			cursor += take;
			remaining -= take;
		}
		return extents;
	}

	void IOFlowBase::submitIoRequest(HostIORequest* request)
	{
		if (request == nullptr) {
			return;
		}
		/* A5.1 / Phase 3 closure item 1.  Checked HERE, before either path is chosen --
		 * not only inside splitAndSubmitIoRequest -- because 0 is <= 65535 and a
		 * zero-sector READ/WRITE would otherwise take the FAST path unexamined and reach
		 * the device as a transfer of nothing.  TRIM is untouched: it is a deallocation
		 * range whose zero-length semantics are TraceBased's to define, not this layer's;
		 * IOFlowKvGen, the one generator that emits deallocates, never sends a zero-length
		 * one. */
		if ((request->Type == Host_IO_Request_Type::READ
			|| request->Type == Host_IO_Request_Type::WRITE)
			&& request->LBA_count == 0) {
			PRINT_ERROR("IOFlowBase " << ID() << ": a "
				<< (request->Type == Host_IO_Request_Type::READ ? "READ" : "WRITE")
				<< " request of zero sectors at LBA " << request->Start_LBA
				<< " transfers nothing and cannot be submitted.")
		}
		STAT_logical_requests_submitted_++;
		/* A5.6 P6-5.  The earliest point this base class can truthfully observe
		 * this flow doing workload work: the logical request's own submission,
		 * before any split/delay accounting. See noteWorkloadEventStart's
		 * declaration (IOFlowBase.h) for what this does and does not capture. */
		noteWorkloadEventStart(Simulator->Time());
		/* THE FAST PATH IS UNTOUCHED.  A request that already fits in one device
		 * command takes exactly the route it took before this existed: no parent/child
		 * state is allocated, no lookup is added, and its timing, ownership, event
		 * order and statistics are unchanged. */
		if (request->LBA_count <= kMaxSectorsPerHostCommand) {
			submitIoRequestWithDelay(request);
			return;
		}
		splitAndSubmitIoRequest(request);
	}

	void IOFlowBase::submitIoRequestWithDelay(HostIORequest* request)
	{
		if (host_request_submission_delay_ > 0) {
			Simulator->RegisterSimEvent(Simulator->Time() + host_request_submission_delay_, this, request, static_cast<int>(IOFlowEventTypes::DELAYED_REQUEST_READY));
			return;
		}
		submitIoRequestImmediate(request);
	}

	void IOFlowBase::splitAndSubmitIoRequest(HostIORequest* parent)
	{
		/* Only READ and WRITE are split.  A TRIM is a single logical deallocation
		 * range, not a data transfer that can be divided into equivalent pieces, so an
		 * oversized one is refused rather than silently truncated or reinterpreted --
		 * which is what the 16-bit encoder would otherwise do to it. */
		if (parent->Type != Host_IO_Request_Type::READ
			&& parent->Type != Host_IO_Request_Type::WRITE) {
			PRINT_ERROR("IOFlowBase " << ID() << ": a " << (parent->Type == Host_IO_Request_Type::TRIM
				? "TRIM" : "non-data") << " request of " << parent->LBA_count
				<< " sectors exceeds the " << kMaxSectorsPerHostCommand
				<< "-sector command limit. Only READ and WRITE are split automatically; this "
				"operation cannot be divided and would be truncated by the transfer-length "
				"encoding.")
		}
		if (parent->LBA_count == 0) {
			PRINT_ERROR("IOFlowBase " << ID() << ": a request of zero sectors at LBA "
				<< parent->Start_LBA << " transfers nothing and cannot be serviced.")
		}
		/* Overflow BEFORE the address arithmetic that would wrap.  The last sector is
		 * Start_LBA + LBA_count - 1, computed in LHA_type. */
		if (parent->Start_LBA > std::numeric_limits<LHA_type>::max() - (LHA_type)(parent->LBA_count - 1)) {
			PRINT_ERROR("IOFlowBase " << ID() << ": a request of " << parent->LBA_count
				<< " sectors at LBA " << parent->Start_LBA << " overflows the logical address "
				"space; its last sector cannot be represented.")
		}
		const LHA_type last_lba = parent->Start_LBA + (LHA_type)(parent->LBA_count - 1);
		if (parent->Start_LBA < start_lsa_on_device || last_lba > end_lsa_on_device) {
			PRINT_ERROR("IOFlowBase " << ID() << ": a request covering LBAs " << parent->Start_LBA
				<< ".." << last_lba << " leaves the address range available to this flow ("
				<< start_lsa_on_device << ".." << end_lsa_on_device << ").")
		}

		const std::vector<std::pair<LHA_type, unsigned int> > extents =
			SplitExtents(parent->Start_LBA, parent->LBA_count, kMaxSectorsPerHostCommand);

		/* The parent's state is complete BEFORE the first child is submitted: a child
		 * can complete inside its own submission call, so a count established
		 * afterwards could already be stale. */
		SplitParentState& state = split_parents_[parent];
		state.children_total = (unsigned int)extents.size();
		state.children_outstanding = (unsigned int)extents.size();
		STAT_logical_requests_split_++;
		STAT_child_commands_generated_ += extents.size();

		std::vector<HostIORequest*> children;
		children.reserve(extents.size());
		for (size_t i = 0; i < extents.size(); ++i) {
			HostIORequest* child = new HostIORequest();
			*child = *parent;                       //every field the transport reads
			child->Start_LBA = extents[i].first;
			child->LBA_count = extents[i].second;
			child_to_parent_[child] = parent;
			children.push_back(child);
		}
		/* Ascending LBA order, which `extents` already is.  Order of SUBMISSION only:
		 * each child is independently eligible from here, none waits for an earlier
		 * child to complete, and they may complete in any order. */
		for (size_t i = 0; i < children.size(); ++i) {
			submitIoRequestWithDelay(children[i]);
		}
	}

	void IOFlowBase::settleChildTransport(CompletionQueueEntry* cqe, HostIORequest* child)
	{
		/* Exactly the transport half of nvmeConsumeIoRequest, for a child that is not
		 * the last of its parent: the identifier is recycled, the submission-queue head
		 * follows the device, and anything the full queue had held back is admitted.
		 * Deliberately NOT the statistics half -- a child is not a logical request, so
		 * it must not advance the serviced count or write a per-request log row. */
		/* The write-data buffer is keyed by the command identifier and is released by
		 * the ordinary completion path.  A child settled here never reaches that path,
		 * so its buffer has to be released with its identifier: otherwise the next
		 * WRITE to reuse the identifier finds a stale buffer and the emplace throws
		 * "Duplicate write-data buffer".  Found by the shallow-queue test, where 60
		 * children cycle through 16 identifiers. */
		if (child->Type == Host_IO_Request_Type::WRITE) {
			pending_write_data_buffers_.erase(
				NVMeWriteDataAddress(flow_id, cqe->Command_Identifier));
		}
		nvme_software_request_queue.erase(cqe->Command_Identifier);
		available_command_ids.insert(cqe->Command_Identifier);
		delete child;
		/* THE COMPLETION QUEUE HEAD MUST ADVANCE ONCE PER ENTRY CONSUMED, and the device
		 * posted one entry per CHILD.  The flows advance it from their own
		 * nvmeConsumeIoRequest override, which a non-last child never reaches, so without
		 * this a split parent acknowledged N entries with ONE advance: the device saw the
		 * completion queue fill and stopped posting, and the run went quiet with work
		 * unfinished -- measured, 14 of 30 logical requests serviced on a 16-entry queue,
		 * which is exactly where the unacknowledged entries ran out. */
		nVMeUpdateAndSubmitCompletionQueueTail();
		nvme_queue_pair.Submission_queue_head = cqe->SQ_Head;
		while (waiting_requests.size() > 0) {
			if (!NVME_SQ_FULL(nvme_queue_pair, nvme_software_request_queue) && available_command_ids.size() > 0) {
				HostIORequest* new_req = waiting_requests.front();
				waiting_requests.pop_front();
				if (nvme_software_request_queue[*available_command_ids.begin()] != nullptr) {
					PRINT_ERROR("Unexpteced situation in IOFlowBase! Overwriting a waiting I/O request in the queue!")
				} else {
					new_req->IO_queue_info = *available_command_ids.begin();
					nvme_software_request_queue[*available_command_ids.begin()] = new_req;
					available_command_ids.erase(available_command_ids.begin());
					request_queue_in_memory[nvme_queue_pair.Submission_queue_tail] = new_req;
					NVME_UPDATE_SQ_TAIL(nvme_queue_pair);
				}
				new_req->Enqueue_time = Simulator->Time();
				pcieRootComplex_->WriteToDevice(nvme_queue_pair.Submission_tail_register_address_on_device, nvme_queue_pair.Submission_queue_tail);
			} else {
				break;
			}
		}
	}

	void IOFlowBase::deliverNvmeCompletion(CompletionQueueEntry* cqe)
	{
		/* THE ONE PLACE the parent/child decision is made.  Both base-owned dispatch
		 * points -- the immediate path in ConsumePcieMessage and the deferred one in
		 * HandleDelayedCompletion -- come through here, so a flow that overrides
		 * nvmeConsumeIoRequest still sees exactly one call per LOGICAL request and
		 * attributes it the way it always did. */
		HostIORequest* settled = findOutstandingRequest(cqe->Command_Identifier);
		std::unordered_map<HostIORequest*, HostIORequest*>::iterator link =
			settled == nullptr ? child_to_parent_.end() : child_to_parent_.find(settled);
		if (link == child_to_parent_.end()) {
			nvmeConsumeIoRequest(cqe);      //unsplit: the original path, untouched
			return;
		}

		HostIORequest* parent = link->second;
		child_to_parent_.erase(link);
		std::unordered_map<HostIORequest*, SplitParentState>::iterator ps =
			split_parents_.find(parent);
		if (ps == split_parents_.end()) {
			PRINT_ERROR("IOFlowBase " << ID() << ": a physical child command completed for a "
				"logical request this flow is no longer tracking. Parent state was released "
				"before its children settled.")
		}
		SplitParentState& state = ps->second;
		STAT_child_commands_completed_++;
		state.sectors_settled += settled->LBA_count;
		/* The EARLIEST child admission is the parent's enqueue time, so its device
		 * response time spans from the first command reaching the queue to the last one
		 * completing -- the interval the device actually held the logical request. */
		if (!state.enqueue_stamped || settled->Enqueue_time < parent->Enqueue_time) {
			parent->Enqueue_time = settled->Enqueue_time;
			state.enqueue_stamped = true;
		}
		if (childCompletionFailed(cqe)) {
			/* A failed child fails the logical parent.  The remaining children are NOT
			 * cancelled: they stay in flight and drain, because the device has already
			 * been given them and a partially written range is not rolled back. */
			state.any_child_failed = true;
			state.children_failed++;
			STAT_child_commands_failed_++;
		}
		state.children_outstanding--;
		if (state.children_outstanding > 0) {
			settleChildTransport(cqe, settled);   //no generator notification yet
			return;
		}

		/* EVERY CHILD HAS SETTLED.  The parent takes the last child's queue slot so the
		 * ordinary completion path finds the ORIGINAL pointer the generator submitted,
		 * recycles the identifier once, and runs the logical statistics on the parent's
		 * own full size -- which the children covered exactly. */
		if (state.sectors_settled != parent->LBA_count) {
			PRINT_ERROR("IOFlowBase " << ID() << ": the physical children of a logical request "
				"settled " << state.sectors_settled << " sectors but the request covers "
				<< parent->LBA_count << ". The split did not cover the parent exactly.")
		}
		const bool failed = state.any_child_failed;
		const unsigned int failed_children = state.children_failed;
		const bool was_write = parent->Type == Host_IO_Request_Type::WRITE;
		const unsigned int total_children = state.children_total;
		split_parents_.erase(ps);
		nvme_software_request_queue[cqe->Command_Identifier] = parent;
		delete settled;

		if (failed) {
			STAT_logical_requests_failed_++;
			if (was_write && failed_children < total_children) {
				/* A multi-child WRITE that partly succeeded HAS modified the device.
				 * Reported as what it is; no atomicity or rollback is implied. */
				STAT_partial_write_outcomes_++;
			}
			/* The host-to-generator contract carries no failure status -- the
			 * completion entry has a phase tag and nothing else -- so a failed logical
			 * request cannot be delivered as a failure.  Reporting it through the
			 * ordinary path would be reporting silent success, so the simulation ends
			 * here with an explicit diagnostic instead. */
			PRINT_ERROR("IOFlowBase " << ID() << ": " << failed_children << " of "
				<< total_children << " physical commands failed for a logical "
				<< (was_write ? "WRITE" : "READ") << " of " << parent->LBA_count
				<< " sectors at LBA " << parent->Start_LBA
				<< (was_write && failed_children < total_children
					? ". The device was PARTIALLY MODIFIED and is not rolled back."
					: ".")
				<< " The host-to-generator completion contract cannot express a failed "
				"logical request, so the simulation stops rather than reporting success.")
		}
		nvmeConsumeIoRequest(cqe);          //exactly one notification, original pointer
	}

	void IOFlowBase::settleSataChildTransport(HostIORequest* child)
	{
		/* Deliberately NOT the NVMe twin's queue/NCQ bookkeeping, and no longer the
		 * write-data buffer either: SATAHBA already did all the transport-level
		 * bookkeeping, unconditionally, once per physical command, before it ever
		 * called in (see SATAHBA::ExecuteSimulatorEvent's CONSUME_IO_REQUEST case),
		 * and ConsumeSataCompletion below already released the write-data buffer,
		 * at the same (undelayed) instant, for the same reason -- see its comment. */
		delete child;
	}

	void IOFlowBase::ConsumeSataCompletion(HostIORequest* request)
	{
		/* Mirrors IOFlowBase::ConsumePcieMessage's NVMe wait exactly, for the same
		 * reason: SATAHBA has already done everything that makes the completion
		 * visible to the DEVICE side of the link (NCQ head advance, command-id
		 * recycling, waiting-submission drain -- all unconditional, once per
		 * physical command, before this is ever called). Host SOFTWARE has not yet
		 * detected and acted on it, and Host_Completion_Check_Delay is how long
		 * that takes. So the request waits here, and the parent/child aggregation
		 * and the generator's own notification do not move until it is picked up.
		 *
		 * The write-data buffer is released HERE, UNDELAYED, rather than from
		 * sataConsumeIoRequest's now-delayed tail or from settleSataChildTransport:
		 * SATAHBA recycles this command's identifier eagerly and unconditionally,
		 * independent of whether host software has noticed the completion -- real
		 * NCQ hardware frees a command slot for reuse the instant it completes,
		 * not once a driver gets around to processing it. Releasing the buffer any
		 * later leaves the identifier reusable before the buffer keyed to its
		 * OLD use is gone: measured, a back-to-back WRITE landing on the
		 * just-recycled identifier threw "Duplicate write-data buffer" the moment
		 * Host_Completion_Check_Delay first became nonzero and real. The device
		 * has no further use for the buffer once it has posted the completion
		 * this call answers, so releasing it now -- before host software has
		 * even noticed -- does not shorten its real lifetime.
		 *
		 * With no delay configured the request is consumed in place, on the
		 * original call path with no event at all, so the event order at a given
		 * timestamp is exactly what it was before this existed. */
		if (request->Type == Host_IO_Request_Type::WRITE) {
			pending_write_data_buffers_.erase(
				NVMeWriteDataAddress(flow_id, request->IO_queue_info));
		}
		if (host_completion_check_delay_ == 0) {
			deliverSataCompletion(request);
			return;
		}
		Simulator->RegisterSimEvent(Simulator->Time() + host_completion_check_delay_, this, request,
			static_cast<int>(IOFlowEventTypes::DELAYED_COMPLETION_READY));
	}

	void IOFlowBase::deliverSataCompletion(HostIORequest* settled)
	{
		/* THE ONE PLACE the parent/child decision is made for SATA, mirroring
		 * deliverNvmeCompletion exactly. SATAHBA calls here instead of
		 * sataConsumeIoRequest directly, so a flow that overrides
		 * sataConsumeIoRequest still sees exactly one call per LOGICAL request. */
		std::unordered_map<HostIORequest*, HostIORequest*>::iterator link =
			child_to_parent_.find(settled);
		if (link == child_to_parent_.end()) {
			sataConsumeIoRequest(settled);      //unsplit: the ordinary path, untouched
			return;
		}

		HostIORequest* parent = link->second;
		child_to_parent_.erase(link);
		std::unordered_map<HostIORequest*, SplitParentState>::iterator ps =
			split_parents_.find(parent);
		if (ps == split_parents_.end()) {
			PRINT_ERROR("IOFlowBase " << ID() << ": a physical child command completed for a "
				"logical request this flow is no longer tracking. Parent state was released "
				"before its children settled.")
		}
		SplitParentState& state = ps->second;
		STAT_child_commands_completed_++;
		state.sectors_settled += settled->LBA_count;
		if (!state.enqueue_stamped || settled->Enqueue_time < parent->Enqueue_time) {
			parent->Enqueue_time = settled->Enqueue_time;
			state.enqueue_stamped = true;
		}
		if (childCompletionFailed(settled)) {
			/* A failed child fails the logical parent.  The remaining children are NOT
			 * cancelled: they stay in flight and drain, because the device has already
			 * been given them and a partially written range is not rolled back. */
			state.any_child_failed = true;
			state.children_failed++;
			STAT_child_commands_failed_++;
		}
		state.children_outstanding--;
		if (state.children_outstanding > 0) {
			settleSataChildTransport(settled);   //no generator notification yet
			return;
		}

		if (state.sectors_settled != parent->LBA_count) {
			PRINT_ERROR("IOFlowBase " << ID() << ": the physical children of a logical request "
				"settled " << state.sectors_settled << " sectors but the request covers "
				<< parent->LBA_count << ". The split did not cover the parent exactly.")
		}
		const bool failed = state.any_child_failed;
		const unsigned int failed_children = state.children_failed;
		const bool was_write = parent->Type == Host_IO_Request_Type::WRITE;
		const unsigned int total_children = state.children_total;
		split_parents_.erase(ps);
		/* The parent inherits the last child's command identifier. Nothing in this
		 * flow still reads it afterward -- ConsumeSataCompletion already released
		 * the write-data buffer for every child, including this last one, before
		 * aggregation ever ran -- but it is set anyway so the parent's own field
		 * never carries a stale, pre-submission value out to the generator. */
		parent->IO_queue_info = settled->IO_queue_info;
		delete settled;

		if (failed) {
			STAT_logical_requests_failed_++;
			if (was_write && failed_children < total_children) {
				/* A multi-child WRITE that partly succeeded HAS modified the device.
				 * Reported as what it is; no atomicity or rollback is implied. */
				STAT_partial_write_outcomes_++;
			}
			/* The host-to-generator contract carries no failure status, so a failed
			 * logical request cannot be delivered as a failure -- same reasoning as
			 * deliverNvmeCompletion's identical stop. */
			PRINT_ERROR("IOFlowBase " << ID() << ": " << failed_children << " of "
				<< total_children << " physical commands failed for a logical "
				<< (was_write ? "WRITE" : "READ") << " of " << parent->LBA_count
				<< " sectors at LBA " << parent->Start_LBA
				<< (was_write && failed_children < total_children
					? ". The device was PARTIALLY MODIFIED and is not rolled back."
					: ".")
				<< " The host-to-generator completion contract cannot express a failed "
				"logical request, so the simulation stops rather than reporting success.")
		}
		sataConsumeIoRequest(parent);      //exactly one notification, original pointer
	}

	void IOFlowBase::noteWorkloadEventStart(sim_time_type t)
	{
		/* Earliest only: the FIRST call wins, every later one is later by
		 * definition (submission order is non-decreasing in simulated time) and
		 * so cannot move the start earlier. */
		if (!workload_window_observed_) {
			first_workload_event_time_ = t;
			last_workload_event_time_ = t;
			workload_window_observed_ = true;
		}
	}

	void IOFlowBase::noteWorkloadEventEnd(sim_time_type t)
	{
		/* A completion can be processed out of submission order (the whole point
		 * of OUT_OF_ORDER scheduling), so this is a running maximum, not an
		 * overwrite. Also serves as the start if this flow's first observed event
		 * is a completion rather than a submission -- cannot happen on the
		 * ordinary path (submission always precedes its own completion) but keeps
		 * this function correct independent of call order. */
		if (!workload_window_observed_ || t < first_workload_event_time_) {
			if (!workload_window_observed_) {
				first_workload_event_time_ = t;
			}
		}
		workload_window_observed_ = true;
		if (t > last_workload_event_time_) {
			last_workload_event_time_ = t;
		}
	}

	bool IOFlowBase::EffectiveWorkloadWindow(sim_time_type& start, sim_time_type& end) const
	{
		const sim_time_type earliest_override = earliestWorkloadEventOverride();
		const sim_time_type latest_override = latestWorkloadEventOverride();
		const bool has_earliest_override = earliest_override != kNoWorkloadEventOverride;
		const bool has_latest_override = latest_override != kNoWorkloadEventOverride;

		if (!workload_window_observed_ && !has_earliest_override && !has_latest_override) {
			return false;   // nothing was ever observed: an empty/zero-request workload
		}

		start = workload_window_observed_ ? first_workload_event_time_
			: (has_earliest_override ? earliest_override : latest_override);
		end = workload_window_observed_ ? last_workload_event_time_
			: (has_latest_override ? latest_override : earliest_override);

		if (has_earliest_override && earliest_override < start) {
			start = earliest_override;
		}
		if (has_latest_override && latest_override > end) {
			end = latest_override;
		}
		return true;
	}

	void IOFlowBase::reportSplittingSummary()
	{
		/* ONE line per flow, at the end, and only for a flow that actually split
		 * something -- never one per child.  The denominator is logical requests,
		 * which is what a percentage of split requests means. */
		if (STAT_logical_requests_split_ == 0) {
			return;
		}
		const double percent = STAT_logical_requests_submitted_ > 0
			? 100.0 * (double)STAT_logical_requests_split_ / (double)STAT_logical_requests_submitted_
			: 0.0;
		PRINT_MESSAGE("  [split] " << ID() << ": " << STAT_logical_requests_split_ << " of "
			<< STAT_logical_requests_submitted_ << " logical requests exceeded the "
			<< kMaxSectorsPerHostCommand << "-sector command limit (" << percent
			<< "%) and were split into " << STAT_child_commands_generated_
			<< " physical commands, of which " << STAT_child_commands_completed_
			<< " completed; " << STAT_logical_requests_failed_ << " logical request(s) and "
			<< STAT_child_commands_failed_ << " physical command(s) failed, "
			<< STAT_partial_write_outcomes_ << " partial write outcome(s).")
	}

	void IOFlowBase::HandleDelayedSubmit(MQSimEngine::SimEvent* event)
	{
		HostIORequest* request = static_cast<HostIORequest*>(event->Parameters);
		submitIoRequestImmediate(request);
	}

	void IOFlowBase::HandleDelayedCompletion(MQSimEngine::SimEvent* event)
	{
		/* The ordinary consumption path, run late.  Nothing about it changes: the
		 * virtual call still reaches the flow's own override, so a flow that
		 * updates the completion-queue head or generates its next request after
		 * consuming still does both, in the same order, simply later.
		 *
		 * All five flows already forward DELAYED_COMPLETION_READY to this function
		 * unconditionally (see each one's ExecuteSimulatorEvent), so branching on
		 * transport HERE -- rather than teaching every flow a second event payload
		 * type -- is what lets ConsumeSataCompletion reuse this same delay
		 * mechanism without touching any flow's event dispatch. */
		if (SSD_device_type == HostInterface_Types::SATA) {
			deliverSataCompletion(static_cast<HostIORequest*>(event->Parameters));
			return;
		}
		deliverNvmeCompletion(static_cast<CompletionQueueEntry*>(event->Parameters));
	}

	void IOFlowBase::submitIoRequestImmediate(HostIORequest* request)
	{
		switch (SSD_device_type) {
			case HostInterface_Types::NVME:
				//If either of software or hardware queue is full
				if (NVME_SQ_FULL(nvme_queue_pair, nvme_software_request_queue) || available_command_ids.size() == 0) {
					waiting_requests.push_back(request);
				} else {
					if (nvme_software_request_queue[*available_command_ids.begin()] != nullptr) {
						PRINT_ERROR("Unexpteced situation in IOFlowBase! Overwriting an unhandled I/O request in the queue!")
					} else {
						request->IO_queue_info = *available_command_ids.begin();
						nvme_software_request_queue[*available_command_ids.begin()] = request;
						available_command_ids.erase(available_command_ids.begin());
						request_queue_in_memory[nvme_queue_pair.Submission_queue_tail] = request;
						NVME_UPDATE_SQ_TAIL(nvme_queue_pair);
					}
					request->Enqueue_time = Simulator->Time();
					pcieRootComplex_->WriteToDevice(nvme_queue_pair.Submission_tail_register_address_on_device, nvme_queue_pair.Submission_queue_tail);//Based on NVMe protocol definition, the updated tail pointer should be informed to the device
				}
				break;
			case HostInterface_Types::SATA:
				request->Source_flow_id = flow_id;
				sata_hba->SubmitIoRequest(request);
				break;
		}
	}

	void IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail()
	{
		nvme_queue_pair.Completion_queue_head++;
		if (nvme_queue_pair.Completion_queue_head == nvme_queue_pair.Completion_queue_size) {
			nvme_queue_pair.Completion_queue_head = 0;
		}
		pcieRootComplex_->WriteToDevice(nvme_queue_pair.Completion_head_register_address_on_device, nvme_queue_pair.Completion_queue_head);//Based on NVMe protocol definition, the updated head pointer should be informed to the device
	}

	const NVMeQueuePair* IOFlowBase::GetNvmeQueuePairInfo()
	{
		return &nvme_queue_pair;
	}

	LHA_type IOFlowBase::GetStartLsaOnDevice()
	{
		return start_lsa_on_device;
	}

	LHA_type IOFlowBase::GetEndLsaAddressOnDevice()
	{
		return end_lsa_on_device;
	}

	uint32_t IOFlowBase::GetGeneratedRequestCount()
	{
		return STAT_generated_request_count;
	}

	uint32_t IOFlowBase::GetServicedRequestCount()
	{
		return STAT_serviced_request_count;
	}

	uint32_t IOFlowBase::GetDeviceResponseTime()
	{
		if (STAT_serviced_request_count == 0) {
			return 0;
		}

		return (uint32_t)(STAT_sum_device_response_time / STAT_serviced_request_count / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t IOFlowBase::GetMinDeviceResponseTime()
	{
		return (uint32_t)(STAT_min_device_response_time / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t IOFlowBase::GetMaxDeviceResponseTime()
	{
		return (uint32_t)(STAT_max_device_response_time / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	double IOFlowBase::GetDeviceResponseTimeRead()
	{
		if (STAT_serviced_read_request_count == 0) {
			return 0.0;
		}

		return static_cast<double>(STAT_sum_device_response_time_read)
			/ STAT_serviced_read_request_count / SIM_TIME_TO_MICROSECONDS_COEFF;
	}

	double IOFlowBase::GetDeviceResponseTimeWrite()
	{
		if (STAT_serviced_write_request_count == 0) {
			return 0.0;
		}

		return static_cast<double>(STAT_sum_device_response_time_write)
			/ STAT_serviced_write_request_count / SIM_TIME_TO_MICROSECONDS_COEFF;
	}

	uint32_t IOFlowBase::GetEndToEndRequestDelay()
	{
		if (STAT_serviced_request_count == 0) {
			return 0;
		}

		return (uint32_t)(STAT_sum_request_delay / STAT_serviced_request_count / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t IOFlowBase::GetMinEndToEndRequestDelay()
	{
		return (uint32_t)(STAT_min_request_delay / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t IOFlowBase::GetMaxEndToEndRequestDelay()
	{
		return (uint32_t)(STAT_max_request_delay / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	double IOFlowBase::GetEndToEndRequestDelayRead()
	{
		if (STAT_serviced_read_request_count == 0) {
			return 0.0;
		}

		return static_cast<double>(STAT_sum_request_delay_read)
			/ STAT_serviced_read_request_count / SIM_TIME_TO_MICROSECONDS_COEFF;
	}

	double IOFlowBase::GetEndToEndRequestDelayWrite()
	{
		if (STAT_serviced_write_request_count == 0) {
			return 0.0;
		}

		return static_cast<double>(STAT_sum_request_delay_write)
			/ STAT_serviced_write_request_count / SIM_TIME_TO_MICROSECONDS_COEFF;
	}

	uint32_t IOFlowBase::getDeviceResponseTimeShortTerm()
	{
		if (STAT_serviced_request_count_short_term == 0) {
			return 0;
		}

		return (uint32_t)(STAT_sum_device_response_time_short_term / STAT_serviced_request_count_short_term / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t IOFlowBase::getEndToEndRequestDelayShortTerm()
	{
		/* The PERIOD count, which is what the division below uses, and which the
		 * periodic-log block resets to zero at every milestone.  Guarding on the
		 * cumulative count instead (N-05) left the division unprotected the moment
		 * any request had ever been serviced: a period that saw no completions then
		 * divided by zero.  The sibling reader above has always guarded the period
		 * count; this one now agrees with it. */
		if (STAT_serviced_request_count_short_term == 0) {
			return 0;
		}

		return (uint32_t)(STAT_sum_request_delay_short_term / STAT_serviced_request_count_short_term / SIM_TIME_TO_MICROSECONDS_COEFF);
	}
	
	void IOFlowBase::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
	{
		std::string tmp = name_prefix + ".IO_Flow";
		xmlwriter.WriteOpenTag(tmp);


		std::string attr = "Name";
		std::string val = ID();
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Request_Count";
		val = std::to_string(STAT_generated_request_count);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Read_Request_Count";
		val = std::to_string(STAT_generated_read_request_count);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Write_Request_Count";
		val = std::to_string(STAT_generated_write_request_count);
		xmlwriter.WriteAttributeString(attr, val);

		/* A5.6 P6-5 (A4STAT-04).  IOPS/Bandwidth below are UNCHANGED: same fields,
		 * same formula, same denominator (Simulator->Time() at report time --
		 * i.e. the whole simulated LIFETIME since t=0, including any interval
		 * before this flow's own first event and any idle tail after its last).
		 * Lifetime_Seconds makes that denominator an explicit, machine-readable
		 * fact instead of one a reader had to already know to interpret these
		 * fields correctly. The WORKLOAD-WINDOW fields further below are the new,
		 * additive P6-5 metric -- a different denominator, a different question
		 * ("how fast did this flow go while it was actually doing something"),
		 * not a replacement. */
		attr = "Lifetime_Seconds";
		val = std::to_string((double)Simulator->Time() / SIM_TIME_TO_SECONDS_COEFF);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "IOPS";
		val = std::to_string((double)STAT_generated_request_count / ((double)Simulator->Time() / SIM_TIME_TO_SECONDS_COEFF));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "IOPS_Read";
		val = std::to_string((double)STAT_generated_read_request_count / ((double)Simulator->Time() / SIM_TIME_TO_SECONDS_COEFF));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "IOPS_Write";
		val = std::to_string((double)STAT_generated_write_request_count / ((double)Simulator->Time() / SIM_TIME_TO_SECONDS_COEFF));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Bytes_Transferred";
		val = std::to_string((double)STAT_transferred_bytes_total);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Bytes_Transferred_Read";
		val = std::to_string((double)STAT_transferred_bytes_read);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Bytes_Transferred_Write";
		val = std::to_string((double)STAT_transferred_bytes_write);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Bandwidth";
		val = std::to_string((double)STAT_transferred_bytes_total / ((double)Simulator->Time() / SIM_TIME_TO_SECONDS_COEFF));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Bandwidth_Read";
		val = std::to_string((double)STAT_transferred_bytes_read / ((double)Simulator->Time() / SIM_TIME_TO_SECONDS_COEFF));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Bandwidth_Write";
		val = std::to_string((double)STAT_transferred_bytes_write / ((double)Simulator->Time() / SIM_TIME_TO_SECONDS_COEFF));
		xmlwriter.WriteAttributeString(attr, val);

		/* A5.6 P6-5 (A4STAT-04).  The WORKLOAD OBSERVATION WINDOW: [this flow's
		 * first observed workload event, its last], per EffectiveWorkloadWindow
		 * (IOFlowBase.h/.cpp) -- excludes preconditioning entirely (preconditioning
		 * never calls noteWorkloadEventStart/End; see FTL::PerformPrecondition),
		 * includes idle gaps and queueing/completion delay WITHIN the window (the
		 * window is [start, end], not a sum of busy intervals), and for MoE
		 * additionally reflects compute that precedes its first fetch or follows
		 * its last (IOFlowMoe's override). PER-FLOW: this is one flow's own
		 * window; a multi-flow or multi-host result document has one such block
		 * per flow and defines no cross-flow aggregate -- a system-wide figure
		 * would need to choose how to combine windows that may not overlap, which
		 * this stage does not do (see the accounting contract doc for why).
		 * "N/A" (not a fabricated number) for a flow that never observed a
		 * workload event (empty/zero-request workload) or whose window has zero
		 * duration (start == end -- one single instantaneous event): a rate over
		 * zero time is not a finite number and this convention (shared with
		 * Device_Response_Time_Read above) says so rather than emitting inf/NaN. */
		{
			sim_time_type window_start = 0, window_end = 0;
			const bool has_window = EffectiveWorkloadWindow(window_start, window_end);
			const sim_time_type window_duration = has_window ? (window_end - window_start) : 0;
			const bool has_duration = has_window && window_duration > 0;

			attr = "Workload_Window_Observed";
			val = has_window ? "true" : "false";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "Workload_Window_Start";
			val = has_window ? std::to_string(window_start) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "Workload_Window_End";
			val = has_window ? std::to_string(window_end) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "Workload_Window_Seconds";
			val = has_window ? std::to_string((double)window_duration / SIM_TIME_TO_SECONDS_COEFF) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			const double window_seconds = has_duration ? (double)window_duration / SIM_TIME_TO_SECONDS_COEFF : 0.0;

			attr = "IOPS_Workload_Window";
			val = has_duration ? std::to_string((double)STAT_generated_request_count / window_seconds) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "IOPS_Workload_Window_Read";
			val = has_duration ? std::to_string((double)STAT_generated_read_request_count / window_seconds) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "IOPS_Workload_Window_Write";
			val = has_duration ? std::to_string((double)STAT_generated_write_request_count / window_seconds) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "Bandwidth_Workload_Window";
			val = has_duration ? std::to_string((double)STAT_transferred_bytes_total / window_seconds) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "Bandwidth_Workload_Window_Read";
			val = has_duration ? std::to_string((double)STAT_transferred_bytes_read / window_seconds) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);

			attr = "Bandwidth_Workload_Window_Write";
			val = has_duration ? std::to_string((double)STAT_transferred_bytes_write / window_seconds) : "N/A";
			xmlwriter.WriteAttributeString(attr, val);
		}


		attr = "Device_Response_Time";
		val = std::to_string(GetDeviceResponseTime());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Device_Response_Time_Read";
		val = STAT_serviced_read_request_count == 0
			? "N/A" : std::to_string(GetDeviceResponseTimeRead());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Device_Response_Time_Write";
		val = STAT_serviced_write_request_count == 0
			? "N/A" : std::to_string(GetDeviceResponseTimeWrite());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Min_Device_Response_Time";
		val = std::to_string(GetMinDeviceResponseTime());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Max_Device_Response_Time";
		val = std::to_string(GetMaxDeviceResponseTime());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "End_to_End_Request_Delay";
		val = std::to_string(GetEndToEndRequestDelay());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "End_to_End_Request_Delay_Read";
		val = STAT_serviced_read_request_count == 0
			? "N/A" : std::to_string(GetEndToEndRequestDelayRead());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "End_to_End_Request_Delay_Write";
		val = STAT_serviced_write_request_count == 0
			? "N/A" : std::to_string(GetEndToEndRequestDelayWrite());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Min_End_to_End_Request_Delay";
		val = std::to_string(GetMinEndToEndRequestDelay());
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Max_End_to_End_Request_Delay";
		val = std::to_string(GetMaxEndToEndRequestDelay());
		xmlwriter.WriteAttributeString(attr, val);

		/* A5.6 P6-2/P6-9.  Logical requests still in flight at simulation end --
		 * unconditional, unlike the split-only block below, since an UNSPLIT
		 * request can be outstanding at termination too and this is the one place
		 * that was missing before (only Host_Child_Commands_Outstanding_At_End,
		 * the PHYSICAL-child view, existed). Every live entry in
		 * nvme_software_request_queue (despite its name, shared by the SATA path
		 * too -- see the map's declaration) is either an unsplit logical request
		 * in its own right, or one physical child of a still-outstanding split
		 * parent; this counts each DISTINCT logical request once either way. */
		{
			size_t outstanding_logical = 0;
			std::unordered_set<HostIORequest*> counted_parents;
			for (auto const &entry : nvme_software_request_queue) {
				HostIORequest* req = entry.second;
				if (req == nullptr) {
					continue;
				}
				auto child_it = child_to_parent_.find(req);
				if (child_it == child_to_parent_.end()) {
					outstanding_logical++;
				} else if (counted_parents.insert(child_it->second).second) {
					outstanding_logical++;
				}
			}
			xmlwriter.WriteAttributeString("Logical_Requests_Outstanding_At_End",
				std::to_string(outstanding_logical));
		}

		/* ---- A5.1 / Phase 3 accounting, ONLY for a flow that actually split ------
		 *
		 * Emitted conditionally so a workload that never exceeds the command limit
		 * produces a byte-identical result document to the one it produced before
		 * splitting existed -- every frozen characterization fixture is in that class.
		 * The full statistics and provenance contract is Phase 6; these are the
		 * minimum needed to tell logical requests from physical commands here.
		 *
		 * Device_* is deliberately absent: these count the commands THIS HOST LAYER
		 * issued and settled.  They are transport commands, not NAND traffic, and must
		 * not be read as internal device work or write amplification. */
		if (STAT_logical_requests_split_ > 0) {
			xmlwriter.WriteAttributeString("Logical_Requests_Submitted",
				std::to_string(STAT_logical_requests_submitted_));
			xmlwriter.WriteAttributeString("Logical_Requests_Split",
				std::to_string(STAT_logical_requests_split_));
			xmlwriter.WriteAttributeString("Host_Child_Commands_Generated",
				std::to_string(STAT_child_commands_generated_));
			xmlwriter.WriteAttributeString("Host_Child_Commands_Completed",
				std::to_string(STAT_child_commands_completed_));
			xmlwriter.WriteAttributeString("Host_Child_Commands_Outstanding_At_End",
				std::to_string(child_to_parent_.size()));
			xmlwriter.WriteAttributeString("Logical_Requests_Failed",
				std::to_string(STAT_logical_requests_failed_));
			xmlwriter.WriteAttributeString("Host_Child_Commands_Failed",
				std::to_string(STAT_child_commands_failed_));
			xmlwriter.WriteAttributeString("Partial_Write_Outcomes",
				std::to_string(STAT_partial_write_outcomes_));
		}

		xmlwriter.WriteCloseTag();
		//One consolidated line per flow, after its results; never one per child.
		reportSplittingSummary();
	}
}
