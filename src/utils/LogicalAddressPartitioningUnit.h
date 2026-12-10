#ifndef LOGICALADDRESSPARTITIONINGUNIT_H
#define LOGICALADDRESSPARTITIONINGUNIT_H

#include <vector>
#include "../ssd/SSD_Defs.h"
#include "../ssd/Host_Interface_Defs.h"

/* MQSim requires the logical address space of the SSD device to be partitioned among the concurrent flows.
In fact, two different storage traces may access the same logical address, but this logical address
should not be assumed to be identical when the traces are executed together.
*/

namespace Utils
{
	// How one device's flash is divided among the I/O flows that use it.
	//
	// Everything here is derived from a single device's geometry - its channels,
	// chips, dies and planes, the blocks and pages inside a plane, and which of
	// those planes each flow was assigned - so one of these describes one device
	// and nothing else.  It is computed once, at construction, and never changes
	// afterwards.
	//
	// It used to exist only as the class-static state of
	// LogicalAddressPartitioningUnit below.  StorageSubsystemBuilder::buildSSDDevice
	// calls that unit once per device, in the loop over SSD_Device_Count, and the
	// call returns immediately if it has already run: so the first device built
	// decided the partitioning, and every later device's address mapping unit
	// sized its mapping domains and read its per-plane share from the *first*
	// device's geometry.  Identical geometry hid it; different geometry would not
	// have.
	class LogicalAddressPartition
	{
	public:
		LogicalAddressPartition(HostInterface_Types hostinterface_type, unsigned int concurrent_stream_no,
			unsigned int channel_count, unsigned int chipsPerChannel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
			const std::vector<std::vector<flash_channel_ID_type>>& stream_channel_ids,
			const std::vector<std::vector<flash_chip_ID_type>>& stream_chip_ids,
			const std::vector<std::vector<flash_die_ID_type>>& stream_die_ids,
			const std::vector<std::vector<flash_plane_ID_type>>& stream_plane_ids,
			unsigned int block_no_per_plane, unsigned int page_no_per_block, unsigned int sector_no_per_page,
			double overprovisioning_ratio);

		// The share of one plane's physical pages that belongs to a flow, i.e. the
		// reciprocal of the number of flows this device assigned that plane to.
		double GetShareOfPhyscialPagesInPlane(flash_channel_ID_type channel_id, flash_chip_ID_type chip_id,
			flash_die_ID_type die_id, flash_plane_ID_type plane_id) const;

		LHA_type StartLhaAvailableToFlow(stream_id_type stream_id) const;
		LHA_type EndLhaAvailableToFlow(stream_id_type stream_id) const;
		LHA_type LHACountAllocateToFlowFromHostView(stream_id_type stream_id) const;
		LHA_type LHACountAllocateToFlowFromDeviceView(stream_id_type stream_id) const;
		PDA_type PDACountAllocateToFlow(stream_id_type stream_id) const;
		LHA_type GetTotalDeviceLhaCount() const noexcept { return total_lha_no; }
		unsigned int FlowCount() const noexcept { return (unsigned int)start_lhas_per_flow.size(); }

	private:
		// Flat index into `plane_sharers`, which holds one entry per plane of this
		// device in channel-major order.
		std::size_t PlaneIndex(flash_channel_ID_type channel_id, flash_chip_ID_type chip_id,
			flash_die_ID_type die_id, flash_plane_ID_type plane_id) const;

		HostInterface_Types hostinterface_type;
		unsigned int chipsPerChannel;
		unsigned int die_no_per_chip;
		unsigned int plane_no_per_die;
		// How many flows were assigned each plane.  One flat allocation owned by
		// the vector, in place of the `int****` the static version allocated by
		// hand and freed in Reset().
		std::vector<unsigned int> plane_sharers;
		std::vector<LHA_type> pdas_per_flow;
		std::vector<LHA_type> start_lhas_per_flow;
		std::vector<LHA_type> end_lhas_per_flow;
		LHA_type total_pda_no;
		LHA_type total_lha_no;
	};

	// The host's view of the logical address space: which range of logical
	// addresses belongs to each I/O flow.  There is one host in a simulation, so
	// this stays a single process-wide partition - the first device built defines
	// it, as it always has.
	//
	// It no longer answers per-device questions.  The two it used to answer -
	// PDACountAllocateToFlow and LHACountAllocateToFlowFromDeviceView, which size
	// a mapping domain, and GetShareOfPhyscialPagesInPlane - are on
	// LogicalAddressPartition above, and each address mapping unit owns one built
	// from its own device's geometry.
	class LogicalAddressPartitioningUnit
	{
	public:
		static void Reset();
		static void AllocateLogicalAddressForFlows(HostInterface_Types hostinterface_type, unsigned int concurrent_stream_no,
			unsigned int channel_count, unsigned int chipsPerChannel, unsigned int die_no_per_chip, unsigned int plane_no_per_die,
			std::vector<std::vector<flash_channel_ID_type>> stream_channel_ids, std::vector<std::vector<flash_chip_ID_type>> stream_chip_ids,
			std::vector<std::vector<flash_die_ID_type>> stream_die_ids, std::vector<std::vector<flash_plane_ID_type>> stream_plane_ids,
			unsigned int block_no_per_plane, unsigned int page_no_per_block, unsigned int sector_no_per_page, double overprovisioning_ratio);
		static LHA_type StartLhaAvailableToFlow(stream_id_type stream_id);
		static LHA_type EndLhaAvailableToFlow(stream_id_type stream_id);
		static LHA_type LHACountAllocateToFlowFromHostView(stream_id_type stream_id);
		static LHA_type GetTotalDeviceLhaCount();
		static bool IsInitialized() noexcept { return partition != nullptr; }
		static unsigned int FlowCount() noexcept;
	private:
		// Null until the first device is built, and again after Reset().
		static LogicalAddressPartition* partition;
	};
}

#endif // !LOGICALADDRESSPARTITIONINGUNIT_H
