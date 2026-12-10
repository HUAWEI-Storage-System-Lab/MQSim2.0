#include "AddressMappingUnitZNS.h"
#include "TSUBase.h"
#include "Stats.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "DataCacheManagerBase.h"
#include "../host/HostParameterSet.h"
#include "../host/IOFlows/IOFlowParameterSet.h"
#include <cstdlib>

namespace SSD_Components
{
	AddressMappingUnitZNS::AddressMappingUnitZNS(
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
		DeviceStats& device_stats,
		CMT_Sharing_Mode sharing_mode,
		bool fold_large_addresses)
		: AddressMappingUnitBase(id, ftl, FlashController, block_manager, ideal_mapping_table,
			no_of_input_streams, ChannelCount, chipsPerChannel, DieNoPerChip, PlaneNoPerDie,
			Block_no_per_plane, Page_no_per_block, SectorsPerPage, PageSizeInBytes,
			Overprovisioning_ratio, device_stats, sharing_mode, fold_large_addresses),
		  zns_config_(zns_config)
	{
	}

	AddressMappingUnitZNS::~AddressMappingUnitZNS()
	{
	}

	bool AddressMappingUnitZNS::GetStreamGlobalZoneRange(stream_id_type stream_id, LPA_type& zone_lo, LPA_type& zone_hi) const
	{
		if (stream_id >= HostParameterSet::IO_Flow_Definitions.size()) return false;
		auto* flow_param = HostParameterSet::IO_Flow_Definitions[stream_id];
		if (flow_param == nullptr || flow_param->Type != Flow_Type::ZNS_SYNTHETIC) return false;
		auto* zns_param = static_cast<IOFlowParameterSetZNS*>(flow_param);
		zone_lo = (LPA_type)zns_param->ZNS_Starting_Zone_Id;
		zone_hi = (LPA_type)(zns_param->ZNS_Starting_Zone_Id + zns_param->ZNS_Active_Zones);
		return true;
	}

	void AddressMappingUnitZNS::AllocateAddressPreconditioning(const stream_id_type stream_id, std::map<LPA_type, page_status_type>& lpa_list, std::vector<double>& steady_state_distribution, const FDPPlacementIdentifierType& placement, int preconditioning_seed)
	{
		/* Unused here, and deliberately so.  The steady-state block-status
		 * distribution models the partially-invalid blocks a page-mapped device
		 * accumulates under garbage collection; ZNS has no page invalidation and no
		 * GC -- a zone is reclaimed whole by reset -- so there is no such mixture to
		 * reproduce.  The FDP placement hint is equally inapplicable: reclaim units
		 * are an FDP concept and ZNS places by zone.  The seed has already been
		 * consumed by the selector that chose the zones. */
		(void)steady_state_distribution; (void)placement; (void)preconditioning_seed;

		if (lpa_list.empty()) return;
		if (zone_manager_ == nullptr) {
			PRINT_ERROR("ZNS preconditioning ran before the zone manager was attached.")
		}
		FlashBlockManagerZNS* fbm = dynamic_cast<FlashBlockManagerZNS*>(block_manager);
		if (fbm == nullptr) {
			PRINT_ERROR("ZNS preconditioning requires the ZNS flash block manager.")
		}

		const LPA_type zone_capacity_pages = PreconditioningUnitPages();
		const LPA_type zone_stride_pages = PreconditioningUnitStridePages();
		if (zone_capacity_pages == 0) {
			PRINT_ERROR("A ZNS zone holds fewer sectors than one page, so no whole-zone "
				"preconditioning unit exists.")
		}

		/* MAXIMUM ACTIVE RESOURCES.  This codebase counts a zone as active unless it
		 * is EMPTY or OFFLINE, so a FULL zone still holds an active resource (see
		 * IsActive in ZoneState.h).  A host therefore cannot write more than MAR
		 * zones: measured on this tree, filling zone MAR+1 raises MAR_Violations and
		 * the write is refused.  Preconditioning past that limit would manufacture a
		 * state no sequence of host commands could reach, and would do it silently,
		 * because setting zone state directly bypasses the transition check that
		 * counts the violation.  It is refused instead, naming the ceiling.
		 *
		 * Whether a FULL zone should consume an active resource at all is a question
		 * about the runtime ZNS model, not about preconditioning; it is recorded for
		 * the maintainer rather than decided here. */
		const unsigned int zones_needed =
			(unsigned int)((lpa_list.size() + zone_capacity_pages - 1) / zone_capacity_pages);
		const unsigned int max_active = zns_config_->MaxActiveResources();
		if (zones_needed > max_active) {
			const LPA_type reachable_pages = (LPA_type)max_active * zone_capacity_pages;
			PRINT_ERROR("Preconditioning this ZNS device to " << lpa_list.size()
				<< " logical pages needs " << zones_needed << " written zones, but the device "
				<< "allows only " << max_active << " active resources, and a written zone holds "
				<< "one. A host could not reach this state either: writing zone " << (max_active + 1)
				<< " raises a MAR violation and is refused. The highest reachable occupancy is "
				<< reachable_pages << " logical pages. Raise ZNS_Max_Active_Resources or lower "
				<< "Initial_Occupancy_Percentage.")
		}

		/* GLOBAL STREAM-OWNERSHIP VALIDATION (Option A, approved repair).
		 * Every LPA this call is handed must fall inside THIS stream's own
		 * global zone range -- the only thing standing between a caller that
		 * built lpa_list from the wrong base (FTL's own preconditioning path,
		 * fixed alongside this; or an enclosure's PreconditionFromPlan, not
		 * separately audited here -- see the repair report) and silently
		 * writing into, or misattributing state onto, another stream's
		 * zones. Falls back to no check when the stream can't be resolved to
		 * a ZNS flow definition (e.g. a unit test driving this class in
		 * isolation), matching GetStreamGlobalZoneRange's own documented
		 * fallback. */
		LPA_type stream_zone_lo = 0, stream_zone_hi = 0;
		const bool have_stream_range = GetStreamGlobalZoneRange(stream_id, stream_zone_lo, stream_zone_hi);

		/* Realize the pages, then close the zones they filled.  Both walks are in
		 * ascending LPA order -- std::map's order -- so the constructed state does
		 * not depend on the order the selector emitted the zones in. */
		std::map<unsigned int, unsigned int> pages_per_zone;
		for (auto const& entry : lpa_list) {
			const LPA_type lpa = entry.first;
			const unsigned int zone_id = (unsigned int)(lpa / zone_stride_pages);
			const LPA_type offset_in_zone = lpa % zone_stride_pages;

			if (have_stream_range && (zone_id < stream_zone_lo || zone_id >= stream_zone_hi)) {
				PRINT_ERROR("ZNS preconditioning for stream " << stream_id << " named a page in "
					<< "zone " << zone_id << ", which is outside this stream's own zone range ["
					<< stream_zone_lo << ", " << stream_zone_hi << "). This would misattribute "
					<< "physical state to a zone this stream does not own.")
			}
			/* ZONE-CAPACITY VS. ZONE-SIZE.  offset_in_zone is measured against the
			 * STRIDE (zone_stride_pages); a zone's writable CAPACITY may be strictly
			 * less, leaving an unmapped padding tail [capacity, stride) that is never
			 * a writable page -- see PreconditioningUnitStridePages's declaration. */
			if (offset_in_zone >= zone_capacity_pages) {
				PRINT_ERROR("ZNS preconditioning named page offset " << offset_in_zone
					<< " in zone " << zone_id << ", which falls inside the zone's unmapped "
					<< "padding region (capacity " << zone_capacity_pages << " pages, stride "
					<< zone_stride_pages << " pages). Padding is never writable capacity.")
			}
			/* The sequential-prefix invariant.  Selection is supposed to hand us whole
			 * zones plus at most one truncated tail, so page k of a zone can only
			 * arrive after pages 0..k-1 of that same zone.  A violation here means a
			 * caller built a page set with holes, which would produce a zone state no
			 * sequence of host writes could reach. */
			const unsigned int already = pages_per_zone[zone_id];
			if ((LPA_type)already != offset_in_zone) {
				PRINT_ERROR("ZNS preconditioning was handed a non-sequential page set: zone "
					<< zone_id << " received page offset " << offset_in_zone << " with only "
					<< already << " pages placed before it. A zone can hold a prefix, never a "
					<< "set with holes.")
			}
			fbm->PreconditionPage(lpa);
			pages_per_zone[zone_id] = already + 1;
		}

		for (auto const& entry : pages_per_zone) {
			zone_manager_->PreconditionZoneWritten(entry.first,
				entry.second * sector_no_per_page);
		}

		preconditioned_pages_[stream_id] = lpa_list.size();
	}

	PPA_type AddressMappingUnitZNS::VerifyPreconditionedState(stream_id_type stream_id, LPA_type expected_mapped_pages)
	{
		/* ZNS keeps no LPA-to-PPA table, so there is no mapping to count.  The
		 * constructed state lives in the zone write pointers, and that is what is
		 * audited: the number of pages the pointers say are written must equal the
		 * number preconditioning claims to have placed. */
		if (zone_manager_ == nullptr) return 0;
		const LPA_type zone_pages = PreconditioningUnitPages();
		LPA_type written_pages = 0;
		unsigned int full = 0, partial = 0;

		/* STREAM-SCOPED ACCOUNTING (Option A, approved repair).
		 * Summing every zone in the device and comparing the total against
		 * THIS stream's own claimed page count is only correct for a single
		 * stream: a second stream's preconditioned zones would already be
		 * included in the sum, so verifying stream B after stream A has
		 * preconditioned its own zones would count A's pages as if they were
		 * B's and fail with a mismatch neither stream actually has. Restrict
		 * the sum to the zones THIS stream owns; fall back to the old,
		 * whole-device sum only when the stream can't be resolved to a ZNS
		 * flow definition (matching GetStreamGlobalZoneRange's documented
		 * fallback), which is also exactly the single-stream case where the
		 * two sums coincide. */
		LPA_type stream_zone_lo = 0, stream_zone_hi = 0;
		const bool have_stream_range = GetStreamGlobalZoneRange(stream_id, stream_zone_lo, stream_zone_hi);
		const auto& zones = zone_manager_->Zones();
		for (LPA_type zone_id = 0; zone_id < (LPA_type)zones.size(); zone_id++) {
			if (have_stream_range && (zone_id < stream_zone_lo || zone_id >= stream_zone_hi)) continue;
			const auto& z = zones[zone_id];
			if (z.write_offset_sectors == 0) continue;
			const LPA_type pages = z.write_offset_sectors / sector_no_per_page;
			written_pages += pages;
			if (pages == zone_pages) ++full; else ++partial;
		}
		last_zones_written_ = full + partial;
		last_zones_partially_written_ = partial;

		const auto it = preconditioned_pages_.find(stream_id);
		const LPA_type claimed = (it == preconditioned_pages_.end()) ? 0 : it->second;
		if (written_pages != claimed) {
			PRINT_ERROR("ZNS preconditioning placed " << claimed << " pages but the zone write "
				<< "pointers account for " << written_pages << ".")
		}
		if (written_pages != expected_mapped_pages) {
			PRINT_ERROR("ZNS preconditioning was asked for " << expected_mapped_pages
				<< " pages and the zone write pointers hold " << written_pages << ".")
		}
		return (PPA_type)written_pages;
	}

int AddressMappingUnitZNS::LoadCMTPreconditioning(stream_id_type, LPA_type)
	{
		return 0;
	}

	void AddressMappingUnitZNS::StoreMappingTableOnFlashAtStart()
	{
	}

	unsigned int AddressMappingUnitZNS::GetCmtUsage(stream_id_type)
	{
		return 0;
	}

	LPA_type AddressMappingUnitZNS::GetAvailableLogicalPageNo(stream_id_type stream_id)
	{
		/* STREAM-SCOPED CAPACITY (Option A, approved repair).
		 * total_logical_pages_no is the WHOLE device's capacity -- every other
		 * address-mapping unit's override of this function (e.g.
		 * AddressMappingUnitPageLevel::GetAvailableLogicalPageNo, which returns
		 * domains[stream_id]->availableLogicalPageNo) already returns THIS
		 * STREAM's own share, which is what both FTL.cpp callers
		 * (PreconditionFromPlan's capacity check, PerformPrecondition's
		 * selectPreconditioningLpasUniformly) need to scope preconditioning's
		 * selectable range to this stream's own zones rather than the whole
		 * device's. Falls back to the device-wide total only when the stream
		 * can't be resolved to a ZNS flow definition, consistent with
		 * GetStreamGlobalZoneRange's own documented fallback. */
		LPA_type zone_lo = 0, zone_hi = 0;
		if (GetStreamGlobalZoneRange(stream_id, zone_lo, zone_hi)) {
			return (LPA_type)(zone_hi - zone_lo) * PreconditioningUnitPages();
		}
		return total_logical_pages_no;
	}

	void AddressMappingUnitZNS::AssignPpaAndDispatch(const std::list<NVMTransaction*>& transactionList)
	{
		_ftl->TSU->PrepareForTransactionSubmit();

		// Make a copy since the transaction list is iterated
		std::vector<NVMTransaction*> tr_list(transactionList.begin(), transactionList.end());

		for (auto* tr : tr_list) {
			DispatchOrDeferTransaction(tr);
		}

		_ftl->TSU->Schedule();
	}

	bool AddressMappingUnitZNS::DispatchOrDeferTransaction(NVMTransaction* tr)
	{
		auto* flash_tr = static_cast<NVMTransactionFlash*>(tr);
		LPA_type lpa = flash_tr->LPA;

		unsigned int sector_address = lpa * sector_no_per_page;
		unsigned int zone_id = sector_address / zns_config_->ZoneSizeSectors();
		unsigned int sector_offset = sector_address % zns_config_->ZoneSizeSectors();

		if (flash_tr->type == Transaction_Type::READ && zone_manager_ != nullptr) {
			const auto& zones = zone_manager_->Zones();
			if (zone_id >= zones.size() || sector_offset >= zones[zone_id].write_offset_sectors) {
				// We skip the whole complexity of handling unwritten pages by failing/throwing an error
				PRINT_ERROR("ZNS read violation: Accessing unwritten logical address " << sector_address << " in zone " << zone_id << " (Write Pointer: " << (zone_id < zones.size() ? zones[zone_id].write_offset_sectors : 0) << ")")
				std::exit(1);
			}
		}

		if (flash_tr->type == Transaction_Type::WRITE) {
			// AddressMappingUnitZNS is only ever constructed paired with a
			// FlashBlockManagerZNS (StorageSubsystemBuilder's ZNS wiring);
			// CanAdmitWrite/the deferred-erase backpressure check below are
			// ZNS-specific and not part of FlashBlockManagerBase's virtual
			// interface, the same reason AllocateBlockPageForGcWrite/
			// AllocateBlockPageForAddrTranslationWrite already refuse
			// ("should not happen in ZNS") rather than being implemented here.
			auto* zns_block_manager = static_cast<FlashBlockManagerZNS*>(block_manager);
			NVM::FlashMemory::PhysicalPageAddress plane_address;
			if (!zns_block_manager->CanAdmitWrite(lpa, plane_address)) {
				// Deferred physical erase: this write needs a fresh
				// block and none is erased yet on the destination plane. Park
				// it rather than crash (the prior behavior) or fabricate
				// capacity; StartServicingWritesForOverfullPlane redispatches
				// it, in order, the moment this exact plane's next erase
				// completion returns a block to Free_block_pool.
				deferred_writes_by_plane_[PlaneKeyOf(plane_address)].push_back(tr);
				return false;
			}
			zns_block_manager->AllocateBlockPageUserWrite(static_cast<NVMTransactionFlashWR*>(flash_tr));
		} else {
			block_manager->AllocateBlockPageForNonexistingUserRead(static_cast<NVMTransactionFlashRD*>(flash_tr));
		}

		flash_tr->PPA = addressToPpa(flash_tr->address);
		flash_tr->physicalAddressDetermined = true;
		_ftl->TSU->SubmitTransaction(flash_tr);
		return true;
	}

	void AddressMappingUnitZNS::GetDataMappingInfoForGc(const stream_id_type, const LPA_type, PPA_type&, page_status_type&)
	{
	}

	void AddressMappingUnitZNS::GetTranslationMappingInfoForGc(const stream_id_type, const MVPN_type, MPPN_type&, sim_time_type&)
	{
	}

	void AddressMappingUnitZNS::AllocateNewPageForGc(NVMTransactionFlashWR*, bool)
	{
	}

	void AddressMappingUnitZNS::SetBarrierForAccessingPhysicalBlock(const NVM::FlashMemory::PhysicalPageAddress&)
	{
	}

	void AddressMappingUnitZNS::SetBarrierForAccessingLpa(const stream_id_type, const LPA_type)
	{
	}

	void AddressMappingUnitZNS::SetBarrierForAccessingMvpn(const stream_id_type, const MVPN_type)
	{
	}

	void AddressMappingUnitZNS::RemoveBarrierForAccessingLpa(const stream_id_type, const LPA_type)
	{
	}

	void AddressMappingUnitZNS::RemoveBarrierForAccessingMvpn(const stream_id_type, const MVPN_type)
	{
	}

	void AddressMappingUnitZNS::StartServicingWritesForOverfullPlane(const NVM::FlashMemory::PhysicalPageAddress plane_address)
	{
		auto it = deferred_writes_by_plane_.find(PlaneKeyOf(plane_address));
		if (it == deferred_writes_by_plane_.end() || it->second.empty()) {
			return;
		}

		// Drain the parked list for exactly this plane now -- a transaction
		// that still can't be admitted (e.g. another zone on the same plane
		// grabbed the block this erase just freed first) is re-parked by
		// DispatchOrDeferTransaction itself, in order.
		std::list<NVMTransaction*> pending;
		pending.swap(it->second);

		_ftl->TSU->PrepareForTransactionSubmit();
		for (auto* tr : pending) {
			DispatchOrDeferTransaction(tr);
		}
		_ftl->TSU->Schedule();
	}

	bool AddressMappingUnitZNS::HasOverfullPendingTransactions(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const
	{
		auto it = deferred_writes_by_plane_.find(PlaneKeyOf(plane_address));
		return it != deferred_writes_by_plane_.end() && !it->second.empty();
	}

	std::pair<size_t, size_t> AddressMappingUnitZNS::OverfullPendingTransactionCounts(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const
	{
		auto it = deferred_writes_by_plane_.find(PlaneKeyOf(plane_address));
		// ZNS never defers a read -- see AllocateBlockPageForNonexistingUserRead's
		// allow_dynamic_allocation=false contract -- so the first count is always 0.
		return {0, it != deferred_writes_by_plane_.end() ? it->second.size() : 0};
	}

	size_t AddressMappingUnitZNS::TotalBarrierAndCmtWaiterCount() const
	{
		return 0;
	}

	bool AddressMappingUnitZNS::queryCmt(NVMTransactionFlash*)
	{
		return true;
	}

	PPA_type AddressMappingUnitZNS::onlineCreateEntryForReads(NVMTransactionFlashRD*)
	{
		return 0;
	}

	void AddressMappingUnitZNS::manageUserTransactionFacingBarrier(NVMTransactionFlash*)
	{
	}

	void AddressMappingUnitZNS::manageMappingTransactionFacingBarrier(stream_id_type, MVPN_type, bool)
	{
	}

	bool AddressMappingUnitZNS::isLpaLockedForGc(stream_id_type, LPA_type)
	{
		return false;
	}

	bool AddressMappingUnitZNS::isMvpnLockedForGc(stream_id_type, MVPN_type)
	{
		return false;
	}
}
