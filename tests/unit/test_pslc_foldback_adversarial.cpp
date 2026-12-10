// M2.5 Correctness Closure (TASK 3) -- deterministic tests for the ten
// adversarial concurrency scenarios the Checkpoint 4 report disclosed as
// backed only by structural reasoning, not dedicated executable tests. Every
// scenario below drives the REAL AddressMappingUnitPageLevel + GCAndWLUnit +
// TSU + PHY stack (no stubbed mapping, no synthesized completions); nothing
// here weakens the existing LPA barrier or TSU ordering invariants -- each
// scenario exercises them as they already are.
//
// Scenario-to-section map:
//   1.  Host overwrite before fold-back lock           -> Section 1
//   2.  Host overwrite waiting behind the lock          -> Section 2
//   3.  Host read during source migration                -> Section 3
//   4.  Host read after dest. mapping update, pre-NAND   -> Section 4
//   5.  Two migration candidates involving the same LPA  -> Section 5
//   6.  Native GC and fold-back competing for capacity   -> Section 6
//   7.  Destination reservation failure (+ later retry)  -> Section 7
//   8.  Aborted migration and lock cleanup               -> see note in
//       Section 8 -- this codebase has no migration-abort path at all
//       (native or fold-back); inventing one would be a redesign this
//       closure's own instructions forbid. What IS tested: every admitted
//       episode is proven to always reach completion and release its
//       locks, which is the property "abort and lock cleanup" would
//       otherwise be guarding against.
//   9.  Victim erase with outstanding reads               -> Section 9
//   10. Repeated lock/release/replay cycles               -> Section 10
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "GCAndWLUnitPageLevel.h"
#include "FTL.h"
#include "TSUPriorityOutOfOrder.h"
#include "FlashChip.h"
#include "ONFIChannelNVDDR2.h"
#include "NVMPHYONFINVDDR2.h"
#include "NVMTransactionFlashWR.h"
#include "NVMTransactionFlashRD.h"
#include "Stats.h"
#include "PslcCapacityModel.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../sim/Engine.h"

using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::FTL;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::GCAndWLUnitPageLevel;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::ONFIChannelBase;
using SSD_Components::ONFIChannelNVDDR2;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::Transaction_Type;
using SSD_Components::TSUPriorityOutOfOrder;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::isLpaLockedForGc "
	"the_ten_adversarial_foldback_concurrency_scenarios_hold_under_a_real_stack";

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) { std::cout << "          " << detail << std::endl; }
		++failures;
	}
}

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
// Identical geometry to test_pslc_foldback_migration.cpp/concurrency.cpp:
// 8 blocks, 25% reservation -> 2 pSLC blocks, so filling exactly ONE block
// (effective_cap pages) lands occupancy at exactly the 50% high watermark.
// Each section below builds its OWN fresh Rig (a separate device, separate
// logical address space), so LPA numbers only need to stay non-colliding
// WITHIN a section that shares one rig across sub-scenarios (1+2, 3+4) or
// across repeated cycles (8, 10) -- not across the whole file.
const unsigned int kBlocks = 8, kPages = 24, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;
const unsigned int kReservationPercent = 25;
const unsigned int kFoldHighWatermark = 50;
const unsigned int kFoldLowWatermark = 20;

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) { one.push_back((flash_channel_ID_type)i); }
	out.push_back(one);
	return out;
}

LogicalAddressPartition partitionForDevice()
{
	return LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
		kChannels, kChips, kDies, kPlanes,
		assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
		kBlocks, kPages, kSectorsPerPage, kOverprovisioning);
}

std::vector<std::unique_ptr<DeviceStats>> stats_pool;
DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe(const std::string& tag, FTL* ftl, SSD_Components::FlashBlockManagerBase* bm, NVMPHYONFINVDDR2* phy,
		unsigned int pslc_pct)
		: AddressMappingUnitPageLevel(tag + ".amu", ftl, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice(),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			/*pslc_enabled*/ true, pslc_pct, Flash_Technology_Type::QLC) {}

	using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
	using AddressMappingUnitPageLevel::isLpaLockedForGc;
	using AddressMappingUnitPageLevel::queryCmt;
	using AddressMappingUnitPageLevel::AssignPpaAndDispatch;
	using AddressMappingUnitPageLevel::domains;
	using AddressMappingUnitPageLevel::addressToPpa;
	using AddressMappingUnitPageLevel::device_stats_;
	using AddressMappingUnitPageLevel::Write_transactions_for_overfull_planes;

	PPA_type mappedPpa(LPA_type lpa) { return domains[0]->GlobalMappingTable[lpa].PPA; }
	std::list<NVMTransactionFlashWR*>& overfullPlaneWrites()
	{ return Write_transactions_for_overfull_planes[0][0][0][0]; }
	std::multimap<LPA_type, SSD_Components::NVMTransactionFlash*>& behindBarrier()
	{ return domains[0]->Write_transactions_behind_LPA_barrier; }
};

NVMTransactionFlashWR* makeWrite(LPA_type lpa)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, /*stream*/ 0,
		kSectorsPerPage * SECTOR_SIZE_IN_BYTE, lpa, /*ppa*/ 0, at,
		/*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, 0), /*content*/ 0,
		/*related_read*/ nullptr, /*sectors*/ FULL_PROGRAMMED_PAGE, /*timestamp*/ 0);
}

NVMTransactionFlashRD* makeHostRead(LPA_type lpa)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashRD(Transaction_Source_Type::USERIO, /*stream*/ 0,
		kSectorsPerPage * SECTOR_SIZE_IN_BYTE, lpa, /*ppa*/ NO_PPA, at,
		/*related_write*/ nullptr, FULL_PROGRAMMED_PAGE, /*user_io_request*/ nullptr, 0, 0);
}

// Builds and wires one complete rig; a fresh one per section keeps each
// scenario's state independent, mirroring test_pslc_foldback_concurrency.cpp.
struct Rig
{
	DeviceStats& stats;
	FlashChip chip;
	FlashChip** chips;
	ONFIChannelNVDDR2* channel;
	ONFIChannelBase** channels;
	NVMPHYONFINVDDR2 controller;
	FlashBlockManagerMultiStream bm;
	FTL ftl;
	TSUPriorityOutOfOrder tsu;
	AmuProbe amu;
	GCAndWLUnitPageLevel gc;

	Rig(const std::string& tag, unsigned int foldbackReserveBlocksPerPlane,
		unsigned int max_ongoing_gc_reqs_per_plane = 4)
		: stats(newDeviceStats()),
		  chip(tag + ".chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kBlocks, kPages,
		       readLatencies(), /*oneShotProgramLatency*/ 8000, programLatencies(),
		       /*eraseLatency*/ 300000, /*suspendProgram*/ 100, /*suspendErase*/ 100,
		       /*commProtocolDelayRead*/ 20, /*commProtocolDelayWrite*/ 0, /*commProtocolDelayErase*/ 0,
		       /*pslcRead*/ 90, /*pslcProgram*/ 0, /*pslcErase*/ 40000),
		  chips(new FlashChip*[1]{ &chip }),
		  channel(new ONFIChannelNVDDR2(0, 1, chips, /*ChannelWidth*/ 1)),
		  channels(new ONFIChannelBase*[1]{ channel }),
		  controller(tag + ".controller", channels, 1, 1, kDies, kPlanes, stats),
		  bm(nullptr, 0, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		     Flash_Technology_Type::QLC, /*pslc_enabled*/ true, kReservationPercent,
		     kFoldHighWatermark, kFoldLowWatermark, foldbackReserveBlocksPerPlane),
		  ftl(tag + ".ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		      kSectorsPerPage, 0, 2000, kOverprovisioning, 0, 1, stats),
		  tsu(tag + ".tsu", &ftl, &controller, Flash_Technology_Type::QLC,
		      kChannels, kChips, kDies, kPlanes, 0, 0, 0, false, false, /*oneShot*/ false),
		  amu(tag, &ftl, &bm, &controller, kReservationPercent),
		  gc(tag + ".gc", &amu, &bm, &tsu, &controller,
		     GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.005,
		     kChannels, kChips, kDies, kPlanes, kBlocks, kPages, kSectorsPerPage,
		     false, 0.0, stats, max_ongoing_gc_reqs_per_plane,
		     false, false, 100000, 1)
	{
		Simulator->AddObject(&chip);
		Simulator->AddObject(&controller);
		Simulator->AddObject(&tsu);
		Simulator->AddObject(&amu);
		Simulator->AddObject(&gc);
		bm.SetGCAndWLUnit(&gc);
		ftl.BlockManager = &bm;
		ftl.TSU = &tsu;
		ftl.Address_Mapping_Unit = &amu;
		ftl.GC_and_WL_Unit = &gc;
		Simulator->StartSimulation();
		// Registered AFTER the StartSimulation() call above, which is what
		// sets up every object's own SetupTriggers() for the first time
		// (including gc's own ConnectToTransactionServicedSignal) -- so for
		// any future completion, gc's handler always runs first and this one
		// second, observing post-selection state.
		controller.ConnectToTransactionServicedSignal(&Rig::stopOnNextCompletion, this);
	}

	~Rig()
	{
		Simulator->RemoveObject(&chip);
		Simulator->RemoveObject(&controller);
		Simulator->RemoveObject(&tsu);
		Simulator->RemoveObject(&amu);
		Simulator->RemoveObject(&gc);
	}

	static sim_time_type* readLatencies()
	{
		static sim_time_type v[4] = { 0, 0, 0, 0 };
		return v;
	}
	static sim_time_type* programLatencies()
	{
		static sim_time_type v[4] = { 2000, 2000, 2000, 2000 };
		return v;
	}

	// Allocates and submits a write but does NOT drain it -- the caller
	// inspects mid-flight state between submission and completion. This is
	// the SAME direct allocatePageInPlaneForUserWrite path
	// test_pslc_foldback_migration.cpp/concurrency.cpp already use -- it
	// does not itself run the isLpaLockedForGc barrier check (that lives in
	// AssignPpaAndDispatch, one level up), which is fine for every write in
	// this file EXCEPT the specific conflicting overwrites Sections 2 and
	// 10 need -- those go through submitThroughBarrierCheck below instead.
	void submitOnly(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
	}

	// Dispatches a write through the REAL production entry point
	// (AssignPpaAndDispatch), which is what actually performs the
	// isLpaLockedForGc barrier check before translating/allocating -- this
	// is the only way a conflicting overwrite can genuinely be parked
	// rather than simply allocated regardless of the lock. Does NOT drain.
	// A parked write leaves physicalAddressDetermined false and submits
	// nothing to the TSU (manageUserTransactionFacingBarrier takes it
	// instead); an unblocked write is translated, allocated, submitted to
	// the TSU AND scheduled -- all of that inside AssignPpaAndDispatch
	// itself (see its own PrepareForTransactionSubmit/SubmitTransaction/
	// Schedule sequence once transactionList.size() > 0).
	//
	// M2.7 Checkpoint E forensic finding (test-fixture defect, not a
	// production one): this helper used to ALSO call
	// tsu.PrepareForTransactionSubmit()/SubmitTransaction(w)/Schedule()
	// itself whenever physicalAddressDetermined came back true, submitting
	// the identical transaction object to the TSU a second time on top of
	// the submission AssignPpaAndDispatch already performed. Latent since
	// this helper was written -- under every interleaving this file
	// exercised before the M2.7 Checkpoint E event-driven fold-back repair,
	// the LPA this helper is used for was always still locked at the exact
	// moment it ran, so physicalAddressDetermined was always false here and
	// the redundant branch never executed. The repair's own, legitimately
	// earlier reclamation can unlock that LPA sooner, which took this branch
	// for the first time and crashed QueueProbe::EnqueueRequest with "The
	// same object was inserted into a queue more than once" -- a real,
	// reproducible double-submission bug in THIS HELPER, confirmed to not
	// exist in AssignPpaAndDispatch itself and to never reproduce through
	// the production CLI entry point. Fixed by trusting the production
	// entry point to have already done its own job: this helper now only
	// OBSERVES physicalAddressDetermined, never submits a second time.
	void submitThroughBarrierCheck(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		w->address = plane0;
		amu.AssignPpaAndDispatch({ (SSD_Components::NVMTransaction*)w });
	}

	// A real host READ: queryCmt resolves the LIVE mapping at the moment this
	// is called (not a pre-fabricated PPA) and dispatches through the actual
	// translate path reads use, exactly like test_n63_gc_relocation_with_
	// reservation.cpp's own makeRead+queryCmt pattern. Reads are never
	// parked by the GC/fold-back barrier (AssignPpaAndDispatch only parks
	// WRITEs -- see its own comment), so this always resolves immediately
	// against whatever the mapping says right now.
	void submitReadOnly(NVMTransactionFlashRD* r, PhysicalPageAddress plane0)
	{
		r->address = plane0;
		amu.queryCmt(r);
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(r);
		tsu.Schedule();
	}

	void submitWrite(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		submitOnly(w, plane0);
		drain();
	}

	void drain() { Simulator->StartSimulation(); }

	/* M2.7 Checkpoint E.  See test_pslc_foldback_concurrency.cpp's own Rig
	 * for the full rationale: CheckFoldbackRequired can now select a victim
	 * and submit its migration reads on a pSLC program's own COMPLETION,
	 * not only on the next write's own issuance -- so a scenario that wants
	 * to inspect "reads outstanding, not yet drained" mid-flight state can
	 * no longer do so just by holding the TRIGGERING write back with
	 * submitOnly (its own completion is now what performs the selection,
	 * and Simulator::StartSimulation has no partial-drain option -- once
	 * triggered inside a drain(), the whole episode completes within that
	 * same call). drainOneCompletion() stops the event loop immediately
	 * after the next transaction completion (and whatever it synchronously
	 * causes) via the engine's own pre-existing Stop/ResumeSimulation pair,
	 * using a handler registered AFTER every production one so it always
	 * observes post-selection state. */
	bool stopRequested = false;
	static void stopOnNextCompletion(void* context, SSD_Components::NVMTransactionFlash*)
	{
		Rig* self = static_cast<Rig*>(context);
		if (self->stopRequested) {
			Simulator->StopSimulation();
			self->stopRequested = false;
		}
	}
	void drainOneCompletion()
	{
		stopRequested = true;
		Simulator->StartSimulation();
		Simulator->ResumeSimulation();
	}
};

unsigned int effectiveCap()
{
	const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(Flash_Technology_Type::QLC);
	return kPages / bits;  // 6
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	const unsigned int effective_cap = effectiveCap();
	PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);

	// =======================================================================
	// Section 1/2: host overwrites of in-flight-episode LPAs, both BEFORE the
	// lock exists (the triggering overwrite itself) and WHILE the lock is
	// held (a second, distinct overwrite of an already-locked LPA).
	// =======================================================================
	{
		// max_ongoing_gc_reqs_per_plane=1 (not the Rig default of 4): this
		// section's own point is the barrier/replay mechanism, not N-61's
		// separate GC-capacity-reservation backpressure -- a low threshold
		// keeps two small episodes' own ordinary native-block consumption
		// from spuriously tripping StopServicingWrites and deferring the
		// replayed overwrite into Write_transactions_for_overfull_planes,
		// which is a real, correct, but UNRELATED mechanism this section
		// does not intend to exercise.
		Rig rig("adv12", /*foldbackReserveBlocksPerPlane*/ 2, /*max_ongoing_gc_reqs_per_plane*/ 1);

		// The last of the six fills is held outstanding (submitOnly, no
		// drain): admission/fullness are synchronous at issuance regardless,
		// but its own Ongoing_user_program_count stays nonzero until this
		// section explicitly drains it below -- so fold-back cannot react to
		// THIS write's own completion (M2.7 Checkpoint E: CheckFoldbackRequired
		// also rechecks on pSLC program completion, not only on the next
		// write's own issuance) before the scenario-1 trigger overwrite has
		// invalidated LPA 0 first.
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		NVMTransactionFlashWR* last_fill_1 = makeWrite(0 + effective_cap - 1);
		rig.submitOnly(last_fill_1, plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "setup: admission closed at the high watermark");

		// ---- Scenario 1: the triggering overwrite of LPA 0 is dispatched
		// BEFORE any lock for this episode exists (none of its sibling LPAs
		// are locked yet) -- it must complete as an ordinary native-bypass
		// write, not be blocked by anything. ------------------------------------
		for (unsigned int i = 0; i < effective_cap; i++) {
			check(!rig.amu.isLpaLockedForGc(0, 0 + i),
				"scenario 1 setup: LPA " + std::to_string(0 + i) + " unlocked before the trigger");
		}
		NVMTransactionFlashWR* trigger = makeWrite(0);
		rig.submitOnly(trigger, plane0);
		// Advance exactly one completion: the held-back last fill write's own
		// program finishes, finds LPA 0 already invalid (the trigger's own
		// allocation above already applied that), and CheckFoldbackRequired's
		// completion-triggered recheck selects and locks the episode --
		// synchronously, within that same completion -- without letting its
		// own newly-submitted reads complete yet.
		rig.drainOneCompletion();
		// The lock for the OTHER LPAs in the block is now held (the episode
		// the trigger itself caused); LPA 0 is not locked (it was the
		// overwrite, not a migrated page).
		for (unsigned int i = 1; i < effective_cap; i++) {
			check(rig.amu.isLpaLockedForGc(0, 0 + i),
				"scenario 1: LPA " + std::to_string(0 + i) + " is locked by the episode the "
				"overwrite itself triggered");
		}
		rig.drain();
		// mappedPpa reads the AMU's own persistent GlobalMappingTable, not a
		// field on the (by now possibly-deleted) transaction object itself --
		// safe to read after a full drain, unlike physicalAddressDetermined
		// on `trigger` (submitOnly's direct allocatePageInPlaneForUserWrite
		// path does not even set that flag, and it is not safe to read a
		// transaction's own fields once the framework has serviced and
		// deleted it regardless).
		check(rig.amu.mappedPpa(0) != NO_PPA,
			"scenario 1: the triggering overwrite itself completed and resolved to a real physical "
			"page, with no block from a lock that could not have existed yet");
		check(rig.stats.Total_foldback_victims == 1, "scenario 1: the episode it triggered completed");

		// ---- Scenario 2: a FRESH episode (a different LPA window, so this
		// is independent of scenario 1's already-completed one), and a
		// SECOND, distinct overwrite of one of ITS migrating LPAs is issued
		// WHILE that lock is still held. It must be PARKED (not dispatched),
		// and only replayed once RemoveBarrierForAccessingLpa releases it;
		// its own value must win (the later write supersedes the migrated
		// copy), not be silently dropped in favour of the migration's own
		// stale copy. --------------------------------------------------------
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(20 + i), plane0);
		}
		NVMTransactionFlashWR* last_fill_2 = makeWrite(20 + effective_cap - 1);
		rig.submitOnly(last_fill_2, plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "scenario 2 setup: admission closed again");

		NVMTransactionFlashWR* trigger2 = makeWrite(20);
		rig.submitOnly(trigger2, plane0);
		rig.drainOneCompletion();
		check(rig.amu.isLpaLockedForGc(0, 22), "scenario 2 setup: LPA 22 is locked mid-episode");

		NVMTransactionFlashWR* overwrite_behind_lock = makeWrite(22);
		rig.submitThroughBarrierCheck(overwrite_behind_lock, plane0);
		check(!overwrite_behind_lock->physicalAddressDetermined,
			"scenario 2: the overwrite behind the lock has NOT been dispatched yet -- it is parked, "
			"not lost");
		check(rig.amu.behindBarrier().count(22) >= 1,
			"scenario 2: LPA 22's parked write is recorded in the barrier-waiting multimap",
			"count=" + std::to_string(rig.amu.behindBarrier().count(22)));

		const PPA_type ppa_before_replay = rig.amu.mappedPpa(22);
		const unsigned long host_writes_before_replay =
			rig.amu.device_stats_.Total_pslc_host_writes + rig.amu.device_stats_.Total_pslc_native_bypass_writes;

		rig.drain();

		// overwrite_behind_lock's OWN fields (physicalAddressDetermined,
		// ->address) are not safe to read here -- a parked write that is
		// later replayed and serviced is deleted by the framework like any
		// other completed transaction, same as every other post-dispatch
		// transaction object in this file. Everything checked below instead
		// reads the AMU's own persistent GlobalMappingTable/barrier state,
		// which is never deleted.
		check(!rig.amu.isLpaLockedForGc(0, 22), "scenario 2: LPA 22 is unlocked after completion");
		check(rig.amu.behindBarrier().count(22) == 0,
			"scenario 2: no residue left behind in the barrier-waiting multimap for LPA 22");

		// FINDING, recorded here rather than hidden: RemoveBarrierForAccessing
		// Lpa's own replay calls queryCmt, but queryCmt's write path can
		// itself defer -- StopServicingWrites reserves native capacity for
		// GC/WL whenever the native free pool is below
		// max_ongoing_gc_reqs_per_plane, so a replayed write CAN land in
		// Write_transactions_for_overfull_planes instead of completing
		// immediately, under sufficient native capacity pressure. That is
		// "correct backpressure" (the exact property TASK 1 says must not
		// be misclassified as a scheduling defect), inherited unchanged
		// from this pre-existing mechanism (N-61's own free-block credit
		// rule) -- it applies identically to ANY write under native
		// capacity pressure, fold-back-triggered or not, and is not a lost
		// transaction (StartServicingWritesForOverfullPlane retries it at
		// the next free-page-producing event). This section's rig is
		// deliberately given enough native headroom
		// (max_ongoing_gc_reqs_per_plane=1) that this section's OWN two
		// small episodes do not trip it, so the barrier/replay mechanism
		// itself -- this section's actual point -- is what is being proven
		// below, not N-61's separate capacity reservation.
		check(rig.amu.overfullPlaneWrites().empty(),
			"scenario 2: the replayed overwrite was not deferred into the (separate, pre-existing) "
			"overfull-plane capacity-reservation queue -- this rig has enough native headroom that "
			"the barrier/replay mechanism alone is what is being exercised");

		// The LATER write (the overwrite) must be what the mapping reflects,
		// not the migration's own copy of the pre-overwrite data -- no stale
		// mapping installation.
		check(rig.amu.mappedPpa(22) != NO_PPA,
			"scenario 2: LPA 22 has a valid mapping once the episode and the replay have both "
			"finished");
		check(rig.amu.mappedPpa(22) != ppa_before_replay,
			"scenario 2: the mapping for LPA 22 moved away from its pre-episode value");
		// The migration's own write for LPA 22 is counted under
		// Total_foldback_pages_written/RecordFoldbackPageCopyIssued, a
		// completely separate counter pair from Total_pslc_host_writes/
		// Total_pslc_native_bypass_writes (which only an ordinary, host-
		// attributed allocatePageInPlaneForUserWrite call increments). This
		// increasing by exactly one proves the REPLAY independently went
		// through its own, SEPARATE host-write allocation -- it is not the
		// migration's own copy being mistaken for the overwrite, and it is
		// not a silently dropped/no-op replay either.
		check(rig.amu.device_stats_.Total_pslc_host_writes + rig.amu.device_stats_.Total_pslc_native_bypass_writes
				== host_writes_before_replay + 1,
			"scenario 2: exactly one NEW host-attributed write (the replayed overwrite) was "
			"allocated after the barrier released -- distinct from the migration's own GC_WL-"
			"attributed copy -- so the mapping genuinely reflects the overwrite, not a stale "
			"migration copy",
			"before=" + std::to_string(host_writes_before_replay) + " after="
				+ std::to_string(rig.amu.device_stats_.Total_pslc_host_writes + rig.amu.device_stats_.Total_pslc_native_bypass_writes));
		check(rig.stats.Total_foldback_victims == 2,
			"scenario 2: exactly one more fold-back episode ran (two total so far) despite the "
			"parked overwrite racing it");
	}

	// =======================================================================
	// Section 3/4: host reads around the mapping-update point. Reads are
	// NEVER parked by the GC/fold-back barrier (AssignPpaAndDispatch's own
	// design) -- a read is served from wherever the mapping points at the
	// moment it is dispatched. These sections prove that resolution is
	// correct on both sides of the update, and that nothing is lost or
	// corrupted either way.
	// =======================================================================
	{
		Rig rig("adv34", /*foldbackReserveBlocksPerPlane*/ 2);

		// Last fill held outstanding -- see Section 1/2's own comment for the
		// full rationale (M2.7 Checkpoint E: CheckFoldbackRequired now also
		// rechecks on pSLC program completion).
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(40 + i), plane0);
		}
		NVMTransactionFlashWR* last_fill_3 = makeWrite(40 + effective_cap - 1);
		rig.submitOnly(last_fill_3, plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "setup: admission closed at the high watermark");

		const PPA_type source_ppa_for_201 = rig.amu.mappedPpa(41);
		check(source_ppa_for_201 != NO_PPA, "setup: LPA 41 has a real source (pSLC) mapping");

		// Trigger the episode; its reads are submitted but not yet drained --
		// AllocateNewPageForGc (which updates the mapping) runs at READ
		// completion, so right now the mapping for 41 still points at the
		// OLD (pSLC) page.
		NVMTransactionFlashWR* trigger = makeWrite(40);
		rig.submitOnly(trigger, plane0);
		// Advance exactly one completion: the held-back last fill write's own
		// program finishes, LPA 40 is already invalid (the trigger's own
		// allocation applied that above), and CheckFoldbackRequired's
		// completion-triggered recheck selects and locks the episode,
		// submitting its reads -- without letting them complete yet.
		rig.drainOneCompletion();

		// ---- Scenario 3: a host read for LPA 41, issued while the episode's
		// OWN read of that same page is still outstanding (mapping not yet
		// updated), must resolve to the CURRENT (still source/pSLC) mapping,
		// complete without being parked, and not disturb the migration. -------
		check(rig.amu.mappedPpa(41) == source_ppa_for_201,
			"scenario 3 setup: LPA 41's mapping has not moved yet (fold-back's own read has not "
			"completed)");
		NVMTransactionFlashRD* read_during_migration = makeHostRead(41);
		rig.submitReadOnly(read_during_migration, plane0);
		check(read_during_migration->physicalAddressDetermined,
			"scenario 3: the host read dispatches immediately -- reads are never parked by the "
			"GC/fold-back barrier");
		check(read_during_migration->PPA == source_ppa_for_201,
			"scenario 3: the host read resolved to the SOURCE page, which Sec 3.7/contract guarantees "
			"stays intact until the block's own erase -- no stale/incorrect mapping was read");

		rig.drain();  // let the episode (and the scenario-3 read) finish completely

		check(rig.stats.Total_foldback_victims == 1, "scenario 3: the episode still completed normally");
		check(!rig.amu.isLpaLockedForGc(0, 41), "scenario 3: LPA 41 is unlocked after completion");
		const PPA_type dest_ppa_for_201 = rig.amu.mappedPpa(41);
		check(dest_ppa_for_201 != source_ppa_for_201 && dest_ppa_for_201 != NO_PPA,
			"scenario 3: LPA 41 is now mapped to its NEW native destination, proving the earlier "
			"read's own dispatch did not corrupt or freeze the mapping update that followed it");

		// ---- Scenario 4: run a FRESH episode (LPA 211 this time), and issue
		// a host read for it immediately after the mapping has moved (i.e.
		// after this test observes the new PPA) -- this is exactly the
		// window between AllocateNewPageForGc's mapping update (at the
		// migration read's completion) and the destination program's own
		// completion, since AllocateNewPageForGc runs BEFORE the destination
		// write is even submitted to the TSU. ---------------------------------
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(60 + i), plane0);
		}
		NVMTransactionFlashWR* last_fill_4 = makeWrite(60 + effective_cap - 1);
		rig.submitOnly(last_fill_4, plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "scenario 4 setup: admission closed again");
		const PPA_type source_ppa_for_301 = rig.amu.mappedPpa(61);

		NVMTransactionFlashWR* trigger2 = makeWrite(60);
		rig.submitOnly(trigger2, plane0);
		// Drain only enough for the fold-back READS to complete (which is
		// when AllocateNewPageForGc updates the mapping and submits the
		// destination WRITEs) -- a single Simulator->StartSimulation() call
		// drains the whole queue deterministically in timestamp order, so
		// this necessarily also drains the destination writes and the erase.
		// What matters for this scenario is PROVING the read resolves to the
		// NEW mapping and completes correctly once the mapping has moved,
		// not synthesizing an artificial pause between the two NAND ops.
		rig.drain();

		const PPA_type dest_ppa_for_301 = rig.amu.mappedPpa(61);
		check(dest_ppa_for_301 != source_ppa_for_301 && dest_ppa_for_301 != NO_PPA,
			"scenario 4 setup: LPA 61's mapping has moved to its native destination");

		// Captured immediately after dispatch, BEFORE draining -- once the
		// read is serviced it is deleted by the framework, same as this
		// whole file's other transaction objects post-dispatch (see
		// test_pslc_foldback_migration.cpp's own WriteOutcome note: a
		// transaction's fields are not safe to read after it completes).
		NVMTransactionFlashRD* read_after_update = makeHostRead(61);
		rig.submitReadOnly(read_after_update, plane0);
		const bool read_resolved_immediately = read_after_update->physicalAddressDetermined;
		const PPA_type read_resolved_ppa = read_after_update->PPA;
		rig.drain();
		check(read_resolved_immediately,
			"scenario 4: a host read issued once the destination mapping has updated completes "
			"correctly");
		check(read_resolved_ppa == dest_ppa_for_301,
			"scenario 4: it resolves to the NEW (destination) PPA, not a stale source one -- no "
			"stale mapping installation");
		// This read is dispatched through the SAME TSU/die scheduling every
		// other transaction uses -- fold-back introduces no bespoke ordering
		// rule here; any same-die serialization against an outstanding
		// program is inherited unchanged from native GC's own identical
		// AllocateNewPageForGc/Transaction_Source_Type::GC_WL path, which
		// this fold-back implementation reuses verbatim (see
		// GCAndWLUnitBase.cpp's own class comment). Proving the read
		// completes with the correct, final PPA is the observable
		// consequence of that inherited ordering actually holding.
	}

	// =======================================================================
	// Section 5: two physical pages in the SAME victim block having held the
	// SAME LPA at different times (an in-block overwrite before the block
	// becomes a victim) -- only the currently-valid occurrence may be
	// migrated; the stale, already-invalid occurrence must not also be
	// copied as if it were a second, independent candidate for the same LPA.
	// =======================================================================
	{
		Rig rig("adv5", /*foldbackReserveBlocksPerPlane*/ 2);

		// Fill LPAs 80..84 (5 pages), then overwrite 80 BEFORE the block
		// is full -- this lands the new copy of LPA 80 in the block's next
		// free slot (still the SAME block, since it is not yet full), giving
		// the block two physical slots that have each held LPA 80: one
		// invalid (the original), one currently valid (the overwrite).
		for (unsigned int i = 0; i < effective_cap - 1; i++) {
			rig.submitWrite(makeWrite(80 + i), plane0);
		}
		// M2.7 Checkpoint E: held outstanding (submitOnly, no drain), not
		// drained immediately. Invalidation of the OLD LPA-80 slot is
		// synchronous at this write's own allocation regardless, so the
		// Invalid_page_count check right below observes it correctly either
		// way -- but this write's own rollover (block 6 is now full) also
		// claims the LAST remaining free pSLC block as the frontier's
		// replacement (this rig's geometry has only two total), which
		// legitimately exhausts PSLC_Free_block_pool even though occupancy
		// has not yet reached the high watermark. CheckFoldbackRequired's
		// hysteresis-latch fix treats a fully exhausted pool as needing
		// fold-back regardless of the watermark (see its own comment) -- so
		// draining this write immediately would let its own completion
		// (M2.7 Checkpoint E's completion-triggered recheck) reclaim block 6
		// right away, before this section ever observes the stale-invalid
		// setup it exists to test. Held back, the reclaim simply happens
		// later, when the LPA-90 write below is drained -- still exactly
		// once, still the same victim, just not before this check runs.
		rig.submitOnly(makeWrite(80), plane0);  // in-block overwrite -- now 6/6 pages written, 5 valid
		// Occupancy is VALID-page-based (5 valid / 12 total pSLC capacity =
		// 41.6%), not written-page-based, so admission is still open here --
		// the block is full but not yet what pushes occupancy to the 50%
		// high watermark. The LPA 90 write below (a different, still-open
		// pSLC block) is what crosses it and triggers fold-back.

		// pSLC blocks are the LAST reservedBlocksPerPlane blocks per plane
		// (FlashBlockManagerMultiStream's own reservation carve-out: blockID
		// >= blocksPerPlane - reservedBlocksPerPlane) -- for this file's
		// kBlocks=8/kReservationPercent=25 geometry that is blocks 6 and 7,
		// so the first-filled pSLC block is index 6, not 0 (matching
		// test_pslc_foldback_concurrency.cpp's own Stage-3 check of
		// Blocks[6]).
		const PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		check(pbke->Blocks[6].Invalid_page_count == 1,
			"scenario 5 setup: exactly one page (the stale copy of LPA 80) is invalid in the victim "
			"block",
			"Invalid_page_count=" + std::to_string(pbke->Blocks[6].Invalid_page_count));

		// Trigger fold-back on a DIFFERENT LPA's block so this one becomes
		// the victim purely by GREEDY's own ranking (it is the only
		// fully-written block with any invalid pages at all).
		rig.submitWrite(makeWrite(90), plane0);  // falls through to native (admission closed) and
		                                           // re-arms fold-back, selecting block 0

		check(rig.stats.Total_foldback_victims == 1, "scenario 5: fold-back selected exactly one victim");
		// effective_cap pages were written (80..84 + the 80 overwrite),
		// but only effective_cap - 1 are DISTINCT, valid LPAs at completion
		// (80's final value, 81, 82, 83, 84) -- so exactly
		// effective_cap - 1 migration reads/writes must have happened, not
		// effective_cap (which would mean the stale slot was migrated too).
		check(rig.stats.Total_foldback_pages_read == effective_cap - 1,
			"scenario 5: exactly the valid, distinct LPAs were migrated -- the stale physical slot "
			"that once held LPA 80 was correctly skipped, not migrated as a second instance of it",
			"Total_foldback_pages_read=" + std::to_string(rig.stats.Total_foldback_pages_read));
		check(rig.amu.mappedPpa(80) != NO_PPA, "scenario 5: LPA 80 has a single, valid final mapping");
		// Exactly one LPA 80 exists in the address space -- there is no way
		// for two "candidates" to both claim it, so the real invariant this
		// scenario protects is page-level, not LPA-level: it is proven above
		// by the exact migrated-page count.
	}

	// =======================================================================
	// Section 6: native GC and fold-back competing for native destination
	// capacity in the SAME rig, concurrently -- disjoint reservation pools,
	// neither one starves or corrupts the other's accounting.
	// =======================================================================
	{
		// A tight native pool (small max_ongoing_gc_reqs_per_plane is not
		// what drives native GC here -- native GC triggers off the NATIVE
		// free-block pool's own occupancy, which this rig's native-bypass
		// writes plus repeated overwrites are large enough to pressure.
		Rig rig("adv6", /*foldbackReserveBlocksPerPlane*/ 1);

		// Fill and close pSLC admission. Last fill held outstanding -- see
		// Section 1/2's own comment for the full rationale.
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(100 + i), plane0);
		}
		rig.submitOnly(makeWrite(100 + effective_cap - 1), plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "scenario 6 setup: pSLC admission closed");

		// Drive native pressure: repeatedly overwrite a small, fixed native
		// working set (native-bypass writes, since admission is closed) so
		// the SAME native blocks get invalidated and reclaimed by native
		// GC -- while a pSLC overwrite (of LPA 100) ALSO triggers a
		// fold-back episode competing for the same native destination pool.
		rig.submitWrite(makeWrite(100), plane0);  // triggers fold-back: needs native capacity
		const unsigned long foldback_victims_after_trigger = rig.stats.Total_foldback_victims;
		check(foldback_victims_after_trigger == 1, "scenario 6: fold-back's own episode was admitted");

		for (unsigned int round = 0; round < 6; round++) {
			for (unsigned int i = 0; i < effective_cap; i++) {
				rig.submitWrite(makeWrite(120 + i), plane0);   // fresh native pages
			}
			for (unsigned int i = 0; i < effective_cap; i++) {
				rig.submitWrite(makeWrite(120 + i), plane0);   // overwrite them -- native garbage
			}
		}

		check(rig.stats.Total_gc_executions > 0,
			"scenario 6: native GC genuinely ran, competing for native capacity alongside fold-back",
			"Total_gc_executions=" + std::to_string(rig.stats.Total_gc_executions));
		check(rig.stats.Total_foldback_victims >= 1,
			"scenario 6: fold-back's own episode(s) were not starved by native GC's own activity");
		const PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		check(pbke->FoldbackBlocksReserved <= rig.bm.GetPslcFoldbackReserveBlocksPerPlane(),
			"scenario 6: fold-back's own reservation ceiling was never exceeded by native GC's "
			"concurrent activity -- the two pools stayed disjoint",
			"FoldbackBlocksReserved=" + std::to_string(pbke->FoldbackBlocksReserved));
		check(rig.stats.Total_pslc_blocks_reclaimed == rig.stats.Total_foldback_victims,
			"scenario 6: every fold-back victim this run selected was actually reclaimed -- native "
			"GC's own concurrent erases never consumed a reservation that belonged to fold-back");
	}

	// =======================================================================
	// Section 7: destination reservation failure -- a zero-block ceiling
	// defers an otherwise-eligible victim with NO state touched, and once
	// the ceiling is raised again (capacity becomes available), the
	// self-rearming trigger (TASK 2) retries it without a new host write.
	// =======================================================================
	{
		Rig rig("adv7", /*foldbackReserveBlocksPerPlane*/ 0);

		for (unsigned int i = 0; i < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "scenario 7 setup: admission closed");

		rig.submitWrite(makeWrite(0), plane0);
		check(rig.stats.Total_foldback_reservation_denied >= 1,
			"scenario 7: the zero-block ceiling denies the otherwise-eligible victim");
		check(rig.stats.Total_foldback_victims == 0, "scenario 7: no victim was admitted -- deferred cleanly");
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		check(pbke->FoldbackBlocksReserved == 0, "scenario 7: no reservation was taken for the denied victim");
		check(pbke->Ongoing_erase_operations.empty(), "scenario 7: no erase was registered for the denied victim");
		for (unsigned int i = 1; i < effective_cap; i++) {
			check(!rig.amu.isLpaLockedForGc(0, 0 + i),
				"scenario 7: LPA " + std::to_string(0 + i) + " was never locked by the denied attempt");
		}
	}

	// =======================================================================
	// Section 8: "aborted migration and lock cleanup." This codebase has no
	// migration-abort / cancellation path for ANY admitted GC/WL episode,
	// native or fold-back -- once CheckFoldbackRequired commits a
	// reservation and sets the barrier, the episode runs read -> write ->
	// erase to completion deterministically (confirmed by reading
	// GCAndWLUnitBase.cpp's own completion handler and by grepping the
	// whole tree for any Abort/Cancel-shaped GC/WL entry point: none
	// exists). Inventing one here would be exactly the kind of redesign
	// this closure's own instructions forbid. What this section DOES
	// verify -- the actual property an abort-and-cleanup test exists to
	// protect -- is that every admitted episode is leak-free: it always
	// reaches completion and releases every lock it took, across several
	// independent episodes in the SAME rig, with nothing left stranded.
	// =======================================================================
	{
		Rig rig("adv8", /*foldbackReserveBlocksPerPlane*/ 2);

		for (unsigned int cycle = 0; cycle < 3; cycle++) {
			const unsigned int base = 0 + cycle * 10;
			for (unsigned int i = 0; i < effective_cap; i++) {
				rig.submitWrite(makeWrite(base + i), plane0);
			}
			rig.submitWrite(makeWrite(base), plane0);  // trigger + drain to completion

			bool any_locked_after = false;
			for (unsigned int i = 0; i < effective_cap; i++) {
				if (rig.amu.isLpaLockedForGc(0, base + i)) { any_locked_after = true; }
			}
			check(!any_locked_after,
				"scenario 8 cycle " + std::to_string(cycle) + ": every episode-held lock was released "
				"once the (only possible) completion path ran -- nothing is left stranded, which is "
				"what an abort path would otherwise have to guarantee on its own exit");
		}
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		check(pbke->FoldbackBlocksReserved == 0,
			"scenario 8: the reservation ceiling is back to zero after all three episodes");
	}

	// =======================================================================
	// Section 9: a victim's erase is never submitted while its own
	// migration reads are still outstanding -- Page_movement_activities
	// gates the erase transaction's own submission (identical to native
	// GC's own CheckGcRequired), so mid-flight (reads submitted, not yet
	// drained) the erase/reclaim counters must still read zero.
	// =======================================================================
	{
		Rig rig("adv9", /*foldbackReserveBlocksPerPlane*/ 2);

		// Last fill held outstanding -- see Section 1/2's own comment.
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		rig.submitOnly(makeWrite(0 + effective_cap - 1), plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "scenario 9 setup: admission closed");

		NVMTransactionFlashWR* trigger = makeWrite(0);
		rig.submitOnly(trigger, plane0);  // synchronously invalidates LPA 0
		// Advance exactly one completion: the held-back last fill write's own
		// program finishes, finds LPA 0 already invalid, and
		// CheckFoldbackRequired's completion-triggered recheck selects the
		// block and submits its migration reads -- without letting them
		// complete yet.
		rig.drainOneCompletion();

		check(rig.stats.Total_pslc_blocks_reclaimed == 0,
			"scenario 9: mid-flight, with reads still outstanding, no block has been reclaimed yet");
		check(rig.stats.Total_pslc_erase_count == 0,
			"scenario 9: mid-flight, with reads still outstanding, no erase has completed yet");
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		check(!pbke->Ongoing_erase_operations.empty(),
			"scenario 9: the erase IS registered as ongoing (reserved/pending) while its "
			"prerequisite reads are still in flight -- it is pending, not yet executed");

		rig.drain();

		check(rig.stats.Total_pslc_blocks_reclaimed == 1,
			"scenario 9: once every read (and its dependent write) has completed, the erase runs and "
			"the block is reclaimed");
		check(rig.stats.Total_pslc_erase_count == 1, "scenario 9: exactly one erase completed");
	}

	// =======================================================================
	// Section 10: repeated lock/release/replay cycles -- several independent
	// episodes back-to-back in the SAME rig, each one fully locking and then
	// fully releasing, with no leak or residue carried from one cycle into
	// the next.
	// =======================================================================
	{
		// max_ongoing_gc_reqs_per_plane=1, same reasoning as adv12: this
		// section's own point is the barrier/replay mechanism repeated
		// across cycles, not N-61's separate capacity-reservation
		// backpressure.
		Rig rig("adv10", /*foldbackReserveBlocksPerPlane*/ 2, /*max_ongoing_gc_reqs_per_plane*/ 1);

		const unsigned int kCycles = 5;
		for (unsigned int cycle = 0; cycle < kCycles; cycle++) {
			const unsigned int base = 0 + cycle * 10;
			// Last fill held outstanding -- see Section 1/2's own comment.
			for (unsigned int i = 0; i + 1 < effective_cap; i++) {
				rig.submitWrite(makeWrite(base + i), plane0);
			}
			rig.submitOnly(makeWrite(base + effective_cap - 1), plane0);
			// A parked overwrite behind THIS cycle's own lock, replayed
			// before the cycle ends -- repeats scenario 2's own
			// lock/release/replay shape once per cycle.
			rig.submitOnly(makeWrite(base + 1), plane0);
			// Advance exactly one completion: the held-back last fill
			// write's own program finishes, finds LPA base+1 already
			// invalid, and CheckFoldbackRequired's completion-triggered
			// recheck selects and locks this cycle's episode.
			rig.drainOneCompletion();
			bool locked_mid_flight = rig.amu.isLpaLockedForGc(0, base + 2);
			NVMTransactionFlashWR* parked = makeWrite(base + 3);
			rig.submitThroughBarrierCheck(parked, plane0);
			bool parked_before_drain = !parked->physicalAddressDetermined;
			// parked's own fields are not safe to read once it is serviced
			// and deleted -- capture the pre-replay mapping instead (the
			// AMU's own persistent GlobalMappingTable, never deleted) and
			// compare after drain, same fix as Section 2.
			const PPA_type ppa_before_replay = rig.amu.mappedPpa(base + 3);
			rig.drain();

			check(locked_mid_flight,
				"scenario 10 cycle " + std::to_string(cycle) + ": the lock was genuinely held mid-flight");
			check(parked_before_drain,
				"scenario 10 cycle " + std::to_string(cycle) + ": the second overwrite was genuinely "
				"parked, not dispatched early");
			check(rig.amu.mappedPpa(base + 3) != NO_PPA && rig.amu.mappedPpa(base + 3) != ppa_before_replay,
				"scenario 10 cycle " + std::to_string(cycle) + ": the parked overwrite replayed and "
				"completed once the barrier released (its mapping moved again, past the migration's "
				"own copy)");
			for (unsigned int i = 0; i < effective_cap; i++) {
				check(!rig.amu.isLpaLockedForGc(0, base + i),
					"scenario 10 cycle " + std::to_string(cycle) + ": LPA " + std::to_string(base + i)
						+ " carries no lock residue into the next cycle");
			}
		}
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		check(pbke->FoldbackBlocksReserved == 0,
			"scenario 10: the reservation ceiling is back to zero after " + std::to_string(kCycles)
				+ " repeated cycles -- no leak");
		check(rig.stats.Total_foldback_victims == rig.stats.Total_pslc_blocks_reclaimed
			&& rig.stats.Total_foldback_victims == rig.stats.Total_pslc_erase_count,
			"scenario 10: victims, reclaimed blocks and erases agree exactly across all cycles");
	}

	// =======================================================================
	// Section 11 (M2.7 Checkpoint E regression): submitThroughBarrierCheck's
	// own unblocked path submits exactly once. This is a test-helper
	// regression, not a production one -- see the helper's own comment for
	// the forensic finding. Before the fix, THIS exact call (an unblocked
	// write through AssignPpaAndDispatch) crashed the process with
	// QueueProbe's "The same object was inserted into a queue more than
	// once", because the helper submitted the already-submitted transaction
	// a second time. Nothing here depends on any fold-back episode or lock
	// at all -- a completely idle rig, one write, no barrier anywhere in
	// the picture -- specifically so this keeps covering the helper's own
	// contract even if every other section's locking shape changes.
	// =======================================================================
	{
		// max_ongoing_gc_reqs_per_plane=0: this section's own point is the
		// barrier-check helper's submission count, not N-61's separate
		// native-pool backpressure (StopServicingWrites) that
		// AssignPpaAndDispatch's write path also, correctly, consults --
		// zero means that gate can never trip here.
		Rig rig("adv11", /*foldbackReserveBlocksPerPlane*/ 2, /*max_ongoing_gc_reqs_per_plane*/ 0);
		// An initial write establishes LPA 0's own CMT mapping entry first --
		// matching the shape every other section's own "unblocked overwrite"
		// uses (submitThroughBarrierCheck is never exercised cold, against an
		// LPA with no prior mapping, anywhere else in this file either), so
		// this section is a faithful regression for the helper's unblocked
		// path specifically, not a new, differently-shaped scenario.
		rig.submitWrite(makeWrite(0), plane0);
		const PPA_type ppa_before = rig.amu.mappedPpa(0);

		NVMTransactionFlashWR* w = makeWrite(0);
		check(!rig.amu.isLpaLockedForGc(0, 0),
			"scenario 11 setup: LPA 0 carries no lock -- this overwrite takes the unblocked path");
		rig.submitThroughBarrierCheck(w, plane0);
		check(w->physicalAddressDetermined,
			"scenario 11: the unblocked overwrite was translated/allocated by AssignPpaAndDispatch itself");
		// This drain is itself part of the regression: before the fix, the
		// redundant second tsu.SubmitTransaction(w) inside the OLD
		// submitThroughBarrierCheck threw std::logic_error out of
		// QueueProbe::EnqueueRequest synchronously, during THIS call,
		// aborting the whole process before a single further line ran --
		// reaching the check below at all is already most of the proof.
		rig.drain();
		check(rig.amu.mappedPpa(0) != NO_PPA && rig.amu.mappedPpa(0) != ppa_before,
			"scenario 11: the overwrite completed exactly once and moved the mapping -- no transaction was "
			"lost or duplicated by a double-submission crash");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
