// A translation page keeps the placement identity it already has when it is
// rewritten at run time.
//
// N-59.  SEED AT BIRTH, PRESERVE THEREAFTER.  Mapping pages are internal FTL
// metadata.  Every path that writes one reaches the same allocator,
// `FlashBlockManagerFDP::AllocateBlockPageForAddrTranslationWrite`, which
// validates the transaction's FDP placement identity and selects
// `Translation_wf[managementId(stream, rgi, ruh)]` from it -- so the identity is
// the frontier selector, not decoration.  The identity itself lives in the Global
// Translation Directory: `allocatePageInPlaneForTranslationWrite` records it per
// MVPN after EVERY translation-page allocation.
//
//   * `StoreMappingTableOnFlashAtStart` is the ORIGIN event.  There is no prior
//     identity to preserve, so it seeds one from `block_manager->DefaultFDPInfo()`
//     -- for FDP, {DEFAULT_RGI_, DEFAULT_RUH_}.  Case A pins that seeding.
//   * Translation GC already PRESERVES: `GCAndWLUnitBase` copies the victim
//     block's identity into the migration write rather than re-deriving one.
//   * `generateFlashWritebackRequestForMappingData` supplied
//     `*FDPPlacementIdentifierType::Null()` -- {INVALID_VALUE, INVALID_VALUE} --
//     which is exactly what `validateFDPInfo` exists to reject, so the FIRST dirty
//     mapping-page eviction ended the simulation with "No FDP placement identifier
//     found for the write transaction!".  It now preserves the identity the GTD
//     already holds for that MVPN.
//
// This test asserts the CONTRACT -- which identity the page ends up with, and
// which frontier and block it lands on -- never the mechanism by which the
// writeback obtains it.  In particular it does NOT assert that the writeback
// calls `DefaultFDPInfo()`; it must not, because that override returns memory no
// caller can free safely, and calling it per writeback would amplify an
// independent pre-existing ownership defect.
//
// The combination that reaches this path is supported: nothing couples FDP to the
// mapping model, `Ideal_Mapping_Table` DEFAULTS TO FALSE, and a finite CMT is
// ordinary.  No tracked configuration reaches it only because all of them set
// `Ideal_Mapping_Table=true`, under which `requestMappingEntry` -- the sole caller
// of both mapping-flash generators -- is unreachable.
//
// WHY NOT THE HOST HANDLE.  A translation page covers a fixed window of
// `Translation_entries_per_page` consecutive LPAs, chosen by `lpa / E` with no
// reference to any handle.  Case F below shows one such window carrying several
// different per-LPA identities at once -- a host handle, DEFAULT_RUH_ for pages
// born from a read of an unmapped LPA (N-54), and INVALID_VALUE for LPAs never
// touched.  "The handle of the write that dirtied it" is therefore not a property
// the page has, and a repair that copied it would be arbitrary.  That case exists
// to make such a repair fail.
//
// WHAT IS NOT CHANGED.  Host data placement still uses the user's handle and
// `Data_wf` (case E).  The identity is read back by `AllocateBlockPageForAddrTranslationWrite`
// as before, N-52's replacement rule is untouched, and the two isolation modes
// behave identically here because the mode is consulted only in the data-GC
// allocator.
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <list>
#include <memory>
#include <set>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerFDP.h"
#include "GCAndWLUnitBase.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "PhysicalPageAddress.h"
#include "LogicalAddressPartitioningUnit.h"
#include "NVMPHYONFI.h"
#include "FTL.h"
#include "TSUBase.h"

using NVM::FlashMemory::PhysicalPageAddress;
using namespace SSD_Components;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::generateFlashWritebackRequestForMappingData "
	"translation_writeback_carries_the_internal_placement_identity";

const unsigned int kCh = 1, kCp = 1, kDi = 1, kPl = 2;
const unsigned int kBlocks = 256, kPages = 64, kSectorsPerPage = 8, kStreams = 1;
const double kOverprovisioning = 0.1;

// Mirror FlashBlockManagerFDP's private constants.
const uint16_t kDefaultRuh = FDPPlacementIdentifierType::HANDLE_COUNT - 1;   // 10
const uint16_t kDefaultRgi = 0;
const uint16_t kHostHandle = 1;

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

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) { one.push_back((flash_channel_ID_type)i); }
	out.push_back(one);
	return out;
}

class StubPhy : public NVMPHYONFI
{
public:
	StubPhy() : NVMPHYONFI("n59.phy", kCh, kCp, kDi, kPl) {}
	void ChangeFlashPageStatusForPreconditioning(const PhysicalPageAddress&, const LPA_type) override {}
	LPA_type GetMetadata(flash_channel_ID_type, flash_chip_ID_type, flash_die_ID_type,
		flash_plane_ID_type, flash_block_ID_type, flash_page_ID_type) override { return NO_LPA; }
	BusChannelStatus GetChannelStatus(flash_channel_ID_type) override { return BusChannelStatus::IDLE; }
	NVM::FlashMemory::FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override { return nullptr; }
	bool HasSuspendedCommand(NVM::FlashMemory::FlashChip*) override { return false; }
	ChipStatus GetChipStatus(NVM::FlashMemory::FlashChip*) override { return ChipStatus::IDLE; }
	bool IsDieAvailable(NVM::FlashMemory::FlashChip*, flash_die_ID_type) override { return true; }
	bool IsDieSuspendable(NVM::FlashMemory::FlashChip*, flash_die_ID_type) override { return false; }
	sim_time_type ExpectedFinishTime(NVM::FlashMemory::FlashChip*) override { return 0; }
	void SendCommandToChip(std::list<NVMTransactionFlash*>&) override {}
	void ChangeMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, const void*) override {}
	void ReadMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, void*) override {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
};

// `generateFlashWritebackRequestForMappingData` submits its read and write
// transactions through `_ftl->TSU`.  `PrepareForTransactionSubmit` and
// `SubmitTransaction` are non-virtual and only push into `transaction_receive_slots`,
// so a TSU whose four pure virtuals are inert is enough to let the production
// path run to the allocator -- and the collected transactions are then exactly
// what the allocator was handed.
class StubTsu : public TSUBase
{
public:
	StubTsu(FTL* ftl)
		: TSUBase("n59.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
			Flash_Technology_Type::QLC, kCh, kCp, kDi, kPl,
			false, false, false, 0, 0, 0) {}
	void Schedule() override {}
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	const std::list<NVMTransactionFlash*>& collected() const { return transaction_receive_slots; }
protected:
	bool serviceReadTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceWriteTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceEraseTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
};

class StubGcUnit : public GCAndWLUnitBase
{
public:
	StubGcUnit(FlashBlockManagerBase* bm)
		: GCAndWLUnitBase("n59.gc", nullptr, bm, nullptr, nullptr,
			GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.01,
			kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			false, 0.0, 1, false, false, 100, 1, newDeviceStats()) {}
	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override {}
};

// The whole mapping stack, with a FINITE CMT so a dirty eviction is forced.
class Fixture
{
public:
	StubPhy phy;
	FlashBlockManagerFDP bm;
	StubGcUnit gc;
	FTL ftl;
	StubTsu tsu;

	class Amu : public AddressMappingUnitPageLevel
	{
	public:
		Amu(FTL* ftl, NVMPHYONFI* p, FlashBlockManagerBase* b, unsigned int cmt_bytes)
			: AddressMappingUnitPageLevel("n59.amu", ftl, p, b,
				/*ideal_mapping_table*/ false, cmt_bytes,
				Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams, kCh, kCp, kDi, kPl,
				assignAll(kCh), assignAll(kCp), assignAll(kDi), assignAll(kPl),
				kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
				kOverprovisioning, /*fdp*/ true, newDeviceStats(),
				Utils::LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
					kCh, kCp, kDi, kPl, assignAll(kCh), assignAll(kCp), assignAll(kDi),
					assignAll(kPl), kBlocks, kPages, kSectorsPerPage, kOverprovisioning)) {}
		using AddressMappingUnitPageLevel::domains;
		using AddressMappingUnitPageLevel::StoreMappingTableOnFlashAtStart;
		using AddressMappingUnitPageLevel::generateFlashWritebackRequestForMappingData;
		using AddressMappingUnitPageLevel::allocatePlaneForUserWrite;
		using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
		using AddressMappingUnitPageLevel::getMVPN;
		using AddressMappingUnitPageLevel::getStartLPNInMVP;
		using AddressMappingUnitPageLevel::getEndLPNInMVP;
		using AddressMappingUnitPageLevel::ppaToAddress;
		MVPN_type topMvpn() { return domains[0]->Total_translation_pages_no; }
		unsigned int entriesPerPage() { return domains[0]->Translation_entries_per_page; }
		LPA_type logicalPages() { return domains[0]->availableLogicalPageNo; }
		GTDEntryType& gtd(MVPN_type m) { return domains[0]->GlobalTranslationDirectory[m]; }
		CachedMappingTable* cmt() { return domains[0]->CMT; }
		GMTEntryType& gmt(LPA_type l) { return domains[0]->GlobalMappingTable[l]; }
	};
	Amu amu;

	Fixture(RUHIsolationModes mode, unsigned int cmt_bytes)
		: bm(nullptr, 100000, kStreams, kCh, kCp, kDi, kPl, kBlocks, kPages, mode),
		  gc(&bm),
		  ftl("n59.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			  1000, 10000, kOverprovisioning, 100000, 1, newDeviceStats()),
		  tsu(&ftl),
		  amu(&ftl, &phy, &bm, cmt_bytes)
	{
		bm.SetGCAndWLUnit(&gc);
		ftl.TSU = &tsu;
		ftl.BlockManager = &bm;
		ftl.Address_Mapping_Unit = &amu;
		ftl.GC_and_WL_Unit = &gc;
	}
};

// Which Translation_wf slot currently holds `block`.  With one stream the slot
// index IS the frontier's handle.
bool findTranslationSlot(PlaneBookKeepingType* pbk, flash_block_ID_type block, unsigned int& slot)
{
	for (unsigned int g = 0; g < pbk->AllocationGroupCount; g++) {
		if (pbk->Translation_wf[g] != nullptr && pbk->Translation_wf[g]->BlockID == block) {
			slot = g; return true;
		}
	}
	return false;
}

// Dirties one CMT entry for `lpa` so the MVPN has something to write back.
void dirtyOneEntry(Fixture& f, LPA_type lpa)
{
	f.amu.cmt()->ReserveSlotForLpn(0, lpa);
	f.amu.cmt()->InsertNewMappingInfo(0, lpa, /*ppa*/ 1234, FULL_PROGRAMMED_PAGE,
		kDefaultRgi, kHostHandle);
	// UpdateMappingInfo is what marks the slot dirty, which is the state the
	// writeback exists to flush.
	f.amu.cmt()->UpdateMappingInfo(0, lpa, /*ppa*/ 1234, FULL_PROGRAMMED_PAGE,
		kDefaultRgi, kHostHandle);
}

}  // namespace

int main(int argc, char** argv)
{
	// The child runs only the writeback, because the pre-fix rejection calls
	// PRINT_ERROR, which ends the process by design.
	if (argc > 1 && std::strcmp(argv[1], "--writeback") == 0) {
		Fixture f(RUHIsolationModes::PERSISTENTLY_ISOLATED, 4096);
		f.amu.StoreMappingTableOnFlashAtStart();
		const LPA_type lpa = f.amu.entriesPerPage();     // MVPN 1, a middle page
		dirtyOneEntry(f, lpa);
		f.amu.generateFlashWritebackRequestForMappingData(0, lpa);
		std::cout << "WRITEBACK-COMPLETED" << std::endl;
		return 0;
	}

	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A.  The startup contract the writeback must match. -----------------
	{
		Fixture f(RUHIsolationModes::PERSISTENTLY_ISOLATED, 4096);
		f.amu.StoreMappingTableOnFlashAtStart();
		bool all_default = true;
		for (MVPN_type m = 0; m <= f.amu.topMvpn(); m++) {
			if (f.amu.gtd(m).MPPN == (MPPN_type)NO_MPPN
				|| f.amu.gtd(m).reclaimGroupId != kDefaultRgi
				|| f.amu.gtd(m).reclaimUnitId != kDefaultRuh) { all_default = false; }
		}
		check(all_default,
			"A: every translation page is SEEDED at startup with the internal identity "
			"{DEFAULT_RGI_, DEFAULT_RUH_}, recorded per MVPN in the GTD");
	}

	// ---- B.  The runtime writeback completes. -------------------------------
	{
		int fds[2];
		if (pipe(fds) != 0) {
			check(false, "B: could not create a pipe");
		} else {
			pid_t pid = fork();
			if (pid == 0) {
				close(fds[0]);
				dup2(fds[1], STDERR_FILENO);
				int devnull = open("/dev/null", O_WRONLY);
				if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); }
				execl(argv[0], argv[0], "--writeback", (char*)nullptr);
				_exit(127);
			}
			close(fds[1]);
			std::string err;
			char buf[512];
			ssize_t n;
			while ((n = read(fds[0], buf, sizeof buf)) > 0) { err.append(buf, (size_t)n); }
			close(fds[0]);
			int status = 0;
			waitpid(pid, &status, 0);
			check(err.find("No FDP placement identifier found") == std::string::npos,
				"B: the runtime mapping writeback is NOT refused for want of a placement "
				"identity", "stderr: " + err.substr(0, 140));
			check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
				"B: and the writeback path completes",
				WIFEXITED(status) ? ("exit " + std::to_string(WEXITSTATUS(status)))
				                  : "killed by a signal");
		}
	}

	// ---- C and D.  Destination frontier, block metadata and the GTD. --------
	{
		Fixture f(RUHIsolationModes::PERSISTENTLY_ISOLATED, 4096);
		f.amu.StoreMappingTableOnFlashAtStart();
		const LPA_type lpa = f.amu.entriesPerPage();
		const MVPN_type mvpn = f.amu.getMVPN(lpa, 0);
		const MPPN_type before = f.amu.gtd(mvpn).MPPN;
		dirtyOneEntry(f, lpa);
		f.amu.generateFlashWritebackRequestForMappingData(0, lpa);

		const MPPN_type after = f.amu.gtd(mvpn).MPPN;
		check(after != (MPPN_type)NO_MPPN && after != before,
			"D: the writeback allocated a new translation page and recorded its MPPN",
			"before " + std::to_string((long long)before) + ", after " + std::to_string((long long)after));
		check(f.amu.gtd(mvpn).reclaimGroupId == kDefaultRgi
			&& f.amu.gtd(mvpn).reclaimUnitId == kDefaultRuh,
			"D: the writeback PRESERVED the identity -- the GTD entry still carries "
			"{DEFAULT_RGI_, DEFAULT_RUH_}",
			"{" + std::to_string(f.amu.gtd(mvpn).reclaimGroupId) + ","
				+ std::to_string(f.amu.gtd(mvpn).reclaimUnitId) + "}");

		PhysicalPageAddress addr;
		f.amu.ppaToAddress(after, addr);
		PlaneBookKeepingType* pbk = f.bm.GetPlaneBookkeepingEntry(addr);
		unsigned int slot = 0;
		const bool found = findTranslationSlot(pbk, addr.BlockID, slot);
		check(found, "C: the new page lies on a translation write frontier");
		if (found) {
			check(slot == kDefaultRuh,
				"C: and that frontier is Translation_wf[DEFAULT_RUH_], not a host handle's",
				"slot " + std::to_string(slot));
			check(pbk->Blocks[addr.BlockID].reclaimGroupId == kDefaultRgi
				&& pbk->Blocks[addr.BlockID].reclaimUnitId == kDefaultRuh,
				"C: and the destination block carries {DEFAULT_RGI_, DEFAULT_RUH_}",
				"{" + std::to_string(pbk->Blocks[addr.BlockID].reclaimGroupId) + ","
					+ std::to_string(pbk->Blocks[addr.BlockID].reclaimUnitId) + "}");
		}
	}

	// ---- E.  Host data placement is untouched. ------------------------------
	{
		Fixture f(RUHIsolationModes::PERSISTENTLY_ISOLATED, 4096);
		f.amu.StoreMappingTableOnFlashAtStart();
		PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
		NVMTransactionFlashWR* wr = new NVMTransactionFlashWR(
			Transaction_Source_Type::USERIO, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			/*lpa*/ 7, NO_PPA, at, nullptr,
			FDPPlacementIdentifierType(kDefaultRgi, kHostHandle), 0, nullptr,
			FULL_PROGRAMMED_PAGE, 0);
		f.amu.allocatePlaneForUserWrite(wr);
		f.bm.AllocateBlockPageUserWrite(wr);

		check(wr->fdpPlacementIdentifier.placementHandle == kHostHandle,
			"E: the host write keeps its own placement handle",
			"handle " + std::to_string(wr->fdpPlacementIdentifier.placementHandle));
		PlaneBookKeepingType* pbk = f.bm.GetPlaneBookkeepingEntry(wr->address);
		check(pbk->Data_wf[kHostHandle] != nullptr
			&& pbk->Data_wf[kHostHandle]->BlockID == wr->address.BlockID,
			"E: it lands on Data_wf[H], not on any translation frontier");
		check(pbk->Blocks[wr->address.BlockID].reclaimUnitId == kHostHandle
			&& pbk->Blocks[wr->address.BlockID].reclaimGroupId == kDefaultRgi,
			"E: and its block carries {0, H} -- the internal handle does not bleed into "
			"user data",
			"{" + std::to_string(pbk->Blocks[wr->address.BlockID].reclaimGroupId) + ","
				+ std::to_string(pbk->Blocks[wr->address.BlockID].reclaimUnitId) + "}");
		delete wr;
	}

	// ---- F.  One translation page spans several per-LPA identities. ---------
	// This is why the identity cannot be "the handle of the write that dirtied
	// the page": the window is chosen by lpa / E and knows nothing of handles.
	{
		Fixture f(RUHIsolationModes::PERSISTENTLY_ISOLATED, 4096);
		const MVPN_type mvpn = 0;
		const LPA_type s0 = f.amu.getStartLPNInMVP(mvpn);
		// Two LPAs in the SAME window, given different identities through the production
		// setter -- `AddressMappingDomain::UpdateMappingInfo`, the one every write path
		// goes through -- rather than by writing the members directly.  The two values
		// are the ones production really produces: a host write's own handle, and
		// DEFAULT_RUH_ for a page born from a read of an unmapped LPA (N-54).
		// Both LPAs must be resident first: with a finite CMT, UpdateMappingInfo
		// forwards to the cache, which asserts the entry exists.  That is the same
		// reserve-then-update order the host write path uses.
		f.amu.cmt()->ReserveSlotForLpn(0, s0);
		f.amu.cmt()->InsertNewMappingInfo(0, s0, /*ppa*/ 11, FULL_PROGRAMMED_PAGE,
			kDefaultRgi, kHostHandle);
		f.amu.cmt()->ReserveSlotForLpn(0, s0 + 1);
		f.amu.cmt()->InsertNewMappingInfo(0, s0 + 1, /*ppa*/ 12, FULL_PROGRAMMED_PAGE,
			kDefaultRgi, kDefaultRuh);
		f.amu.domains[0]->UpdateMappingInfo(/*ideal_mapping*/ false, 0, s0,
			/*ppa*/ 11, FULL_PROGRAMMED_PAGE, kDefaultRgi, kHostHandle);
		f.amu.domains[0]->UpdateMappingInfo(/*ideal_mapping*/ false, 0, s0 + 1,
			/*ppa*/ 12, FULL_PROGRAMMED_PAGE, kDefaultRgi, kDefaultRuh);

		std::set<uint16_t> handles;
		const LPA_type e0 = f.amu.getEndLPNInMVP(mvpn);
		for (LPA_type l = s0; l <= e0 && l < f.amu.logicalPages(); l++) {
			handles.insert(f.amu.gmt(l).reclaimUnitId);
		}
		check(handles.size() > 1,
			"F: one translation page represents LPAs carrying MORE THAN ONE placement "
			"identity, so no host handle can represent it -- a repair that inherited the "
			"dirtying write's handle would be arbitrary",
			"distinct identities: " + std::to_string(handles.size()));
		check(f.amu.getMVPN(s0, 0) == f.amu.getMVPN(s0 + 1, 0),
			"F: and those LPAs really do share one MVPN");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
