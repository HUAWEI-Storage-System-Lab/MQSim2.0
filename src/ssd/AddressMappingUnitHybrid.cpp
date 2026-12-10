#include "AddressMappingUnitHybrid.h"

namespace SSD_Components
{
	AddressMappingUnitHybrid::AddressMappingUnitHybrid(sim_object_id_type id, FTL* ftl, NVMPHYONFI* flash_controller, FlashBlockManagerBase* block_manager,
		bool ideal_mapping_table, unsigned int concurrent_streams_no,
		unsigned int channel_count, unsigned int chipsPerChannel, unsigned int die_no_per_chip, unsigned int plane_no_in_die,
		unsigned int block_no_per_plane, unsigned int page_no_per_block, unsigned int sectors_per_page, unsigned int page_size_in_byte,
		double overprovisioning_ratio, DeviceStats& device_stats,
		CMT_Sharing_Mode sharing_mode, bool fold_out_of_range_addresses) :
		AddressMappingUnitBase(id, ftl, flash_controller, block_manager, ideal_mapping_table,
			concurrent_streams_no, channel_count, chipsPerChannel, die_no_per_chip, plane_no_in_die,
			block_no_per_plane, page_no_per_block, sectors_per_page, page_size_in_byte, overprovisioning_ratio,
			device_stats, sharing_mode, fold_out_of_range_addresses) {}
	void AddressMappingUnitHybrid::SetupTriggers() {}
	void AddressMappingUnitHybrid::StartSimulation() {}
	void AddressMappingUnitHybrid::ValidateSimulationConfig() {}
	void AddressMappingUnitHybrid::ExecuteSimulatorEvent(MQSimEngine::SimEvent*) {}

	/* This whole unit is an incomplete-by-design stub (see
	 * VerifyPreconditionedState's own comment below and the project's own
	 * SUPPORT_MATRIX -- AddressMappingUnitHybrid is unsupported), so every
	 * method below is a no-op or a fixed-value stub and genuinely does not
	 * use most of its own parameters; left unnamed rather than individually
	 * annotated. */
	void AddressMappingUnitHybrid::AllocateAddressPreconditioning(const stream_id_type, std::map<LPA_type, page_status_type>&, std::vector<double>&, const FDPPlacementIdentifierType&, int) {}
		PPA_type AddressMappingUnitHybrid::VerifyPreconditionedState(stream_id_type, LPA_type)
	{
		/* This unit does not implement preconditioning -- see the explicit
		 * rejection in FTL::PerformPrecondition -- so there is no constructed
		 * state to audit. */
		return 0;
	}

int AddressMappingUnitHybrid::LoadCMTPreconditioning(stream_id_type, LPA_type) { return 0; }
	unsigned int AddressMappingUnitHybrid::GetCmtUsage(stream_id_type) { return 0; }
	void AddressMappingUnitHybrid::AssignPpaAndDispatch(const std::list<NVMTransaction*>&) {}
	void AddressMappingUnitHybrid::GetDataMappingInfoForGc(const stream_id_type, const LPA_type, PPA_type&, page_status_type&) {}
	void AddressMappingUnitHybrid::GetTranslationMappingInfoForGc(const stream_id_type, const MVPN_type, MPPN_type&, sim_time_type&) {}

	PPA_type AddressMappingUnitHybrid::onlineCreateEntryForReads(NVMTransactionFlashRD*) { return 0; }

	bool AddressMappingUnitHybrid::queryCmt(NVMTransactionFlash*) { return true; }


	LPA_type AddressMappingUnitHybrid::GetAvailableLogicalPageNo(stream_id_type)
	{
		return 0;
	}

	void AddressMappingUnitHybrid::StoreMappingTableOnFlashAtStart() {}
	void AddressMappingUnitHybrid::AllocateNewPageForGc(NVMTransactionFlashWR*, bool) {}
	void AddressMappingUnitHybrid::SetBarrierForAccessingPhysicalBlock(const NVM::FlashMemory::PhysicalPageAddress&) {}
	void AddressMappingUnitHybrid::SetBarrierForAccessingLpa(stream_id_type, LPA_type) {}
	void AddressMappingUnitHybrid::RemoveBarrierForAccessingLpa(stream_id_type, LPA_type) {}
	void AddressMappingUnitHybrid::SetBarrierForAccessingMvpn(stream_id_type, MVPN_type) {}
	void AddressMappingUnitHybrid::RemoveBarrierForAccessingMvpn(stream_id_type, MVPN_type) {}
	bool AddressMappingUnitHybrid::isLpaLockedForGc(stream_id_type, LPA_type) { return false; }
	bool AddressMappingUnitHybrid::isMvpnLockedForGc(stream_id_type, MVPN_type) { return false; }
	void AddressMappingUnitHybrid::manageUserTransactionFacingBarrier(NVMTransactionFlash*) {}
	void AddressMappingUnitHybrid::manageMappingTransactionFacingBarrier(stream_id_type, MVPN_type, bool) {}
	void AddressMappingUnitHybrid::StartServicingWritesForOverfullPlane(const NVM::FlashMemory::PhysicalPageAddress) {}
	bool AddressMappingUnitHybrid::HasOverfullPendingTransactions(const NVM::FlashMemory::PhysicalPageAddress&) const { return false; }
	std::pair<size_t, size_t> AddressMappingUnitHybrid::OverfullPendingTransactionCounts(const NVM::FlashMemory::PhysicalPageAddress&) const { return {0, 0}; }
	size_t AddressMappingUnitHybrid::TotalBarrierAndCmtWaiterCount() const { return 0; }
}