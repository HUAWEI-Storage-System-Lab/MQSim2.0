#ifndef GCANDWLUNITZNS_H
#define GCANDWLUNITZNS_H

#include "GCAndWLUnitBase.h"

namespace SSD_Components
{
	class GCAndWLUnitZNS : public GCAndWLUnitBase
	{
	public:
		GCAndWLUnitZNS(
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
			// This device's counters, passed to the base for the same reason.
			DeviceStats& device_stats);

		~GCAndWLUnitZNS() = default;

		bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override
		{
			return false;
		}

		void CheckGcRequired(const unsigned int, const NVM::FlashMemory::PhysicalPageAddress&) override
		{
			// No-op for ZNS: GC is host-managed
		}
	};
}

#endif // !GCANDWLUNITZNS_H
