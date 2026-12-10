#ifndef FLASHBLOCKMANAGERMULTISTREAM_H
#define FLASHBLOCKMANAGERMULTISTREAM_H

#include <list>
#include "FlashBlockManagerBase.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"

namespace SSD_Components
{
	class FlashBlockManagerMultiStream : public FlashBlockManagerBase
	{
	public:
		FlashBlockManagerMultiStream(
			GCAndWLUnitBase* gc_and_wl_unit, 
			unsigned int max_allowed_block_erase_count,
			unsigned int total_concurrent_streams_no,
			unsigned int channel_count,
			unsigned int chipsPerChannel,
			unsigned int die_no_per_chip,
			unsigned int plane_no_per_die,
			unsigned int block_no_per_plane,
			unsigned int page_no_per_block,
			// M2.2 Checkpoint 1, Task 3 -- forwarded to FlashBlockManagerBase.
			Flash_Technology_Type flash_technology = Flash_Technology_Type::QLC,
			// M2.4 Checkpoint 3 (Stage A) -- forwarded to FlashBlockManagerBase.
			bool pslc_enabled = false,
			unsigned int pslc_reservation_percent = 0,
			// M2.5 Checkpoint 4 (Stage 7) -- forwarded to FlashBlockManagerBase.
			unsigned int pslc_fold_high_watermark_percent = 100,
			unsigned int pslc_fold_low_watermark_percent = 0,
			unsigned int pslc_foldback_reserve_blocks_per_plane = 0,
			unsigned int pslc_max_erase_count = 0);
		~FlashBlockManagerMultiStream();
		void AllocateBlockPageForNonexistingUserRead(NVMTransactionFlashRD* readTransaction) override;
		bool NonexistingUserReadWouldConsumeFreeBlock(NVMTransactionFlashRD* readTransaction) override;
		void AllocateBlockPageUserWrite(NVMTransactionFlashWR* flashWriteTransaction) override;
		void AllocateBlockPageForGcWrite(NVMTransactionFlashWR* flashWriteTransaction, const NVM::FlashMemory::PhysicalPageAddress& oldAddress) override;
		void AllocatePagesAndInvalidateRemainingPreconditioning(const stream_id_type stream_id, const NVM::FlashMemory::PhysicalPageAddress& plane_address, std::vector<NVM::FlashMemory::PhysicalPageAddress>& page_addresses, const FDPPlacementIdentifierType& placement) override;
		void AllocateBlockPageForAddrTranslationWrite(NVMTransactionFlashWR* transaction, bool is_for_gc) override;
		void SealOneShotWordline(const NVMTransactionFlashWR* transaction, unsigned int oneShotBundleSize) override;
		// M2.4 Checkpoint 3 (Stage B).
		void AllocateBlockPagePslcUserWrite(NVMTransactionFlashWR* flashWriteTransaction) override;
	private:
        void initializeBookkeepingData();
        unsigned int totalConcurrentStreamsNo_;
	};
}

#endif // !FLASHBLOCKMANAGERMULTISTREAM_H
