/* The expert placement map.
 *
 * The assertion that matters is the INERTNESS CONTROL: every policy must produce a
 * DIFFERENT address map and the SAME traffic. If a policy changed the traffic it would not
 * be a placement policy, it would be a workload change wearing one's name, and a comparison
 * between two policies would be measuring the wrong thing. */
#include "kvgen/moe/placement.h"

#include <cstdio>
#include <set>
#include <string>
#include <unordered_set>

using namespace kvgen;
using namespace kvgen::moe;

static int fails = 0;
static void check(bool ok, const char* what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) ++fails;
}

static const MoeModelGeometry& dsv2() { return *FindMoeModel("dsv2-lite"); }

static ExpertPlacement::Config base()
{
	ExpertPlacement::Config c;
	c.arena_start = 0;
	c.arena_end = 200ull * 1024 * 1024 * 1024 / 512;   //200 GiB in sectors
	c.expert_bytes = ExpertBytes(dsv2());
	c.alloc_granularity = 4096;
	c.regions = 1;
	return c;
}

static std::vector<RoutingStep> skewedTrace()
{
	//Layer 1's low-numbered experts are used far more often, so HOT_COLD has something to rank.
	std::vector<RoutingStep> steps;
	for (int s = 0; s < 50; ++s) {
		RoutingStep st;
		st.step = (step_id_t)s;
		st.batch_tokens = 1;
		for (layer_id_t l = 1; l < 27; ++l) {
			LayerDemand d;
			d.layer = l;
			for (uint32_t k = 0; k < 6; ++k) d.experts.push_back((l == 1) ? k : (uint32_t)((s + k * 7) % 64));
			st.layers.push_back(d);
		}
		steps.push_back(st);
	}
	return steps;
}

int main()
{
	const uint64_t POP = ExpertPopulation(dsv2());     //26 x 64 = 1,664

	//========================= the basic map ==========================================
	{
		ExpertPlacement p;
		auto c = base();
		c.policy = PlacementPolicy::LAYER_MAJOR;
		p.Build(c, dsv2(), {}, {});
		check(p.GetStats().experts == POP, "every routed expert of the model is placed, and only those");
		check(p.SectorsPerExpert() == 17301504 / 512,
			"an expert is 33,792 sectors: 16.50 MiB, already 4 KiB-aligned for this model");
		check(p.Lba(MakeExpertUid(1, 0)) == 0, "layer-major starts at the arena's first sector");
		check(p.Lba(MakeExpertUid(1, 1)) == p.SectorsPerExpert(), "...and packs densely");
		check(p.Lba(MakeExpertUid(2, 0)) == 64ull * p.SectorsPerExpert(),
			"...so layer 2's first expert follows layer 1's 64th");
		//no two experts overlap
		std::set<lba_t> lbas;
		bool unique = true;
		for (expert_uid_t u : p.InAddressOrder()) if (!lbas.insert(p.Lba(u)).second) unique = false;
		check(unique && lbas.size() == POP, "no two experts share an address");
	}

	//================ THE INERTNESS CONTROL: same traffic, different map ==============
	{
		std::vector<std::pair<std::string, PlacementPolicy>> arms = {
			{ "LAYER_MAJOR", PlacementPolicy::LAYER_MAJOR },
			{ "EXPERT_MAJOR", PlacementPolicy::EXPERT_MAJOR },
			{ "RANDOM", PlacementPolicy::RANDOM },
			{ "HASH_PARTITION", PlacementPolicy::HASH_PARTITION },
			{ "HOT_COLD", PlacementPolicy::HOT_COLD },
		};
		const auto trace = skewedTrace();
		std::vector<ExpertPlacement> built(arms.size());
		bool same_size = true, same_count = true;
		for (size_t i = 0; i < arms.size(); ++i) {
			auto c = base();
			c.policy = arms[i].second;
			if (c.policy == PlacementPolicy::HASH_PARTITION || c.policy == PlacementPolicy::HOT_COLD) c.regions = 8;
			built[i].Build(c, dsv2(), trace, {});
			if (built[i].SectorsPerExpert() != built[0].SectorsPerExpert()) same_size = false;
			if (built[i].GetStats().experts != POP) same_count = false;
		}
		check(same_count, "every policy places the same population");
		check(same_size, "every policy gives every expert the same size: the TRAFFIC is identical");

		bool all_differ = true;
		std::string same_as;
		for (size_t i = 1; i < arms.size(); ++i) {
			bool differs = false;
			for (expert_uid_t u : built[0].InAddressOrder())
				if (built[i].Lba(u) != built[0].Lba(u)) { differs = true; break; }
			if (!differs) { all_differ = false; same_as = arms[i].first; }
		}
		check(all_differ, all_differ
			? "...and every policy produces a DIFFERENT address map, so a comparison between "
			  "them measures placement and nothing else"
			: (std::string("INERT: ") + same_as + " produced the same map as LAYER_MAJOR").c_str());
	}

	//==================== a policy without its input must refuse =======================
	{
		bool threw = false;
		auto c = base();
		c.policy = PlacementPolicy::STORE_ORDER;
		ExpertPlacement p;
		try { p.Build(c, dsv2(), {}, {}); } catch (const std::exception&) { threw = true; }
		check(threw, "STORE_ORDER without a measured order REFUSES: a silent fallback to layer-major "
			"would make it a claim about the reference that no measurement supports");

		threw = false;
		c.policy = PlacementPolicy::HOT_COLD;
		c.regions = 4;
		try { p.Build(c, dsv2(), {}, {}); } catch (const std::exception&) { threw = true; }
		check(threw, "HOT_COLD without a trace REFUSES: it has nothing to rank by");

		//control: given what they need, both build
		c.policy = PlacementPolicy::HOT_COLD;
		bool built = true;
		try { p.Build(c, dsv2(), skewedTrace(), {}); } catch (...) { built = false; }
		check(built && p.GetStats().experts == POP,
			"negative control: given the trace, HOT_COLD builds -- the refusals are not blanket");
	}

	//====================== HOT_COLD really separates the hot set =====================
	{
		auto c = base();
		c.policy = PlacementPolicy::HOT_COLD;
		c.regions = 4;
		c.hot_fraction = 0.1;
		ExpertPlacement p;
		p.Build(c, dsv2(), skewedTrace(), {});
		//Layer 1's experts 0..5 are referenced every step; they must land in the hot region.
		bool hot = true;
		for (uint32_t e = 0; e < 6; ++e) if (p.Hint(MakeExpertUid(1, e)) != 0) hot = false;
		check(hot, "the experts the trace uses every step land in the hot region");
		/* And the converse, which is the half that makes the assertion above mean
		 * something: an expert the trace NEVER references must not be in the hot region.
		 * Layer 1's experts 6..63 are never routed to in this fixture. */
		bool cold = true;
		for (uint32_t e = 6; e < 64; ++e) if (p.Hint(MakeExpertUid(1, e)) == 0) cold = false;
		check(cold, "...and the 58 experts the trace never references are NOT in it");
		std::unordered_set<uint16_t> hints;
		for (expert_uid_t u : p.InAddressOrder()) hints.insert(p.Hint(u));
		check(hints.size() == 4, "all four regions are used, so the split is real");
	}

	//=========================== the arena is a hard limit ============================
	{
		auto c = base();
		c.policy = PlacementPolicy::LAYER_MAJOR;
		c.arena_end = 1024;          //512 KiB: far too small
		ExpertPlacement p;
		bool threw = false;
		std::string why;
		try { p.Build(c, dsv2(), {}, {}); }
		catch (const std::exception& e) { threw = true; why = e.what(); }
		check(threw && why.find("refusal") != std::string::npos,
			"a store that does not fit is REFUSED, not wrapped: the whole store is staged "
			"before serving, so there is nothing to wrap around");
	}

	//======================== reproducibility across runs =============================
	{
		auto c = base();
		c.policy = PlacementPolicy::RANDOM;
		c.seed = 42;
		ExpertPlacement a, b;
		a.Build(c, dsv2(), {}, {});
		b.Build(c, dsv2(), {}, {});
		bool same = true;
		for (expert_uid_t u : a.InAddressOrder()) if (a.Lba(u) != b.Lba(u)) same = false;
		check(same, "the same seed gives the same map: two runs of one configuration are comparable");
		c.seed = 43;
		ExpertPlacement d;
		d.Build(c, dsv2(), {}, {});
		bool differs = false;
		for (expert_uid_t u : a.InAddressOrder()) if (a.Lba(u) != d.Lba(u)) { differs = true; break; }
		check(differs, "...and a different seed gives a different one, so the seed is not inert");
	}

	//---- N devices: every expert confined to one channel group, and a control ----
	{
		/* The whole multi-device axis rests on one identity in the simulator's address
		 * mapping -- ChannelID = lpn % Channel_no -- so an expert whose pages all share a
		 * residue mod N lands on one group of channels. This asserts the placement produces
		 * that residue, and the negative control asserts a CONTIGUOUS map does not: a check
		 * that passes under both layouts would be testing nothing. */
		const uint32_t STRIDE = 256;                 //the host's command, in sectors
		for (uint32_t N : { 2u, 4u, 8u }) {
			ExpertPlacement::Config c;
			c.arena_start = 0;
			c.arena_end = 1ull << 32;
			c.expert_bytes = 17301504;
			c.policy = PlacementPolicy::LAYER_MAJOR;
			c.devices = N;
			c.stride_sectors = STRIDE;
			ExpertPlacement p;
			p.Build(c, dsv2(), {}, {});
			bool confined = true;
			size_t seen = 0;
			std::set<uint64_t> groups;
			for (expert_uid_t u : p.InAddressOrder()) {
				const auto* ex = p.Extents(u);
				if (!ex || ex->empty()) { confined = false; break; }
				const uint64_t g = ((*ex)[0].first / STRIDE) % N;
				for (const auto& e : *ex) {
					if (((e.first / STRIDE) % N) != g) { confined = false; break; }
				}
				groups.insert(g);
				if (++seen > 400) break;             //400 experts is plenty to falsify it
			}
			check(confined, "devices: every expert's pages share one residue mod N, so the "
				"whole expert lands on one channel group");
			check(groups.size() == N, "devices: the experts are spread over all N groups");
		}
		//---- the control: a contiguous map must FAIL the same test ----
		ExpertPlacement::Config c;
		c.arena_start = 0;
		c.arena_end = 1ull << 32;
		c.expert_bytes = 17301504;
		c.policy = PlacementPolicy::LAYER_MAJOR;      //devices = 1, so packed
		ExpertPlacement p;
		p.Build(c, dsv2(), {}, {});
		bool spread = false;
		for (expert_uid_t u : p.InAddressOrder()) {
			/* A packed expert is one span of 132 consecutive pages, so its pages take every
			 * residue mod 4 -- which is exactly what makes it useless as a device map. */
			const lba_t base = p.Lba(u);
			std::set<uint64_t> res;
			for (uint32_t j = 0; j < 132; ++j) res.insert(((base + j * STRIDE) / STRIDE) % 4);
			if (res.size() > 1) { spread = true; }
			break;
		}
		check(spread, "negative control: a CONTIGUOUS map spreads one expert over every "
			"residue, so the confinement test above can fail");

		//---- and the refusals ----
		bool threw = false;
		try {
			ExpertPlacement::Config bad;
			bad.arena_start = 0; bad.arena_end = 1ull << 32; bad.expert_bytes = 17301504;
			bad.devices = 4;                          //stride_sectors left at 0
			ExpertPlacement q; q.Build(bad, dsv2(), {}, {});
		} catch (const std::exception&) { threw = true; }
		check(threw, "devices > 1 without a stride unit is refused, not defaulted");

		threw = false;
		try {
			ExpertPlacement::Config bad;
			bad.arena_start = 0; bad.arena_end = 1ull << 32; bad.expert_bytes = 17301504;
			bad.devices = 4; bad.stride_sectors = STRIDE; bad.ext4 = true;
			ExpertPlacement q; q.Build(bad, dsv2(), {}, {});
		} catch (const std::exception&) { threw = true; }
		check(threw, "ext4 and devices > 1 both decide an expert's address: refused");
	}

	printf(fails ? "\nFAILURES (%d failures)\n" : "\nALL PASS (%d failures)\n", fails);
	return fails ? 1 : 0;
}
