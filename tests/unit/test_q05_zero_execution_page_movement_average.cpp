// Q-05: an average over zero executions is a number, not a NaN.
//
// THE DEFECT.  `FTL::ReportResultsInXML` emitted both page-movement averages as
// unguarded divisions:
//
//     Average_Page_Movement_For_GC = Total_page_movements_for_gc / Total_gc_executions
//     Average_Page_Movement_For_WL = Total_page_movements_for_wl / Total_wl_executions
//
// A run that collected no garbage divides 0.0 by 0.0 and writes the literal
// string `nan` into a numeric XML attribute, which any consumer parsing the
// result document trips on.  Four harnesses in this repository already code
// around it -- `test_n50_gc_barrier_overfull_drain.py` and
// `test_n52_seal_frontier_reclaim_identity.py` both read
// `0 if ex == 0 else round(ex * float(...))`, and `test_nvme_trim.py` reads the
// field only inside `if ctl_gc > 0 and trm_gc > 0`.
//
// THE CONVENTION, which is what the repair follows rather than invents.  Every
// guarded average in the tree returns numeric zero on an empty denominator:
// `IOFlowBase::GetEndToEndRequestDelay`, `GetEndToEndRequestDelayRead`,
// `GetEndToEndRequestDelayWrite`, `getDeviceResponseTimeShortTerm`,
// `getEndToEndRequestDelayShortTerm`, and the six guards in
// `HostInterfaceBase`.  No field is ever omitted to mean "no data"; the one
// omission in this very report block, the sparse `GC_Copies_RUH_*` list, records
// that reporting nothing at all was the REJECTED alternative because it "reads as
// though no copying happened".
//
// WHAT THIS DRIVES.  `FTL::ReportResultsInXML` itself, on a real `FTL` with a
// real `DeviceStats` and a real `XmlWriter`, with the attribute read back out of
// the file the writer produced.  Between its first and last line that function
// touches nothing but `device_stats_` and the writer, so an otherwise inert FTL
// is enough and nothing about the report is restated here.
//
// UPDATE.  `Total_page_movements_for_wl` now has a real writer
// (GCAndWLUnitBase::runStaticWearleveling increments it once per valid page
// actually migrated, mirroring GC's own RecordGcPageCopy call site exactly).
// Case E below is NOT testing that prior absence anymore: it poses zero
// movements over a non-zero execution count directly, which is a real,
// LEGITIMATE state this guard must still handle correctly now that the
// counter is wired up -- `Total_wl_executions` is incremented before the
// valid-page check that gates any migration at all (see
// runStaticWearleveling: a selected victim block can have zero valid pages,
// e.g. one already fully invalidated, giving an execution that erases
// without migrating anything). The guard's job is unchanged either way: a
// wrong finite zero would be indistinguishable from this legitimate zero
// before the counter was wired up, which is exactly why this case existed
// before the fix and still pins correct behavior after it.

#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "FTL.h"
#include "Stats.h"
#include "XMLWriter.h"

using SSD_Components::DeviceStats;
using SSD_Components::FTL;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER FTL::ReportResultsInXML page_movement_average_guards_zero_executions";

// The representation the convention above requires, produced the same way the
// report produces every other double, so the test cannot drift from the
// formatting the writer actually uses.
const std::string kZero = std::to_string(0.0);

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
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
}

std::string attributeOf(const std::string& path, const std::string& name)
{
	std::ifstream in(path);
	std::stringstream buffer;
	buffer << in.rdbuf();
	const std::string text = buffer.str();
	const std::string key = name + "=\"";
	const std::string::size_type at = text.find(key);
	if (at == std::string::npos) {
		return "<absent>";
	}
	const std::string::size_type start = at + key.size();
	return text.substr(start, text.find('"', start) - start);
}

struct Report
{
	std::string gc_average;
	std::string wl_average;
};

// One emission of the real report, with the four counters posed directly.
Report emit(unsigned int gc_movements, unsigned int gc_executions,
            unsigned int wl_movements, unsigned int wl_executions)
{
	DeviceStats stats;
	// A geometry small enough that the erase histogram the FTL owns by value
	// costs nothing; nothing in the report reads it.
	FTL ftl("q05.probe.ftl", nullptr, /*channels*/ 1, /*chips per channel*/ 1,
		/*dies per chip*/ 1, /*planes per die*/ 1, /*blocks per plane*/ 4,
		/*pages per block*/ 8, /*sectors per page*/ 8,
		/*avg read latency*/ 1, /*avg program latency*/ 1,
		/*overprovisioning*/ 0.1, /*max erase count*/ 100, /*seed*/ 1, stats);

	ftl.Statistics().Total_page_movements_for_gc = gc_movements;
	ftl.Statistics().Total_gc_executions         = gc_executions;
	ftl.Statistics().Total_page_movements_for_wl = wl_movements;
	ftl.Statistics().Total_wl_executions         = wl_executions;

	const std::string path = "q05_report_probe.xml";
	Utils::XmlWriter writer;
	writer.Open(path);
	ftl.ReportResultsInXML("Probe", writer);
	writer.Close();

	Report report;
	report.gc_average = attributeOf(path, "Average_Page_Movement_For_GC");
	report.wl_average = attributeOf(path, "Average_Page_Movement_For_WL");
	std::remove(path.c_str());
	return report;
}

bool looksLikeNaN(const std::string& value)
{
	// clang and MSVC spell it differently -- "nan", "-nan(ind)" -- so match the
	// stem rather than one platform's wording.
	return value.find("nan") != std::string::npos || value.find("NAN") != std::string::npos;
}

}  // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;

	// ---- A: no garbage collection and no wear levelling ----------------------
	{
		const Report r = emit(0, 0, 0, 0);
		check(!looksLikeNaN(r.gc_average),
		      "A: with no GC executions the GC average is not a NaN",
		      "reported \"" + r.gc_average + "\"");
		check(r.gc_average == kZero,
		      "A: and it is the numeric zero every other guarded average in the tree reports",
		      "reported \"" + r.gc_average + "\", convention \"" + kZero + "\"");
		check(!looksLikeNaN(r.wl_average),
		      "A: with no WL executions the WL average is not a NaN",
		      "reported \"" + r.wl_average + "\"");
		check(r.wl_average == kZero,
		      "A: and it is that same numeric zero",
		      "reported \"" + r.wl_average + "\", convention \"" + kZero + "\"");
	}

	// ---- B: the measured GC cell, unchanged ---------------------------------
	// 766 movements over 152 executions is what the 30000-request gc_pressure
	// cell produces, and 5.039474 is what it reported before this repair.
	{
		const Report r = emit(766, 152, 0, 0);
		check(r.gc_average == std::to_string(766.0 / 152.0),
		      "B: a non-zero GC denominator still divides, to the same value as before",
		      "reported \"" + r.gc_average + "\", expected \""
		      + std::to_string(766.0 / 152.0) + "\"");
		check(r.gc_average == "5.039474",
		      "B: and that value is the one the 30000-request cell reports, pinned literally");
		check(r.wl_average == kZero,
		      "B: the two denominators are guarded independently -- GC ran, WL did not, and "
		      "only the WL average is the zero-execution value",
		      "reported \"" + r.wl_average + "\"");
	}

	// ---- C: a non-zero WL denominator -----------------------------------------
	{
		const Report r = emit(766, 152, 34, 17);
		check(r.wl_average == std::to_string(34.0 / 17.0) && r.wl_average == "2.000000",
		      "C: a non-zero WL denominator still divides",
		      "reported \"" + r.wl_average + "\"");
		check(r.gc_average == "5.039474",
		      "C: and the GC average is untouched by it",
		      "reported \"" + r.gc_average + "\"");
	}

	// ---- D: the guard is on the denominator, not on the numerator ------------
	{
		const Report r = emit(0, 152, 0, 0);
		check(r.gc_average == kZero,
		      "D: zero movements over a non-zero count is a true zero average, reported as "
		      "the same number, so the guard cannot be read as hiding a real result",
		      "reported \"" + r.gc_average + "\"");
	}

	// ---- E: a legitimate zero-movement execution still guards correctly -----
	{
		const Report r = emit(766, 152, 0, 17);
		check(r.wl_average == kZero,
		      "E: wear levelling executing with zero migrated pages (e.g. an erase-only "
		      "episode against an already-fully-invalid victim) still reports a true, "
		      "guarded zero, not a NaN -- the same convention as every other guarded "
		      "average, independent of whether the 17 executions moved any pages",
		      "reported \"" + r.wl_average + "\"");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
