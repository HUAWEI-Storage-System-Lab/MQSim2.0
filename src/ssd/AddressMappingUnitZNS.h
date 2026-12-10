#ifndef ADDRESSMAPPINGUNITZNS_H
#define ADDRESSMAPPINGUNITZNS_H

#include "AddressMappingUnitBase.h"
#include "ZNSConfig.h"
#include "ZoneManager.h"
#include "FlashBlockManagerZNS.h"
#include <map>
#include <list>

namespace SSD_Components
{
	class AddressMappingUnitZNS : public AddressMappingUnitBase
	{
	public:
		/* ZNS: space is reclaimed by zone reset, not by invalidating a page mapping, so it REFUSES the command
		 * rather than accepting it and doing nothing. See AddressMappingUnitBase::InvalidateLpa. */
		void InvalidateLpa(const stream_id_type stream_id, const LPA_type lpa) override
		{
			(void)stream_id; (void)lpa;
			PRINT_ERROR("a host deallocate (TRIM) reached ZNS, a mapping unit that does not "
				"implement logical deallocation. Reclamation here is not page invalidation, so the "
				"command is refused instead of being silently ignored.")
		}
		AddressMappingUnitZNS(
			const sim_object_id_type& id,
			FTL* ftl,
			NVMPHYONFI* FlashController,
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
			const ZNSConfig* zns_config,
			// This device's counters, passed to the base for the same reason.
			DeviceStats& device_stats,
			CMT_Sharing_Mode sharing_mode = CMT_Sharing_Mode::SHARED,
			bool fold_large_addresses = true);

		~AddressMappingUnitZNS() override;

		void SetZoneManager(ZoneManager* zm) noexcept { zone_manager_ = zm; }

		// Zone accounting from the last VerifyPreconditionedState, for the result
		// the enclosure and the standalone FTL both report.
		unsigned int PreconditionedZonesWritten() const noexcept { return last_zones_written_; }
		unsigned int PreconditionedZonesPartiallyWritten() const noexcept { return last_zones_partially_written_; }

		void ReportPreconditionedZones(unsigned int& zones_written,
			unsigned int& zones_partially_written) const override
		{
			zones_written = last_zones_written_;
			zones_partially_written = last_zones_partially_written_;
		}

		void AllocateAddressPreconditioning(const stream_id_type stream_id, std::map<LPA_type, page_status_type>& lpa_list, std::vector<double>& steady_state_distribution, const FDPPlacementIdentifierType& placement, int preconditioning_seed) override;
		/* N-21 closed in Stage 6B.11.  ZNS preconditioning places whole zones. */
		bool SupportsPreconditioning() const override { return true; }
		bool UsesGlobalLogicalAddressSpace() const override { return true; }
		LPA_type PreconditioningUnitPages() const override
		{
			return (LPA_type)(zns_config_->ZoneCapacitySectors() / sector_no_per_page);
		}
		/* The host-visible LBA stride between zones (ZoneSizeSectors(), a
		 * power-of-two >= ZoneCapacitySectors()) -- distinct from
		 * PreconditioningUnitPages() (capacity) whenever a zone's capacity is
		 * not itself already a power of two. FlashBlockManagerZNS::
		 * getAddressFromLPA recovers zone_id as lpa / (ZoneSizeSectors() /
		 * sector_no_per_page); preconditioning's own zone placement must use
		 * the identical stride to stay consistent with it. */
		LPA_type PreconditioningUnitStridePages() const override
		{
			return (LPA_type)(zns_config_->ZoneSizeSectors() / sector_no_per_page);
		}
		PPA_type VerifyPreconditionedState(stream_id_type stream_id, LPA_type expected_mapped_pages) override;
		int LoadCMTPreconditioning(stream_id_type stream_id, LPA_type lpa) override;
		void StoreMappingTableOnFlashAtStart() override;
		unsigned int GetCmtUsage(stream_id_type stream_id) override;
		LPA_type GetAvailableLogicalPageNo(stream_id_type stream_id) override;

		void StartSimulation() override {}
		void ValidateSimulationConfig() override {}
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}

		void AssignPpaAndDispatch(const std::list<NVMTransaction*>& transactionList) override;
		void GetDataMappingInfoForGc(const stream_id_type stream_id, const LPA_type lpa, PPA_type& ppa, page_status_type& page_state) override;
		void GetTranslationMappingInfoForGc(const stream_id_type stream_id, const MVPN_type mvpn, MPPN_type& mppa, sim_time_type& timestamp) override;
		void AllocateNewPageForGc(NVMTransactionFlashWR* transaction, bool is_translation_page) override;

		void SetBarrierForAccessingPhysicalBlock(const NVM::FlashMemory::PhysicalPageAddress& block_address) override;
		void SetBarrierForAccessingLpa(const stream_id_type stream_id, const LPA_type lpa) override;
		void SetBarrierForAccessingMvpn(const stream_id_type stream_id, const MVPN_type mvpn) override;
		void RemoveBarrierForAccessingLpa(const stream_id_type stream_id, const LPA_type lpa) override;
		void RemoveBarrierForAccessingMvpn(const stream_id_type stream_id, const MVPN_type mvpn) override;
		void StartServicingWritesForOverfullPlane(const NVM::FlashMemory::PhysicalPageAddress plane_address) override;
		bool HasOverfullPendingTransactions(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const override;
		std::pair<size_t, size_t> OverfullPendingTransactionCounts(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const override;
		size_t TotalBarrierAndCmtWaiterCount() const override;

	protected:
		bool queryCmt(NVMTransactionFlash* transaction) override;
		PPA_type onlineCreateEntryForReads(NVMTransactionFlashRD* readTransaction) override;
		void manageUserTransactionFacingBarrier(NVMTransactionFlash* transaction) override;
		void manageMappingTransactionFacingBarrier(stream_id_type stream_id, MVPN_type mvpn, bool read) override;
		bool isLpaLockedForGc(stream_id_type stream_id, LPA_type lpa) override;
		bool isMvpnLockedForGc(stream_id_type stream_id, MVPN_type mvpn) override;

	private:
		// Deferred physical erase backpressure: a write that needs a
		// fresh block but found the destination plane's Free_block_pool empty
		// is parked here (keyed by that plane) instead of crashing or
		// overcommitting, and is redispatched, in order, by
		// StartServicingWritesForOverfullPlane once that exact plane's next
		// erase completion returns a block to the pool -- the same existing
		// hook GCAndWLUnitBase::handleTransactionServicedSignalFromPHY already
		// calls unconditionally after every completed erase, conventional GC
		// or ZNS alike.
		static uint64_t PlaneKeyOf(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
		{
			return (static_cast<uint64_t>(plane_address.ChannelID) << 48)
				| (static_cast<uint64_t>(plane_address.ChipID) << 32)
				| (static_cast<uint64_t>(plane_address.DieID) << 16)
				| static_cast<uint64_t>(plane_address.PlaneID);
		}
		// Returns true if `tr` was dispatched to the TSU; false if it was
		// parked in deferred_writes_by_plane_ instead (always a WRITE that
		// needed a fresh block that was not yet available -- ZNS never defers
		// a read, see AllocateBlockPageForNonexistingUserRead's
		// allow_dynamic_allocation=false contract). Caller must already be
		// inside a PrepareForTransactionSubmit()/Schedule() bracket.
		bool DispatchOrDeferTransaction(NVMTransaction* tr);
		std::map<uint64_t, std::list<NVMTransaction*>> deferred_writes_by_plane_;

		/* GLOBAL ADDRESS CORRECTNESS (Option A).  The one place this stream's
		 * own global zone range [zone_lo, zone_hi) is recovered from its XML
		 * configuration -- mirrors ZoneManager::considerFlowPartitionForUserRange's
		 * already-established HostParameterSet::IO_Flow_Definitions lookup
		 * exactly, so this introduces no new per-stream state, only a second,
		 * narrowly-scoped reader of state that already has exactly one owner.
		 * Returns false (leaving zone_lo/zone_hi untouched) when stream_id
		 * cannot be resolved to a ZNS flow definition -- e.g. a unit test that
		 * exercises this class without going through the full HostSystem/
		 * IOFlow construction path -- so every caller must have a defined,
		 * documented fallback for that case. */
		bool GetStreamGlobalZoneRange(stream_id_type stream_id, LPA_type& zone_lo, LPA_type& zone_hi) const;

		const ZNSConfig* zns_config_;
		ZoneManager* zone_manager_{ nullptr };
		// Pages preconditioning claims to have placed, per stream, so
		// VerifyPreconditionedState can audit the claim against the zone pointers
		// rather than trusting it.
		std::map<stream_id_type, LPA_type> preconditioned_pages_;
		unsigned int last_zones_written_{ 0 };
		unsigned int last_zones_partially_written_{ 0 };
	};
}

#endif // !ADDRESSMAPPINGUNITZNS_H
