// Focused linked test: the statistics an FTL reports belong to one device.
//
// Every counter FTL::ReportResultsInXML emits describes one flash device: the
// commands its own PHY issued, the mapping traffic and CMT activity of its own
// address mapping unit, the executions of its own garbage collection and wear
// levelling unit.  They used to be class-static members of a never-instantiated
// `Stats`, so the storage was process-wide while the meaning was per device.
// Every SplitFTL and JBOF configuration with SSD_Device_Count > 1 builds several
// devices - StorageSubsystemBuilder calls buildSSDDevice in a loop - and with
// more than one of them:
//
//   * every device's components incremented one shared set of counters;
//   * every device then reported the sum over all devices as its own figures;
//   * and each new FTL constructor called Stats::InitStats, which zeroed what
//     the devices built before it had already recorded.
//
// An SSDDevice now owns a DeviceStats by value and hands a reference to the four
// components that write it.  This test asserts the ownership through the
// production reporting path: it writes a distinct signature into each device's
// counters, calls the real FTL::ReportResultsInXML, and reads the numbers back
// out of the XML that production emits - so a field routed to the wrong device,
// or summed across devices, is visible as the wrong number.
//
// The values are written directly rather than produced by a simulated workload
// because the property under test is ownership, not accounting: a component
// holds a reference to one device's counters, and this fixes which counters a
// given device reports.  Whether the whole wired device produces the same
// figures as before is a separate claim, checked end to end by tests/nvme.
//
// Scenarios C and D originally asserted "byte-for-byte
// identical over the whole object" with a raw memcmp-equivalent
// (std::vector<unsigned char> equality over sizeof(DeviceStats)). This is a
// CONFIRMED, DEMONSTRATED structure-padding artifact, not a value mismatch:
// DeviceStats has two compiler-inserted alignment gaps (4 bytes immediately
// before GC_page_copies_per_ruh, which needs 8-byte alignment after a run of
// 4-byte members; 4 bytes of trailing padding after the object's last 4-byte
// member, so the whole object's size is a multiple of its own 8-byte
// alignment). Padding is never touched by any member's initializer, so it
// retains whatever bytes were already in that memory -- typically zero on a
// freshly-mapped heap page, but genuinely uninitialized leftover stack
// content on a reused stack frame. A disposable, out-of-tree reproduction
// (constructing a heap DeviceStats after prior stack activity, then a stack
// DeviceStats, and diffing every byte) reproduced this deterministically at
// EXACTLY these two padding ranges and nowhere else; a probe built directly
// into a scratch copy of this file confirmed, against the real production
// FTL/DeviceStats, that the 5 bytes this test's own failure differed on were
// offsets 15620 (1 of the 4-byte internal gap) and 17860-17863 (the full
// 4-byte trailing gap) -- never inside any named member, including the ones
// this file's own field tables below did not previously cover.
//
// The repair: compare semantic field VALUES, not raw object representation.
// `kExtraULFields`/`kExtraUIFields`/`kExtraULArrays` below extend this file's
// existing reported-field tables to cover the entire DeviceStats contract,
// including members FTL::ReportResultsInXML only reports conditionally (the
// pSLC/fold-back block is gated on `BlockManager->PslcEnabled()`, and this
// test's FTL never sets a BlockManager -- confirmed in FTL.cpp's own comment
// at the null check guarding that block) or sparsely (GC_page_copies_per_ruh
// only reports a handle that actually saw a copy). Those members are
// compared directly against DeviceStats, not through the XML report.
//
// `assertDeviceStatsFullyCovered()` is this repair's maintenance mechanism:
// it marks every byte this test's field tables are responsible for, marks
// the two documented padding ranges explicitly, and requires the union to
// be the ENTIRE object with no gap and no double-coverage. A future field
// added to DeviceStats without a matching entry here grows sizeof(DeviceStats)
// while this test's own byte accounting does not, so the uncovered gap is
// caught by name and by offset -- not silently passed, and not confused with
// padding, because padding's own two ranges are independently justified
// above from the real compiler's own layout rather than asserted by fiat.

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "FTL.h"
#include "Stats.h"
#include "XMLWriter.h"
#include "../sim/Engine.h"

using SSD_Components::DeviceStats;
using SSD_Components::FTL;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER FTL::ReportResultsInXML statistics_are_per_device";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Every FTL records into the counters of the device it belongs to, and in
// production the SSDDevice owns them and outlives its FTL.  This pool stands in
// for that: one DeviceStats per FTL, at a stable address, released only when the
// process ends - so no FTL here can outlive its own counters.
std::vector<std::unique_ptr<DeviceStats>> stats_pool;

DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

// A small but valid geometry; none of it is exercised, because reporting is what
// is under test.
FTL* makeFtl(const std::string& id, int seed)
{
	return new FTL(id, /*data_cache*/ nullptr,
		/*channel_no*/ 2, /*chipsPerChannel*/ 1, /*die_no_per_chip*/ 1, /*plane_no_per_die*/ 1,
		/*block_no_per_plane*/ 8, /*page_no_per_block*/ 16, /*page_size_in_sectors*/ 8,
		/*avg_flash_read_latency*/ 1000, /*avg_flash_program_latency*/ 10000,
		/*over_provisioning_ratio*/ 0.1, /*max_allowed_block_erase_count*/ 1000, seed,
		newDeviceStats());
}

// The reported fields, paired with the member each one is read from.  This is
// the reporting contract of FTL::ReportResultsInXML, restated once so that a
// value arriving from the wrong device can be named.
struct ULField { const char* attr; unsigned long DeviceStats::* member; };
struct UIField { const char* attr; unsigned int DeviceStats::* member; };

const ULField kULFields[] = {
	{ "Issued_UserIO_Flash_Read_Transaction", &DeviceStats::IssuedUserIOReadTransaction },
	{ "Issued_Mapping_Flash_Read_Transaction", &DeviceStats::IssuedMappingReadTransaction },
	{ "Issued_GC_Flash_Read_Transaction", &DeviceStats::IssuedGCReadTransaction },
	{ "Issued_Single_Flash_Read_CMD", &DeviceStats::IssuedSingleReadCMD },
	{ "Issued_Flash_Interleaved_Read_CMD", &DeviceStats::IssuedInterleaveReadCMD },
	{ "Issued_Flash_Multiplane_Read_CMD", &DeviceStats::IssuedMultiplaneReadCMD },
	{ "Issued_Flash_Copyback_Read_CMD", &DeviceStats::IssuedCopybackReadCMD },
	{ "Issued_Flash_Multiplane_Copyback_Read_CMD", &DeviceStats::IssuedMultiplaneCopybackReadCMD },
	{ "Issued_UserIO_Flash_Program_Transaction", &DeviceStats::IssuedUserIOProgramTransaction },
	{ "Issued_Mapping_Flash_Program_Transaction", &DeviceStats::IssuedMappingProgramTransaction },
	{ "Issued_GC_Flash_Program_Transaction", &DeviceStats::IssuedGCProgramTransaction },
	{ "Issued_Single_Flash_Program_CMD", &DeviceStats::IssuedSingleProgramCMD },
	{ "Issued_Flash_Interleaved_Program_CMD", &DeviceStats::IssuedInterleaveProgramCMD },
	{ "Issued_Flash_Multiplane_Program_CMD", &DeviceStats::IssuedMultiplaneProgramCMD },
	{ "Issued_Flash_Interleaved_Multiplane_Program_CMD", &DeviceStats::IssuedInterleaveMultiplaneProgramCMD },
	{ "Issued_Flash_Copyback_Program_CMD", &DeviceStats::IssuedCopybackProgramCMD },
	{ "Issued_Flash_Multiplane_Copyback_Program_CMD", &DeviceStats::IssuedMultiplaneCopybackProgramCMD },
	// The one-shot program commands (Q-12).  Listed here for the same reason as
	// every other counter in this table: so that a value arriving from the wrong
	// device can be named, and so the reported-field count stays derived from the
	// contract rather than from a number someone has to remember to change.
	{ "Issued_Single_Plane_One_Shot_Program_CMD", &DeviceStats::IssuedSinglePlaneOneShotProgramCMD },
	{ "Issued_Multiplane_One_Shot_Program_CMD", &DeviceStats::IssuedMultiplaneOneShotProgramCMD },
	{ "Issued_Flash_Erase_CMD", &DeviceStats::IssuedEraseCMD },
	{ "Issued_Flash_Interleaved_Erase_CMD", &DeviceStats::IssuedInterleaveEraseCMD },
	{ "Issued_Flash_Multiplane_Erase_CMD", &DeviceStats::IssuedMultiplaneEraseCMD },
	{ "Issued_Flash_Interleaved_Multiplane_Erase_CMD", &DeviceStats::IssuedInterleaveMultiplaneEraseCMD },
	{ "Issued_Flash_Suspend_Program_CMD", &DeviceStats::IssuedSuspendProgramCMD },
	{ "Issued_Flash_Suspend_Erase_CMD", &DeviceStats::IssuedSuspendEraseCMD },
	{ "Issued_Flash_Read_CMD_For_Mapping", &DeviceStats::Total_flash_reads_for_mapping },
	{ "Issued_Flash_Program_CMD_For_Mapping", &DeviceStats::Total_flash_writes_for_mapping },
};

const UIField kUIFields[] = {
	{ "CMT_Hits", &DeviceStats::CMT_hits },
	{ "CMT_Hits_For_Read", &DeviceStats::readTR_CMT_hits },
	{ "CMT_Hits_For_Write", &DeviceStats::writeTR_CMT_hits },
	{ "CMT_Misses", &DeviceStats::CMT_miss },
	{ "CMT_Misses_For_Read", &DeviceStats::readTR_CMT_miss },
	{ "CMT_Misses_For_Write", &DeviceStats::writeTR_CMT_miss },
	{ "Total_CMT_Queries", &DeviceStats::total_CMT_queries },
	{ "Total_CMT_Queries_For_Reads", &DeviceStats::total_readTR_CMT_queries },
	{ "Total_CMT_Queries_For_Writes", &DeviceStats::total_writeTR_CMT_queries },
	{ "Total_GC_Executions", &DeviceStats::Total_gc_executions },
	{ "Total_WL_Executions", &DeviceStats::Total_wl_executions },
};

// The remaining scalar members of DeviceStats:
// FTL::ReportResultsInXML reports every one of these (confirmed by direct
// reading), but conditionally -- the pSLC/fold-back block only when
// `BlockManager != nullptr && BlockManager->PslcEnabled()` (this test's FTL
// never sets a BlockManager, so these never appear in the XML this test
// reads), and the per-handle array sparsely (a handle with zero copies is
// omitted entirely, the sparse-reporting convention FTL.cpp documents).
// `Current_foldback_pages_in_flight` is never reported at all -- an internal
// live gauge, not a result-document field. All are still real, per-device
// DeviceStats members whose ownership this test must verify; they are
// compared directly against the DeviceStats object rather than through the
// XML report, since the report's own sparse/conditional convention makes the
// XML path unsuitable for exercising them here.
// These two DO appear in the XML -- GC_page_copies_with_no_ruh/
// with_unknown_ruh use the same sparse-reporting convention as the per-handle
// array (omitted only when exactly zero), and writeSignature's signature is
// always nonzero -- so they are verified both ways: via kExtraULFields below
// (coverage/sameValues) and explicitly against the report in
// checkReportIsOwn.
const ULField kXmlVisibleExtraULFields[] = {
	{ "GC_Copies_No_RUH", &DeviceStats::GC_page_copies_with_no_ruh },
	{ "GC_Copies_Unknown_RUH", &DeviceStats::GC_page_copies_with_unknown_ruh },
};

// The pSLC/fold-back scalars: confirmed never reported by this test's FTL
// (FTL.cpp gates the whole block on `BlockManager->PslcEnabled()`, and this
// test's BlockManager is always null), so these are verified only directly
// against DeviceStats (sameValues/assertDeviceStatsFullyCovered), never via
// the XML report.
const ULField kNeverReportedULFields[] = {
	{ "PSLC_Host_Writes", &DeviceStats::Total_pslc_host_writes },
	{ "PSLC_Native_Bypass_Writes", &DeviceStats::Total_pslc_native_bypass_writes },
	{ "Foldback_Victims", &DeviceStats::Total_foldback_victims },
	{ "Foldback_Pages_Read", &DeviceStats::Total_foldback_pages_read },
	{ "Foldback_Pages_Written", &DeviceStats::Total_foldback_pages_written },
	{ "PSLC_Blocks_Reclaimed", &DeviceStats::Total_pslc_blocks_reclaimed },
	{ "PSLC_Erase_Count", &DeviceStats::Total_pslc_erase_count },
	{ "Foldback_Reservation_Denied", &DeviceStats::Total_foldback_reservation_denied },
};

// Every extra unsigned-long scalar, for writeSignature/sameValues/coverage,
// which do not care whether a field is XML-visible.
const ULField kExtraULFields[] = {
	{ "GC_Copies_No_RUH", &DeviceStats::GC_page_copies_with_no_ruh },
	{ "GC_Copies_Unknown_RUH", &DeviceStats::GC_page_copies_with_unknown_ruh },
	{ "PSLC_Host_Writes", &DeviceStats::Total_pslc_host_writes },
	{ "PSLC_Native_Bypass_Writes", &DeviceStats::Total_pslc_native_bypass_writes },
	{ "Foldback_Victims", &DeviceStats::Total_foldback_victims },
	{ "Foldback_Pages_Read", &DeviceStats::Total_foldback_pages_read },
	{ "Foldback_Pages_Written", &DeviceStats::Total_foldback_pages_written },
	{ "PSLC_Blocks_Reclaimed", &DeviceStats::Total_pslc_blocks_reclaimed },
	{ "PSLC_Erase_Count", &DeviceStats::Total_pslc_erase_count },
	{ "Foldback_Reservation_Denied", &DeviceStats::Total_foldback_reservation_denied },
};

const UIField kExtraUIFields[] = {
	{ "PSLC_Max_Occupancy_Percent", &DeviceStats::Max_pslc_occupancy_percent },
	{ "Foldback_Max_Pages_In_Flight", &DeviceStats::Max_foldback_pages_in_flight },
	// Current_foldback_pages_in_flight has no attribute name at all -- it is
	// never written to any report by any code path, not merely gated -- so
	// it is excluded from the "confirmed absent from the report" loop below
	// (searching for a made-up string would assert nothing meaningful) and
	// checked only via sameValues()/assertDeviceStatsFullyCovered().
	{ "Current_foldback_pages_in_flight (no XML attribute exists)", &DeviceStats::Current_foldback_pages_in_flight },
};

// The 15 per-stream arrays, which no reported field reads today but which are
// part of the same per-device state and must move with it.
typedef unsigned long (DeviceStats::* ULArray)[MAX_SUPPORT_STREAMS];
typedef unsigned int (DeviceStats::* UIArray)[MAX_SUPPORT_STREAMS];

const ULArray kULArrays[] = {
	&DeviceStats::Total_flash_reads_for_mapping_per_stream,
	&DeviceStats::Total_flash_writes_for_mapping_per_stream,
};

const UIArray kUIArrays[] = {
	&DeviceStats::CMT_hits_per_stream,
	&DeviceStats::readTR_CMT_hits_per_stream,
	&DeviceStats::writeTR_CMT_hits_per_stream,
	&DeviceStats::CMT_miss_per_stream,
	&DeviceStats::readTR_CMT_miss_per_stream,
	&DeviceStats::writeTR_CMT_miss_per_stream,
	&DeviceStats::total_CMT_queries_per_stream,
	&DeviceStats::total_readTR_CMT_queries_per_stream,
	&DeviceStats::total_writeTR_CMT_queries_per_stream,
	&DeviceStats::Total_gc_executions_per_stream,
	&DeviceStats::Total_gc_page_movements_per_stream,
	&DeviceStats::Total_wl_executions_per_stream,
	&DeviceStats::Total_wl_page_movements_per_stream,
};

// GC_page_copies_per_ruh[FDPPlacementIdentifierType::HANDLE_COUNT]
// is the one remaining array member: unlike kULArrays above, it is reported
// (sparsely) rather than unreported, but for the same reason as
// kExtraULFields its values are still verified directly.
typedef unsigned long (DeviceStats::* ULHandleArray)[FDPPlacementIdentifierType::HANDLE_COUNT];
const ULHandleArray kExtraULArrays[] = {
	&DeviceStats::GC_page_copies_per_ruh,
};

// Gives one device's counters values no other device in this test can produce:
// member k gets base + k, so a field read from the wrong device is a visibly
// wrong number rather than an accidental match.  Every member of DeviceStats is
// written, the per-stream arrays included, so that "nothing of B moved" is a
// statement about the whole object and not only about the reported part of it.
void writeSignature(DeviceStats& s, unsigned long base, unsigned int gc_pages_per_execution,
	unsigned int wl_pages_per_execution)
{
	unsigned long k = 1;
	for (const ULField& f : kULFields) s.*f.member = base + k++;
	for (const UIField& f : kUIFields) s.*f.member = (unsigned int)(base + k++);
	// The two page-movement counters are reported only as an average over the
	// executions above, so they are set to an exact multiple of them.
	s.Total_page_movements_for_gc = s.Total_gc_executions * gc_pages_per_execution;
	s.Total_page_movements_for_wl = s.Total_wl_executions * wl_pages_per_execution;
	for (ULArray a : kULArrays)
		for (unsigned int i = 0; i < MAX_SUPPORT_STREAMS; i++) (s.*a)[i] = base + k++;
	for (UIArray a : kUIArrays)
		for (unsigned int i = 0; i < MAX_SUPPORT_STREAMS; i++) (s.*a)[i] = (unsigned int)(base + k++);
	for (const ULField& f : kExtraULFields) s.*f.member = base + k++;
	for (const UIField& f : kExtraUIFields) s.*f.member = (unsigned int)(base + k++);
	for (ULHandleArray a : kExtraULArrays)
		for (uint16_t i = 0; i < FDPPlacementIdentifierType::HANDLE_COUNT; i++) (s.*a)[i] = base + k++;
}

// Semantic equality: every named field this file knows about,
// compared by VALUE. Replaces the former whole-object byte comparison, which
// a confirmed, demonstrated compiler-inserted padding artifact made fail
// independently of any field's actual value (see this file's header comment).
bool sameValues(const DeviceStats& a, const DeviceStats& b)
{
	for (const ULField& f : kULFields) if (a.*f.member != b.*f.member) return false;
	for (const UIField& f : kUIFields) if (a.*f.member != b.*f.member) return false;
	if (a.Total_page_movements_for_gc != b.Total_page_movements_for_gc) return false;
	if (a.Total_page_movements_for_wl != b.Total_page_movements_for_wl) return false;
	for (ULArray arr : kULArrays)
		for (unsigned int i = 0; i < MAX_SUPPORT_STREAMS; i++)
			if ((a.*arr)[i] != (b.*arr)[i]) return false;
	for (UIArray arr : kUIArrays)
		for (unsigned int i = 0; i < MAX_SUPPORT_STREAMS; i++)
			if ((a.*arr)[i] != (b.*arr)[i]) return false;
	for (const ULField& f : kExtraULFields) if (a.*f.member != b.*f.member) return false;
	for (const UIField& f : kExtraUIFields) if (a.*f.member != b.*f.member) return false;
	for (ULHandleArray arr : kExtraULArrays)
		for (uint16_t i = 0; i < FDPPlacementIdentifierType::HANDLE_COUNT; i++)
			if ((a.*arr)[i] != (b.*arr)[i]) return false;
	return true;
}

// The maintenance mechanism Case A requires: every byte of
// DeviceStats must be accounted for, either by one of the fields this file
// compares or by one of the two padding ranges confirmed above (derived from
// the real compiler's own layout via offsetof/sizeof, not asserted by fiat).
// A future field added to DeviceStats without an entry in this file grows
// sizeof(DeviceStats) without growing this coverage, so the uncovered range
// this function reports widens past the two known gaps -- caught here,
// before any value-level assertion runs, rather than silently ignored.
void assertDeviceStatsFullyCovered()
{
	std::vector<bool> covered(sizeof(DeviceStats), false);
	auto mark = [&](std::size_t offset, std::size_t size, const char* name) {
		check(offset + size <= covered.size(), std::string("coverage: ") + name + " fits inside DeviceStats");
		for (std::size_t i = offset; i < offset + size && i < covered.size(); i++) {
			check(!covered[i], std::string("coverage: ") + name + " does not overlap a previously covered byte");
			covered[i] = true;
		}
	};

	DeviceStats probe; // never read, only used for offsetof-style member addresses
	auto offset_of = [&](auto member_ptr) -> std::size_t {
		return reinterpret_cast<const unsigned char*>(&(probe.*member_ptr))
			- reinterpret_cast<const unsigned char*>(&probe);
	};

	for (const ULField& f : kULFields) mark(offset_of(f.member), sizeof(unsigned long), f.attr);
	for (const UIField& f : kUIFields) mark(offset_of(f.member), sizeof(unsigned int), f.attr);
	mark(offset_of(&DeviceStats::Total_page_movements_for_gc), sizeof(unsigned int), "Total_page_movements_for_gc");
	mark(offset_of(&DeviceStats::Total_page_movements_for_wl), sizeof(unsigned int), "Total_page_movements_for_wl");
	for (ULArray a : kULArrays) mark(offset_of(a), sizeof(unsigned long) * MAX_SUPPORT_STREAMS, "a ULArray");
	for (UIArray a : kUIArrays) mark(offset_of(a), sizeof(unsigned int) * MAX_SUPPORT_STREAMS, "a UIArray");
	for (const ULField& f : kExtraULFields) mark(offset_of(f.member), sizeof(unsigned long), f.attr);
	for (const UIField& f : kExtraUIFields) mark(offset_of(f.member), sizeof(unsigned int), f.attr);
	for (ULHandleArray a : kExtraULArrays)
		mark(offset_of(a), sizeof(unsigned long) * FDPPlacementIdentifierType::HANDLE_COUNT, "GC_page_copies_per_ruh");

	// The two padding ranges this file's header comment documents, confirmed
	// by direct offsetof/sizeof inspection of the real DeviceStats layout
	// against this exact compiler, and by a disposable byte-diff
	// reproduction:
	// 4 bytes immediately before GC_page_copies_per_ruh (which needs 8-byte
	// alignment after Total_gc_page_movements_per_stream's run of 4-byte
	// ints), and 4 trailing bytes after the object's last 4-byte member, up
	// to sizeof(DeviceStats) itself (the whole object's own 8-byte
	// alignment, driven by its unsigned long members).
	const std::size_t gc_ruh_offset = offset_of(&DeviceStats::GC_page_copies_per_ruh);
	const std::size_t gc_ruh_array_end =
		offset_of(&DeviceStats::Total_gc_page_movements_per_stream) + sizeof(unsigned int) * MAX_SUPPORT_STREAMS;
	check(gc_ruh_offset >= gc_ruh_array_end, "coverage: the internal padding gap has nonnegative size");
	if (gc_ruh_offset > gc_ruh_array_end) {
		mark(gc_ruh_array_end, gc_ruh_offset - gc_ruh_array_end, "internal alignment padding before GC_page_copies_per_ruh");
	}
	const std::size_t last_member_end =
		offset_of(&DeviceStats::Current_foldback_pages_in_flight) + sizeof(unsigned int);
	check(sizeof(DeviceStats) >= last_member_end, "coverage: trailing padding has nonnegative size");
	if (sizeof(DeviceStats) > last_member_end) {
		mark(last_member_end, sizeof(DeviceStats) - last_member_end, "trailing alignment padding");
	}

	std::size_t first_uncovered = covered.size();
	for (std::size_t i = 0; i < covered.size(); i++) {
		if (!covered[i]) { first_uncovered = i; break; }
	}
	check(first_uncovered == covered.size(),
		"coverage: every byte of DeviceStats is accounted for by a named field or documented padding"
		" (first uncovered offset: " + std::to_string(first_uncovered) + ")");
}

// Every byte of one device's counters.  Retained only for this file's own
// negative controls below (demonstrating exactly what the old whole-object
// check could and could not distinguish) -- no longer used as the primary
// ownership-equality check; see sameValues() above.
std::vector<unsigned char> bytes(const DeviceStats& s)
{
	const unsigned char* first = reinterpret_cast<const unsigned char*>(&s);
	return std::vector<unsigned char>(first, first + sizeof(DeviceStats));
}

// The attributes of the one element FTL::ReportResultsInXML writes, parsed back
// out of the file production wrote.  Reading the report rather than the members
// is the point: it is the path a result file is produced by.
std::map<std::string, std::string> report(FTL& ftl, const std::string& prefix)
{
	const std::string dir = std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp";
	const std::string path = dir + "/mqsim_device_stats_" + prefix + ".xml";

	Utils::XmlWriter writer;
	writer.Open(path);
	ftl.ReportResultsInXML(prefix, writer);
	writer.Close();

	std::map<std::string, std::string> fields;
	std::ifstream in(path);
	std::string line;
	const std::string element = "<" + prefix + ".FTL";
	while (std::getline(in, line)) {
		// The XML prologue carries name="value" pairs of its own, so only the
		// element this report wrote is read.
		if (line.compare(0, element.size(), element) != 0) continue;
		std::string::size_type at = 0;
		while ((at = line.find("=\"", at)) != std::string::npos) {
			const std::string::size_type name_start = line.rfind(' ', at) + 1;
			const std::string::size_type value_start = at + 2;
			const std::string::size_type value_end = line.find('"', value_start);
			if (value_end == std::string::npos) break;
			fields[line.substr(name_start, at - name_start)] =
				line.substr(value_start, value_end - value_start);
			at = value_end + 1;
		}
	}
	return fields;
}

// Asserts that every reported field of this device carries this device's own
// value.  `other` is a second device whose signature differs in every member, so
// a field that names it - or the sum of the two - is caught by name.
void checkReportIsOwn(FTL& ftl, const std::string& prefix, const DeviceStats& own,
	const DeviceStats* other, unsigned int gc_pages_per_execution, unsigned int wl_pages_per_execution)
{
	std::map<std::string, std::string> fields = report(ftl, prefix);
	// writeSignature() gives GC_page_copies_per_ruh and the no/unknown-RUH
	// counters nonzero values, so FTL.cpp's own sparse-reporting convention
	// (a zero entry is omitted entirely) now exposes all of them -- +1 per
	// handle, +2 for the no/unknown-RUH scalars -- which this test's earlier
	// field count (reported_fields=40 in RESULT output below) never reached,
	// because those fields previously stayed at their untouched zero.
	const std::size_t kReportedFields = sizeof(kULFields) / sizeof(kULFields[0])
		+ sizeof(kUIFields) / sizeof(kUIFields[0]) + 2  // + the two derived averages
		+ FDPPlacementIdentifierType::HANDLE_COUNT
		+ sizeof(kXmlVisibleExtraULFields) / sizeof(kXmlVisibleExtraULFields[0]);
	check(fields.size() == kReportedFields,
		prefix + ": the report has all " + std::to_string(kReportedFields)
		+ " fields (has " + std::to_string(fields.size()) + ")");

	for (const ULField& f : kULFields) {
		const std::string want = std::to_string(own.*f.member);
		check(fields[f.attr] == want,
			prefix + ": " + f.attr + " is this device's " + want + " (reported " + fields[f.attr] + ")");
		if (other != nullptr) {
			check(fields[f.attr] != std::to_string(other->*f.member),
				prefix + ": " + f.attr + " is not the other device's value");
			check(fields[f.attr] != std::to_string(own.*f.member + other->*f.member),
				prefix + ": " + f.attr + " is not the sum over both devices");
		}
	}
	for (const UIField& f : kUIFields) {
		const std::string want = std::to_string(own.*f.member);
		check(fields[f.attr] == want,
			prefix + ": " + f.attr + " is this device's " + want + " (reported " + fields[f.attr] + ")");
		if (other != nullptr) {
			check(fields[f.attr] != std::to_string(other->*f.member),
				prefix + ": " + f.attr + " is not the other device's value");
			check(fields[f.attr] != std::to_string((unsigned int)(own.*f.member + other->*f.member)),
				prefix + ": " + f.attr + " is not the sum over both devices");
		}
	}
	// The two derived fields: an exact multiple was written, so the average is
	// exact and the wrong device's average is a different number.
	check(fields["Average_Page_Movement_For_GC"] == std::to_string((double)gc_pages_per_execution),
		prefix + ": Average_Page_Movement_For_GC is this device's "
		+ std::to_string((double)gc_pages_per_execution) + " (reported "
		+ fields["Average_Page_Movement_For_GC"] + ")");
	check(fields["Average_Page_Movement_For_WL"] == std::to_string((double)wl_pages_per_execution),
		prefix + ": Average_Page_Movement_For_WL is this device's "
		+ std::to_string((double)wl_pages_per_execution) + " (reported "
		+ fields["Average_Page_Movement_For_WL"] + ")");

	// GC_page_copies_per_ruh and the no/unknown-RUH
	// counters: nonzero under this test's signature, so FTL.cpp's own sparse
	// convention reports every one of them. Verified here exactly like
	// kULFields above, dynamic attribute names included.
	for (uint16_t h = 0; h < FDPPlacementIdentifierType::HANDLE_COUNT; h++) {
		const std::string attr = "GC_Copies_RUH_" + std::to_string(h);
		const std::string want = std::to_string(own.GC_page_copies_per_ruh[h]);
		check(fields[attr] == want,
			prefix + ": " + attr + " is this device's " + want + " (reported " + fields[attr] + ")");
		if (other != nullptr) {
			check(fields[attr] != std::to_string(other->GC_page_copies_per_ruh[h]),
				prefix + ": " + attr + " is not the other device's value");
			check(fields[attr] != std::to_string(own.GC_page_copies_per_ruh[h] + other->GC_page_copies_per_ruh[h]),
				prefix + ": " + attr + " is not the sum over both devices");
		}
	}
	for (const ULField& f : kXmlVisibleExtraULFields) {
		const std::string want = std::to_string(own.*f.member);
		check(fields[f.attr] == want,
			prefix + ": " + f.attr + " is this device's " + want + " (reported " + fields[f.attr] + ")");
		if (other != nullptr) {
			check(fields[f.attr] != std::to_string(other->*f.member),
				prefix + ": " + f.attr + " is not the other device's value");
			check(fields[f.attr] != std::to_string(own.*f.member + other->*f.member),
				prefix + ": " + f.attr + " is not the sum over both devices");
		}
	}

	// The pSLC/fold-back scalars and Current_foldback_pages_
	// in_flight are never reported by this test's FTL (BlockManager is never
	// set, so FTL.cpp's own null check keeps that whole block from running;
	// see this file's header comment) -- confirmed here, not just asserted,
	// and their ownership is instead verified directly against the
	// DeviceStats object by sameValues() and assertDeviceStatsFullyCovered().
	for (const ULField& f : kNeverReportedULFields) {
		check(fields.find(f.attr) == fields.end(),
			prefix + ": " + f.attr + " is confirmed absent from the report (never reported by this test's FTL)");
	}
	// Max_pslc_occupancy_percent and Max_foldback_pages_in_flight have real
	// attribute names and are checked for absence; Current_foldback_pages_
	// in_flight's table entry carries no real attribute name (see its own
	// comment above) and is skipped here.
	for (const UIField& f : kExtraUIFields) {
		if (f.member == &DeviceStats::Current_foldback_pages_in_flight) continue;
		check(fields.find(f.attr) == fields.end(),
			prefix + ": " + f.attr + " is confirmed absent from the report (never reported by this test's FTL)");
	}
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	assertDeviceStatsFullyCovered();

	// --- A. one device alone: the report is exactly what its counters hold ----
	//
	// This is the single-device contract the fix had to preserve: with one device
	// the numbers are the ones the class-static version reported, because a single
	// device was the only case in which the shared counters and this device's
	// counters were the same thing.
	{
		FTL* only = makeFtl("test.ftl.single", 1);
		writeSignature(only->Statistics(), 1000, /*gc pages*/ 4, /*wl pages*/ 3);
		checkReportIsOwn(*only, "single", only->Statistics(), nullptr, 4, 3);
		delete only;
	}

	// --- B. two devices with asymmetric activity -------------------------------
	{
		FTL* a = makeFtl("test.ftl.a", 1);
		FTL* b = makeFtl("test.ftl.b", 2);
		check(&a->Statistics() != &b->Statistics(),
		      "each FTL reports its own counters object");

		// Deliberately asymmetric: different bases and different page-movement
		// multiples, so no field of one device can coincide with the other's.
		writeSignature(a->Statistics(), 1000, 4, 3);
		writeSignature(b->Statistics(), 5000, 7, 9);

		checkReportIsOwn(*a, "two.a", a->Statistics(), &b->Statistics(), 4, 3);
		checkReportIsOwn(*b, "two.b", b->Statistics(), &a->Statistics(), 7, 9);
		check(!sameValues(a->Statistics(), b->Statistics()),
		      "two devices with asymmetric signatures do not compare equal");

		// Writing one device moves nothing of the other, over every member.
		// `b_reference` is an independent DeviceStats given B's own signature,
		// not a snapshot of B's memory -- so this checks B's own values stayed
		// what they were, not merely that some memory region didn't change.
		DeviceStats& b_reference = newDeviceStats();
		writeSignature(b_reference, 5000, 7, 9);
		writeSignature(a->Statistics(), 20000, 2, 5);
		check(sameValues(b->Statistics(), b_reference),
		      "no member of B changed value when A was written");
		checkReportIsOwn(*b, "two.b.again", b->Statistics(), nullptr, 7, 9);

		delete a;
		delete b;
	}

	// --- C. constructing another device disturbs nothing -----------------------
	//
	// The static version called Stats::InitStats from every FTL constructor, so
	// building the second device zeroed the first device's counters.
	{
		FTL* first = makeFtl("test.ftl.first", 1);
		writeSignature(first->Statistics(), 1000, 4, 3);
		DeviceStats& first_reference = newDeviceStats();
		writeSignature(first_reference, 1000, 4, 3);

		FTL* second = makeFtl("test.ftl.second", 2);
		check(sameValues(first->Statistics(), first_reference),
		      "constructing a second device left the first device's counters' values unchanged");
		checkReportIsOwn(*first, "after.second", first->Statistics(), nullptr, 4, 3);

		// And the new device starts from zero without anyone resetting it.
		DeviceStats fresh;
		check(sameValues(second->Statistics(), fresh),
		      "a newly constructed device starts with every counter at zero");

		delete first;
		delete second;
	}

	// --- D. Reset touches one device only --------------------------------------
	{
		FTL* a = makeFtl("test.ftl.reset.a", 1);
		FTL* b = makeFtl("test.ftl.reset.b", 2);
		writeSignature(a->Statistics(), 1000, 4, 3);
		writeSignature(b->Statistics(), 5000, 7, 9);
		DeviceStats& b_reference = newDeviceStats();
		writeSignature(b_reference, 5000, 7, 9);

		a->Statistics().Reset();

		DeviceStats fresh;
		check(sameValues(a->Statistics(), fresh),
		      "Reset returns every one of A's members to its constructed value");
		check(sameValues(b->Statistics(), b_reference), "Reset left B's values untouched");
		checkReportIsOwn(*b, "reset.b", b->Statistics(), nullptr, 7, 9);

		// A is still usable afterwards rather than merely zero.
		writeSignature(a->Statistics(), 30000, 6, 8);
		checkReportIsOwn(*a, "reset.a", a->Statistics(), nullptr, 6, 8);

		delete a;
		delete b;
	}

	// --- E. six live devices, the largest SplitFTL case tests/nvme builds ------
	{
		const unsigned int kDevices = 6;
		std::vector<FTL*> ftls;
		for (unsigned int i = 0; i < kDevices; i++) {
			ftls.push_back(makeFtl("test.ftl.multi." + std::to_string(i), (int)i + 1));
			writeSignature(ftls.back()->Statistics(), 1000 * (i + 1), i + 2, i + 3);
		}
		for (unsigned int i = 0; i < kDevices; i++) {
			for (unsigned int j = i + 1; j < kDevices; j++) {
				check(&ftls[i]->Statistics() != &ftls[j]->Statistics(),
				      "device " + std::to_string(i) + " and " + std::to_string(j)
				      + " have separate counters");
			}
		}
		// All six written before any is read: with a shared set every one of
		// them would report the signature of whichever device wrote last.
		for (unsigned int i = 0; i < kDevices; i++) {
			checkReportIsOwn(*ftls[i], "multi." + std::to_string(i),
				ftls[i]->Statistics(), nullptr, i + 2, i + 3);
		}

		// --- F. destruction in an interleaved order ---------------------------
		// Every surviving device stays readable and writable, whichever of its
		// neighbours went first.  The counters belong to the pool here, which is
		// what the SSDDevice's member does in production: outlive its FTL.
		const unsigned int order[kDevices] = { 2, 0, 5, 3, 1, 4 };
		std::vector<bool> alive(kDevices, true);
		for (unsigned int step = 0; step < kDevices; step++) {
			const unsigned int victim = order[step];
			delete ftls[victim];
			ftls[victim] = nullptr;
			alive[victim] = false;
			for (unsigned int i = 0; i < kDevices; i++) {
				if (!alive[i]) continue;
				checkReportIsOwn(*ftls[i], "survivor." + std::to_string(i),
					ftls[i]->Statistics(), nullptr, i + 2, i + 3);

				// Still writable, not merely readable: a write lands in this
				// device's own report.  Restored afterwards so the signature
				// this device is checked against stays the one it was given.
				const unsigned long erases = ftls[i]->Statistics().IssuedEraseCMD;
				ftls[i]->Statistics().IssuedEraseCMD = erases + 1;
				check(report(*ftls[i], "survivor.write." + std::to_string(i))["Issued_Flash_Erase_CMD"]
				      == std::to_string(erases + 1),
				      "surviving device " + std::to_string(i) + " still records into its own counters");
				ftls[i]->Statistics().IssuedEraseCMD = erases;
			}
		}
	}

	// --- G. negative controls: this file's own comparison actually discriminates
	//
	// Two controls, run against disposable local objects only
	// (never against production state): (1) sameValues() detects a real,
	// meaningful field difference -- proving scenarios B/C/D's passing
	// assertions are not vacuous; (2) sameValues() does NOT fail merely
	// because the two objects' PADDING bytes differ, even though the old
	// whole-object bytes()-equality check would have -- proving the repair
	// fixes exactly the confirmed defect without losing the ability to catch
	// a genuine value mismatch.
	{
		DeviceStats x, y;
		writeSignature(x, 100, 4, 3);
		writeSignature(y, 100, 4, 3);
		check(sameValues(x, y), "control: two independently-signed objects with the IDENTICAL signature compare equal");

		DeviceStats z;
		writeSignature(z, 100, 4, 3);
		z.IssuedEraseCMD += 1; // a single, real, meaningful field now differs
		check(!sameValues(x, z),
		      "control: sameValues DETECTS a real field-value difference (IssuedEraseCMD mutated)");
		check(bytes(x) != bytes(z),
		      "control: the raw bytes also differ here, as expected for a value change outside padding");

		// Force the two known padding ranges to differ while every semantic
		// field stays identical, by writing directly into the raw bytes at
		// the exact offsets this file's header comment and
		// assertDeviceStatsFullyCovered() establish are padding -- not by
		// relying on incidental uninitialized content, so this control is
		// deterministic rather than a coincidence of the stack/heap this run
		// happened to get.
		DeviceStats p, q;
		writeSignature(p, 100, 4, 3);
		writeSignature(q, 100, 4, 3);
		unsigned char* p_bytes = reinterpret_cast<unsigned char*>(&p);
		unsigned char* q_bytes = reinterpret_cast<unsigned char*>(&q);
		const std::size_t gc_ruh_offset =
			reinterpret_cast<const unsigned char*>(&p.GC_page_copies_per_ruh) - p_bytes;
		const std::size_t gc_ruh_array_end =
			(reinterpret_cast<const unsigned char*>(&p.Total_gc_page_movements_per_stream) - p_bytes)
			+ sizeof(unsigned int) * MAX_SUPPORT_STREAMS;
		const std::size_t last_member_end =
			(reinterpret_cast<const unsigned char*>(&p.Current_foldback_pages_in_flight) - p_bytes)
			+ sizeof(unsigned int);
		bool touched_internal_gap = false, touched_trailing_gap = false;
		for (std::size_t i = gc_ruh_array_end; i < gc_ruh_offset; i++) {
			p_bytes[i] = 0xAA; q_bytes[i] = 0x55; touched_internal_gap = true;
		}
		for (std::size_t i = last_member_end; i < sizeof(DeviceStats); i++) {
			p_bytes[i] = 0xBB; q_bytes[i] = 0x66; touched_trailing_gap = true;
		}
		check(touched_internal_gap || touched_trailing_gap,
		      "control setup: at least one padding range exists on this compiler/platform to perturb");
		check(bytes(p) != bytes(q),
		      "control: the raw bytes genuinely differ after perturbing only padding");
		check(sameValues(p, q),
		      "control: sameValues correctly IGNORES a difference confined to padding -- "
		      "this is the exact defect this task fixes");
	}

	std::cout << "  reported_fields=" << (sizeof(kULFields) / sizeof(kULFields[0])
		+ sizeof(kUIFields) / sizeof(kUIFields[0]) + 2)
		<< " device_stats_bytes=" << sizeof(DeviceStats) << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
