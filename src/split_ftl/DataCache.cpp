#include "DataCache.h"
#include "../sim/Engine.h"
#include "../ssd/Host_Interface_Defs.h"
#include "../utils/DRAMDelayEstimation.h"
#include <cstring>

namespace SplitFTLComponents
{
	DataCache::DataCache(const sim_object_id_type& id, CacheMode mode, 
		unsigned int capacity, unsigned int dram_row_size, unsigned int dram_data_rate, 
		unsigned int dram_burst_size, unsigned int dram_trcd, unsigned int dram_tcl, unsigned int dram_trp)
		: DataCacheBase(id), mode(mode), capacity(capacity), in_flight_bytes_(0), dram_row_size(dram_row_size), 
		dram_data_rate(dram_data_rate), dram_burst_size(dram_burst_size), 
		dram_trcd(dram_trcd), dram_tcl(dram_tcl), dram_trp(dram_trp)
	{
	}

	DataCache::~DataCache() {}

	void DataCache::StartSimulation() {}

	void DataCache::ValidateSimulationConfig() {}

	bool DataCache::CanAcceptMoreUserIO() const
	{
		return in_flight_bytes_ < capacity;
	}

	sim_time_type DataCache::calculateDRAMDelay(unsigned int bytes)
	{
		return Utils::EstimateDramAccessTime(bytes, dram_row_size, dram_burst_size,
			dram_data_rate, dram_trcd, dram_tcl, dram_trp);
	}

	void DataCache::HandleUserRequest(SSD_Components::UserRequest* request)
	{
		in_flight_bytes_ += request->sizeInByte;
		if (request->type == SSD_Components::UserRequestType::WRITE) {
			sim_time_type delay = calculateDRAMDelay(request->sizeInByte);
			Simulator->RegisterSimEvent(Simulator->Time() + delay, this, request, static_cast<int>(DataCache_Event_Type::DRAM_ACCESS_FINISHED));
		} else {
			// READ requests do not incur cache delay until backend brings the data
			broadcastUserRequestReadyToBackendSignal(request);
		}
	}

	void DataCache::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		if (event->Type == static_cast<int>(DataCache_Event_Type::DRAM_ACCESS_FINISHED)) {
			SSD_Components::UserRequest* request = (SSD_Components::UserRequest*)event->Parameters;
			
			if (request->type == SSD_Components::UserRequestType::WRITE) {
				if (mode == CacheMode::WRITE_BACK_CACHE) {
					// Clone the request for the backend because the original will be ACKed and deleted by DPUHostInterface
					SSD_Components::UserRequest* cloneReq = new SSD_Components::UserRequest;
					*cloneReq = *request;
					cloneReq->ioCommandInfo = new SubmissionQueueEntry;
					*(SubmissionQueueEntry*)cloneReq->ioCommandInfo = *(SubmissionQueueEntry*)request->ioCommandInfo;
					cloneReq->transactionList.clear();
					cloneReq->data = nullptr;
					if (request->data != nullptr && request->sizeInByte > 0) {
						cloneReq->data = new char[request->sizeInByte];
						std::memcpy(cloneReq->data, request->data, request->sizeInByte);
					}

					// Pass the clone to backend for actual writing
					broadcastUserRequestReadyToBackendSignal(cloneReq);
					
					// Send ACK to host immediately (DPUHostInterface will delete the original request)
					in_flight_bytes_ -= request->sizeInByte;
					broadcastUserRequestServicedSignal(request);
				} else {
					// WRITE_THROUGH_CACHE: pass original request to backend, don't ACK yet
					broadcastUserRequestReadyToBackendSignal(request);
				}
			} else { // READ
				broadcastUserRequestReadyToBackendSignal(request);
			}
		} else if (event->Type == static_cast<int>(DataCache_Event_Type::DRAM_READ_FOR_HOST_FINISHED)) {
			SSD_Components::UserRequest* request = (SSD_Components::UserRequest*)event->Parameters;
			in_flight_bytes_ -= request->sizeInByte;
			broadcastUserRequestServicedSignal(request);
		}
	}

	void DataCache::CompleteBackendRequest(SSD_Components::UserRequest* request)
	{
		if (request->type == SSD_Components::UserRequestType::WRITE && mode == CacheMode::WRITE_BACK_CACHE) {
			// In WRITE_BACK_CACHE, we already sent ACK. Now the backend is done, so we can delete the request.
			delete (SubmissionQueueEntry*)request->ioCommandInfo;
			if (request->data != nullptr) {
				delete[] (char*)request->data;
			}
			for (auto tr : request->transactionList) {
				delete tr;
			}
			delete request;
		} else if (request->type == SSD_Components::UserRequestType::WRITE && mode == CacheMode::WRITE_THROUGH_CACHE) {
			// Ack now
			in_flight_bytes_ -= request->sizeInByte;
			broadcastUserRequestServicedSignal(request);
		} else {
			// READ request completed by backend SSD
			// Backend SSD has transferred data to DPU DRAM (DRAM Write delay). 
			// Now DPU needs to read it from DRAM to send to Host (DRAM Read delay).
			// So total DRAM delay = 2 * calculateDRAMDelay.
			sim_time_type delay = 2 * calculateDRAMDelay(request->sizeInByte);
			Simulator->RegisterSimEvent(Simulator->Time() + delay, this, request, static_cast<int>(DataCache_Event_Type::DRAM_READ_FOR_HOST_FINISHED));
		}
	}
}