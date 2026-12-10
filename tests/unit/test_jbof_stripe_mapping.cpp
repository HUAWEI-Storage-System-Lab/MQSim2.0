// The JBOF address map and request splitter, verified exhaustively.
//
// A JBOF DPU performs no flash translation.  It spreads one aggregate logical
// namespace across N backend SSDs at page granularity and cuts a host command at
// every page boundary it crosses.  With K logical blocks per page:
//
//     system_lpa     = H / K
//     ssd_id         = system_lpa % N
//     ssd_local_lpa  = system_lpa / N
//     offset_in_page = H % K
//     backend_lba    = ssd_local_lpa * K + offset_in_page
//
// Because `JbofStripe` is a pure function of (H, K, N) with no simulator state,
// the mapping can be checked over every block of several stripe cycles rather
// than sampled -- which is what makes the "no gap, no overlap, no dropped block"
// claim about the splitter a proof over the tested range rather than a spot
// check.
//
// This covers Parts 6, 11 and 12 of Stage 6B.6: the golden example the maintainer
// specified, the fold-back after SSD N-1, and the whole cross-boundary matrix.
// The end-to-end behaviour of those fragments -- that they reach different SSDs,
// that the parent completes only after all of them -- is in
// tests/storage/test_jbof_topology.py, which needs a running simulator.

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

#include "DpuPageSplitter.h"

using SplitFTLComponents::DpuPageSplitter;
using SplitFTLComponents::DpuPageFragment;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER DpuPageSplitter page_decomposition_and_stripe_mapping";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Every block of [start, start+length) appears exactly once across the fragments,
// in order, on the SSD the mapping names for it, at the backend LBA it names.
bool CoversExactly(LHA_type start, LHA_type length, unsigned int k, unsigned int n,
                   const std::vector<DpuPageFragment>& fragments, std::string& why)
{
	LHA_type expected_host_lba = start;
	LHA_type total = 0;
	for (auto const& fragment : fragments) {
		if (fragment.Length == 0) { why = "a fragment of zero length"; return false; }
		if (fragment.Host_LBA != expected_host_lba) {
			why = "gap or overlap at host LBA " + std::to_string(expected_host_lba);
			return false;
		}
		// Wholly inside one page, therefore wholly on one SSD.
		const LHA_type first_page = DpuPageSplitter::SystemLpaFor(fragment.Host_LBA, k);
		const LHA_type last_page = DpuPageSplitter::SystemLpaFor(fragment.Host_LBA + fragment.Length - 1, k);
		if (first_page != last_page) { why = "a fragment straddles a page boundary"; return false; }

		for (LHA_type i = 0; i < fragment.Length; i++) {
			const LHA_type host_lba = fragment.Host_LBA + i;
			if (DpuPageSplitter::SsdIdFor(host_lba, k, n) != fragment.Ssd_id) {
				why = "a block inside the fragment maps to a different SSD";
				return false;
			}
			if (DpuPageSplitter::BackendLbaFor(host_lba, k, n) != fragment.Backend_LBA + i) {
				why = "backend LBAs are not contiguous inside the fragment";
				return false;
			}
		}
		expected_host_lba += fragment.Length;
		total += fragment.Length;
	}
	if (total != length) {
		why = "lengths sum to " + std::to_string(total) + ", expected " + std::to_string(length);
		return false;
	}
	if (expected_host_lba != start + length) { why = "coverage ends in the wrong place"; return false; }
	return true;
}

bool SplitCoversExactly(LHA_type start, LHA_type length, unsigned int k, unsigned int n,
                        std::string& why)
{
	std::vector<DpuPageFragment> fragments;
	DpuPageSplitter::Split(start, length, k, n, fragments);
	return CoversExactly(start, length, k, n, fragments, why);
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// ---- the maintainer's golden example: B=512, P=2 KiB, K=4, N=4 ----------
	{
		const unsigned int k = 4, n = 4;
		struct Row { LHA_type host; unsigned int ssd; LHA_type local_page; LHA_type backend; };
		const Row rows[] = {
			{  0, 0, 0,  0 }, {  3, 0, 0,  3 },
			{  4, 1, 0,  0 }, {  7, 1, 0,  3 },
			{  8, 2, 0,  0 }, { 11, 2, 0,  3 },
			{ 12, 3, 0,  0 }, { 15, 3, 0,  3 },
			{ 16, 0, 1,  4 }, { 19, 0, 1,  7 },
			{ 20, 1, 1,  4 }, { 23, 1, 1,  7 },
			{ 17, 0, 1,  5 },   // the worked example in the brief
		};
		bool all = true;
		for (auto const& row : rows) {
			const unsigned int ssd = DpuPageSplitter::SsdIdFor(row.host, k, n);
			const LHA_type backend = DpuPageSplitter::BackendLbaFor(row.host, k, n);
			if (ssd != row.ssd || backend != row.backend) {
				all = false;
				std::cout << "        H=" << row.host << " gave ssd=" << ssd << " backend=" << backend
				          << ", expected ssd=" << row.ssd << " backend=" << row.backend << std::endl;
			}
		}
		check(all, "golden 512 B block / 2 KiB page / 4 SSDs: every row of the maintainer's table, "
		           "including H=17 -> system LPA 4, SSD 0, local page 1, backend LBA 5");
	}

	// ---- the mapping, exhaustively, over several stripe cycles --------------
	for (unsigned int n : {1u, 2u, 4u, 6u}) {
		for (unsigned int k : {1u, 4u, 8u, 32u}) {
			const LHA_type blocks = (LHA_type)k * n * 5;   // five full stripe cycles
			bool bijective = true, folds = true;
			std::vector<LHA_type> seen;
			seen.reserve((std::size_t)blocks);
			for (LHA_type host = 0; host < blocks; host++) {
				const unsigned int ssd = DpuPageSplitter::SsdIdFor(host, k, n);
				const LHA_type backend = DpuPageSplitter::BackendLbaFor(host, k, n);
				if (ssd >= n) { bijective = false; break; }
				// (ssd, backend) must be unique across the whole range: no two host
				// blocks may land on the same block of the same device.
				seen.push_back((LHA_type)ssd * blocks + backend);
			}
			std::sort(seen.begin(), seen.end());
			if (std::adjacent_find(seen.begin(), seen.end()) != seen.end()) bijective = false;

			// Fold-back: page i and page i+N are the same SSD, one local page apart.
			for (LHA_type page = 0; page + n < (LHA_type)k * n * 5 / k; page++) {
				const LHA_type first = page * k;
				const LHA_type folded = (page + n) * k;
				if (DpuPageSplitter::SsdIdFor(first, k, n) != DpuPageSplitter::SsdIdFor(folded, k, n)) folds = false;
				if (DpuPageSplitter::BackendLbaFor(folded, k, n)
				    != DpuPageSplitter::BackendLbaFor(first, k, n) + k) folds = false;
			}
			check(bijective, "N=" + std::to_string(n) + " K=" + std::to_string(k)
			      + ": every host block maps to a distinct (SSD, backend LBA) over five stripe cycles");
			check(folds, "N=" + std::to_string(n) + " K=" + std::to_string(k)
			      + ": page i and page i+N share an SSD, exactly one local page apart");
		}
	}

	// ---- the cross-boundary matrix ------------------------------------------
	{
		const unsigned int k = 4, n = 4;
		struct Case { const char* name; LHA_type start; LHA_type length; std::size_t fragments; };
		const Case cases[] = {
			{ "A. one block wholly inside a page",              1,  1, 1 },
			{ "B. exactly one full page",                       4,  4, 1 },
			{ "C. starts mid-page, ends at a boundary",         2,  2, 1 },
			{ "D. starts at a boundary, spans several pages",   0, 12, 3 },
			{ "E. starts mid-page, spans two pages",            2,  6, 2 },
			{ "F. spans more pages than there are SSDs",        0, 24, 6 },
			{ "G. wraps from the last SSD back to SSD 0",      12,  8, 2 },
			{ "H. an unaligned run across the fold",            3, 18, 6 },
		};
		for (auto const& c : cases) {
			std::vector<DpuPageFragment> fragments;
			DpuPageSplitter::Split(c.start, c.length, k, n, fragments);
			std::string why;
			check(CoversExactly(c.start, c.length, k, n, fragments, why),
			      std::string(c.name) + ": fragments cover the interval exactly -- no gap, no overlap, "
			      "no duplicated or dropped block"
			      + (why.empty() ? "" : " [" + why + "]"));
			check(fragments.size() == c.fragments,
			      std::string(c.name) + ": split into " + std::to_string(c.fragments)
			      + " maximal fragment(s), so an aligned request pays nothing for the general case");
		}
		// G explicitly: the second fragment must be on SSD 0, having folded round.
		{
			std::vector<DpuPageFragment> fragments;
			DpuPageSplitter::Split(12, 8, k, n, fragments);
			check(fragments.size() == 2 && fragments[0].Ssd_id == 3 && fragments[1].Ssd_id == 0,
			      "G. the run leaves SSD 3 and continues on SSD 0, one local page further in");
			check(fragments.size() == 2 && fragments[1].Backend_LBA == 4,
			      "G. and lands at backend LBA 4 there, the start of SSD 0's second local page");
		}
	}

	// ---- every start offset and every length, over two stripe cycles --------
	{
		bool all = true;
		std::string why, first_why;
		for (unsigned int n : {1u, 2u, 4u, 6u}) {
			const unsigned int k = 4;
			const LHA_type span = (LHA_type)k * n * 2;
			for (LHA_type start = 0; start < span && all; start++) {
				for (LHA_type length = 1; length <= span && all; length++) {
					if (!SplitCoversExactly(start, length, k, n, why)) {
						all = false;
						first_why = "N=" + std::to_string(n) + " start=" + std::to_string(start)
						          + " length=" + std::to_string(length) + ": " + why;
					}
				}
			}
		}
		check(all, "every start offset and every length over two stripe cycles, for N in {1,2,4,6}, "
		           "splits into a covering, non-overlapping set"
		           + (first_why.empty() ? "" : " [" + first_why + "]"));
	}

	// ---- N=1 is the degenerate case: one SSD, identity mapping --------------
	{
		bool identity = true;
		for (LHA_type host = 0; host < 64; host++) {
			if (DpuPageSplitter::SsdIdFor(host, 4, 1) != 0) identity = false;
			if (DpuPageSplitter::BackendLbaFor(host, 4, 1) != host) identity = false;
		}
		check(identity, "N=1: every block stays on SSD 0 at its own LBA, so a one-device JBOF is a "
		                "pass-through rather than a special case");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
