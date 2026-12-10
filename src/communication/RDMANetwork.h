#ifndef RDMA_NETWORK_H
#define RDMA_NETWORK_H

#include "../sim/SimObject.h"
#include "../sim/SimEvent.h"
#include "../sim/Sim_Defs.h"
#include "PCIeMessage.h"
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace Communication_Components
{
	class RDMANIC;

	class RDMANetwork : public MQSimEngine::SimObject
	{
	public:
		RDMANetwork(const sim_object_id_type& id,
			double rdma_bandwidth_GBps,
			unsigned int rdma_latency_ns,
			unsigned int rdma_mtu_bytes = 4096,
			unsigned int rdma_packet_overhead_bytes = 0,
			unsigned int rdma_nic_processing_delay_ns = 0);
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;

		void RegisterNIC(RDMANIC* nic);
		void SendMessage(RDMANIC* source, RDMANIC* dest, PCIeMessage* msg);

	private:
		double rdma_bandwidth_GBps;
		unsigned int rdma_latency_ns;
		unsigned int rdma_mtu_bytes;
		unsigned int rdma_packet_overhead_bytes;
		unsigned int rdma_nic_processing_delay_ns;
		std::vector<RDMANIC*> registered_nics;
		// RDMANetwork is full duplex.  Each source RNIC owns one serialized
		// transmit direction, so traffic in opposite directions may overlap while
		// messages sent by the same RNIC consume link bandwidth in FIFO order.
		std::unordered_map<RDMANIC*, sim_time_type> transmit_available_time_ns_;

		sim_time_type calculateSerializationTime(PCIeMessage* msg) const;
	};
}

#endif // !RDMA_NETWORK_H
