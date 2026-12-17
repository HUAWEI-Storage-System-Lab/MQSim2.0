// The DPU stripe unit (DPUParameterSet::Stripe_Unit_Sectors), verified exhaustively.
//
// The aggregate namespace is striped across N backend SSDs in units of P whole
// pages, K logical blocks each (S = P * K sectors):
//
//     system_lpa     = H / K
//     stripe         = system_lpa / P
//     ssd_id         = stripe % N
//     ssd_local_lpa  = (stripe / N) * P + system_lpa % P
//     backend_lba    = ssd_local_lpa * K + H % K
//
// so every sector of [u * S, (u + 1) * S) lands on SSD u mod N, contiguously, at
// backend LBAs [(u / N) * S, (u / N + 1) * S).  P = 1 is the per-page stripe of
// tests/unit/test_jbof_stripe_mapping.cpp, unchanged.
//
// Four properties, each checked over every block of the tested range rather
// than sampled:
//
//   1. P = 1 is EXACTLY the pre-existing per-page arithmetic, through every entry
//      point -- the default-unchanged guarantee at the level of the formula.
//   2. With S = 33,792 sectors (one DeepSeek-V2-Lite expert) and 16 KiB pages,
//      every sector of unit u is on SSD u mod N, at the backend LBA above.
//   3. No aliasing: (SSD, backend LBA) is distinct for every host block, and
//      each backend's image of the namespace is a gap-free prefix.
//   4. A command crossing a stripe boundary is cut there (a stripe boundary is
//      always a page boundary) and each side goes to its own SSD.
//
// StripePlacementPolicy::Resolve is checked against the same arithmetic, so the
// policy the engine actually consults cannot drift from the reference.  The
// running-simulator side -- validation, per-SSD traffic, the result document --
// is tests/storage/test_dpu_stripe_unit.py.

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

#include "DpuPageSplitter.h"
#include "StripePlacementPolicy.h"

using SplitFTLComponents::DpuPageFragment;
using SplitFTLComponents::DpuPageSplitter;
using SplitFTLComponents::DpuPlacementDecision;
using SplitFTLComponents::DpuPlacementRequest;
using SplitFTLComponents::StripePlacementPolicy;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER DpuPageSplitter stripe_unit_mapping";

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

std::string Cfg(unsigned int k, unsigned int n, unsigned int p)
{
	return "K=" + std::to_string(k) + " N=" + std::to_string(n) + " P=" + std::to_string(p);
}

// Every block of [start, start+length) appears exactly once across the fragments,
// in order, each fragment inside one page, on the SSD and at the backend LBA the
// stripe-unit arithmetic names for every one of its blocks.
bool CoversExactly(LHA_type start, LHA_type length, unsigned int k, unsigned int n, unsigned int p,
                   const std::vector<DpuPageFragment>& fragments, std::string& why)
{
	LHA_type expected = start;
	for (auto const& f : fragments) {
		if (f.Length == 0) { why = "a zero-length fragment"; return false; }
		if (f.Host_LBA != expected) { why = "gap or overlap at " + std::to_string(expected); return false; }
		if (f.Host_LBA / k != (f.Host_LBA + f.Length - 1) / k) { why = "a fragment straddles a page"; return false; }
		for (LHA_type i = 0; i < f.Length; i++) {
			const LHA_type h = f.Host_LBA + i;
			if (DpuPageSplitter::SsdIdFor(h, k, n, p) != f.Ssd_id) { why = "SSD differs inside a fragment"; return false; }
			if (DpuPageSplitter::BackendLbaFor(h, k, n, p) != f.Backend_LBA + i) { why = "backend LBAs not contiguous"; return false; }
		}
		expected += f.Length;
	}
	if (expected != start + length) { why = "coverage ends at " + std::to_string(expected); return false; }
	return true;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// ---- 1. P = 1 is the per-page stripe, through every entry point ---------
	{
		bool same = true;
		for (unsigned int n : {1u, 2u, 3u, 4u, 8u}) {
			for (unsigned int k : {1u, 4u, 32u}) {
				for (LHA_type h = 0; h < (LHA_type)k * n * 7 && same; h++) {
					const LHA_type lpa = h / k;
					// The literal pre-existing formulas, written out here.
					const unsigned int old_ssd = (unsigned int)(lpa % n);
					const LHA_type old_backend = (lpa / n) * k + h % k;
					same = same
						&& DpuPageSplitter::SsdIdFor(h, k, n) == old_ssd
						&& DpuPageSplitter::SsdIdFor(h, k, n, 1) == old_ssd
						&& DpuPageSplitter::BackendLbaFor(h, k, n) == old_backend
						&& DpuPageSplitter::BackendLbaFor(h, k, n, 1) == old_backend
						&& DpuPageSplitter::SsdIdForPage(lpa, n) == old_ssd
						&& DpuPageSplitter::BackendLpaForPage(lpa, n) == lpa / n;
				}
				StripePlacementPolicy per_page(n, "probe");
				for (LHA_type lpa = 0; lpa < (LHA_type)n * 9 && same; lpa++) {
					DpuPlacementRequest req;
					req.System_lpa = lpa;
					const DpuPlacementDecision d = per_page.Resolve(req);
					same = same && d.Backend_ssd_id == lpa % n && d.Backend_lpa == lpa / n;
				}
			}
		}
		check(same, "P=1 (and the defaulted argument) reproduce the per-page stripe exactly: "
		            "ssd = lpa % N, backend_lpa = lpa / N, for the splitter and the policy alike");

		// Split with the defaulted argument and with P=1 give identical fragments.
		std::vector<DpuPageFragment> a, b;
		DpuPageSplitter::Split(3, 200, 8, 4, a);
		DpuPageSplitter::Split(3, 200, 8, 4, b, 1);
		bool identical = a.size() == b.size();
		for (std::size_t i = 0; identical && i < a.size(); i++) {
			identical = a[i].Host_LBA == b[i].Host_LBA && a[i].Backend_LBA == b[i].Backend_LBA
				&& a[i].Length == b[i].Length && a[i].Ssd_id == b[i].Ssd_id;
		}
		check(identical, "Split with P=1 is fragment-for-fragment identical to Split without it");
	}

	// ---- 2. one MoE expert per SSD: S = 33,792 sectors, 16 KiB pages --------
	{
		const unsigned int k = 32;                  // 16 KiB page / 512 B
		const unsigned int s = 33792;               // 16.5 MiB expert
		const unsigned int p = s / k;               // 1056 pages
		for (unsigned int n : {1u, 2u, 4u, 8u}) {
			bool ssd_ok = true, lba_ok = true;
			const LHA_type units = (LHA_type)n * 3 + 1;   // three full rows and a fold
			for (LHA_type u = 0; u < units; u++) {
				for (LHA_type h = u * s; h < (u + 1) * s; h++) {
					if (DpuPageSplitter::SsdIdFor(h, k, n, p) != (unsigned int)(u % n)) ssd_ok = false;
					if (DpuPageSplitter::BackendLbaFor(h, k, n, p) != (u / n) * s + (h - u * s)) lba_ok = false;
				}
			}
			check(ssd_ok, "S=33792, K=32, N=" + std::to_string(n) + ": every sector of [u*S, (u+1)*S) "
			              "maps to SSD u mod N, for every u over three stripe rows and a fold");
			check(lba_ok, "S=33792, K=32, N=" + std::to_string(n) + ": and lands at backend LBA "
			              "(u / N) * S + its offset in the unit -- one contiguous S-sector run per unit");
		}

		// The policy the engine consults says the same thing, page by page.
		StripePlacementPolicy policy(4, "probe", p);
		bool agree = policy.PagesPerStripeUnit() == p;
		for (LHA_type lpa = 0; lpa < (LHA_type)p * 4 * 3 && agree; lpa++) {
			DpuPlacementRequest req;
			req.System_lpa = lpa;
			const DpuPlacementDecision d = policy.Resolve(req);
			agree = d.Backend_ssd_id == (lpa / p) % 4
				&& d.Backend_lpa == (lpa / (p * 4)) * p + lpa % p;
		}
		check(agree, "StripePlacementPolicy::Resolve with P=1056, N=4 agrees with the reference "
		             "arithmetic for every page of three stripe rows");
	}

	// ---- 3. no aliasing, and every backend image is a gap-free prefix -------
	{
		bool all = true;
		std::string first_bad;
		for (unsigned int n : {1u, 2u, 3u, 4u, 6u}) {
			for (unsigned int k : {1u, 4u, 8u}) {
				for (unsigned int p : {1u, 2u, 3u, 5u, 8u}) {
					const LHA_type rows = 4;
					const LHA_type blocks = rows * (LHA_type)n * p * k;
					std::vector<std::vector<LHA_type>> per_ssd(n);
					bool ok = true;
					for (LHA_type h = 0; h < blocks; h++) {
						const unsigned int ssd = DpuPageSplitter::SsdIdFor(h, k, n, p);
						if (ssd >= n) { ok = false; break; }
						per_ssd[ssd].push_back(DpuPageSplitter::BackendLbaFor(h, k, n, p));
					}
					for (unsigned int i = 0; ok && i < n; i++) {
						std::vector<LHA_type>& v = per_ssd[i];
						std::sort(v.begin(), v.end());
						// Exactly rows * P * K blocks, and they are 0, 1, 2, ... with no
						// repeat (no two host blocks on one backend block) and no hole.
						if (v.size() != rows * p * k) { ok = false; break; }
						for (LHA_type j = 0; j < v.size(); j++) {
							if (v[j] != j) { ok = false; break; }
						}
					}
					if (!ok && first_bad.empty()) first_bad = Cfg(k, n, p);
					all = all && ok;
				}
			}
		}
		check(all, "for K in {1,4,8}, N in {1,2,3,4,6}, P in {1,2,3,5,8}: over four stripe rows every "
		           "host block has its own (SSD, backend LBA) and each SSD's image is exactly "
		           "[0, rows*P*K) -- no aliasing between units sharing an SSD, no hole"
		           + (first_bad.empty() ? "" : " [first failure " + first_bad + "]"));
	}

	// ---- 4. commands that cross a stripe boundary ---------------------------
	{
		const unsigned int k = 4, n = 4, p = 3;      // S = 12 blocks
		const LHA_type s = (LHA_type)p * k;
		struct Case { const char* name; LHA_type start; LHA_type length; std::size_t fragments; };
		const Case cases[] = {
			{ "inside one unit, one page",                 s + 1,      2, 1 },
			{ "exactly one unit",                          s,          s, p },
			{ "last page of unit 0 into unit 1",           s - k,  2 * k, 2 },
			{ "unaligned, straddling the 0/1 boundary",    s - 3,     10, 3 },
			{ "unit 3 (SSD 3) folding back to unit 4 (SSD 0)", 4 * s - 2, 5, 2 },
			{ "more units than SSDs",                      1, 6 * s, 6 * p + 1 },
		};
		for (auto const& c : cases) {
			std::vector<DpuPageFragment> f;
			DpuPageSplitter::Split(c.start, c.length, k, n, f, p);
			std::string why;
			check(CoversExactly(c.start, c.length, k, n, p, f, why) && f.size() == c.fragments,
			      std::string("S=12 (P=3,K=4), N=4, ") + c.name + ": " + std::to_string(c.fragments)
			      + " page fragment(s) covering the range exactly, each on its unit's SSD"
			      + (why.empty() ? "" : " [" + why + "]")
			      + (f.size() == c.fragments ? "" : " [got " + std::to_string(f.size()) + "]"));
		}
		// The boundary itself, explicitly: the last sector of unit 0 and the first
		// of unit 1 go to different SSDs, each at the edge of its own unit.
		std::vector<DpuPageFragment> f;
		DpuPageSplitter::Split(s - 1, 2, k, n, f, p);
		check(f.size() == 2
		      && f[0].Ssd_id == 0 && f[0].Backend_LBA == s - 1 && f[0].Length == 1
		      && f[1].Ssd_id == 1 && f[1].Backend_LBA == 0 && f[1].Length == 1,
		      "a two-sector command across the 0/1 boundary: sector S-1 to SSD 0 at backend LBA S-1, "
		      "sector S to SSD 1 at backend LBA 0");
		f.clear();
		DpuPageSplitter::Split(4 * s - 1, 2, k, n, f, p);
		check(f.size() == 2
		      && f[0].Ssd_id == 3 && f[0].Backend_LBA == s - 1
		      && f[1].Ssd_id == 0 && f[1].Backend_LBA == s,
		      "across the fold: the last sector of unit 3 stays on SSD 3, the first of unit 4 starts "
		      "SSD 0's second unit at backend LBA S, after unit 0 -- not on top of it");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
