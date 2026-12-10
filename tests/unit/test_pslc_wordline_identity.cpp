// Focused linked test: TSUBase::makeWordlineKey computes physical wordline
// identity, not programming bundle size.
//
// Background: makeWordlineKey used to divide a transaction's raw physical
// PageID by EffectiveOneShotBundleSize(transaction) -- the device's native
// bits-per-cell bundle size (e.g. 4 for QLC) for a native-mode block, but 1
// for a PSLC-mode block, since a PSLC block has no bit-plane bundling to do.
// That conflated two different questions: "how many bit-planes can this
// block's own wordline bundle into one program command" (correctly
// density-mode-dependent) and "which physical wordline does this raw page ID
// address" (a property of the NAND array's own layout, NOT of density mode --
// confirmed by reading PslcCapacityModel.h's own PhysicalPageIdForLogicalWrite,
// which strides a PSLC block's page IDs by exactly the device's native
// bits-per-cell constant, the same constant native mode uses for its own
// addressing).
//
// Reproduced here exactly as the task names it: for QLC (bits-per-cell 4),
// native PageID=16 addresses physical wordline 4 (16/4); PSLC PageID=4 (PSLC's
// own logical write #1, 1*4) addresses physical wordline 1 (4/4) -- but the
// OLD formula divided the PSLC transaction's PageID by
// EffectiveOneShotBundleSize=1, giving WordlineID=4, an exact numeric
// collision with the native transaction's own (correct) WordlineID=4, despite
// addressing different physical rows. The multiplane grouping check in
// dispatchOneShotForChip ("same wordline ID, different planes") compares
// exactly this WordlineID field across candidates from different planes, so
// this collision would make the scheduler treat them as eligible to share one
// physical multiplane command.
//
// The fix (TSUBase::PhysicalWordlineDivisor(), used by makeWordlineKey instead
// of EffectiveOneShotBundleSize) divides by the device's native bits-per-cell
// unconditionally, recovering the true physical wordline for a PSLC
// transaction's own raw page ID too. This test drives the real, unmodified
// makeWordlineKey directly -- protected, so reached through a test-only
// subclass exposing it by thin wrapper, exactly the existing convention in
// test_tsu_queue_ownership.cpp's own TsuHarness. makeWordlineKey needs no
// FlashBlockManager/FTL state for its own computation after this fix (it only
// reads the transaction's own address fields and the device's own
// oneShotBundleSize), so ftl=nullptr is sufficient, as it already is for the
// existing TsuHarness.

#include <iostream>
#include <list>
#include <string>

#include "TSUBase.h"
#include "NVMPHYONFINVDDR2.h"
#include "NVMTransactionFlashRD.h"
#include "Stats.h"

using SSD_Components::Flash_Scheduling_Type;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::TSUBase;
using SSD_Components::Transaction_Source_Type;
using NVM::FlashMemory::FlashChip;

SSD_Components::DeviceStats device_stats;

namespace {

const char* const kTriggerMarker =
	"MQSIM-UNIT-TRIGGER TSUBase::makeWordlineKey physical_wordline_identity_not_bundle_size";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

class ControllerStub : public NVMPHYONFINVDDR2
{
public:
	ControllerStub()
		: NVMPHYONFINVDDR2("pslc.wordline.controller", nullptr, 1, 1, 1, 4, device_stats) {}
	FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override { return nullptr; }
	void SendCommandToChip(std::list<NVMTransactionFlash*>&) override {}
};

// Test-only subclass, exposing only makeWordlineKey (protected in production)
// through a thin wrapper. No production access level is widened and no
// accessor is added to production for testing.
class TsuHarness : public TSUBase
{
public:
	TsuHarness(ControllerStub* controller, Flash_Technology_Type technology)
		: TSUBase("pslc.wordline.harness", nullptr, controller,
		          Flash_Scheduling_Type::OUT_OF_ORDER,
		          technology,
		          /*Channel_no*/ 1, /*chipsPerChannel*/ 1,
		          /*DieNoPerChip*/ 1, /*PlaneNoPerDie*/ 4,
		          /*eraseSuspensionEnabled*/ false,
		          /*programSuspensionEnabled*/ false,
		          /*oneShotProgrammingEnabled*/ technology == Flash_Technology_Type::TLC
		              || technology == Flash_Technology_Type::QLC,
		          /*WriteReasonableSuspensionTimeForRead*/ 0,
		          /*EraseReasonableSuspensionTimeForRead*/ 0,
		          /*EraseReasonableSuspensionTimeForWrite*/ 0) {}

	unsigned int Divisor() const { return PhysicalWordlineDivisor(); }

	unsigned int WordlineIdFor(unsigned int die, unsigned int plane, unsigned int blockId, unsigned int pageId)
	{
		NVMTransactionFlashRD transaction(Transaction_Source_Type::USERIO, 0, 4096, 0, 0, nullptr, 0, nullptr, 0, 0);
		transaction.address.ChannelID = 0;
		transaction.address.ChipID = 0;
		transaction.address.DieID = die;
		transaction.address.PlaneID = plane;
		transaction.address.BlockID = blockId;
		transaction.address.PageID = pageId;
		WordlineBufferKey* key = makeWordlineKey(&transaction);
		unsigned int wordlineId = key->WordlineID;
		delete key;
		return wordlineId;
	}

	void Schedule() override {}
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}

protected:
	bool serviceReadTransaction(FlashChip*) override { return false; }
	bool serviceWriteTransaction(FlashChip*) override { return false; }
	bool serviceEraseTransaction(FlashChip*) override { return false; }
};

// --- A. the exact collision example named in the task text -----------------
void caseTheNamedCollisionIsResolved()
{
	std::cout << kTriggerMarker << std::endl;
	std::cout.flush();

	ControllerStub controller;
	TsuHarness tsu(&controller, Flash_Technology_Type::QLC);
	check(tsu.Divisor() == 4, "QLC's physical wordline divisor is its own bits-per-cell, 4");

	unsigned int nativeWordline = tsu.WordlineIdFor(0, 0, 7, 16);
	unsigned int pslcWordline = tsu.WordlineIdFor(0, 1, 9, 4);

	check(nativeWordline == 4, "native QLC PageID=16 addresses physical wordline 4 (16/4)");
	check(pslcWordline == 1, "PSLC PageID=4 (PSLC's own logical write #1) addresses physical wordline 1 (4/4), "
	      "not 4 -- the OLD formula (PageID/EffectiveOneShotBundleSize, which is 1 for a PSLC block) gave "
	      "WordlineID=4 here, an exact collision with the native transaction above despite addressing a "
	      "different physical row");
	check(nativeWordline != pslcWordline,
	      "mixed-density: these two transactions must NOT compare equal for multiplane grouping purposes -- "
	      "they address different physical wordlines, confirmed by the corrected formula, despite having "
	      "numerically collided under the old one");
}

// --- B. native/native grouping: matching physical wordlines -----------------
void caseNativeNativeMatchingWordlines()
{
	ControllerStub controller;
	TsuHarness tsu(&controller, Flash_Technology_Type::QLC);

	// Two native transactions on different planes, both addressing wordline
	// 4's own LSB sub-page (PageID 16) and CSB sub-page (PageID 17) -- same
	// wordline, different planes, different sub-pages: a legitimate
	// multiplane-eligible pair.
	unsigned int planeA = tsu.WordlineIdFor(0, 0, 7, 16);
	unsigned int planeB = tsu.WordlineIdFor(0, 1, 7, 17);
	check(planeA == 4 && planeB == 4,
	      "native/native: two sub-pages of the same wordline, on different planes, both compute WordlineID=4");
}

// --- C. native/native, nonmatching physical wordlines -----------------------
void caseNativeNativeNonmatchingWordlines()
{
	ControllerStub controller;
	TsuHarness tsu(&controller, Flash_Technology_Type::QLC);

	unsigned int wordline4 = tsu.WordlineIdFor(0, 0, 7, 16);
	unsigned int wordline5 = tsu.WordlineIdFor(0, 1, 7, 20);
	check(wordline4 != wordline5,
	      "native/native: different wordlines (4 vs 5) on different planes must not compare equal");
}

// --- D. pSLC/pSLC grouping: matching physical wordlines ---------------------
void casePslcPslcMatchingWordlines()
{
	ControllerStub controller;
	TsuHarness tsu(&controller, Flash_Technology_Type::QLC);

	// Both planes' PSLC pools at their own logical write index #2 (raw PageID
	// 2*4=8 each, per PslcCapacityModel's own stride) -- a legitimate
	// multiplane-eligible pair, each addressing physical wordline 2.
	unsigned int planeA = tsu.WordlineIdFor(0, 0, 11, 8);
	unsigned int planeB = tsu.WordlineIdFor(0, 1, 13, 8);
	check(planeA == 2 && planeB == 2,
	      "pSLC/pSLC: both planes' own logical write #2 compute the identical physical wordline 2");
}

// --- E. pSLC/pSLC, nonmatching physical wordlines ---------------------------
void casePslcPslcNonmatchingWordlines()
{
	ControllerStub controller;
	TsuHarness tsu(&controller, Flash_Technology_Type::QLC);

	unsigned int writeIndex1 = tsu.WordlineIdFor(0, 0, 11, 4);
	unsigned int writeIndex2 = tsu.WordlineIdFor(0, 1, 13, 8);
	check(writeIndex1 != writeIndex2,
	      "pSLC/pSLC: different logical write indices (1 vs 2) must not compare equal");
}

} // namespace

int main()
{
	caseTheNamedCollisionIsResolved();
	caseNativeNativeMatchingWordlines();
	caseNativeNativeNonmatchingWordlines();
	casePslcPslcMatchingWordlines();
	casePslcPslcNonmatchingWordlines();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
