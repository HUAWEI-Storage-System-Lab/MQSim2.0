#ifndef ADDRESSMAPPINGUNITBASE_H
#define ADDRESSMAPPINGUNITBASE_H

#include <utility>
#include "../sim/SimObject.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "SSD_Defs.h"
#include "NVMTransactionFlash.h"
#include "NVMPHYONFINVDDR2.h"
#include "FTL.h"
#include "Stats.h"
#include "FlashBlockManagerBase.h"

namespace SSD_Components
{
	class FTL;
	class FlashBlockManagerBase;

	typedef uint32_t MVPN_type;
	typedef uint32_t MPPN_type;

	enum class Flash_Address_Mapping_Type {PAGE_LEVEL, HYBRID};
	enum class Flash_Plane_Allocation_Scheme_Type
	{
		CWDP, CWPD, CDWP, CDPW, CPWD, CPDW,
		WCDP, WCPD, WDCP, WDPC, WPCD, WPDC,
		DCWP, DCPW, DWCP, DWPC, DPCW, DPWC,
		PCWD, PCDW, PWCD, PWDC, PDCW, PDWC
	};
	enum class CMT_Sharing_Mode { SHARED, EQUAL_SIZE_PARTITIONING };

	enum class Moving_LPA_Status { GC_IS_READING_PHYSICAL_BLOCK, GC_IS_READING_DATA, GC_IS_WRITING_DATA, 
		GC_IS_READING_PHYSICAL_BLOCK_AND_THERE_IS_USER_READ, GC_IS_READING_DATA_AND_THERE_IS_USER_READ,
	    GC_IS_READING_PHYSICAL_BLOCK_AND_PAGE_IS_INVALIDATED, GC_IS_READING_DATA_AND_PAGE_IS_INVALIDATED, GC_IS_WRITING_DATA_AND_PAGE_IS_INVALIDATED};

	class AddressMappingUnitBase : public MQSimEngine::SimObject
	{
	public:
		AddressMappingUnitBase(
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
                // This device's counters.  The mapping unit records its own
                // flash traffic and CMT hits and misses in them, so they must be the
                // ones belonging to the device this unit serves.
                DeviceStats& device_stats,
                CMT_Sharing_Mode sharing_mode = CMT_Sharing_Mode::SHARED,
                bool fold_large_addresses = true,
                // M2.2 Checkpoint 1 (docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md §1).
                // Defaulted to disabled so every existing caller (AddressMappingUnitZNS,
                // AddressMappingUnitHybrid -- D6 makes pSLC+ZNS mutually exclusive, so
                // the ZNS path never needs to pass non-default values here) is
                // byte-identical without modification.
                bool pslc_enabled = false,
                unsigned int pslc_reservation_percent = 0,
                // M2.2 Checkpoint 1.  Passed explicitly rather than read from
                // FlashParameterSet::Flash_Technology directly, so this
                // constructor introduces no new link-time dependency on
                // FlashParameterSet.cpp for callers (several existing unit
                // tests) that construct this class without it. Default is
                // inert: only consulted inside the pslc_enabled branch.
                Flash_Technology_Type flash_technology = Flash_Technology_Type::QLC);
		virtual ~AddressMappingUnitBase();

		//Functions used for preconditioning
		virtual void AllocateAddressPreconditioning(
                const stream_id_type stream_id,
                std::map<LPA_type, page_status_type>& lpa_list,
                std::vector<double>& steady_state_distribution,
                const FDPPlacementIdentifierType& placement,
                /* The configured seed that must drive every random choice made while
                 * building the initial device state.  Preconditioning previously seeded
                 * a static thread_local mt19937_64 from std::random_device, so the same
                 * configuration produced a different device on every run (N-16). */
                int preconditioning_seed) = 0;
		/* Whether this mapping unit can build an initial device state at all.  The
		 * ZNS and hybrid units inherit the preconditioning entry points but their
		 * bodies are empty, so a non-zero occupancy request on them used to run the
		 * expensive Steps 1 and 2 and then populate nothing, reporting success.  The
		 * FTL asks this first and refuses the run instead. */
		virtual bool SupportsPreconditioning() const = 0;

		/* LOCKED PLACEMENT GRANULARITY.  The number of logical pages that
		 * preconditioning must place as an indivisible unit.  A page-mapped device
		 * places one page at a time, so the unit is 1 and selection is unchanged.
		 * ZNS returns the zone capacity in pages: a zone may hold a sequential
		 * PREFIX of its pages, but never a set with holes, so scattering individual
		 * pages across zones would build a state the device could not have reached.
		 * At most one unit -- the last in selection order -- is truncated, which is
		 * how an exact page target stays reachable at any percentage. */
		virtual LPA_type PreconditioningUnitPages() const { return 1; }

		/* GLOBAL VS. STREAM-RELATIVE LOGICAL ADDRESS SPACE (Option A, approved
		 * repair).  False for every ordinary multi-stream mapping unit: each
		 * stream's own LPA space is independent and 0-based (HostInterfaceNVMe::
		 * segmentUserRequest rebases to it), so a preconditioning offset derived
		 * from a stream's own host LBA window would be wrong there -- it must
		 * stay exactly 0. True only for ZNS, where FlashBlockManagerZNS::
		 * getAddressFromLPA recovers zone identity from the device's ONE global
		 * LPA space, so FTL.cpp's preconditioning selection needs this stream's
		 * own global starting offset, not 0.
		 *
		 * Deliberately a virtual predicate, not a dynamic_cast to
		 * AddressMappingUnitZNS: FTL.cpp is linked by nearly every unit test in
		 * this suite, many of which do not also link AddressMappingUnitZNS.cpp
		 * -- a dynamic_cast naming that type there would need its typeinfo at
		 * link time in every one of them. An ordinary virtual call needs only
		 * the vtable already present on the constructed object. */
		virtual bool UsesGlobalLogicalAddressSpace() const { return false; }

		/* LOCKED PLACEMENT STRIDE.  The logical distance between successive units'
		 * own starting pages -- distinct from PreconditioningUnitPages() (the
		 * CAPACITY placed per unit) whenever a unit's addressable stride exceeds
		 * its writable capacity. A page-mapped device places one page per unit
		 * with no gap, so stride equals capacity (1) and this is unchanged. ZNS
		 * zones are addressed at ZoneSizeSectors() (the host-visible, power-of-two
		 * LBA stride NVMe ZNS requires) but hold only ZoneCapacitySectors() <=
		 * ZoneSizeSectors() writable pages -- the remainder is an unmapped padding
		 * tail, never a writable page. Defaults to PreconditioningUnitPages() so
		 * every existing non-ZNS caller is unaffected. */
		virtual LPA_type PreconditioningUnitStridePages() const { return PreconditioningUnitPages(); }

		/* Zone accounting for the preconditioning result.  A page-mapped device has
		 * no zones, so it reports none; ZNS reports what its write pointers hold. */
		virtual void ReportPreconditionedZones(unsigned int& zones_written,
			unsigned int& zones_partially_written) const
		{
			zones_written = 0; zones_partially_written = 0;
		}
		/* Audits the state preconditioning just built for one stream and aborts the
		 * run if it is not self-consistent.  Returns the number of valid physical
		 * user-data pages found, so the caller can report it.  Implementations that
		 * do not precondition return 0 without checking anything. */
		virtual PPA_type VerifyPreconditionedState(stream_id_type stream_id, LPA_type expected_mapped_pages) = 0;
		virtual int LoadCMTPreconditioning(stream_id_type stream_id, LPA_type lpa) = 0;//Used for warming up the cached mapping table during preconditioning
		virtual void StoreMappingTableOnFlashAtStart() = 0; //It should only be invoked at the begenning of the simulation to store mapping table entries on the flash space

		inline unsigned int getCmtCapacity() const { return _totalCmtCapacity; };//Returns the maximum number of entries that could be stored in the cached mapping table
		virtual unsigned int GetCmtUsage(stream_id_type stream_id) = 0;
        inline CMT_Sharing_Mode getCmtSharingMode()
        {
            return sharing_mode;
        }
        virtual LPA_type GetAvailableLogicalPageNo(stream_id_type stream_id) = 0; //Returns the number of logical pages allocated to an I/O stream
        // M2.2 Checkpoint 1.  Always false/0 unless constructed with
        // pslc_enabled=true (docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md Sec 5.3).
        bool IsPslcEnabled() const { return pslc_enabled_; }
        unsigned int GetPslcReservedBlocksPerPlane() const { return pslc_reserved_blocks_per_plane_; }

        inline bool isIdealMappingTable()
        {
            return _idealMappingTable;
        }

		//Address translation functions
        inline void ppaToAddress(const PPA_type ppn, NVM::FlashMemory::PhysicalPageAddress& address)
        {
            address.ChannelID = (flash_channel_ID_type)(ppn / page_no_per_channel);
            address.ChipID = (flash_chip_ID_type)((ppn % page_no_per_channel) / page_no_per_chip);
            address.DieID = (flash_die_ID_type)(((ppn % page_no_per_channel) % page_no_per_chip) / page_no_per_die);
            address.PlaneID = (flash_plane_ID_type)((((ppn % page_no_per_channel) % page_no_per_chip) % page_no_per_die) / page_no_per_plane);
            address.BlockID = (flash_block_ID_type)(((((ppn % page_no_per_channel) % page_no_per_chip) % page_no_per_die) % page_no_per_plane) / _pagesPerBlock);
            address.PageID = (flash_page_ID_type)((((((ppn % page_no_per_channel) % page_no_per_chip) % page_no_per_die) % page_no_per_plane) % _pagesPerBlock) % _pagesPerBlock);
        }

        inline PPA_type addressToPpa(const NVM::FlashMemory::PhysicalPageAddress& pageAddress)
        {
            return (PPA_type)this->page_no_per_chip * (PPA_type)(pageAddress.ChannelID * this->_chipsPerChannel + pageAddress.ChipID)
                   + this->page_no_per_die * pageAddress.DieID + this->page_no_per_plane * pageAddress.PlaneID
                   + this->_pagesPerBlock * pageAddress.BlockID + pageAddress.PageID;
        }

        inline unsigned int getNoOfInputStreams() { return no_of_input_streams; }


        virtual void AssignPpaAndDispatch(const std::list<NVMTransaction*>& transactionList) = 0;
		virtual void GetDataMappingInfoForGc(const stream_id_type stream_id, const LPA_type lpa, PPA_type& ppa, page_status_type& page_state) = 0;
		virtual void GetTranslationMappingInfoForGc(const stream_id_type stream_id, const MVPN_type mvpn, MPPN_type& mppa, sim_time_type& timestamp) = 0;
		virtual void AllocateNewPageForGc(NVMTransactionFlashWR* transaction, bool is_translation_page) = 0;


		/*********************************************************************************************************************
		 These are system state consistency control functions that are used for garbage collection and wear-leveling execution.
		 Once the GCAndWLUnitBase starts moving a logical page (LPA) from one physical location to another physcial
		 location, no new request should be allowed to the moving LPA. Otherwise, the system may become inconsistent.

		 GC starts on a physical block ------>  set barrier for physical block  ----(LPAs are read from flash)----->  set barrier for LPA  -----(LPA is written into its new location)------>  remove barrier for LPA

		**********************************************************************************************************************/
		/* Deallocate (TRIM) one logical page: its physical page becomes invalid and the mapping
		 * entry is cleared, with no flash transaction.
		 *
		 * PURE VIRTUAL ON PURPOSE. An earlier design gave the base a `{}` default, which means a mapping
		 * unit that cannot deallocate -- the ZNS unit, where reclamation is zone reset and there
		 * is no page mapping to clear -- would SILENTLY accept a host deallocate and do nothing.
		 * A host that believes a range was deallocated when it was not is exactly the "silently
		 * performs the wrong mutation" case. Each unit therefore has to state its answer, and the
		 * units that cannot support it refuse the command instead. */
		virtual void InvalidateLpa(const stream_id_type stream_id, const LPA_type lpa) = 0;
		virtual void SetBarrierForAccessingPhysicalBlock(const NVM::FlashMemory::PhysicalPageAddress& block_address) = 0;//At the very beginning of executing a GC request, the GC target physical block (that is selected for erase) should be protected by a barrier. The LPAs within this block are unknown until the content of the physical pages within the block are read one-by-one. Therfore, at the start of the GC execution, the barrier is set for the physical block. Later, when the LPAs are read from the physical block, the above functions are used to lock each of the LPAs.
		virtual void SetBarrierForAccessingLpa(const stream_id_type stream_id, const LPA_type lpa) = 0; //It sets a barrier for accessing an LPA, when the GC unit (i.e., GCAndWLUnitBase) starts moving an LPA from one physical page to another physical page. This type of barrier is pretty much like a memory barrier in CPU, i.e., all accesses to the lpa that issued before setting the barrier still can be executed, but no new access is allowed.
		virtual void SetBarrierForAccessingMvpn(const stream_id_type stream_id, const MVPN_type mvpn) = 0; //It sets a barrier for accessing an MVPN, when the GC unit(i.e., GCAndWLUnitBase) starts moving an mvpn from one physical page to another physical page. This type of barrier is pretty much like a memory barrier in CPU, i.e., all accesses to the lpa that issued before setting the barrier can be executed, but no new access is allowed.
		virtual void RemoveBarrierForAccessingLpa(const stream_id_type stream_id, const LPA_type lpa) = 0; //Removes the barrier that has already been set for accessing an LPA (i.e., the GCAndWLUnitBase unit successfully finished relocating LPA from one physical location to another physical location).
		virtual void RemoveBarrierForAccessingMvpn(const stream_id_type stream_id, const MVPN_type mvpn) = 0; //Removes the barrier that has already been set for accessing an MVPN (i.e., the GCAndWLUnitBase unit successfully finished relocating MVPN from one physical location to another physical location).
		virtual void StartServicingWritesForOverfullPlane(const NVM::FlashMemory::PhysicalPageAddress plane_address) = 0;//This function is invoked when GC execution is finished on a plane and the plane has enough number of free pages to service writes
		/* A transaction parked here (AddressMappingUnitPageLevel's overfull write/read
		 * queues) has no owner that will ever retry it except an erase completing on
		 * THIS exact plane -- StartServicingWritesForOverfullPlane above is the only
		 * caller that drains it. GCAndWLUnitPageLevel::CheckGcRequired decides whether
		 * to admit another GC episode purely from the plane's free-block count against
		 * a routine threshold, with no visibility into this queue: once ordinary
		 * turnover lets the free count recover above that threshold, nothing ever
		 * re-admits GC for this plane again, and a transaction still parked at that
		 * moment is orphaned permanently -- not delayed, never serviced, with its
		 * charged back-pressure credit never refunded either. This predicate lets GC
		 * admission see that queue regardless of mapping scheme; units with no such
		 * queue (Hybrid, ZNS) simply return false. */
		virtual bool HasOverfullPendingTransactions(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const = 0;
		/* M5 Phase 2 (occ50 accounting).  The exact count behind
		 * HasOverfullPendingTransactions above -- {reads, writes} parked on this
		 * plane right now -- so an end-of-run diagnostic can account for every
		 * outstanding host request individually instead of inferring a reason
		 * from an empty event queue alone. Read-only; never consulted by any
		 * admission or dispatch decision. Units with no such queue (Hybrid, ZNS)
		 * return {0, 0}. */
		virtual std::pair<size_t, size_t> OverfullPendingTransactionCounts(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const = 0;
		/* M5 Phase 2.  Device-wide count of transactions parked waiting for a CMT
		 * slot, an LPA barrier, or an MVPN barrier -- every OTHER place a
		 * transaction can be stalled without being queued for NAND dispatch.
		 * Summed across every stream's domain. Read-only diagnostic; units with
		 * no such structures (Hybrid, ZNS) return 0. */
		virtual size_t TotalBarrierAndCmtWaiterCount() const = 0;
		/* Stage B2 physical-quiescence barrier.  Device-wide convenience
		 * wrapper over HasOverfullPendingTransactions above, looping every
		 * (channel,chip,die,plane) using this unit's own already-stored
		 * geometry. Read-only; implemented once here rather than per
		 * subclass since it needs nothing subclasses don't already expose
		 * through the existing pure-virtual interface. */
		inline bool HasAnyOverfullPendingTransactions() const
		{
			NVM::FlashMemory::PhysicalPageAddress plane_address;
			for (unsigned int ch = 0; ch < _channelCount; ch++) {
				plane_address.ChannelID = ch;
				for (unsigned int c = 0; c < _chipsPerChannel; c++) {
					plane_address.ChipID = c;
					for (unsigned int d = 0; d < _diesPerChip; d++) {
						plane_address.DieID = d;
						for (unsigned int p = 0; p < _planesPerDie; p++) {
							plane_address.PlaneID = p;
							if (HasOverfullPendingTransactions(plane_address)) {
								return true;
							}
						}
					}
				}
			}
			return false;
		}
	protected:
		FTL* _ftl;
		// Borrowed, never owned; the SSDDevice that holds it outlives this unit.
		DeviceStats& device_stats_;
		NVMPHYONFI* flash_controller;
		FlashBlockManagerBase* block_manager;
		CMT_Sharing_Mode sharing_mode;
		bool _idealMappingTable;//If mapping is ideal, then all the mapping entries are found in the DRAM and there is no need to read mapping entries from flash
		unsigned int no_of_input_streams;
		LHA_type max_logical_sector_address;
		unsigned int total_logical_pages_no = 0;

		unsigned int _channelCount;
		unsigned int _chipsPerChannel;
		unsigned int _diesPerChip;
		unsigned int _planesPerDie;
		unsigned int _blocksPerPlane;
		unsigned int _pagesPerBlock;
		unsigned int sector_no_per_page;
		unsigned int page_size_in_byte;
		unsigned int total_physical_pages_no = 0;
		unsigned int page_no_per_channel = 0;
		unsigned int page_no_per_chip = 0;
		unsigned int page_no_per_die = 0;
		unsigned int page_no_per_plane = 0;
		double overprovisioning_ratio;
		// M2.2 Checkpoint 1 (docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md Sec 1).
		bool pslc_enabled_ = false;
		unsigned int pslc_reservation_percent_ = 0;
		unsigned int pslc_reserved_blocks_per_plane_ = 0;
		bool fold_large_addresses;
		bool mapping_table_stored_on_flash;
        unsigned int _totalCmtCapacity;

		virtual bool queryCmt(NVMTransactionFlash* transaction) = 0;
		virtual PPA_type onlineCreateEntryForReads(NVMTransactionFlashRD* readTransaction) = 0;
		virtual void manageUserTransactionFacingBarrier(NVMTransactionFlash* transaction) = 0;
		virtual void manageMappingTransactionFacingBarrier(stream_id_type stream_id, MVPN_type mvpn, bool read) = 0;
		virtual bool isLpaLockedForGc(stream_id_type stream_id, LPA_type lpa) = 0;
		virtual bool isMvpnLockedForGc(stream_id_type stream_id, MVPN_type mvpn) = 0;
	};
}

#endif // !ADDRESSMAPPINGUNITBASE_H
