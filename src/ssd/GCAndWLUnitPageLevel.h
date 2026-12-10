#ifndef GCANDWLUNITPAGELEVEL_H
#define GCANDWLUNITPAGELEVEL_H

#include "GCAndWLUnitBase.h"
#include "NVMPHYONFI.h"
#include "../utils/RandomGenerator.h"
#include <queue>


namespace SSD_Components
{
	class GCAndWLUnitPageLevel : public GCAndWLUnitBase
	{
	public:
		GCAndWLUnitPageLevel(
                const sim_object_id_type& id,
                AddressMappingUnitBase* address_mapping_unit,
                FlashBlockManagerBase* block_manager,
                TSUBase* tsu,
                NVMPHYONFI* flash_controller,
                GC_Block_Selection_Policy_Type block_selection_policy,
                double gc_threshold,
                bool preemptible_gc_enabled,
                double gc_hard_threshold,
                unsigned int channel_count,
                unsigned int chipsPerChannel,
                unsigned int die_no_per_chip,
                unsigned int plane_no_per_die,
                unsigned int block_no_per_plane,
                unsigned int page_no_per_block,
                unsigned int sectors_per_page,
                bool use_copyback,
                double rho,
                // This device's counters.  A garbage collection or wear levelling
                // execution belongs to the device whose blocks it moved, so the unit
                // records into the counters of the device it serves.
                DeviceStats& device_stats,
                unsigned int max_ongoing_gc_reqs_per_plane = 10,
                bool dynamic_wearleveling_enabled = true,
                bool static_wearleveling_enabled = true,
                unsigned int static_wearleveling_threshold = 100,
                int seed = 432);

		/*This function is used for implementing preemptible GC execution. If for a flash chip the free block
		* pool becomes close to empty, then the GC requests for that flash chip should be prioritized and
		* GC should go on in non-preemptible mode.*/
		bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*);

		void CheckGcRequired(const unsigned int free_block_pool_size, const NVM::FlashMemory::PhysicalPageAddress& plane_address);
	private:
		/* Confirmed dead -- never appears in this class's own
		 * constructor's init list (left permanently uninitialized) and
		 * never read anywhere; the constructor's own `flash_controller`
		 * parameter is correctly forwarded to the GCAndWLUnitBase base
		 * class instead, which has its own, actually-used member of the
		 * same name. */
	};
}
#endif // !GCANDWLUNITPAGELEVEL_H
