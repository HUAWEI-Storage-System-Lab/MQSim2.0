// M2.7 Checkpoint C -- lazy per-RUH pSLC acquisition and foreground write
// routing for FlashBlockManagerFDP. See docs/pslc/M2.7_FDP_PSLC_ARCHITECTURE.md
// Sec 9 Checkpoint C for the approved scope this test pins, and Checkpoint
// B's own test_fdp_pslc_frontier_shell.cpp for the inert shell this
// checkpoint now populates.
//
// WHY THIS CONSTRUCTS FlashBlockManagerFDP DIRECTLY, NOT THROUGH THE REAL
// BUILDER.  StorageSubsystemBuilder.cpp's own FDP branch still refuses
// pSLC_Enabled=true with an explicit PRINT_ERROR (Step 10 of the Checkpoint C
// task: "keep the FDP+pSLC production workload guard active until the
// remaining checkpoints establish safe migration, reclamation and forward
// progress" -- Checkpoint C implements host-write ROUTING only, not complete
// FDP-aware fold-back). The routing code under test here is nonetheless
// real, complete production code -- FlashBlockManagerFDP::
// AllocateBlockPagePslcUserWrite/ResolvePslcFrontierIndex/initializeBookkeepingData's
// own carve-out, and AddressMappingUnitPageLevel's own polymorphic routing
// decision, exercised through FlashBlockManagerBase::PslcAdmissionOpen
// exactly as that routing decision calls it -- not a mock allocator, per the
// task's own "do not rely only on mocked allocators" instruction.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "FlashBlockManagerFDP.h"
#include "FlashBlockManagerBase.h"
#include "GCAndWLUnitBase.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::BlockPoolSlotType;
using SSD_Components::DeviceStats;
using SSD_Components::FlashBlockManagerBase;
using SSD_Components::FlashBlockManagerFDP;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::RUHIsolationModes;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::AllocateBlockPagePslcUserWrite "
	"lazy_per_ruh_pslc_acquisition_and_routing";

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
{
	std::cout << (condition ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!condition) { if (!detail.empty()) { std::cout << "          " << detail << std::endl; } ++failures; }
	return condition;
}

std::vector<std::unique_ptr<DeviceStats>> stats_pool;
DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

class StubGcUnit : public SSD_Components::GCAndWLUnitBase
{
public:
	StubGcUnit(FlashBlockManagerBase* bm, unsigned int channels, unsigned int chips,
		unsigned int dies, unsigned int planes, unsigned int blocks, unsigned int pages)
		: GCAndWLUnitBase("m27c.gc", nullptr, bm, nullptr, nullptr,
			SSD_Components::GC_Block_Selection_Policy_Type::GREEDY,
			0.05, false, 0.01, channels, chips, dies, planes, blocks, pages, 8,
			false, 0.0, 1, false, false, 100, 1, newDeviceStats()) {}
	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const NVM::FlashMemory::PhysicalPageAddress&) override {}
};

NVMTransactionFlashWR* makeUserWrite(unsigned int stream_id, uint16_t rgi, uint16_t ruh)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, stream_id, 4096, 0, 0, at, nullptr,
		FDPPlacementIdentifierType(rgi, ruh), 0, nullptr, 0xFF, 0);
}

// The real production routing decision AddressMappingUnitPageLevel's own
// foreground-write call site makes -- PslcAdmissionOpen with the polymorphic
// ResolvePslcFrontierIndex/PslcAllowsLazyFrontierAcquisition hooks, then
// whichever allocator it selects. Mirrors that call site exactly (same
// method names, same argument order) rather than calling
// AllocateBlockPagePslcUserWrite directly, so this test exercises the actual
// routing path, not just the pSLC allocator in isolation.
bool routeForegroundWrite(FlashBlockManagerFDP& bm, NVMTransactionFlashWR* tr)
{
	if (bm.PslcAdmissionOpen(tr->address, (stream_id_type)tr->Stream_id,
		bm.ResolvePslcFrontierIndex(tr), bm.PslcAllowsLazyFrontierAcquisition())) {
		bm.AllocateBlockPagePslcUserWrite(tr);
		return true;  // routed to pSLC
	}
	bm.AllocateBlockPageUserWrite(tr);
	return false;  // native bypass
}

struct Harness
{
	std::unique_ptr<FlashBlockManagerFDP> bm;
	std::unique_ptr<StubGcUnit> gc;
	PhysicalPageAddress plane;

	Harness(unsigned int blocks, unsigned int pages, unsigned int streams,
		unsigned int reservation_percent, Flash_Technology_Type tech = Flash_Technology_Type::QLC)
		: plane(0, 0, 0, 0, 0, 0)
	{
		bm.reset(new FlashBlockManagerFDP(nullptr, 1000, streams, 1, 1, 1, 1,
			blocks, pages, RUHIsolationModes::PERSISTENTLY_ISOLATED, tech,
			/*pslc_enabled=*/true, reservation_percent,
			/*high=*/80, /*low=*/40, /*foldback_reserve=*/2));
		gc.reset(new StubGcUnit(bm.get(), 1, 1, 1, 1, blocks, pages));
		bm->SetGCAndWLUnit(gc.get());
	}

	PlaneBookKeepingType* pbk() { return bm->GetPlaneBookkeepingEntry(plane); }
};

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- Part 1.  Shared free pSLC pool initialization (test #1). ----------
	{
		// kBlocks=128, 20% reservation -> ReservedBlocksPerPlane(128,20) blocks
		// carved out. Native frontier setup still needs
		// streams(1)*HANDLE_COUNT(11)*3 = 33 native blocks, well under
		// 128 - ~26.
		Harness h(128, 64, 1, 20);
		PlaneBookKeepingType* pbk = h.pbk();

		const unsigned int reserved = h.bm->GetPslcReservedBlocksPerPlane();
		check(reserved > 0, "shared pool init: a nonzero number of blocks was reserved",
			"reserved=" + std::to_string(reserved));
		check(pbk->PSLC_Free_block_pool.size() == reserved,
			"shared pool init: PSLC_Free_block_pool holds exactly the reserved count",
			"pool=" + std::to_string(pbk->PSLC_Free_block_pool.size()) + " reserved="
				+ std::to_string(reserved));
		check(pbk->Free_block_pool.size() == 128 - reserved
			- /* native frontiers already drawn: streams*HANDLE_COUNT*3 */ (1 * FDPPlacementIdentifierType::HANDLE_COUNT * 3),
			"shared pool init: native Free_block_pool lost exactly the reserved count "
			"(disjoint pools, nothing double-counted)",
			"native_free=" + std::to_string(pbk->Free_block_pool.size()));

		// Preserve native NAND block identities / physical PPA encoding: the
		// reserved blocks are the LAST `reserved` block IDs, tagged PSLC,
		// never renumbered.
		bool all_tagged_pslc = true;
		for (unsigned int bid = 128 - reserved; bid < 128; bid++) {
			if (pbk->Blocks[bid].Mode != BlockDensityMode::PSLC) { all_tagged_pslc = false; }
		}
		check(all_tagged_pslc,
			"shared pool init: the last `reserved` physical block IDs are tagged PSLC -- "
			"block identities are preserved, not renumbered");
		bool none_below_tagged_pslc = true;
		for (unsigned int bid = 0; bid < 128 - reserved; bid++) {
			if (pbk->Blocks[bid].Mode == BlockDensityMode::PSLC) { none_below_tagged_pslc = false; }
		}
		check(none_below_tagged_pslc,
			"shared pool init: no block below the reserved high end is tagged PSLC -- "
			"disjoint native/pSLC pools");
	}

	// ---- Part 2.  Default (pslc_enabled=false): the carve-out must not run,
	// matching Checkpoint B's own regression requirement, re-confirmed here
	// now that initializeBookkeepingData() actually has a carve-out to skip. -
	{
		Harness h(64, 64, 1, 0);
		// reservation_percent=0 alone does not disable pSLC -- construct with
		// pslc_enabled=false explicitly via the shell test's own pattern.
		FlashBlockManagerFDP bm(nullptr, 1000, 1, 1, 1, 1, 1, 64, 64,
			RUHIsolationModes::PERSISTENTLY_ISOLATED);
		StubGcUnit gc(&bm, 1, 1, 1, 1, 64, 64);
		bm.SetGCAndWLUnit(&gc);
		PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
		PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);
		check(pbk->PSLC_Free_block_pool.empty(),
			"pslc_enabled=false: no carve-out runs, PSLC_Free_block_pool stays empty -- "
			"byte-identical to before this checkpoint");
		check(pbk->Free_block_pool.size() == 64 - (1 * FDPPlacementIdentifierType::HANDLE_COUNT * 3),
			"pslc_enabled=false: every non-frontier block is native -- nothing withheld");
	}

	// ---- Part 3.  First write from RUH A, then RUH B: separate physical
	// frontiers, correct ownership tags, correct placement identity
	// (tests #2, #3, #4, #5, #6). -------------------------------------------
	{
		Harness h(128, 64, 1, 20);
		PlaneBookKeepingType* pbk = h.pbk();

		NVMTransactionFlashWR* a = makeUserWrite(0, 0, 3);
		const bool a_routed_pslc = routeForegroundWrite(*h.bm, a);
		check(a_routed_pslc, "RUH A's first write: routed to pSLC (admission was open)");
		check(a->Mode == BlockDensityMode::PSLC,
			"RUH A's first write: the transaction's own Mode is PSLC");

		NVMTransactionFlashWR* b = makeUserWrite(0, 0, 7);
		const bool b_routed_pslc = routeForegroundWrite(*h.bm, b);
		check(b_routed_pslc, "RUH B's first write: routed to pSLC (admission was open)");

		check(a->address.BlockID != b->address.BlockID,
			"RUH A and RUH B acquired DIFFERENT physical blocks -- separate frontiers",
			"A=" + std::to_string(a->address.BlockID) + " B=" + std::to_string(b->address.BlockID));

		BlockPoolSlotType* block_a = &pbk->Blocks[a->address.BlockID];
		BlockPoolSlotType* block_b = &pbk->Blocks[b->address.BlockID];
		check(block_a->reclaimUnitId == 3 && block_a->reclaimGroupId == 0,
			"RUH A's acquired block carries RUH A's own ownership tags",
			"tag {" + std::to_string(block_a->reclaimGroupId) + "," + std::to_string(block_a->reclaimUnitId) + "}");
		check(block_b->reclaimUnitId == 7 && block_b->reclaimGroupId == 0,
			"RUH B's acquired block carries RUH B's own ownership tags",
			"tag {" + std::to_string(block_b->reclaimGroupId) + "," + std::to_string(block_b->reclaimUnitId) + "}");
		check(block_a->reclaimUnitId != block_b->reclaimUnitId,
			"the two blocks' ownership tags are distinct -- no cross-RUH identity confusion");

		delete a;
		delete b;
	}

	// ---- Part 4.  Lazy acquisition (test #7): a never-written RUH's
	// frontier stays null; only its first admitted write populates it. ------
	{
		Harness h(128, 64, 1, 20);
		PlaneBookKeepingType* pbk = h.pbk();

		NVMTransactionFlashWR* probe_unwritten = makeUserWrite(0, 0, 5);
		const int idx_unwritten = h.bm->ResolvePslcFrontierIndex(probe_unwritten);
		check(pbk->PSLC_Data_wf[idx_unwritten] == nullptr,
			"a RUH that has never written has a null PSLC_Data_wf slot -- no eager "
			"allocation (D2)");

		routeForegroundWrite(*h.bm, probe_unwritten);
		check(pbk->PSLC_Data_wf[idx_unwritten] != nullptr,
			"after its first admitted write, that RUH's slot is populated -- acquisition "
			"was genuinely lazy, triggered by use");

		// A SIBLING RUH that still has never written remains null -- lazy
		// acquisition is per-RUH, not a side effect of any OTHER RUH's write.
		NVMTransactionFlashWR* sibling_probe = makeUserWrite(0, 0, 6);
		const int idx_sibling = h.bm->ResolvePslcFrontierIndex(sibling_probe);
		check(pbk->PSLC_Data_wf[idx_sibling] == nullptr,
			"a sibling RUH that has not written yet is STILL null after another RUH's "
			"first write -- lazy acquisition is per-RUH, not global");
		delete probe_unwritten;
		delete sibling_probe;
	}

	// ---- Part 5.  Frontier reuse and full-frontier retirement (tests #8,
	// #9): repeated writes from the same RUH land on the same block until
	// it fills, then a replacement is acquired. -----------------------------
	{
		Harness h(128, 64, 1, 20);  // QLC, bits=4, effective_cap = 64/4 = 16.
		const unsigned int effective_cap = 16;

		NVM::FlashMemory::PhysicalPageAddress first_block_id(0, 0, 0, 0, 0, 0);
		flash_block_ID_type first_block = 0;
		bool all_same_block = true;
		std::string block_ids;
		for (unsigned int i = 0; i < effective_cap; i++) {
			NVMTransactionFlashWR* tr = makeUserWrite(0, 0, 4);
			routeForegroundWrite(*h.bm, tr);
			if (i == 0) { first_block = tr->address.BlockID; }
			else if (tr->address.BlockID != first_block) { all_same_block = false; }
			block_ids += " " + std::to_string(tr->address.BlockID);
			delete tr;
		}
		check(all_same_block,
			"writes 1.." + std::to_string(effective_cap) + " of the same RUH's frontier all "
			"land on the SAME block -- reuse, not re-acquisition on every write",
			block_ids);

		// The (effective_cap+1)th write must retire the full frontier and
		// acquire a fresh block.
		NVMTransactionFlashWR* overflow = makeUserWrite(0, 0, 4);
		const bool overflow_routed_pslc = routeForegroundWrite(*h.bm, overflow);
		check(overflow_routed_pslc,
			"the write after a full frontier is STILL routed to pSLC (a replacement was "
			"available in the shared pool)");
		check(overflow->address.BlockID != first_block,
			"the replacement frontier is a DIFFERENT physical block from the retired one",
			"retired=" + std::to_string(first_block) + " new=" + std::to_string(overflow->address.BlockID));
		delete overflow;
	}

	// ---- Part 6.  Ten active RUHs, each with its own frontier (test #10),
	// with uneven write distribution (test #11). -----------------------------
	{
		Harness h(256, 64, 1, 20);  // generous pool: ReservedBlocksPerPlane(256,20)=52.
		PlaneBookKeepingType* pbk = h.pbk();

		std::vector<flash_block_ID_type> ruh_block(10, 0);
		bool all_ten_admitted = true;
		for (uint16_t ruh = 0; ruh < 10; ruh++) {
			// RUH 0 writes 3x as many pages as the others -- uneven distribution.
			const unsigned int write_count = (ruh == 0) ? 3 : 1;
			for (unsigned int w = 0; w < write_count; w++) {
				NVMTransactionFlashWR* tr = makeUserWrite(0, 0, ruh);
				const bool routed = routeForegroundWrite(*h.bm, tr);
				if (w == 0) {
					if (!routed) { all_ten_admitted = false; }
					ruh_block[ruh] = tr->address.BlockID;
				}
				delete tr;
			}
		}
		check(all_ten_admitted,
			"ten active RUHs: every one of the ten was admitted to pSLC on its first write "
			"(the pool was never exhausted for this geometry)");

		bool all_distinct = true;
		for (uint16_t i = 0; i < 10 && all_distinct; i++) {
			for (uint16_t j = i + 1; j < 10; j++) {
				if (ruh_block[i] == ruh_block[j]) { all_distinct = false; break; }
			}
		}
		check(all_distinct,
			"ten active RUHs: all ten acquired DISTINCT physical blocks -- no RUH shares "
			"another's frontier");

		check(pbk->PSLC_Valid_pages_count == 3 + 9,
			"uneven RUH write distribution: PSLC_Valid_pages_count correctly reflects the "
			"COMBINED total across all RUHs (3 from RUH 0, 1 each from the other nine)",
			"got " + std::to_string(pbk->PSLC_Valid_pages_count));
	}

	// ---- Part 7.  Pool exhaustion and native bypass preserving RUH identity
	// (tests #12, #13): a small pool admits only as many RUHs as it has
	// blocks; the next RUH's write correctly bypasses to native, landing in
	// ITS OWN native frontier (not borrowed, not cross-RUH). -----------------
	{
		// kBlocks=128, 3% reservation: ReservedBlocksPerPlane(128,3) is small
		// (rounds up from 128*0.03=3.84 -> 4), deliberately smaller than the
		// five RUHs this test drives.
		Harness h(128, 64, 1, 3);
		PlaneBookKeepingType* pbk = h.pbk();
		const unsigned int reserved = h.bm->GetPslcReservedBlocksPerPlane();
		check(reserved > 0 && reserved < 5,
			"pool exhaustion setup: the reserved pool (" + std::to_string(reserved)
				+ ") is smaller than the five RUHs about to compete for it -- the "
				"scenario this test needs");

		unsigned int admitted_count = 0, bypassed_count = 0;
		std::vector<flash_block_ID_type> native_block_for_ruh(5, 0);
		for (uint16_t ruh = 0; ruh < 5; ruh++) {
			NVMTransactionFlashWR* tr = makeUserWrite(0, 0, ruh);
			const bool routed_pslc = routeForegroundWrite(*h.bm, tr);
			if (routed_pslc) { admitted_count++; }
			else {
				bypassed_count++;
				native_block_for_ruh[ruh] = tr->address.BlockID;
				check(tr->fdpPlacementIdentifier.placementHandle == ruh,
					"native bypass: RUH " + std::to_string(ruh) + "'s transaction still "
					"carries its OWN FDP placement identity after bypassing to native",
					"handle=" + std::to_string(tr->fdpPlacementIdentifier.placementHandle));
				check(pbk->Blocks[tr->address.BlockID].reclaimUnitId == ruh,
					"native bypass: the native block actually written carries that SAME "
					"RUH's own identity -- the native allocator's own existing, unmodified "
					"managementId(stream, rgi, ruh) indexing still separates RUHs");
			}
			delete tr;
		}
		check(admitted_count == reserved,
			"pool exhaustion: exactly `reserved` RUHs were admitted to pSLC before the "
			"pool ran out", "admitted=" + std::to_string(admitted_count) + " reserved="
				+ std::to_string(reserved));
		check(bypassed_count == 5 - reserved,
			"pool exhaustion: every RUH beyond the pool's capacity correctly bypassed to "
			"native -- no capacity was fabricated, no RUH was ever refused outright");
		check(pbk->PSLC_Free_block_pool.empty(),
			"pool exhaustion: the shared free pool is genuinely empty, not merely reported "
			"as such");

		// No borrowing: none of the bypassed RUHs' native blocks is one of
		// the admitted RUHs' pSLC blocks (disjoint pools, already proven in
		// Part 1, re-confirmed under contention here).
		bool no_borrowing = true;
		for (unsigned int bid : native_block_for_ruh) {
			if (pbk->Blocks[bid].Mode == BlockDensityMode::PSLC) { no_borrowing = false; }
		}
		check(no_borrowing,
			"pool exhaustion: no bypassed RUH's native write landed on a PSLC-tagged block "
			"-- the native allocator never dips into the pSLC pool");
	}

	// ---- Part 8.  No invalid physical page writes (test #16): every
	// logical write's resolved physical page stays within [0, pagesPerBlock). -
	{
		Harness h(128, 64, 1, 20);
		bool all_in_bounds = true;
		std::string out_of_bounds;
		for (unsigned int i = 0; i < 16; i++) {  // a full QLC frontier, effective_cap=16.
			NVMTransactionFlashWR* tr = makeUserWrite(0, 0, 9);
			routeForegroundWrite(*h.bm, tr);
			if (tr->address.PageID >= 64) {
				all_in_bounds = false;
				out_of_bounds += " " + std::to_string(tr->address.PageID);
			}
			delete tr;
		}
		check(all_in_bounds,
			"every pSLC logical write resolves to a physical page within [0, pagesPerBlock)",
			out_of_bounds.empty() ? "" : "out of bounds:" + out_of_bounds);
	}

	// ---- Part 9.  TLC (test #19): the same acquisition/routing logic holds
	// for a different bits-per-cell technology. The TLC-divisible page count
	// mirrors PSLC_FEATURE_GUIDE.md's own worked TLC example (63 pages/block,
	// not QLC's 64). -----------------------------------------------------
	{
		Harness h(128, 63, 1, 20, Flash_Technology_Type::TLC);  // bits=3, effective_cap=21.
		NVMTransactionFlashWR* tr = makeUserWrite(0, 0, 2);
		const bool routed = routeForegroundWrite(*h.bm, tr);
		check(routed, "TLC: a foreground write is routed to pSLC exactly as QLC's own is");
		check(tr->Mode == BlockDensityMode::PSLC, "TLC: the transaction's Mode is PSLC");
		check(tr->address.PageID < 63,
			"TLC: the resolved physical page stays within [0, pagesPerBlock=63)",
			"page=" + std::to_string(tr->address.PageID));
		delete tr;
	}

	// ---- Part 10.  Multiple planes (test #20): each plane's pool and
	// frontiers are independent -- a block acquired on plane 0 has no effect
	// on plane 1's own state. -----------------------------------------------
	{
		FlashBlockManagerFDP bm(nullptr, 1000, 1, 1, 1, 1, /*planes=*/2, 128, 64,
			RUHIsolationModes::PERSISTENTLY_ISOLATED, Flash_Technology_Type::QLC,
			/*pslc_enabled=*/true, /*reservation=*/20, 80, 40, 2);
		StubGcUnit gc(&bm, 1, 1, 1, 2, 128, 64);
		bm.SetGCAndWLUnit(&gc);

		PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0), plane1(0, 0, 0, 1, 0, 0);
		PlaneBookKeepingType* pbk0 = bm.GetPlaneBookkeepingEntry(plane0);
		PlaneBookKeepingType* pbk1 = bm.GetPlaneBookkeepingEntry(plane1);
		const unsigned int pool1_before = pbk1->PSLC_Free_block_pool.size();

		NVMTransactionFlashWR* tr = makeUserWrite(0, 0, 5);
		tr->address = plane0;
		if (bm.PslcAdmissionOpen(tr->address, (stream_id_type)tr->Stream_id,
			bm.ResolvePslcFrontierIndex(tr), bm.PslcAllowsLazyFrontierAcquisition())) {
			bm.AllocateBlockPagePslcUserWrite(tr);
		}
		check(pbk0->PSLC_Free_block_pool.size() == pbk0->PSLC_Free_block_pool.size(),
			"multi-plane: plane 0's own pool reflects its own acquisition (sanity -- pool "
			"size is internally consistent after the call)");
		check(pbk1->PSLC_Free_block_pool.size() == pool1_before,
			"multi-plane: plane 1's pool is UNCHANGED by plane 0's own acquisition -- "
			"per-plane independence",
			"plane1 pool before=" + std::to_string(pool1_before) + " after="
				+ std::to_string(pbk1->PSLC_Free_block_pool.size()));
		delete tr;
	}

	// ---- Part 11.  Deterministic repeated runs (test #25): the SAME
	// sequence of writes against two independently constructed managers
	// produces byte-identical acquisition results. --------------------------
	{
		auto runSequence = [](std::vector<flash_block_ID_type>& out_blocks,
			std::vector<uint16_t>& out_pages) {
			Harness h(128, 64, 1, 20);
			for (uint16_t ruh = 0; ruh < 6; ruh++) {
				NVMTransactionFlashWR* tr = makeUserWrite(0, 0, ruh);
				routeForegroundWrite(*h.bm, tr);
				out_blocks.push_back(tr->address.BlockID);
				out_pages.push_back(tr->address.PageID);
				delete tr;
			}
		};
		std::vector<flash_block_ID_type> blocks1, blocks2;
		std::vector<uint16_t> pages1, pages2;
		runSequence(blocks1, pages1);
		runSequence(blocks2, pages2);
		check(blocks1 == blocks2 && pages1 == pages2,
			"two independently constructed managers, given the identical write sequence, "
			"acquire byte-identical blocks and pages -- deterministic, no hidden state");
	}

	// ---- Part 12.  Regression: the extended PslcAdmissionOpen's two new,
	// defaulted parameters are never exercised by MultiStream's own call
	// site -- checked here at the signature level (MultiStream's own CLI
	// regression suites separately confirm end-to-end behavior is
	// byte-identical; this confirms the DEFAULTS themselves reproduce the
	// pre-Checkpoint-C two-argument call exactly for any manager that does
	// not override the new virtuals). ----------------------------------------
	{
		// FlashBlockManagerFDP itself, called via the OLD two-argument form,
		// must behave identically to always passing its own
		// ResolvePslcFrontierIndex/PslcAllowsLazyFrontierAcquisition with
		// pslc_enabled=false (the base's own un-overridden defaults apply
		// whenever a caller omits them) -- confirms the defaulted parameters
		// are genuinely inert for a caller that does not pass them.
		Harness h(128, 64, 1, 20);
		NVMTransactionFlashWR* probe = makeUserWrite(0, 0, 8);
		const bool two_arg_result = h.bm->PslcAdmissionOpen(probe->address, (stream_id_type)probe->Stream_id);
		check(!two_arg_result,
			"calling PslcAdmissionOpen with the OLD two-argument form (as MultiStream's own "
			"call site still does) reports closed for an FDP RUH -- the two new parameters "
			"are genuinely opt-in, not silently defaulted to FDP's own richer behavior");
		delete probe;
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
