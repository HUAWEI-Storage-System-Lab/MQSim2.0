#include "LogicalAddressPartitioningUnit.h"


namespace Utils
{
	LogicalAddressPartition::LogicalAddressPartition(HostInterface_Types hostinterface_type, unsigned int concurrent_stream_no,
		unsigned int channel_count, unsigned int chipsPerChannel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
		const std::vector<std::vector<flash_channel_ID_type>>& stream_channel_ids,
		const std::vector<std::vector<flash_chip_ID_type>>& stream_chip_ids,
		const std::vector<std::vector<flash_die_ID_type>>& stream_die_ids,
		const std::vector<std::vector<flash_plane_ID_type>>& stream_plane_ids,
		unsigned int block_no_per_plane, unsigned int page_no_per_block, unsigned int sector_no_per_page,
		double overprovisioning_ratio)
		: hostinterface_type(hostinterface_type),
		  chipsPerChannel(chipsPerChannel),
		  die_no_per_chip(die_no_per_chip),
		  plane_no_per_die(plane_no_per_die),
		  plane_sharers((std::size_t)channel_count * chipsPerChannel * die_no_per_chip * plane_no_per_die, 0),
		  total_pda_no(0),
		  total_lha_no(0)
	{
		for (unsigned int stream_id = 0; stream_id < concurrent_stream_no; stream_id++)
		{
			for (flash_channel_ID_type channel_id = 0; channel_id < stream_channel_ids[stream_id].size(); channel_id++) {
				for (flash_chip_ID_type chip_id = 0; chip_id < stream_chip_ids[stream_id].size(); chip_id++) {
					for (flash_die_ID_type die_id = 0; die_id < stream_die_ids[stream_id].size(); die_id++) {
						for (flash_plane_ID_type plane_id = 0; plane_id < stream_plane_ids[stream_id].size(); plane_id++) {
							if (!(stream_channel_ids[stream_id][channel_id] < channel_count)) {
								PRINT_ERROR("Invalid channel ID specified for I/O flow " << stream_id);
							}

							if (!(stream_chip_ids[stream_id][chip_id] < chipsPerChannel)) {
								PRINT_ERROR("Invalid chip ID specified for I/O flow " << stream_id);
							}

							if (!(stream_die_ids[stream_id][die_id] < die_no_per_chip)) {
								PRINT_ERROR("Invalid die ID specified for I/O flow " << stream_id);
							}

							if (!(stream_plane_ids[stream_id][plane_id] < plane_no_per_die)) {
								PRINT_ERROR("Invalid plane ID specified for I/O flow " << stream_id);
							}
							plane_sharers[PlaneIndex(stream_channel_ids[stream_id][channel_id], stream_chip_ids[stream_id][chip_id],
								stream_die_ids[stream_id][die_id], stream_plane_ids[stream_id][plane_id])]++;
						}
					}
				}
			}
		}

		std::vector<LHA_type> lsa_count_per_stream;
		for (unsigned int stream_id = 0; stream_id < concurrent_stream_no; stream_id++) {
			LHA_type lsa_count = 0;
			for (flash_channel_ID_type channel_id = 0; channel_id < stream_channel_ids[stream_id].size(); channel_id++) {
				for (flash_chip_ID_type chip_id = 0; chip_id < stream_chip_ids[stream_id].size(); chip_id++) {
					for (flash_die_ID_type die_id = 0; die_id < stream_die_ids[stream_id].size(); die_id++) {
						for (flash_plane_ID_type plane_id = 0; plane_id < stream_plane_ids[stream_id].size(); plane_id++) {
							lsa_count += (LHA_type)((block_no_per_plane * page_no_per_block * sector_no_per_page * (1.0 - overprovisioning_ratio) *
								1.0 / double(plane_sharers[PlaneIndex(stream_channel_ids[stream_id][channel_id], stream_chip_ids[stream_id][chip_id],
									stream_die_ids[stream_id][die_id], stream_plane_ids[stream_id][plane_id])])));
						}
					}
				}
			}
			pdas_per_flow.push_back(LHA_type(double(lsa_count) / (1.0 - overprovisioning_ratio)));
			total_pda_no += pdas_per_flow[stream_id];
			lsa_count_per_stream.push_back(lsa_count);
		}

		total_lha_no = 0;
		for (unsigned int stream_id = 0; stream_id < concurrent_stream_no; stream_id++) {
			start_lhas_per_flow.push_back(total_lha_no);
			end_lhas_per_flow.push_back(total_lha_no + lsa_count_per_stream[stream_id]);
			total_lha_no += lsa_count_per_stream[stream_id];
		}
	}

	std::size_t LogicalAddressPartition::PlaneIndex(flash_channel_ID_type channel_id, flash_chip_ID_type chip_id,
		flash_die_ID_type die_id, flash_plane_ID_type plane_id) const
	{
		return (((std::size_t)channel_id * chipsPerChannel + chip_id) * die_no_per_chip + die_id) * plane_no_per_die + plane_id;
	}

	double LogicalAddressPartition::GetShareOfPhyscialPagesInPlane(flash_channel_ID_type channel_id, flash_chip_ID_type chip_id,
		flash_die_ID_type die_id, flash_plane_ID_type plane_id) const
	{
		switch (hostinterface_type) {
			case HostInterface_Types::NVME:
				return 1.0 / double(plane_sharers[PlaneIndex(channel_id, chip_id, die_id, plane_id)]);
			case HostInterface_Types::SATA:
			default:
				break;
		}

		return 1.0;
	}

	LHA_type LogicalAddressPartition::StartLhaAvailableToFlow(stream_id_type stream_id) const
	{
		switch (hostinterface_type) {
			case HostInterface_Types::SATA:
				return start_lhas_per_flow[stream_id];
			case HostInterface_Types::NVME:
				return start_lhas_per_flow[stream_id];
			default:
				break;
		}
		PRINT_ERROR("Unknown host interface type in the address partitioning unit!")
	}

	LHA_type LogicalAddressPartition::EndLhaAvailableToFlow(stream_id_type stream_id) const
	{
		switch (hostinterface_type) {
			case HostInterface_Types::SATA:
				return end_lhas_per_flow[stream_id];
			case HostInterface_Types::NVME:
				return end_lhas_per_flow[stream_id];
			default:
				break;
		}
		PRINT_ERROR("Unknown host interface type in the address partitioning unit!")
	}

	LHA_type LogicalAddressPartition::LHACountAllocateToFlowFromHostView(stream_id_type stream_id) const
	{
		switch (hostinterface_type) {
			case HostInterface_Types::SATA:
				return (end_lhas_per_flow[stream_id] - start_lhas_per_flow[stream_id] + 1);
			case HostInterface_Types::NVME:
				return (end_lhas_per_flow[stream_id] - start_lhas_per_flow[stream_id] + 1);
			default:
				break;
		}
		PRINT_ERROR("Unknown host interface type in the address partitioning unit!")
	}

	LHA_type LogicalAddressPartition::LHACountAllocateToFlowFromDeviceView(stream_id_type stream_id) const
	{
		switch (hostinterface_type) {
			case HostInterface_Types::SATA://It is not possible to differentiate between streams inside the device when a SATA host interface is used, so all lha space is available to all streams
				return total_lha_no;
			case HostInterface_Types::NVME:
				return (end_lhas_per_flow[stream_id] - start_lhas_per_flow[stream_id] + 1);
			default:
				break;
		}
		PRINT_ERROR("Unknown host interface type in the address partitioning unit!")
	}

	PDA_type LogicalAddressPartition::PDACountAllocateToFlow(stream_id_type stream_id) const
	{
		switch (hostinterface_type) {
			case HostInterface_Types::SATA://It is not possible to differentiate between streams inside the device when a SATA host interface is used, so all lha space is available to all streams
				return total_pda_no;
			case HostInterface_Types::NVME:
				return pdas_per_flow[stream_id];
			default:
				break;
		}
		PRINT_ERROR("Unknown host interface type in the address partitioning unit!")
	}


	LogicalAddressPartition* LogicalAddressPartitioningUnit::partition = nullptr;

	void LogicalAddressPartitioningUnit::Reset()
	{
		// One owner, released here.  The previous version freed a hand-built
		// int**** with the geometry still held in statics, so a Reset with no
		// intervening initialisation would have walked a dangling pointer.
		delete partition;
		partition = nullptr;
	}

	void LogicalAddressPartitioningUnit::AllocateLogicalAddressForFlows(HostInterface_Types hostinterface_type, unsigned int concurrent_stream_no,
		unsigned int channel_count, unsigned int chipsPerChannel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
		std::vector<std::vector<flash_channel_ID_type>> stream_channel_ids, std::vector<std::vector<flash_chip_ID_type>> stream_chip_ids,
		std::vector<std::vector<flash_die_ID_type>> stream_die_ids, std::vector<std::vector<flash_plane_ID_type>> stream_plane_ids,
		unsigned int block_no_per_plane, unsigned int page_no_per_block, unsigned int sector_no_per_page, double overprovisioning_ratio)
	{
		// The first device built defines the host's address space, as before.  The
		// devices built after it no longer take their own geometry from here.
		if (partition != nullptr) {
			return;
		}

		partition = new LogicalAddressPartition(hostinterface_type, concurrent_stream_no,
			channel_count, chipsPerChannel, die_no_per_chip, plane_no_per_die,
			stream_channel_ids, stream_chip_ids, stream_die_ids, stream_plane_ids,
			block_no_per_plane, page_no_per_block, sector_no_per_page, overprovisioning_ratio);
	}

	LHA_type LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(stream_id_type stream_id)
	{
		if (partition != nullptr) {
			return partition->StartLhaAvailableToFlow(stream_id);
		}

		PRINT_ERROR("The address partitioning unit is not initialized!")
	}

	LHA_type LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(stream_id_type stream_id)
	{
		if (partition != nullptr) {
			return partition->EndLhaAvailableToFlow(stream_id);
		}
		PRINT_ERROR("The address partitioning unit is not initialized!")
	}

	LHA_type LogicalAddressPartitioningUnit::LHACountAllocateToFlowFromHostView(stream_id_type stream_id)
	{
		if (partition != nullptr) {
			return partition->LHACountAllocateToFlowFromHostView(stream_id);
		}
		PRINT_ERROR("The address partitioning unit is not initialized!")
	}

	unsigned int LogicalAddressPartitioningUnit::FlowCount() noexcept
	{
		if (partition == nullptr) {
			return 0;
		}
		return partition->FlowCount();
	}

	LHA_type LogicalAddressPartitioningUnit::GetTotalDeviceLhaCount()
	{
		if (partition == nullptr) {
			return 0;
		}
		return partition->GetTotalDeviceLhaCount();
	}
}
