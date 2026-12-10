#ifndef ADDRESSMAPPINGUNITHYBRID_H
#define ADDRESSMAPPINGUNITHYBRID_H

#include "AddressMappingUnitBase.h"

namespace SSD_Components
{
	class AddressMappingUnitHybrid : public AddressMappingUnitBase
	{
	public:
		/* the hybrid mapping unit, which has no page-level invalidation path, so it REFUSES the command
		 * rather than accepting it and doing nothing. See AddressMappingUnitBase::InvalidateLpa. */
		void InvalidateLpa(const stream_id_type stream_id, const LPA_type lpa) override
		{
			(void)stream_id; (void)lpa;
			PRINT_ERROR("a host deallocate (TRIM) reached the hybrid mapping unit, a mapping unit that does not "
				"implement logical deallocation. Reclamation here is not page invalidation, so the "
				"command is refused instead of being silently ignored.")
		}
		AddressMappingUnitHybrid(sim_object_id_type id, FTL* ftl, NVMPHYONFI* flash_controller, FlashBlockManagerBase* block_manager,
			bool ideal_mapping_table, unsigned int ConcurrentStreamNo,
			unsigned int ChannelCount, unsigned int chipsPerChannel, unsigned int DieNoPerChip, unsigned int PlaneNoPerDie,
			unsigned int Block_no_per_plane, unsigned int Page_no_per_block, unsigned int SectorsPerPage, unsigned int PageSizeInBytes,
			double Overprovisioning_ratio, DeviceStats& device_stats,
			CMT_Sharing_Mode sharing_mode = CMT_Sharing_Mode::SHARED, bool fold_large_addresses = true);
		void SetupTriggers() override;
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;

		void AllocateAddressPreconditioning(const stream_id_type stream_id, std::map<LPA_type, page_status_type>& lpa_list, std::vector<double>& steady_state_distribution, const FDPPlacementIdentifierType& placement, int preconditioning_seed) override;
		// Every preconditioning entry point in this unit is an empty body (N-21).
		bool SupportsPreconditioning() const override { return false; }
		PPA_type VerifyPreconditionedState(stream_id_type stream_id, LPA_type expected_mapped_pages) override;
		int LoadCMTPreconditioning(stream_id_type stream_id, LPA_type lpa) override;



        unsigned int GetCmtUsage(stream_id_type stream_id) override;


        void AssignPpaAndDispatch(const std::list<NVMTransaction*>& transactionList) override;



		void GetDataMappingInfoForGc(const stream_id_type stream_id, const LPA_type lpa, PPA_type& ppa, page_status_type& page_state) override;
		void GetTranslationMappingInfoForGc(const stream_id_type stream_id, const MVPN_type mvpn, MPPN_type& mppa, sim_time_type& timestamp) override;
		void AllocateNewPageForGc(NVMTransactionFlashWR* transaction, bool is_translation_page) override;

		void StoreMappingTableOnFlashAtStart() override;
		LPA_type GetAvailableLogicalPageNo(stream_id_type stream_id) override;

		void SetBarrierForAccessingPhysicalBlock(const NVM::FlashMemory::PhysicalPageAddress& block_address) override;
		void SetBarrierForAccessingLpa(stream_id_type stream_id, LPA_type lpa) override;
		void SetBarrierForAccessingMvpn(stream_id_type stream_id, MVPN_type mpvn) override;
		void RemoveBarrierForAccessingLpa(stream_id_type stream_id, LPA_type lpa) override;
		void RemoveBarrierForAccessingMvpn(stream_id_type stream_id, MVPN_type mpvn) override;
		void StartServicingWritesForOverfullPlane(const NVM::FlashMemory::PhysicalPageAddress plane_address) override;
		bool HasOverfullPendingTransactions(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const override;
		std::pair<size_t, size_t> OverfullPendingTransactionCounts(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const override;
		size_t TotalBarrierAndCmtWaiterCount() const override;
	private:
		bool queryCmt(NVMTransactionFlash* transaction) override;
		PPA_type onlineCreateEntryForReads(NVMTransactionFlashRD* readTransaction) override;
		void manageUserTransactionFacingBarrier(NVMTransactionFlash* transaction) override;
		void manageMappingTransactionFacingBarrier(stream_id_type stream_id, MVPN_type mvpn, bool read) override;
		bool isLpaLockedForGc(stream_id_type stream_id, LPA_type lpa) override;
		bool isMvpnLockedForGc(stream_id_type stream_id, MVPN_type mvpn) override;
	};
}

#endif // !ADDRESSMAPPINGUNITHYBRID_H
