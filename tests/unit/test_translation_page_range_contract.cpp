// The translation directory's upper bound is the highest VALID MVPN.
//
// N-58.  With L = availableLogicalPageNo and E = Translation_entries_per_page,
// an MVPN is lpa / E and the highest valid LPA is L - 1, so the largest MVPN any
// legal access can produce is
//
//     M = floor((L - 1) / E)
//
// and the device needs exactly N = ceil(L / E) = M + 1 translation pages.
//
// `Total_translation_pages_no` was floor(L / E), which equals M only when L is
// NOT an exact multiple of E.  At an exact multiple it is M + 1 -- one PAST the
// highest valid index.  One name carrying two meanings is why the consumers
// disagreed: five of them read it as an inclusive maximum (the allocation of
// T + 1 entries, the initialisation loop, the preconditioning audit loop, N-51's
// barrier guard, and the diagnostic that prints T + 1 as the page count) while
// two read it as a count -- `StoreMappingTableOnFlashAtStart` looped `< T` and
// `generateFlashReadRequestForMappingData` rejected `>= T`.
//
// The consequences were real, not cosmetic.  In every ordinary geometry (L is
// essentially never an exact multiple of E) the pre-storage left the final
// translation page unwritten, and a legitimate host access to a logical page in
// that final page ended the simulation with "Out of range virtual translation
// page number!".
//
// WHY THE BOUND MOVED RATHER THAN THE CONSUMERS.  Making T the true maximum
// leaves all five already-inclusive sites exactly correct and requires no change
// to N-51's test, whose probe is literally named `highestValidMvpn()` and whose
// assertion is that T itself is not refused -- a statement that becomes true in
// EVERY geometry rather than only in non-multiples.  Converting to count
// semantics instead would have reached the same behaviour by editing eight
// expressions and rewriting that test.
//
// WHAT THIS PINS, AND THE TRAP IT GUARDS.  The exact-multiple case is here
// because the obvious two-line repair -- widening the two exclusive bounds while
// leaving T = floor(L / E) -- is WRONG there: it would store a translation page
// whose MVPN no valid LPA can produce.  Case EXACT below requires exactly k
// pages and no page k, so that repair cannot be reintroduced.
//
// The directory's size is asserted through the range contract (T + 1 == ceil(L/E))
// and never by reading one past the end of the array.
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "Stats.h"
#include "PhysicalPageAddress.h"
#include "LogicalAddressPartitioningUnit.h"
#include "NVMPHYONFI.h"

using NVM::FlashMemory::PhysicalPageAddress;
using namespace SSD_Components;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingDomain::AddressMappingDomain "
	"total_translation_pages_no_is_the_highest_valid_mvpn";

// Small enough that an exact multiple is easy to hit, and the three geometry
// classes stay a few pages apart.
const unsigned int kE = 64;          // translation entries per page
const unsigned int kSectorsPerPage = 8;

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
{
	std::cout << (condition ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!condition) { if (!detail.empty()) { std::cout << "          " << detail << std::endl; } ++failures; }
	return condition;
}

template <class T>
bool checkEq(T got, T want, const std::string& what)
{
	return check(got == want, what,
		"got " + std::to_string(got) + ", want " + std::to_string(want));
}

std::vector<std::unique_ptr<DeviceStats>> stats_pool;
DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

// A domain built at a chosen L: the constructor derives availableLogicalPageNo
// from total_logical_sectors_no, so L is selected directly rather than hoping a
// device geometry lands on one.  That is what makes the exact-multiple case
// reachable at all.
AddressMappingDomain* domainWithLogicalPages(LPA_type L)
{
	static flash_channel_ID_type ch[1] = { 0 };
	static flash_chip_ID_type    cp[1] = { 0 };
	static flash_die_ID_type     di[1] = { 0 };
	static flash_plane_ID_type   pl[1] = { 0 };
	return new AddressMappingDomain(/*cmt_capacity*/ 1024, /*cmt_entry_size*/ 8, kE,
		/*CMT*/ nullptr, Flash_Plane_Allocation_Scheme_Type::CWDP,
		ch, 1, cp, 1, di, 1, pl, 1,
		/*total_physical_sectors*/ (PPA_type)L * kSectorsPerPage * 4,
		/*total_logical_sectors*/  (LHA_type)L * kSectorsPerPage,
		kSectorsPerPage);
}

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) { one.push_back((flash_channel_ID_type)i); }
	out.push_back(one);
	return out;
}

const unsigned int kCh = 1, kCp = 1, kDi = 1, kPl = 1, kBlocks = 64, kPages = 64;
const double kOverprovisioning = 0.1;

// Inert, except that it records nothing: StoreMappingTableOnFlashAtStart stamps
// each translation page it writes through the controller, so one has to exist.
class StubPhy : public NVMPHYONFI
{
public:
	StubPhy() : NVMPHYONFI("n58.phy", kCh, kCp, kDi, kPl) {}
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

static StubPhy g_phy;

// A real AddressMappingUnitPageLevel, so the child calls the production range
// check rather than re-evaluating the relation here.
class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe()
		: AddressMappingUnitPageLevel("n58.amu", nullptr, &g_phy, &block_manager_,
			/*ideal_mapping_table*/ false, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, 1, kCh, kCp, kDi, kPl,
			assignAll(kCh), assignAll(kCp), assignAll(kDi), assignAll(kPl),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdp*/ false, newDeviceStats(),
			Utils::LogicalAddressPartition(HostInterface_Types::NVME, 1, kCh, kCp, kDi, kPl,
				assignAll(kCh), assignAll(kCp), assignAll(kDi), assignAll(kPl),
				kBlocks, kPages, kSectorsPerPage, kOverprovisioning)) {}
	using AddressMappingUnitPageLevel::domains;
	using AddressMappingUnitPageLevel::generateFlashReadRequestForMappingData;
	using AddressMappingUnitPageLevel::StoreMappingTableOnFlashAtStart;
	unsigned int populatedGtdEntries()
	{
		unsigned int n = 0;
		for (MVPN_type m = 0; m <= domains[0]->Total_translation_pages_no; m++) {
			if (domains[0]->GlobalTranslationDirectory[m].MPPN != (MPPN_type)NO_MPPN) { n++; }
		}
		return n;
	}
	bool topEntryPopulated()
	{
		return domains[0]->GlobalTranslationDirectory[domains[0]->Total_translation_pages_no].MPPN
			!= (MPPN_type)NO_MPPN;
	}
	LPA_type logicalPages() { return domains[0]->availableLogicalPageNo; }
	MVPN_type highestValidMvpn() { return domains[0]->Total_translation_pages_no; }
	unsigned int entriesPerPage() { return domains[0]->Translation_entries_per_page; }
	// An LPA whose MVPN is exactly `mvpn`, and one whose MVPN is mvpn + 1.
	LPA_type lpaWithin(MVPN_type mvpn) { return (LPA_type)mvpn * entriesPerPage(); }
	LPA_type lpaAbove(MVPN_type mvpn) { return (LPA_type)(mvpn + 1) * entriesPerPage(); }
private:
	static FlashBlockManagerMultiStream block_manager_;
};

FlashBlockManagerMultiStream AmuProbe::block_manager_(nullptr, 100000, 1, kCh, kCp, kDi, kPl, kBlocks, kPages);

MVPN_type expectedMax(LPA_type L) { return (MVPN_type)((L - 1) / kE); }
MVPN_type expectedCount(LPA_type L) { return (MVPN_type)((L + kE - 1) / kE); }

// A and B and C for one geometry class.
void runGeometry(const std::string& label, LPA_type L)
{
	std::unique_ptr<AddressMappingDomain> d(domainWithLogicalPages(L));
	const LPA_type  realL = d->availableLogicalPageNo;
	const MVPN_type T     = d->Total_translation_pages_no;

	checkEq<LPA_type>(realL, L, label + ": the domain really has the requested logical page count");

	// ---- A.  True max-index semantics. --------------------------------------
	checkEq<MVPN_type>(T, expectedMax(realL),
		label + ": A -- Total_translation_pages_no == floor((L-1)/E), the highest valid MVPN");

	// ---- B.  Exhaustive over every valid LPA. -------------------------------
	MVPN_type lo = (MVPN_type)-1, hi = 0;
	bool all_within = true;
	for (LPA_type lpa = 0; lpa < realL; lpa++) {
		const MVPN_type m = (MVPN_type)(lpa / kE);   // the production formula, getMVPN
		if (m < lo) { lo = m; }
		if (m > hi) { hi = m; }
		if (m > T) { all_within = false; }
	}
	checkEq<MVPN_type>(lo, (MVPN_type)0, label + ": B -- the lowest MVPN any valid LPA produces is 0");
	checkEq<MVPN_type>(hi, expectedMax(realL), label + ": B -- the highest MVPN any valid LPA produces is floor((L-1)/E)");
	check(all_within, label + ": B -- every MVPN a valid LPA produces is <= Total_translation_pages_no");
	checkEq<MVPN_type>(hi, T, label + ": B -- and the maximum reached is exactly the bound, so the bound is tight");

	// ---- C.  The directory's logical element count. -------------------------
	// Asserted through the contract, never by reading past the end of the array.
	checkEq<MVPN_type>((MVPN_type)(T + 1), expectedCount(realL),
		label + ": C -- the directory holds T + 1 == ceil(L/E) entries");

	// Every entry the contract claims exists is readable and initialised.
	bool initialised = true;
	for (MVPN_type m = 0; m <= T; m++) {
		if (d->GlobalTranslationDirectory[m].MPPN != (MPPN_type)NO_MPPN) { initialised = false; }
	}
	check(initialised, label + ": C -- every entry 0..T is initialised to NO_MPPN by the constructor");
}

}  // namespace

int main(int argc, char** argv)
{
	// --boundary/--past: a child process for the range check, because the
	// rejection path ends the process by design.  Same arrangement as
	// test_translation_directory_bounds.
	if (argc > 1) {
		// The real mapping-read path, in a child: its rejection calls PRINT_ERROR,
		// which ends the process by design.  The parent inspects stderr for the
		// specific diagnostic rather than the exit status, because the ACCEPTED case
		// goes on to touch an FTL this harness does not build -- reaching that point
		// is itself the evidence that the range check let the MVPN through.
		const bool past = (std::strcmp(argv[1], "--past") == 0);
		AmuProbe amu;
		const MVPN_type T = amu.highestValidMvpn();
		const LPA_type lpa = past ? amu.lpaAbove(T) : amu.lpaWithin(T);
		amu.generateFlashReadRequestForMappingData(0, lpa);
		return 0;
	}

	std::cout << kTrigger << std::endl;
	std::cout.flush();

	const unsigned int k = 5;
	const LPA_type exact = (LPA_type)k * kE;          // L = kE
	const LPA_type below = exact - 1;                 // L = kE - 1
	const LPA_type above = exact + 1;                 // L = kE + 1

	runGeometry("EXACT  (L=kE)  ", exact);
	runGeometry("BELOW  (L=kE-1)", below);
	runGeometry("ABOVE  (L=kE+1)", above);

	// ---- The exact-multiple contract, stated as numbers. --------------------
	{
		std::unique_ptr<AddressMappingDomain> d(domainWithLogicalPages(exact));
		checkEq<MVPN_type>(d->Total_translation_pages_no, (MVPN_type)(k - 1),
			"EXACT: T == k-1 -- the bound is NOT one past the highest valid index");
		checkEq<MVPN_type>((MVPN_type)(d->Total_translation_pages_no + 1), (MVPN_type)k,
			"EXACT: the directory's logical size is exactly k, with no unreachable slot");
		// The trap guard: widening the two bounds while leaving T = floor(L/E) would
		// make this k+1 and would store a page no LPA can address.
		check((MVPN_type)((exact - 1) / kE) == (MVPN_type)(k - 1),
			"EXACT: no valid LPA produces MVPN k, so a page k must never be created");
	}

	// ---- D.  Pre-storage writes the whole mapping table. --------------------
	// On the natural geometry (always a non-multiple in practice), which is the
	// class where the final partial page was being left unwritten.
	{
		AmuProbe amu;
		const MVPN_type T = amu.highestValidMvpn();
		const LPA_type  L = amu.logicalPages();
		const unsigned int E = amu.entriesPerPage();
		checkEq<unsigned int>(amu.populatedGtdEntries(), 0u,
			"D: before pre-storage no translation page is on flash");

		amu.StoreMappingTableOnFlashAtStart();

		checkEq<unsigned int>(amu.populatedGtdEntries(), (unsigned int)(T + 1),
			"D: StoreMappingTableOnFlashAtStart populates exactly T + 1 == ceil(L/E) "
			"translation pages");
		check(amu.topEntryPopulated(),
			"D: the final translation page -- the partial one covering the last "
			+ std::to_string(L % E == 0 ? E : (unsigned int)(L % E)) + " logical pages -- is stored");
	}

	// ---- E.  The read range, on the real mapping-read path. -----------------
	// AddressMappingDomain lets L be chosen directly, which is what makes the
	// exact-multiple case above reachable at all; AddressMappingUnitPageLevel
	// derives L from the logical-address partition, so this half runs on whatever
	// L that geometry yields -- always a non-multiple in practice, which is the
	// class the live defect was in.  The exact-multiple read contract is covered
	// above by the arithmetic the same bound is built from.
	{
		for (int past = 0; past <= 1; past++) {
			int fds[2];
			if (pipe(fds) != 0) { check(false, "E: could not create a pipe"); break; }
			pid_t pid = fork();
			if (pid == 0) {
				close(fds[0]);
				dup2(fds[1], STDERR_FILENO);
				int devnull = open("/dev/null", O_WRONLY);
				if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); }
				const char* flag = past ? "--past" : "--boundary";
				execl(argv[0], argv[0], flag, (char*)nullptr);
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
			const bool refused = err.find("Out of range virtual translation page number") != std::string::npos;
			if (past) {
				check(refused, "E: MVPN T+1 is refused by the real mapping-read range check");
			} else {
				check(!refused, "E: the highest valid MVPN T is NOT refused by the real "
					"mapping-read range check", "stderr: " + err.substr(0, 120));
			}
		}
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
