#include "GCAndWLUnitZNS.h"

namespace SSD_Components
{
	GCAndWLUnitZNS::GCAndWLUnitZNS(
		const sim_object_id_type& id,
		AddressMappingUnitBase* address_mapping_unit,
		FlashBlockManagerBase* block_manager,
		TSUBase* tsu,
		NVMPHYONFI* flash_controller,
		unsigned int channel_count,
		unsigned int chipsPerChannel,
		unsigned int die_no_per_chip,
		unsigned int plane_no_per_die,
		unsigned int block_no_per_plane,
		unsigned int page_no_per_block,
		unsigned int sector_no_per_page,
		DeviceStats& device_stats)
		: GCAndWLUnitBase(id, address_mapping_unit, block_manager, tsu, flash_controller,
			GC_Block_Selection_Policy_Type::GREEDY, // Dummy value
			0.0, // gc_threshold
			false, // preemptible_gc_enabled
			0.0, // gc_hard_threshold
			channel_count, chipsPerChannel, die_no_per_chip, plane_no_per_die,
			block_no_per_plane, page_no_per_block, sector_no_per_page,
			false, // use_copyback
			0.0, // rho
			1, // max_ongoing_gc_reqs_per_plane
			false, // dynamic_wearleveling_enabled
			false, // static_wearleveling_enabled
			100, // static_wearleveling_threshold
			0, // seed
			device_stats
		)
	{
	}
}
