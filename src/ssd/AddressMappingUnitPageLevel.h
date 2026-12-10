#ifndef ADDRESSMAPPINGUNITPAGELEVEL_H
#define ADDRESSMAPPINGUNITPAGELEVEL_H

#include <unordered_map>
#include <map>
#include <queue>
#include <set>
#include <list>
#include "AddressMappingUnitBase.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "FlashBlockManagerBase.h"
#include "SSD_Defs.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"

namespace SSD_Components
{
#define MAKE_TABLE_INDEX(LPN,STREAM)

	enum class CMTEntryStatus {FREE, WAITING, VALID};

	/* N-62.  What `requestMappingEntry` was able to do for the caller.  It used to
	 * be a bool, which could not distinguish "your mapping fetch is in flight" from
	 * "there is no CMT slot to start a fetch with" -- two different dependencies,
	 * woken by two different events. */
	enum class MappingEntryRequestResult
	{
		MAPPING_ACCESSIBLE,      //the mapping is resident now; translate immediately
		FETCH_IN_FLIGHT,         //a reservation exists and its mapping page is being read
		NO_EVICTABLE_CMT_SLOT    //every slot is a reservation whose fetch is still in flight
	};

	struct GTDEntryType //Entry type for the Global Translation Directory
	{
		MPPN_type MPPN;
		data_timestamp_type TimeStamp;
		uint16_t reclaimGroupId = FDPPlacementIdentifierType::INVALID_VALUE;
		uint16_t reclaimUnitId = FDPPlacementIdentifierType::INVALID_VALUE;
	};

	struct CMTSlotType
	{
		PPA_type PPA;
		unsigned long long WrittenStateBitmap;
		bool Dirty;
		CMTEntryStatus Status;
		std::list<std::pair<LPA_type, CMTSlotType*>>::iterator listPtr;//used for fast implementation of LRU
		stream_id_type Stream_id;
		uint16_t reclaimGroupId = FDPPlacementIdentifierType::INVALID_VALUE;
		uint16_t reclaimUnitId = FDPPlacementIdentifierType::INVALID_VALUE;
	};

	struct GMTEntryType//Entry type for the Global Mapping Table
	{
		PPA_type PPA;
		uint64_t WrittenStateBitmap;
		data_timestamp_type TimeStamp;
		uint16_t reclaimGroupId = FDPPlacementIdentifierType::INVALID_VALUE;
		uint16_t reclaimUnitId = FDPPlacementIdentifierType::INVALID_VALUE;
	};
	
	class CachedMappingTable
	{
	public:
		CachedMappingTable(unsigned int capacity);
		~CachedMappingTable();
		bool Exists(const stream_id_type streamID, const LPA_type lpa);
		PPA_type RetrievePpa(const stream_id_type streamID, const LPA_type lpa);
		void UpdateMappingInfo(const stream_id_type streamID, const LPA_type lpa, const PPA_type ppa, const page_status_type pageWriteState, uint16_t reclaimGroupId, uint16_t reclaimUnitId);
		void InsertNewMappingInfo(const stream_id_type streamID, const LPA_type lpa, const PPA_type ppa, const unsigned long long pageWriteState, uint16_t reclaimGroupId, uint16_t reclaimUnitId);
		page_status_type GetBitmapVectorOfWrittenSectors(const stream_id_type streamID, const LPA_type lpa);

		bool IsSlotReservedForLpnAndWaiting(const stream_id_type streamID, const LPA_type lpa);
		bool CheckFreeSlotAvailability();
		void ReserveSlotForLpn(const stream_id_type streamID, const LPA_type lpa);

		/* N-62.  Evicts the least-recently-used entry that is NOT a WAITING
		 * reservation, and reports whether it found one.  Returns false, with no
		 * side effect of any kind, when every entry is WAITING. */
		bool EvictOneSlot(LPA_type& lpa, CMTSlotType& evictedItem);
		bool HasEvictableSlot();
		
		bool IsDirty(const stream_id_type streamID, const LPA_type lpa);
		void MakeClean(const stream_id_type streamID, const LPA_type lpa);
	private:
		std::unordered_map<LPA_type, CMTSlotType*> addressMap;
		std::list<std::pair<LPA_type, CMTSlotType*>> lruList;
		unsigned int capacity;
	};

	/* Each stream has its own address mapping domain. It helps isolation of GC interference
	* (e.g., multi-streamed SSD HotStorage 2014, and OPS isolation in FAST 2015)
	* However, the entire memory space can be shared amongst the concurrent streams in two different ways:
    * 1) each address mapping domain shares the whole CMT space with other domains, and
    * 2) each address mapping domain has  its own share of CMT (equal partitioning of CMT space among concurrent streams).
    * */
	class AddressMappingDomain
	{
	public:
		AddressMappingDomain(unsigned int cmt_capacity, unsigned int cmt_entry_size, unsigned int no_of_translation_entries_per_page,
			CachedMappingTable* CMT,
			Flash_Plane_Allocation_Scheme_Type PlaneAllocationScheme,
			flash_channel_ID_type* channel_ids, unsigned int channel_no, flash_chip_ID_type* chip_ids, unsigned int chip_no,
			flash_die_ID_type* die_ids, unsigned int die_no, flash_plane_ID_type* plane_ids, unsigned int plane_no,
			PPA_type total_physical_sectors_no, LHA_type total_logical_sectors_no, unsigned int sectors_no_per_page);
		~AddressMappingDomain();

		/*Stores the mapping of Virtual Translation Page Number (MVPN) to Physical Translation Page Number (MPPN).
		* It is always kept in volatile memory.*/
		GTDEntryType* GlobalTranslationDirectory;

		/*The cached mapping table that is implemented based on the DFLT (Gupta et al., ASPLOS 2009) proposal.
		* It is always stored in volatile memory.*/
		unsigned int CMT_entry_size;
		unsigned int Translation_entries_per_page;
		CachedMappingTable* CMT;
		unsigned int No_of_inserted_entries_in_preconditioning;

		/*The logical to physical address mapping of all data pages that is implemented based on the DFTL (Gupta et al., ASPLOS 2009(
		* proposal. It is always stored in non-volatile flash memory.*/
		GMTEntryType* GlobalMappingTable;
		void UpdateMappingInfo(
			const bool ideal_mapping,
			const stream_id_type stream_id,
			const LPA_type lpa,
			const PPA_type ppa,
			const page_status_type page_status_bitmap,
			const uint16_t reclaimGroupId,
			const uint16_t reclaimUnitId);
		page_status_type GetPageStatus(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa);
		PPA_type GetPpa(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa);
		PPA_type GetPpaForPreconditioning(const stream_id_type stream_id, const LPA_type lpa);
		bool MappingEntryAccessible(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa);
		/* N-63.  True when this LPA holds a CMT RESERVATION whose mapping read is still
		 * in flight.  `MappingEntryAccessible` cannot distinguish that from an absent
		 * entry, and the two need opposite handling. */
		bool MappingReservationInFlight(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa);

		std::multimap<LPA_type, NVMTransactionFlash*> Waiting_unmapped_read_transactions;
		std::multimap<LPA_type, NVMTransactionFlash*> Waiting_unmapped_program_transactions;

		/* N-62.  Transactions that could not even START a mapping fetch, because every
		 * CMT slot was a reservation whose own fetch was still in flight.
		 *
		 * This is NOT `Waiting_unmapped_*`: a transaction there owns a reservation and
		 * is woken by ITS OWN mapping page arriving.  A transaction here owns no slot,
		 * no ArrivingMappingEntries record and no flash read, and is woken by ANY
		 * reservation being fulfilled, because that is what makes a slot evictable
		 * again.  FIFO, and non-owning exactly like the barrier queues -- a transaction
		 * leaves through `queryCmt`, which takes it somewhere that does own it. */
		std::list<NVMTransactionFlash*> Transactions_waiting_for_cmt_slot;
		std::multimap<MVPN_type, LPA_type> ArrivingMappingEntries;
		std::set<MVPN_type> DepartingMappingEntries;
		std::set<LPA_type> Locked_LPAs;//Used to manage race conditions, i.e. a user request accesses and LPA while GC is moving that LPA
		std::set<MVPN_type> Locked_MVPNs;//Used to manage race conditions
		std::multimap<LPA_type, NVMTransactionFlash*> Read_transactions_behind_LPA_barrier;
		std::multimap<LPA_type, NVMTransactionFlash*> Write_transactions_behind_LPA_barrier;
		std::set<MVPN_type> MVPN_read_transactions_waiting_behind_barrier;
		std::set<MVPN_type> MVPN_write_transaction_waiting_behind_barrier;

		Flash_Plane_Allocation_Scheme_Type PlaneAllocationScheme;
		flash_channel_ID_type* Channel_ids;
		unsigned int Channel_no;
		flash_chip_ID_type* Chip_ids;
		unsigned int Chip_no;
		flash_die_ID_type* Die_ids;
		unsigned int Die_no;
		flash_plane_ID_type* Plane_ids;
		unsigned int Plane_no;

		LHA_type max_logical_sector_address;
		LPA_type availableLogicalPageNo;
		PPA_type Total_physical_pages_no;
		MVPN_type Total_translation_pages_no;
	};

	class AddressMappingUnitPageLevel : public AddressMappingUnitBase
	{
		friend class GCAndWLUnitPageLevel;
	public:
		AddressMappingUnitPageLevel(
                const sim_object_id_type& id,
                FTL* ftl,
                NVMPHYONFI* flash_controller,
                FlashBlockManagerBase* block_manager,
                bool ideal_mapping_table,
                unsigned int cmt_capacity_in_byte,
                Flash_Plane_Allocation_Scheme_Type PlaneAllocationScheme,
                unsigned int ConcurrentStreamNo,
                unsigned int ChannelCount,
                unsigned int chipsPerChannel,
                unsigned int DieNoPerChip,
                unsigned int PlaneNoPerDie,
                std::vector<std::vector<flash_channel_ID_type>> stream_channel_ids,
                std::vector<std::vector<flash_chip_ID_type>> stream_chip_ids,
                std::vector<std::vector<flash_die_ID_type>> stream_die_ids,
                std::vector<std::vector<flash_plane_ID_type>> stream_plane_ids,
                unsigned int Block_no_per_plane,
                unsigned int Page_no_per_block,
                unsigned int SectorsPerPage,
                unsigned int PageSizeInBytes,
                double Overprovisioning_ratio,
			    bool fdpEnabled,
                // This device's counters.  The mapping unit records its own
                // flash traffic and CMT hits and misses in them, so they must be the
                // ones belonging to the device this unit serves.
                DeviceStats& device_stats,
                // How this device's flash is divided among the flows that use it.
                // Copied, not referenced: it is small, immutable once built, and
                // this way the unit cannot outlive it.
                const Utils::LogicalAddressPartition& address_partition,
                CMT_Sharing_Mode sharing_mode = CMT_Sharing_Mode::SHARED,
                bool fold_large_addresses = true,
                // M2.2 Checkpoint 1 -- forwarded unchanged to AddressMappingUnitBase.
                bool pslc_enabled = false,
                unsigned int pslc_reservation_percent = 0,
                Flash_Technology_Type flash_technology = Flash_Technology_Type::QLC);
		~AddressMappingUnitPageLevel();
		void SetupTriggers() override;
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;

		bool SupportsPreconditioning() const override { return true; }
		PPA_type VerifyPreconditionedState(stream_id_type stream_id, LPA_type expected_mapped_pages) override;
		void AllocateAddressPreconditioning(const stream_id_type stream_id, std::map<LPA_type, page_status_type>& lpa_list, std::vector<double>& steady_state_distribution, const FDPPlacementIdentifierType& placement, int preconditioning_seed) override;
		int LoadCMTPreconditioning(stream_id_type stream_id, LPA_type lpa) override;

        unsigned int GetCmtUsage(stream_id_type stream_id) override;


        void AssignPpaAndDispatch(const std::list<NVMTransaction*>& transactionList) override;



		void GetDataMappingInfoForGc(const stream_id_type stream_id, const LPA_type lpa, PPA_type& ppa, page_status_type& page_state) override;
		void GetTranslationMappingInfoForGc(const stream_id_type stream_id, const MVPN_type mvpn, MPPN_type& mppa, sim_time_type& timestamp) override;
		void AllocateNewPageForGc(NVMTransactionFlashWR* transaction, bool is_translation_page) override;

		void StoreMappingTableOnFlashAtStart() override;
		LPA_type GetAvailableLogicalPageNo(stream_id_type stream_id) override;

		void InvalidateLpa(const stream_id_type stream_id, const LPA_type lpa) override;
		void SetBarrierForAccessingPhysicalBlock(const NVM::FlashMemory::PhysicalPageAddress& block_address) override;
		void SetBarrierForAccessingLpa(stream_id_type stream_id, LPA_type lpa) override;
		void SetBarrierForAccessingMvpn(stream_id_type stream_id, MVPN_type mpvn) override;
		void RemoveBarrierForAccessingLpa(stream_id_type stream_id, LPA_type lpa) override;
		void RemoveBarrierForAccessingMvpn(stream_id_type stream_id, MVPN_type mpvn) override;
		void StartServicingWritesForOverfullPlane(const NVM::FlashMemory::PhysicalPageAddress plane_address) override;
		bool HasOverfullPendingTransactions(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const override;
		std::pair<size_t, size_t> OverfullPendingTransactionCounts(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const override;
		size_t TotalBarrierAndCmtWaiterCount() const override;
		// This device's own partition of its flash among the flows.  Every
		// quantity the mapping domains are sized with comes from here, so that
		// building another device cannot change what this one believes about its
		// own geometry.
		const Utils::LogicalAddressPartition& AddressPartition() const { return address_partition_; }
	// Protected rather than private only so that a test can subclass this unit and
	// observe the queues it moves transactions between -- the same arrangement
	// TSUBase already uses for its own internals.  Nothing in production derives
	// from this class, so this widens nothing that ships.
	protected:
		Utils::LogicalAddressPartition address_partition_;
		AddressMappingDomain** domains;
		unsigned int CMT_entry_size, GTD_entry_size;//In CMT MQSim stores (lpn, ppn, page status bits) but in GTD it only stores (ppn, page status bits)
		void allocatePlaneForUserWrite(NVMTransactionFlashWR* transaction);
		void allocatePageInPlaneForUserWrite(NVMTransactionFlashWR* transaction, bool is_for_gc);
		void allocatePlaneForTranslationWrite(NVMTransactionFlash* transaction);
		void allocatePageInPlaneForTranslationWrite(NVMTransactionFlashWR* transaction, MVPN_type mvpn, bool is_for_gc);
		void allocatePlaneForPreconditioning(stream_id_type stream_id, LPA_type lpn, NVM::FlashMemory::PhysicalPageAddress& targetAddress);
		MappingEntryRequestResult requestMappingEntry(const stream_id_type streamID, const LPA_type lpn);
		static void handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction);
		bool translateLpaToPpa(stream_id_type streamID, NVMTransactionFlash* transaction);
		/* FIFO, deliberately, and this is a determinism fix rather than a policy choice.
		 * This was a std::set keyed by POINTER, so the order in which writes waiting on an
		 * overfull plane were re-serviced followed heap addresses. Those vary between runs,
		 * so the SAME configuration produced DIFFERENT results: measured on this tree, four
		 * runs of one GC-heavy configuration gave four distinct result-file hashes, and the
		 * number of multi-waiter release events varied 61/63/64. Insertion order is
		 * deterministic, and is also the fair order.
		 *
		 * Ported from commit 8abff5e22f8d. */
		std::list<NVMTransactionFlashWR*>**** Write_transactions_for_overfull_planes;

		/* N-61.  Synthetic reads for unmapped LPAs that were deferred before rolling the
		 * data frontier into a block the garbage-collection reserve must protect.  Same
		 * shape and same ownership as the write queue above -- per plane, FIFO, and
		 * non-owning: a read leaves through `queryCmt`, which hands it to whoever owns
		 * it next. */
		std::list<NVMTransactionFlashRD*>**** Read_transactions_for_overfull_planes;

		void generateFlashReadRequestForMappingData(const stream_id_type streamID, const LPA_type lpn);
		void generateFlashWritebackRequestForMappingData(const stream_id_type streamID, const LPA_type lpn);

		unsigned int no_of_translation_entries_per_page;
		MVPN_type getMVPN(const LPA_type lpn, stream_id_type stream_id);
		LPA_type getStartLPNInMVP(const MVPN_type);
		LPA_type getEndLPNInMVP(const MVPN_type);

		bool queryCmt(NVMTransactionFlash* transaction) override;
		PPA_type onlineCreateEntryForReads(NVMTransactionFlashRD* readTransaction) override;
		void mangeUnsuccessfulTranslation(NVMTransactionFlash* transaction);
		void serviceTransactionsWaitingForCmtSlot(const stream_id_type stream_id);
		void manageUserTransactionFacingBarrier(NVMTransactionFlash* transaction) override;
		void manageMappingTransactionFacingBarrier(stream_id_type stream_id, MVPN_type mvpn, bool read) override;
		bool isLpaLockedForGc(stream_id_type stream_id, LPA_type lpa) override;
		bool isMvpnLockedForGc(stream_id_type stream_id, MVPN_type mvpn) override;
		bool fdpEnabled_;
	};

}

#endif // !ADDRESSMAPPINGUNITPAGELEVEL_H
