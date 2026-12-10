#include "kvgen/moe/trace_loader.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

#include "kvgen/json_scan.h"

namespace kvgen { namespace moe
{
	const char* ToString(RoutingPhase p)
	{
		switch (p) {
		case RoutingPhase::PREFILL: return "PREFILL";
		case RoutingPhase::DECODE:  return "DECODE";
		default:                    return "UNKNOWN";
		}
	}

	namespace
	{
		using kvgen::json::findKey;
		using kvgen::json::scanDouble;
		using kvgen::json::scanU64;
		using kvgen::json::scanI64;
		using kvgen::json::scanU64Array;
		using kvgen::json::scanString;
		using kvgen::json::scanObjectArray;

		[[noreturn]] void refuse(size_t line_no, const std::string& why)
		{
			std::ostringstream o;
			o << "MoeTraceLoader: line " << line_no << ": " << why;
			throw std::runtime_error(o.str());
		}

		/* Reads one layer's demand out of [b, e). `layer_time` stays -1 unless the record
		 * says otherwise -- see LayerDemand for why the sentinel is not 0. */
		bool parseLayerObject(const char* b, const char* e, LayerDemand& out)
		{
			const char* p = findKey(b, e, "layer");
			uint64_t v = 0;
			if (!p || !scanU64(p, e, v)) return false;
			out.layer = (layer_id_t)v;

			std::vector<uint64_t> tmp;
			p = findKey(b, e, "experts");
			if (!p || !scanU64Array(p, e, tmp)) return false;
			out.experts.clear();
			out.experts.reserve(tmp.size());
			for (uint64_t x : tmp) out.experts.push_back((expert_id_t)x);

			out.tokens.clear();
			p = findKey(b, e, "tokens");
			if (p && scanU64Array(p, e, tmp)) {
				out.tokens.reserve(tmp.size());
				for (uint64_t x : tmp) out.tokens.push_back((uint32_t)x);
			}

			out.layer_time = -1;
			p = findKey(b, e, "layer_time_ns");
			int64_t t = 0;
			if (p && scanI64(p, e, t)) out.layer_time = (time_ns_t)t;
			return true;
		}
	}

	/* THE FIVE INVARIANTS. Every one of them is a refusal and not a repair, because each
	 * failing shape is a workload that differs from the file's by a FACTOR while looking
	 * entirely ordinary at the count level. */
	void MoeTraceLoader::finishStep(RoutingStep& s, const MoeModelGeometry& geom,
		size_t line_no, Stats& st)
	{
		/* batch_tokens is what invariants 2 and 5 are measured against. When the capture
		 * does not carry it we DERIVE it from the token counts rather than dropping the
		 * guard, because invariant 2 is precisely the per-token / per-request check and a
		 * hook that omits batch_tokens is exactly the hook likely to emit those shapes. */
		if (s.batch_tokens == 0) {
			uint64_t sum = 0;
			bool have = false;
			for (const LayerDemand& d : s.layers) {
				if (d.tokens.empty()) continue;
				uint64_t t = 0;
				for (uint32_t x : d.tokens) t += x;
				if (have && t != sum) {
					refuse(line_no, "layers of one step disagree on the token total ("
						+ std::to_string(sum) + " vs " + std::to_string(t)
						+ "), so batch_tokens cannot be derived");
				}
				sum = t; have = true;
			}
			if (have) {
				if (geom.top_k == 0 || sum % geom.top_k != 0) {
					refuse(line_no, "token total " + std::to_string(sum)
						+ " is not a multiple of top_k " + std::to_string(geom.top_k)
						+ " -- this is not a token-choice router's record");
				}
				s.batch_tokens = (uint32_t)(sum / geom.top_k);
			} else {
				++st.records_without_batch;
			}
		}

		for (const LayerDemand& d : s.layers) {
			//--- 4: the layer must be a layer that HAS a router ---
			if (!IsMoeLayer(geom, d.layer)) {
				refuse(line_no, "layer " + std::to_string(d.layer)
					+ " is not an MoE layer of " + geom.name
					+ " (dense_layers " + std::to_string(geom.dense_layers)
					+ ", layers " + std::to_string(geom.layers) + ")");
			}
			if (d.experts.empty()) {
				refuse(line_no, "layer " + std::to_string(d.layer) + " has an empty expert set");
			}
			//--- 1: the set is a SET ---
			std::unordered_set<expert_id_t> seen;
			seen.reserve(d.experts.size() * 2);
			for (expert_id_t x : d.experts) {
				//--- 3: inside the geometry ---
				if (x >= geom.experts_per_layer) {
					refuse(line_no, "expert " + std::to_string(x) + " is outside [0, "
						+ std::to_string(geom.experts_per_layer) + ") for " + geom.name);
				}
				if (!seen.insert(x).second) {
					refuse(line_no, "expert " + std::to_string(x) + " appears twice in layer "
						+ std::to_string(d.layer)
						+ " -- this is a PER-TOKEN routing record, which over-counts a shared "
						  "load by up to top_k x batch");
				}
			}
			//--- 2: no more experts than the batch could have chosen ---
			if (s.batch_tokens > 0) {
				const uint64_t bound = std::min<uint64_t>(geom.experts_per_layer,
					(uint64_t)geom.top_k * s.batch_tokens);
				if (d.experts.size() > bound) {
					refuse(line_no, "layer " + std::to_string(d.layer) + " names "
						+ std::to_string(d.experts.size()) + " experts, more than min(E, top_k x batch) = "
						+ std::to_string(bound)
						+ " -- a per-request record counts a shared load once per request");
				}
			}
			//--- 5: the token counts must be the batch's ---
			if (!d.tokens.empty()) {
				if (d.tokens.size() != d.experts.size()) {
					refuse(line_no, "layer " + std::to_string(d.layer) + " has "
						+ std::to_string(d.tokens.size()) + " token counts for "
						+ std::to_string(d.experts.size()) + " experts");
				}
				if (s.batch_tokens > 0) {
					uint64_t sum = 0;
					for (uint32_t x : d.tokens) sum += x;
					const uint64_t want = (uint64_t)s.batch_tokens * geom.top_k;
					if (sum != want) {
						refuse(line_no, "layer " + std::to_string(d.layer) + " routes "
							+ std::to_string(sum) + " token-expert pairs, not batch_tokens x top_k = "
							+ std::to_string(want));
					}
				}
			}
		}
	}

	std::vector<RoutingStep> MoeTraceLoader::Load(const std::string& path,
		const MoeModelGeometry& geom, double time_scale, Stats& stats_out,
		std::vector<RequestRecord>* requests_out)
	{
		std::ifstream in(path);
		if (!in) throw std::runtime_error("MoeTraceLoader: cannot open " + path);

		Stats st;
		if (requests_out) requests_out->clear();
		std::vector<RoutingStep> steps;
		std::unordered_set<expert_uid_t> distinct;

		//Folding state for a trace of bare per-layer records.
		bool folding = false;
		int64_t fold_step = -1;
		int64_t fold_prev_layer = -1;

		std::string line;
		size_t line_no = 0;
		uint64_t batch_sum = 0, batch_n = 0;
		bool all_timed = true;

		while (std::getline(in, line)) {
			++line_no;
			const char* b = line.c_str();
			const char* e = b + line.size();
			if (line.empty() || line[0] != '{') continue;

			/* ---- shape FIRST, because a request record carries no timestamp_ns ----
			 *
			 * "layers" is tested before "layer" because a step record contains "layer"
			 * inside each of its nested objects. "request_id" cannot match a step's
			 * "request_ids": findKey requires the closing quote immediately after. */
			const char* lp = findKey(b, e, "layers");
			const char* per_layer = lp ? nullptr : findKey(b, e, "layer");
			if (!lp && !per_layer) {
				/* A REQUEST METADATA RECORD -- what the scheduler saw, not what the router
				 * did. Kept rather than skipped so a per-request figure can be joined to
				 * the steps later; it contributes no demand and no I/O. */
				const char* rp = findKey(b, e, "request_id");
				if (!rp) refuse(line_no, "no \"layers\", no \"layer\" and no \"request_id\": "
					"this record is none of the three shapes the schema defines");
				RequestRecord r;
				int64_t iv = 0;
				uint64_t uv = 0;
				if (scanI64(rp, e, iv)) r.request_id = iv;
				if ((rp = findKey(b, e, "session_id")) && scanI64(rp, e, iv)) r.session_id = iv;
				if ((rp = findKey(b, e, "arrival_ns")) && scanI64(rp, e, iv)) r.arrival = (time_ns_t)iv;
				if ((rp = findKey(b, e, "input_length")) && scanU64(rp, e, uv)) r.input_tokens = (uint32_t)uv;
				if ((rp = findKey(b, e, "output_length")) && scanU64(rp, e, uv)) r.output_tokens = (uint32_t)uv;
				++st.request_records;
				if (requests_out) requests_out->push_back(r);
				continue;
			}

			//---- time. `timestamp_ns` IS nanoseconds; a scale on it is refused, not ignored.
			time_ns_t arrival = 0;
			const char* p = findKey(b, e, "timestamp_ns");
			if (p) {
				if (std::fabs(time_scale - 1.0) > 1e-12) {
					refuse(line_no, "the record carries timestamp_ns (nanoseconds) and "
						"--time-scale is not 1: the two readings differ by 1e9, so the flag is "
						"refused rather than ignored");
				}
				int64_t t = 0;
				if (!scanI64(p, e, t)) refuse(line_no, "timestamp_ns is not a number");
				arrival = (time_ns_t)t;
			} else {
				p = findKey(b, e, "timestamp");
				double t = 0.0;
				if (!p || !scanDouble(p, e, t)) refuse(line_no, "no timestamp_ns or timestamp");
				arrival = (time_ns_t)llround(t * time_scale * 1e9);
			}

			std::vector<std::pair<const char*, const char*>> objs;

			RoutingStep parsed;
			parsed.arrival = arrival;

			uint64_t u = 0;
			if ((p = findKey(b, e, "step")) && scanU64(p, e, u)) parsed.step = (step_id_t)u;
			if ((p = findKey(b, e, "batch_tokens")) && scanU64(p, e, u)) parsed.batch_tokens = (uint32_t)u;
			std::string tag;
			if ((p = findKey(b, e, "phase")) && scanString(p, e, tag)) {
				if (tag == "prefill") parsed.phase = RoutingPhase::PREFILL;
				else if (tag == "decode") parsed.phase = RoutingPhase::DECODE;
			}
			std::vector<uint64_t> ids;
			if ((p = findKey(b, e, "request_ids")) && scanU64Array(p, e, ids)) {
				for (uint64_t x : ids) parsed.request_ids.push_back((int64_t)x);
			}

			if (lp) {
				//---- a step record ----
				if (folding) refuse(line_no, "a step record follows per-layer records; the two "
					"shapes cannot be mixed in one file");
				if (!scanObjectArray(lp, e, objs)) refuse(line_no, "\"layers\" is not an array of objects");
				for (auto& o : objs) {
					LayerDemand d;
					if (!parseLayerObject(o.first, o.second, d))
						refuse(line_no, "a layers[] element lacks \"layer\" or \"experts\"");
					parsed.layers.push_back(std::move(d));
				}
				if (parsed.layers.empty()) refuse(line_no, "\"layers\" is empty");
				finishStep(parsed, geom, line_no, st);
				steps.push_back(std::move(parsed));
			} else {
				/* ---- a bare per-layer record ----
				 *
				 * THE FOLDING RULE, stated because it is an inference and not the
				 * capture's statement: records carrying "step" are grouped by it;
				 * otherwise a new step begins when the layer id does not INCREASE, since
				 * a forward pass runs its layers in order. Each record's own timestamp
				 * becomes that layer's time, and the step's arrival is its first layer's.
				 * Stats::folded_layer_records is nonzero exactly when this ran, so a
				 * figure taken on an inferred step boundary can be told from one taken on
				 * a captured boundary. */
				LayerDemand d;
				if (!parseLayerObject(b, e, d)) refuse(line_no, "a per-layer record with no \"experts\"");
				if (d.layer_time < 0) d.layer_time = arrival;
				++st.folded_layer_records;

				const bool has_step = (findKey(b, e, "step") != nullptr);
				bool start_new = !folding;
				if (folding) {
					start_new = has_step ? ((int64_t)parsed.step != fold_step)
					                     : ((int64_t)d.layer <= fold_prev_layer);
				}
				if (start_new) {
					if (folding) finishStep(steps.back(), geom, line_no, st);
					RoutingStep s;
					s.arrival = arrival;
					s.step = has_step ? parsed.step : (step_id_t)steps.size();
					s.phase = parsed.phase;
					s.batch_tokens = parsed.batch_tokens;
					s.request_ids = parsed.request_ids;
					steps.push_back(std::move(s));
					folding = true;
				}
				fold_step = (int64_t)steps.back().step;
				fold_prev_layer = (int64_t)d.layer;
				steps.back().layers.push_back(std::move(d));
			}
		}
		if (folding && !steps.empty()) finishStep(steps.back(), geom, line_no, st);

		//---- statistics ----
		for (const RoutingStep& s : steps) {
			++st.steps;
			switch (s.phase) {
			case RoutingPhase::PREFILL: ++st.prefill_steps; break;
			case RoutingPhase::DECODE:  ++st.decode_steps; break;
			default:                    ++st.unknown_phase_steps; break;
			}
			if (s.batch_tokens) { batch_sum += s.batch_tokens; ++batch_n; }
			st.max_batch_tokens = std::max(st.max_batch_tokens, s.batch_tokens);
			for (const LayerDemand& d : s.layers) {
				++st.layer_demands;
				st.expert_refs += d.experts.size();
				if (d.layer_time < 0) all_timed = false;
				for (expert_id_t x : d.experts) distinct.insert(MakeExpertUid(d.layer, x));
			}
		}
		st.distinct_experts = distinct.size();
		st.mean_batch_tokens = batch_n ? (double)batch_sum / (double)batch_n : 0.0;
		st.mean_experts_per_demand = st.layer_demands
			? (double)st.expert_refs / (double)st.layer_demands : 0.0;
		st.cadence_captured = all_timed && st.layer_demands > 0;
		if (!steps.empty()) {
			st.first_arrival = steps.front().arrival;
			st.last_arrival = steps.back().arrival;
			for (const RoutingStep& s : steps) {
				st.first_arrival = std::min(st.first_arrival, s.arrival);
				st.last_arrival = std::max(st.last_arrival, s.arrival);
			}
			st.span_seconds = (double)(st.last_arrival - st.first_arrival) / 1e9;
		}
		stats_out = st;
		return steps;
	}
}}
