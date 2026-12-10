#ifndef FLASHBLOCKMANAGERZNS_H
#define FLASHBLOCKMANAGERZNS_H

#include "FlashBlockManagerBase.h"
#include "ZNSConfig.h"
#include <vector>

namespace SSD_Components
{
	class FlashBlockManagerZNS : public FlashBlockManagerBase
	{
	public:
		FlashBlockManagerZNS(
			GCAndWLUnitBase* gc_and_wl_unit,
			unsigned int max_allowed_block_erase_count,
			unsigned int channel_count,
			unsigned int chipsPerChannel,
			unsigned int die_no_per_chip,
			unsigned int plane_no_per_die,
			unsigned int block_no_per_plane,
			unsigned int page_no_per_block,
			const ZNSConfig* zns_config,
			// M2.2 Checkpoint 1, Task 3 -- forwarded to FlashBlockManagerBase.
			// D6 makes pSLC+ZNS mutually exclusive, so PSLC mode is never
			// reached here regardless of this value; threaded through anyway
			// so ZNS carries no hidden QLC assumption of its own.
			Flash_Technology_Type flash_technology = Flash_Technology_Type::QLC);
		~FlashBlockManagerZNS() override;

		void AllocateBlockPageForNonexistingUserRead(NVMTransactionFlashRD* readTransaction) override;
		void AllocateBlockPageUserWrite(NVMTransactionFlashWR* flashWriteTransaction) override;
		void AllocateBlockPageForGcWrite(NVMTransactionFlashWR* flashWriteTransaction, const NVM::FlashMemory::PhysicalPageAddress& oldAddress) override;
		void AllocateBlockPageForAddrTranslationWrite(NVMTransactionFlashWR* transaction, bool is_for_gc) override;
		void AllocatePagesAndInvalidateRemainingPreconditioning(const stream_id_type stream_id, const NVM::FlashMemory::PhysicalPageAddress& plane_address, std::vector<NVM::FlashMemory::PhysicalPageAddress>& page_addresses, const FDPPlacementIdentifierType& placement) override;
		void SealOneShotWordline(const NVMTransactionFlashWR* transaction, unsigned int one_shot_bundle_size) override;

		void ResetZone(unsigned int zone_id);

		// Deferred physical erase: true if `lpa`'s write can be
		// admitted right now -- either its block is already allocated, or a
		// fresh one is needed and the destination plane's Free_block_pool has
		// one to give. `out_plane_address` is always set to the physical
		// plane this LPA resolves to (regardless of the answer), so a caller
		// that gets `false` back knows which plane's erase completion to wait
		// for, without redoing the zone/plane decode itself.
		bool CanAdmitWrite(LPA_type lpa, NVM::FlashMemory::PhysicalPageAddress& out_plane_address);

		// Preconditioning realization for a single logical page.  This is the same
		// physical work AllocateBlockPageUserWrite does -- resolve the zone-striped
		// address, allocate the backing block on first touch, advance the block write
		// index and the plane's free/valid counts -- with one deliberate omission:
		// programTransactionIssued() is NOT called.  That counter tracks a program
		// that is in flight and will later be retired by a completion; preconditioning
		// has no transaction and no completion, so bumping it would leave the plane
		// permanently believing a program is outstanding.
		void PreconditionPage(LPA_type lpa);

	private:
		void initializeBookkeepingData();

		const ZNSConfig* zns_config_;

		// Map [zone_id][plane_index][block_index_in_zone] -> flash_block_ID_type
		std::vector<std::vector<std::vector<flash_block_ID_type>>> zone_block_map_;

		// allow_dynamic_allocation=false (P2-R3.4d.4): a read must never allocate
		// a physical block. getAddressFromLPA's only caller that may legitimately
		// need to is AllocateBlockPageUserWrite and PreconditionPage, both of
		// which keep the default (true). AllocateBlockPageForNonexistingUserRead
		// passes false; a read whose block-map entry is still 0xFFFFFFFF then
		// fails deterministically (PRINT_ERROR, this codebase's established
		// convention for every other ZNS admission/bounds violation) instead of
		// fabricating a mapping and consuming free NAND capacity.
		NVM::FlashMemory::PhysicalPageAddress getAddressFromLPA(LPA_type lpa, unsigned int& block_index_in_zone,
			bool allow_dynamic_allocation = true);

		// The LPA -> (zone_id, plane_index, block_index_in_zone, physical
		// plane address) decode and bounds-checking shared by getAddressFromLPA
		// (which additionally resolves/allocates the block_id) and
		// CanAdmitWrite (which only needs to know whether one is already
		// allocated, never allocates or mutates anything). Extracted so the
		// two can never independently diverge on this decode, the same reason
		// decodePhysicalAddress below is itself already shared.
		NVM::FlashMemory::PhysicalPageAddress resolveZoneLocation(LPA_type lpa, unsigned int& zone_id,
			unsigned int& plane_index, unsigned int& block_index_in_zone) const;

		// Single shared decode from (zone_id, intra-group plane_index) to a
		// physical channel/chip/die/plane -- used by BOTH getAddressFromLPA
		// (address resolution/allocation) and ResetZone (block reclamation), so
		// the two can never independently diverge on which physical group a
		// zone belongs to. Delegates "which group" to
		// ZNSConfig::GroupBaseForZone (the single source of truth for that
		// question) and adds the existing, unchanged intra-group stripe
		// decode on top. plane_index must already be in [0, stripe_channels *
		// stripe_chips * stripe_dies * stripe_planes) -- the same intra-group
		// range zone_block_map_'s own second dimension uses.
		NVM::FlashMemory::PhysicalPageAddress decodePhysicalAddress(unsigned int zone_id, unsigned int plane_index) const;
	};
}

#endif // !FLASHBLOCKMANAGERZNS_H
