#include "RDMANetwork.h"
#include "RDMANIC.h"
#include "../sim/Engine.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace Communication_Components
{
	struct RDMATransferEvent {
		RDMANIC* dest;
		PCIeMessage* msg;
	};

	RDMANetwork::RDMANetwork(
		const sim_object_id_type& id,
		double rdma_bandwidth_GBps,
		unsigned int rdma_latency_ns,
		unsigned int rdma_mtu_bytes,
		unsigned int rdma_packet_overhead_bytes,
		unsigned int rdma_nic_processing_delay_ns)
		: MQSimEngine::SimObject(id),
		  rdma_bandwidth_GBps(rdma_bandwidth_GBps),
		  rdma_latency_ns(rdma_latency_ns),
		  rdma_mtu_bytes(rdma_mtu_bytes),
		  rdma_packet_overhead_bytes(rdma_packet_overhead_bytes),
		  rdma_nic_processing_delay_ns(rdma_nic_processing_delay_ns)
	{
	}

	void RDMANetwork::StartSimulation() {}

	void RDMANetwork::ValidateSimulationConfig()
	{
		if (rdma_bandwidth_GBps <= 0.0) {
			throw std::invalid_argument("RDMA bandwidth must be greater than zero");
		}
		if (rdma_mtu_bytes == 0) {
			throw std::invalid_argument("RDMA MTU must be greater than zero");
		}
	}

	void RDMANetwork::RegisterNIC(RDMANIC* nic)
	{
		registered_nics.push_back(nic);
	}

	sim_time_type RDMANetwork::calculateSerializationTime(PCIeMessage* msg) const
	{
		// RDMA_Bandwidth is expressed in GB/s, numerically equal to bytes/ns.
		// Charge at least one byte so zero-payload control notifications still
		// occupy the wire, then add transport/link overhead once per MTU packet.
		const uint64_t payload_bytes = std::max<uint64_t>(1, msg->PayloadSize);
		const uint64_t packet_count =
			(payload_bytes + rdma_mtu_bytes - 1) / rdma_mtu_bytes;
		const uint64_t wire_bytes = payload_bytes
			+ packet_count * static_cast<uint64_t>(rdma_packet_overhead_bytes);
		return std::max<sim_time_type>(
			1,
			static_cast<sim_time_type>(std::ceil(wire_bytes / rdma_bandwidth_GBps)));
	}

	void RDMANetwork::SendMessage(RDMANIC* source, RDMANIC* dest, PCIeMessage* msg)
	{
		if (source == nullptr || dest == nullptr) {
			throw std::invalid_argument("RDMA transfer requires source and destination RNICs");
		}

		// Model a full-duplex lossless RoCE link.  A direction is unavailable
		// until the previous message has finished serialization.  Propagation and
		// RNIC processing do not hold the wire and therefore are added after it.
		const sim_time_type now = Simulator->Time();
		const sim_time_type transmit_start = std::max(now, transmit_available_time_ns_[source]);
		const sim_time_type transmit_finish = transmit_start + calculateSerializationTime(msg);
		transmit_available_time_ns_[source] = transmit_finish;
		const sim_time_type arrival_time = transmit_finish
			+ rdma_latency_ns
			+ 2ULL * rdma_nic_processing_delay_ns;
		
		RDMATransferEvent* transfer_event = new RDMATransferEvent();
		transfer_event->dest = dest;
		transfer_event->msg = msg;

		Simulator->RegisterSimEvent(arrival_time, this, (void*)transfer_event, 0);
	}

	void RDMANetwork::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		RDMATransferEvent* transfer_event = (RDMATransferEvent*)event->Parameters;
		
		if (transfer_event->dest) {
			transfer_event->dest->ReceiveMessage(transfer_event->msg);
		} else {
			PRINT_ERROR("The transfer even doesn't have its destination set!")
			delete transfer_event->msg;
		}

		delete transfer_event;
	}
}
