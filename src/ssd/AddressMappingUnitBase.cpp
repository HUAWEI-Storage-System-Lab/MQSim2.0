#include "FTL.h"
#include "AddressMappingUnitBase.h"
#include "NVMPHYONFINVDDR2.h"
#include "FlashBlockManagerBase.h"
#include "PslcCapacityModel.h"

namespace SSD_Components
{
	AddressMappingUnitBase::AddressMappingUnitBase(
            const sim_object_id_type& id,
            FTL* ftl,
            NVMPHYONFI* flash_controller,
            FlashBlockManagerBase* block_manager,
            bool ideal_mapping_table,
            unsigned int no_of_input_streams,
            unsigned int ChannelCount,
            unsigned int chipsPerChannel,
            unsigned int DieNoPerChip,
            unsigned int PlaneNoPerDie,
            unsigned int Block_no_per_plane,
            unsigned int Page_no_per_block,
            unsigned int SectorsPerPage,
            unsigned int PageSizeInBytes,
            double Overprovisioning_ratio,
            DeviceStats& device_stats,
            CMT_Sharing_Mode sharing_mode,
            bool fold_large_addresses,
            bool pslc_enabled,
            unsigned int pslc_reservation_percent,
            Flash_Technology_Type flash_technology)
            : SimObject(id),
              _ftl(ftl),
              device_stats_(device_stats),
              flash_controller(flash_controller),
              block_manager(block_manager),
              sharing_mode(sharing_mode),
              _idealMappingTable(ideal_mapping_table),
              no_of_input_streams(no_of_input_streams),
              _channelCount(ChannelCount),
              _chipsPerChannel(chipsPerChannel),
              _diesPerChip(DieNoPerChip),
              _planesPerDie(PlaneNoPerDie),
              _blocksPerPlane(Block_no_per_plane),
              _pagesPerBlock(Page_no_per_block),
              sector_no_per_page(SectorsPerPage),
              page_size_in_byte(PageSizeInBytes),
              overprovisioning_ratio(Overprovisioning_ratio),
              pslc_enabled_(pslc_enabled),
              pslc_reservation_percent_(pslc_reservation_percent),
              fold_large_addresses(fold_large_addresses),
              mapping_table_stored_on_flash(false)
	{
		page_no_per_plane = _pagesPerBlock * _blocksPerPlane;
		page_no_per_die = page_no_per_plane * _planesPerDie;
		page_no_per_chip = page_no_per_die * _diesPerChip;
		page_no_per_channel = page_no_per_chip * chipsPerChannel;
		// Physical address-space accounting (page_no_per_plane/die/chip/channel,
		// total_physical_pages_no -- consulted by ppaToAddress/addressToPpa) is
		// computed exactly as before, from Page_no_per_block device-wide,
		// UNCONDITIONALLY. It must never be derived from pSLC's reduced
		// effective capacity -- see docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md
		// Sec 2.2a's guardrail. Only the HOST-VISIBLE capacity below is pSLC-aware.
		total_physical_pages_no = page_no_per_channel * ChannelCount;

		if (pslc_enabled_) {
			const unsigned int plane_count = ChannelCount * chipsPerChannel * DieNoPerChip * PlaneNoPerDie;
			const PslcCapacity::EffectiveCapacity cap = PslcCapacity::ComputeEffectiveCapacity(
				Block_no_per_plane, Page_no_per_block, plane_count, pslc_reservation_percent_,
				flash_technology, overprovisioning_ratio);
			pslc_reserved_blocks_per_plane_ = cap.reservedBlocksPerPlane;
			total_logical_pages_no = (unsigned int)cap.hostVisibleLogicalPages;
		} else {
			// Byte-identical to the pre-pSLC formula: reservedBlocksPerPlane is
			// implicitly 0 in this branch (no EffectiveCapacity is even computed),
			// so there is no new rounding or precision path for any existing
			// configuration to drift through.
			total_logical_pages_no = (unsigned int)((double)total_physical_pages_no * (1 - overprovisioning_ratio));
		}
		max_logical_sector_address = (LHA_type)(SectorsPerPage * total_logical_pages_no - 1);
	}

	AddressMappingUnitBase::~AddressMappingUnitBase()
	{
	}
}