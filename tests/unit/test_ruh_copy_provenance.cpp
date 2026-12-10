// A garbage-collection copy is filed under the reclaim unit handle of the block it
// was cleaned out of, whichever population that block belongs to.
//
// THIS IS NOT AN N-54 DIFFERENTIAL, and must not be read as one.  The attribution
// machinery is correct before N-54 and after it, so this test passes against both
// source roots.  It exists because N-54 changes which pages are VISIBLE to that
// machinery, and the system suites that observe the result needed a focused oracle
// to rest on.
//
// WHY N-54 CHANGES WHAT IS VISIBLE.  A page-level device serves a read of an
// unmapped LPA by allocating a real page for it.  `FlashBlockManagerFDP` places
// that page on the DEFAULT_RUH_ frontier, because a read transaction carries no FDP
// placement identity of its own -- only writes do.  Before N-54 those pages were
// never mapped, so nothing ever invalidated them, their blocks never accumulated an
// invalid page, and garbage collection never chose them: handle 10 simply never
// appeared.  After N-54 they are ordinary live pages, their blocks age like any
// other, and garbage collection cleans them -- correctly filing the survivors under
// handle 10, the handle those blocks actually belong to.
//
// So after N-54 a workload that declares one handle legitimately reports copies
// under two: its own, and DEFAULT_RUH_.  The danger in widening the system oracles
// to `{declared, 10}` is that it would equally admit a real leak -- an explicitly
// placed page filed under 10, or a synthetic page filed under a declared handle.
// This test closes that gap by checking the two populations separately, which an
// aggregate per-handle count cannot do.
//
// WHAT IT PINS, through the real `DeviceStats::RecordGcPageCopy` that both
// garbage-collection paths call with `block->reclaimUnitId`:
//
//   explicit population  -> counted under its requested handle, and nowhere else;
//   synthetic population -> counted under DEFAULT_RUH_, and nowhere else;
//   neither population leaks into the other;
//   the per-handle totals reconcile with the independent movement total.
//
// The blocks are built through the real FDP manager so the identities under test
// are the ones production stamps on a frontier, not values invented here.
#include <iostream>
#include <string>

#include "FlashBlockManagerFDP.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::DeviceStats;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER DeviceStats::RecordGcPageCopy "
	"gc_copies_are_filed_under_the_cleaned_blocks_own_handle";

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 64, kPages = 64;
const unsigned int kDefaultRuh = 10;    // FlashBlockManagerFDP::DEFAULT_RUH_
const unsigned int kExplicitRuh = 3;    // a handle a host write may legitimately ask for

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "          " << detail << std::endl;
		}
		++failures;
	}
	return condition;
}

class Probe : public SSD_Components::FlashBlockManagerFDP
{
public:
	using FlashBlockManagerFDP::FlashBlockManagerFDP;
	SSD_Components::PlaneBookKeepingType* Plane() { return &this->plane_manager[0][0][0][0]; }
	unsigned int ReclaimUnit(unsigned int block) { return Plane()->Blocks[block].reclaimUnitId; }
};

// Built with the overload that takes no PhysicalPageAddress.  That is deliberate:
// the address-taking sibling accepts an FDPPlacementIdentifierType and does not
// assign it to the member, so a write built that way would arrive at the manager
// with no placement identity.  In production that gap is masked -- the only callers
// are the garbage-collection page moves, and GCAndWLUnitBase re-sets the identity
// from the victim block immediately before the one place it is read -- but a test
// should not depend on a value its constructor silently drops.  The write's address
// is left default, which this one-plane device makes the correct plane anyway.
NVMTransactionFlashWR* makeWrite(LPA_type lpa, unsigned int ruh)
{
	return new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, /*stream*/ 0,
		/*bytes*/ 4096, lpa, /*ppa*/ 0, /*user_io_request*/ nullptr,
		FDPPlacementIdentifierType(/*rgi*/ 0, (uint16_t)ruh), /*content*/ 0,
		/*related_read*/ nullptr, /*sectors*/ FULL_PROGRAMMED_PAGE, /*timestamp*/ 0);
}

NVMTransactionFlashRD* makeRead(LPA_type lpa)
{
	return new NVMTransactionFlashRD(Transaction_Source_Type::USERIO, /*stream*/ 0,
		/*bytes*/ 4096, lpa, NO_PPA, PhysicalPageAddress(), nullptr, 0, nullptr, 0, 0);
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	Probe bm(/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
		kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED);

	// ---- build the two populations through the real manager --------------------
	// EXPLICIT: a host write that names handle 3.
	NVMTransactionFlashWR* wr = makeWrite(/*lpa*/ 100, kExplicitRuh);
	bm.AllocateBlockPageUserWrite(wr);
	const unsigned int explicit_block = wr->address.BlockID;

	// SYNTHETIC: a read of an unmapped LPA, which carries no placement identity.
	NVMTransactionFlashRD* rd = makeRead(/*lpa*/ 200);
	bm.AllocateBlockPageForNonexistingUserRead(rd);
	const unsigned int synthetic_block = rd->address.BlockID;

	check(explicit_block != synthetic_block,
		"the two populations live in different blocks, so their attribution can be told apart",
		"explicit blk " + std::to_string(explicit_block)
			+ ", synthetic blk " + std::to_string(synthetic_block));

	// ---- the source identity each block carries --------------------------------
	check(bm.ReclaimUnit(explicit_block) == kExplicitRuh,
		"explicit population: the block carries the handle the write requested",
		"ru " + std::to_string(bm.ReclaimUnit(explicit_block))
			+ ", expected " + std::to_string(kExplicitRuh));
	check(bm.ReclaimUnit(synthetic_block) == kDefaultRuh,
		"synthetic population: the block carries DEFAULT_RUH_, because a read declares "
		"no placement identity",
		"ru " + std::to_string(bm.ReclaimUnit(synthetic_block))
			+ ", expected " + std::to_string(kDefaultRuh));

	// ---- drive the real attribution the GC paths use ---------------------------
	// Both GCAndWLUnitPageLevel::CheckGcRequired and the postponed execution in
	// GCAndWLUnitBase file a copy with `block->reclaimUnitId`; that is the call
	// reproduced here, once per surviving page of each population.
	DeviceStats stats;
	const unsigned int kExplicitCopies = 7, kSyntheticCopies = 4;
	for (unsigned int i = 0; i < kExplicitCopies; i++) {
		stats.RecordGcPageCopy((uint16_t)bm.ReclaimUnit(explicit_block));
	}
	for (unsigned int i = 0; i < kSyntheticCopies; i++) {
		stats.RecordGcPageCopy((uint16_t)bm.ReclaimUnit(synthetic_block));
	}

	// ---- attribution, per population -------------------------------------------
	check(stats.GC_page_copies_per_ruh[kExplicitRuh] == kExplicitCopies,
		"explicit population: every copy is filed under the requested handle",
		"handle " + std::to_string(kExplicitRuh) + " got "
			+ std::to_string(stats.GC_page_copies_per_ruh[kExplicitRuh])
			+ ", expected " + std::to_string(kExplicitCopies));
	check(stats.GC_page_copies_per_ruh[kDefaultRuh] == kSyntheticCopies,
		"synthetic population: every copy is filed under DEFAULT_RUH_",
		"handle " + std::to_string(kDefaultRuh) + " got "
			+ std::to_string(stats.GC_page_copies_per_ruh[kDefaultRuh])
			+ ", expected " + std::to_string(kSyntheticCopies));

	// ---- zero cross-population leakage, which an aggregate count cannot show ----
	unsigned int other = 0;
	for (unsigned int h = 0; h < FDPPlacementIdentifierType::HANDLE_COUNT; h++) {
		if (h != kExplicitRuh && h != kDefaultRuh) { other += stats.GC_page_copies_per_ruh[h]; }
	}
	check(other == 0,
		"no copy is filed under any third handle",
		std::to_string(other) + " copies landed elsewhere");
	check(stats.GC_page_copies_per_ruh[kDefaultRuh] == kSyntheticCopies
			&& stats.GC_page_copies_per_ruh[kExplicitRuh] == kExplicitCopies,
		"neither population leaks into the other -- explicit copies never reach "
		"DEFAULT_RUH_ and synthetic copies never reach the declared handle");
	check(stats.GC_page_copies_with_no_ruh == 0 && stats.GC_page_copies_with_unknown_ruh == 0,
		"no copy is dropped as identity-less or out of range -- both blocks went "
		"through a real FDP frontier",
		"no_ruh " + std::to_string(stats.GC_page_copies_with_no_ruh)
			+ ", unknown " + std::to_string(stats.GC_page_copies_with_unknown_ruh));

	// ---- the per-handle breakdown reconciles with the movement total ------------
	unsigned int summed = stats.GC_page_copies_with_no_ruh + stats.GC_page_copies_with_unknown_ruh;
	for (unsigned int h = 0; h < FDPPlacementIdentifierType::HANDLE_COUNT; h++) {
		summed += stats.GC_page_copies_per_ruh[h];
	}
	check(summed == stats.Total_page_movements_for_gc,
		"the per-handle breakdown reconciles exactly with the independent movement total",
		std::to_string(summed) + " vs " + std::to_string(stats.Total_page_movements_for_gc));

	bm.ProgramTransactionServiced(wr->address);
	bm.ProgramTransactionServiced(rd->address);
	delete wr;
	delete rd;

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
