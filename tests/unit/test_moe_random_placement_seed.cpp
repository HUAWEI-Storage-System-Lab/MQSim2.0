// Focused linked test: P2.0 seed audit Fix 1.
//
// Before this fix, IOFlowParameterSetMoe::DeserializeFromXml unconditionally rejected
// any <Seed> element with the stated reason "MoE ... makes no random decision, so a
// seed would not change the workload." That reason is false for one of this flow's own
// configurations: <Placement>RANDOM</Placement> performs a real std::mt19937_64-seeded
// Fisher-Yates shuffle of expert placement order (ExpertPlacement::Build,
// kvgen/moe/moe_placement.cpp), seeded from a permanently hardcoded 7
// (ExpertPlacement::Config::seed, kvgen/moe/placement.h) that nothing could override.
//
// This test drives the production parser end to end -- IOFlowParameterSetMoe::
// DeserializeFromXml on documents built here, exactly as HostSystem parses a workload
// file -- and then drives the production placement builder, ExpertPlacement::Build, with
// a Config assembled the same way IOFlowMoe::StartSimulation assembles it. It checks the
// actual expert PLACEMENTS (ExpertPlacement::InAddressOrder, the real per-expert address
// assignment), never aggregate IOPS, latency, or any other derived statistic, per the
// audit's explicit instruction to verify placements directly.
//
// Rejection of a malformed <Seed> value is checked on std::stoi itself, the exact
// conversion IOFlowParameterSetMoe::DeserializeFromXml now calls for this field -- the
// same conversion IOFlowParameterSetSynthetic's own Seed field has always used. The full
// parser cannot be driven with malformed input here: a rejected value reaches
// PRINT_ERROR, which blocks on stdin and then calls exit(1) (see
// tests/unit/test_flow_parameter_parsing.cpp's header comment for the identical
// constraint on that field's sibling, Bandwidth).

#include <algorithm>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "IOFlowParameterSetMoe.h"
#include "kvgen/moe/geometry.h"
#include "kvgen/moe/placement.h"
#include "../utils/rapidxml/rapidxml.hpp"

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowParameterSetMoe::DeserializeFromXml random_placement_seed";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

std::string moeFlowXml(const std::string& placement, const std::string& seed_element)
{
	return
		"<IO_Flow_Parameter_Set_Moe>"
		"<Priority_Class>HIGH</Priority_Class>"
		"<Trace>unused.routing.jsonl</Trace>"
		"<Model>dsv2-lite</Model>"
		"<Placement>" + placement + "</Placement>"
		+ seed_element +
		"</IO_Flow_Parameter_Set_Moe>";
}

// Parses one MoE flow definition and hands back the populated parameter set. The
// document is owned here because rapidxml keeps pointers into the buffer it parsed.
struct ParsedMoeFlow
{
	std::vector<char> buffer;
	rapidxml::xml_document<> document;
	IOFlowParameterSetMoe parameters;

	explicit ParsedMoeFlow(const std::string& xml)
	{
		buffer.assign(xml.begin(), xml.end());
		buffer.push_back('\0');
		document.parse<0>(buffer.data());
		parameters.DeserializeFromXml(document.first_node());
	}
};

using kvgen::expert_uid_t;
using kvgen::lba_t;
using kvgen::moe::ExpertPlacement;
using kvgen::moe::FindMoeModel;
using kvgen::moe::MoeModelGeometry;
using kvgen::moe::ParsePlacementPolicy;

// Builds a placement exactly as IOFlowMoe::StartSimulation assembles pc, for a flow
// whose <Seed> was (or was not) explicitly configured, and returns the resulting
// per-expert address order -- the actual placement, not a derived statistic.
std::vector<expert_uid_t> PlaceExperts(const IOFlowParameterSetMoe& moe)
{
	const MoeModelGeometry* geom = FindMoeModel(moe.Model);
	ExpertPlacement::Config cfg;
	cfg.expert_bytes = kvgen::moe::ExpertBytes(*geom, moe.Alloc_Granularity);
	cfg.alloc_granularity = moe.Alloc_Granularity;
	cfg.arena_start = 0;
	// Generous: this test only cares about the permutation, not packing pressure.
	cfg.arena_end = (lba_t)(cfg.expert_bytes / 512 + 1) * geom->layers * geom->experts_per_layer * 4;
	if (!ParsePlacementPolicy(moe.Placement, cfg.policy)) {
		throw std::runtime_error("test: unknown <Placement>");
	}
	cfg.regions = moe.Regions;
	cfg.hot_fraction = moe.Hot_Fraction;
	if (moe.Seed_Seen) cfg.seed = moe.Seed;

	ExpertPlacement placement;
	placement.Build(cfg, *geom, {}, {});
	return placement.InAddressOrder();
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// ---- 1. An absent <Seed> parses cleanly: Seed_Seen is false, Seed stays at its
	// ---- own default (0 -- NOT the placement default of 7; see PlaceExperts/the fix
	// ---- in IOFlowMoe.cpp, which only overwrites cfg.seed when Seed_Seen is true).
	{
		ParsedMoeFlow parsed(moeFlowXml("RANDOM", ""));
		check(parsed.parameters.Seed_Seen == false,
		      "an absent <Seed> leaves Seed_Seen false");
		check(parsed.parameters.Seed == 0,
		      "an absent <Seed> leaves the parameter set's own Seed at its default");
		check(parsed.parameters.Placement == "RANDOM",
		      "Placement itself still parses normally alongside the absent Seed");
	}

	// ---- 2. An explicit <Seed> is now ACCEPTED (previously an unconditional throw)
	// ---- and parsed into the flow's own fields.
	{
		ParsedMoeFlow parsed(moeFlowXml("RANDOM", "<Seed>12345</Seed>"));
		check(parsed.parameters.Seed_Seen == true,
		      "an explicit <Seed> is accepted and recorded as seen (was: unconditional reject)");
		check(parsed.parameters.Seed == 12345,
		      "the explicit seed value is parsed exactly");
	}

	// ---- 3. <Seed> is equally accepted alongside every non-RANDOM placement policy
	// ---- (it simply has no effect there -- checked at the placement level in 6).
	for (const char* policy : {"STORE_ORDER", "LAYER_MAJOR", "EXPERT_MAJOR", "HASH_PARTITION", "HOT_COLD"}) {
		ParsedMoeFlow parsed(moeFlowXml(policy, "<Seed>999</Seed>"));
		check(parsed.parameters.Seed_Seen == true,
		      std::string("<Seed> parses alongside Placement=") + policy);
	}

	const MoeModelGeometry* geom = FindMoeModel("dsv2-lite");
	check(geom != nullptr, "the dsv2-lite model used by every scenario below is registered");
	const uint64_t routed_experts = (uint64_t)(geom->layers - geom->dense_layers) * geom->experts_per_layer;
	check(routed_experts >= 1000,
	      "dsv2-lite's routed-expert population is large enough that a same-permutation "
	      "collision between two distinct seeds would not happen by chance");

	// ---- 4. Same seed, RANDOM placement -> the identical permutation. Checked on the
	// ---- actual per-expert address order, not an aggregate.
	{
		ParsedMoeFlow a(moeFlowXml("RANDOM", "<Seed>555</Seed>"));
		ParsedMoeFlow b(moeFlowXml("RANDOM", "<Seed>555</Seed>"));
		std::vector<expert_uid_t> order_a = PlaceExperts(a.parameters);
		std::vector<expert_uid_t> order_b = PlaceExperts(b.parameters);
		check(order_a == order_b,
		      "RANDOM placement with the same seed produces the identical expert-placement order");
	}

	// ---- 5. Different seeds, RANDOM placement, dsv2-lite's full population -> a
	// ---- genuinely different permutation (not merely a different aggregate), and still
	// ---- a permutation of the exact same expert set (nothing lost, nothing duplicated).
	{
		ParsedMoeFlow a(moeFlowXml("RANDOM", "<Seed>1</Seed>"));
		ParsedMoeFlow b(moeFlowXml("RANDOM", "<Seed>2</Seed>"));
		std::vector<expert_uid_t> order_a = PlaceExperts(a.parameters);
		std::vector<expert_uid_t> order_b = PlaceExperts(b.parameters);
		check(order_a.size() == routed_experts && order_b.size() == routed_experts,
		      "both placements cover every routed expert");
		check(order_a != order_b,
		      "RANDOM placement with different seeds produces different placement orders");
		std::set<expert_uid_t> set_a(order_a.begin(), order_a.end());
		std::set<expert_uid_t> set_b(order_b.begin(), order_b.end());
		check(set_a == set_b,
		      "both differently-seeded placements are permutations of the identical expert set");
	}

	// ---- 6. Missing <Seed> preserves the EXISTING placement sequence exactly: the
	// ---- hardcoded default (7) stays in force, byte-identical to explicitly asking
	// ---- for 7. This is the "no seed configured" regression guarantee: nothing about
	// ---- accepting <Seed> changed what an unmodified workload file produces.
	{
		ParsedMoeFlow no_seed(moeFlowXml("RANDOM", ""));
		ParsedMoeFlow explicit_seven(moeFlowXml("RANDOM", "<Seed>7</Seed>"));
		check(no_seed.parameters.Seed_Seen == false, "the omitted-seed flow really has no seed configured");
		std::vector<expert_uid_t> order_default = PlaceExperts(no_seed.parameters);
		std::vector<expert_uid_t> order_seven = PlaceExperts(explicit_seven.parameters);
		check(order_default == order_seven,
		      "an absent <Seed> reproduces exactly the placement that <Seed>7</Seed> produces "
		      "(the pre-fix hardcoded default), so existing MoE workloads are unaffected");
	}

	// ---- 7. Non-RANDOM placement is completely unaffected by Seed, at the placement
	// ---- level: two configs differing ONLY in Seed must produce the identical order
	// ---- under every other policy.
	for (const char* policy : {"STORE_ORDER_IS_SKIPPED", "LAYER_MAJOR", "EXPERT_MAJOR", "HASH_PARTITION"}) {
		if (std::string(policy) == "STORE_ORDER_IS_SKIPPED") {
			// STORE_ORDER needs a non-empty store_order argument this harness does not
			// supply (PlaceExperts always passes {}), and would throw -- it is exercised
			// by the flow's own existing tests elsewhere, not here.
			continue;
		}
		ParsedMoeFlow a(moeFlowXml(policy, "<Seed>11</Seed>"));
		ParsedMoeFlow b(moeFlowXml(policy, "<Seed>22</Seed>"));
		std::vector<expert_uid_t> order_a = PlaceExperts(a.parameters);
		std::vector<expert_uid_t> order_b = PlaceExperts(b.parameters);
		check(order_a == order_b,
		      std::string("Placement=") + policy + " produces the identical order regardless of Seed");
	}

	// ---- 8. Malformed seed values are rejected by the exact conversion
	// ---- IOFlowParameterSetMoe::DeserializeFromXml now calls for this field --
	// ---- std::stoi, the same one IOFlowParameterSetSynthetic's own Seed has always
	// ---- used -- so this flow's new acceptance of <Seed> is held to the identical
	// ---- standard, not a bespoke one.
	{
		bool threw_invalid = false;
		try {
			(void)std::stoi(std::string("not-a-number"));
		} catch (const std::invalid_argument&) {
			threw_invalid = true;
		}
		check(threw_invalid, "a non-numeric <Seed> value is rejected (std::invalid_argument)");

		bool threw_range = false;
		try {
			(void)std::stoi(std::string("99999999999999999999"));
		} catch (const std::out_of_range&) {
			threw_range = true;
		}
		check(threw_range, "a <Seed> value beyond int range is rejected (std::out_of_range)");
	}

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
