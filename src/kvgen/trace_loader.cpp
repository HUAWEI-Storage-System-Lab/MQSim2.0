#include "kvgen/trace_loader.h"

#include "kvgen/json_scan.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace kvgen
{
	namespace
	{
		/* The scanners moved to include/kvgen/json_scan.h on 2026-09-13 so the MoE routing
		 * loader uses the same code rather than a second copy. Pulled back into this
		 * anonymous namespace under their original names, so nothing below changed. */
		using kvgen::json::findKey;
		using kvgen::json::scanDouble;
		using kvgen::json::scanU64;
		using kvgen::json::scanI64;
		using kvgen::json::scanU64Array;
	}

	TraceFormat TraceLoader::DetectFormat(const std::string& path)
	{
		std::ifstream in(path);
		if (!in) {
			throw std::runtime_error("TraceLoader: cannot open " + path);
		}
		std::string line;
		while (std::getline(in, line)) {
			if (line.empty()) continue;
			const char* b = line.c_str();
			const char* e = b + line.size();
			//chat_id / parent_chat_id are unique to the Qwen-Bailian schema.
			if (findKey(b, e, "parent_chat_id") || findKey(b, e, "chat_id")) {
				return TraceFormat::QWEN_BAILIAN;
			}
			return TraceFormat::MOONCAKE;
		}
		throw std::runtime_error("TraceLoader: " + path + " is empty");
	}

	bool TraceLoader::parseLine(const char* b, const char* e, TraceFormat format,
		TraceRequest& out, double& raw_timestamp)
	{
		uint64_t u = 0;
		int64_t i = 0;

		if (!scanDouble(findKey(b, e, "timestamp"), e, raw_timestamp)) return false;
		if (!scanU64(findKey(b, e, "input_length"), e, u)) return false;
		out.input_tokens = (uint32_t)u;
		if (!scanU64(findKey(b, e, "output_length"), e, u)) return false;
		out.output_tokens = (uint32_t)u;
		if (!scanU64Array(findKey(b, e, "hash_ids"), e, out.hash_ids)) return false;

		if (format == TraceFormat::QWEN_BAILIAN) {
			//Sessions are GIVEN here, so no trie-walking inference is needed and the
			//27-36% causal ambiguity of inferred Mooncake sessions does not arise.
			if (scanI64(findKey(b, e, "chat_id"), e, i)) out.request_id = i;
			if (scanI64(findKey(b, e, "parent_chat_id"), e, i)) out.parent_id = i;
			if (scanU64(findKey(b, e, "turn"), e, u)) out.turn = (uint32_t)u;
		}
		return true;
	}

	void TraceLoader::applyArrivalModel(std::vector<TraceRequest>& reqs,
		const std::vector<double>& raw_ts, ArrivalModel model,
		int seed, double time_scale, Stats& stats)
	{
		if (reqs.empty()) return;

		//Distinct-timestamp ratio tells us whether the trace resolves arrivals at all.
		std::vector<double> sorted_unique(raw_ts);
		std::sort(sorted_unique.begin(), sorted_unique.end());
		sorted_unique.erase(std::unique(sorted_unique.begin(), sorted_unique.end()),
			sorted_unique.end());
		stats.distinct_timestamps = sorted_unique.size();

		//Modal gap between distinct timestamps == the bin width, when binned.
		double bin_width = 0.0;
		if (sorted_unique.size() > 2) {
			std::unordered_map<long long, uint64_t> gap_counts;
			for (size_t k = 1; k < sorted_unique.size(); ++k) {
				const long long g = (long long)std::llround((sorted_unique[k] - sorted_unique[k - 1]) * 1e3);
				if (g > 0) gap_counts[g]++;
			}
			long long best = 0; uint64_t best_n = 0;
			for (const auto& kv : gap_counts) {
				if (kv.second > best_n) { best_n = kv.second; best = kv.first; }
			}
			bin_width = (double)best / 1e3;
		}
		const double distinct_ratio = (double)sorted_unique.size() / (double)reqs.size();
		stats.binned = (distinct_ratio < 0.9) && (bin_width > 0.0);
		stats.bin_width_ns = (time_ns_t)std::llround(bin_width * time_scale * 1e9);

		const double to_ns = time_scale * 1e9;   //time_scale converts trace units -> seconds

		if (model == ArrivalModel::AS_RECORDED || !stats.binned) {
			for (size_t k = 0; k < reqs.size(); ++k) {
				reqs[k].arrival = (time_ns_t)std::llround(raw_ts[k] * to_ns);
			}
			return;
		}

		//Group indices by bin, then place arrivals inside each bin.
		std::unordered_map<long long, std::vector<size_t>> bins;
		for (size_t k = 0; k < reqs.size(); ++k) {
			bins[(long long)std::llround(raw_ts[k] * 1e3)].push_back(k);
		}
		std::mt19937_64 rng((uint64_t)seed);
		const double bin_ns = bin_width * to_ns;

		/* Visit bins in TIME order, not hash order. BIN_POISSON draws from `rng` as it
		 * walks the bins, so the arrival stream depends on the traversal order -- and an
		 * unordered_map's order is a property of the standard library's bucket layout,
		 * not of the trace. It is stable for one build and silently different across
		 * another libstdc++, another bucket count, or a differently sized --limit. A
		 * seeded generator whose output is not portable is not reproducible, so sort. */
		std::vector<long long> bin_keys;
		bin_keys.reserve(bins.size());
		for (const auto& kv : bins) bin_keys.push_back(kv.first);
		std::sort(bin_keys.begin(), bin_keys.end());

		for (const long long bin_key : bin_keys) {
			const double base_ns = (double)bin_key / 1e3 * to_ns;
			std::vector<size_t>& idx = bins[bin_key];
			const size_t n = idx.size();
			switch (model) {
			case ArrivalModel::BIN_BURST:
				for (size_t j = 0; j < n; ++j) {
					reqs[idx[j]].arrival = (time_ns_t)std::llround(base_ns);
				}
				break;
			case ArrivalModel::BIN_UNIFORM:
				for (size_t j = 0; j < n; ++j) {
					reqs[idx[j]].arrival =
						(time_ns_t)std::llround(base_ns + bin_ns * (double)j / (double)n);
				}
				break;
			case ArrivalModel::BIN_POISSON: {
				//Exponential gaps at the bin's own rate, rescaled to fit the bin so the
				//bin's request count is preserved exactly.
				std::exponential_distribution<double> gap(1.0);
				std::vector<double> t(n);
				double acc = 0.0;
				for (size_t j = 0; j < n; ++j) { acc += gap(rng); t[j] = acc; }
				const double norm = (acc > 0.0) ? acc : 1.0;
				for (size_t j = 0; j < n; ++j) {
					reqs[idx[j]].arrival =
						(time_ns_t)std::llround(base_ns + bin_ns * (t[j] / norm) * 0.999);
				}
				break;
			}
			default:
				break;
			}
		}
		std::stable_sort(reqs.begin(), reqs.end(),
			[](const TraceRequest& a, const TraceRequest& b) {
				return a.arrival < b.arrival;
			});
	}

	std::vector<TraceRequest> TraceLoader::Load(
		const std::string& path, TraceFormat format, uint32_t block_tokens,
		ArrivalModel model, int seed, double time_scale, Stats& stats_out)
	{
		if (block_tokens == 0) {
			throw std::runtime_error("TraceLoader: block_tokens must be non-zero");
		}
		if (format == TraceFormat::AUTO) {
			format = DetectFormat(path);
		}

		std::ifstream in(path);
		if (!in) {
			throw std::runtime_error("TraceLoader: cannot open " + path);
		}

		std::vector<TraceRequest> reqs;
		std::vector<double> raw_ts;
		std::string line;
		uint64_t line_no = 0;

		while (std::getline(in, line)) {
			++line_no;
			if (line.empty()) continue;
			TraceRequest r;
			double ts = 0.0;
			if (!parseLine(line.c_str(), line.c_str() + line.size(), format, r, ts)) {
				std::ostringstream oss;
				oss << "TraceLoader: " << path << ":" << line_no << " is not a valid record";
				throw std::runtime_error(oss.str());
			}
			//The invariant everything downstream depends on. A mismatch means the
			//configured block size does not match the trace's own granularity, which
			//would silently measure the wrong workload.
			const uint64_t expected =
				((uint64_t)r.input_tokens + block_tokens - 1) / block_tokens;
			if (r.hash_ids.size() != expected) {
				std::ostringstream oss;
				oss << "TraceLoader: " << path << ":" << line_no
					<< " has " << r.hash_ids.size() << " hash_ids but ceil("
					<< r.input_tokens << "/" << block_tokens << ") = " << expected
					<< ". Wrong Block_Tokens for this trace?";
				throw std::runtime_error(oss.str());
			}
			//Prefix-chained identity, built once here so every consumer sees the same
			//keys. Two requests sharing a prefix produce identical entries for the
			//shared part, which is what makes cross-request reuse work; the same block
			//under a different prefix does not collide, which is what LMCache does and
			//what content addressing gets wrong.
			r.chain_ids.resize(r.hash_ids.size());
			block_id_t chain = kChainRoot;
			for (size_t k = 0; k < r.hash_ids.size(); ++k) {
				chain = chainBlock(chain, r.hash_ids[k]);
				r.chain_ids[k] = chain;
			}
			raw_ts.push_back(ts);
			reqs.push_back(std::move(r));
		}

		if (reqs.empty()) {
			throw std::runtime_error("TraceLoader: no records parsed from " + path);
		}

		/* Resolve conversation roots. `parent_chat_id` chains requests into a
		 * conversation; the root's id names it. Path-compressed so deep chains -- up to
		 * 54 turns in the Qwen coder trace -- stay cheap. */
		{
			std::unordered_map<int64_t, int64_t> parent_of;
			parent_of.reserve(reqs.size() * 2);
			for (const TraceRequest& r : reqs) {
				if (r.request_id >= 0) parent_of[r.request_id] = r.parent_id;
			}
			std::unordered_map<int64_t, int64_t> root_of;
			root_of.reserve(reqs.size() * 2);
			for (TraceRequest& r : reqs) {
				if (r.request_id < 0) continue;          //trace has no request ids at all
				int64_t cur = r.request_id;
				std::vector<int64_t> path;
				int guard = 0;
				while (guard++ < 4096) {
					auto memo = root_of.find(cur);
					if (memo != root_of.end()) { cur = memo->second; break; }
					auto pit = parent_of.find(cur);
					if (pit == parent_of.end() || pit->second < 0) break;   //cur is the root
					path.push_back(cur);
					cur = pit->second;
				}
				for (int64_t node : path) root_of[node] = cur;
				root_of[r.request_id] = cur;
				r.session_id = cur;
			}
		}

		Stats st;
		st.requests = reqs.size();

		//Infinite-cache prefix hit ratio: the number the run must reproduce when the
		//device is large enough that nothing is evicted. This is the correctness gate.
		std::unordered_set<int64_t> sessions;
		uint64_t refs = 0;

		/* Run the walk once per identity. Content and prefix-chained agree whenever every
		 * block has a single prefix; where they do not, the gate has to match the run. */
		auto ceiling = [&](bool use_chain, double& with_tail, double& no_tail,
			uint64_t& distinct_all, uint64_t& distinct_stored)
		{
			std::unordered_set<uint64_t> seen, seen_nt;
			uint64_t hits = 0, hits_nt = 0, n_refs = 0;
			for (const TraceRequest& r : reqs) {
				const std::vector<block_id_t>& ids =
					(use_chain && r.chain_ids.size() == r.hash_ids.size())
					? r.chain_ids : r.hash_ids;
				const size_t n = ids.size();
				//Whether this request's last block is a partial tail.
				const bool tail_partial = (r.input_tokens % block_tokens) != 0;

				size_t k = 0;
				while (k < n && seen.count(ids[k])) ++k;
				hits += k;

				size_t k_nt = 0;
				while (k_nt < n && seen_nt.count(ids[k_nt])) ++k_nt;
				hits_nt += k_nt;

				n_refs += n;
				for (size_t i = 0; i < n; ++i) {
					seen.insert(ids[i]);
					//Under the no-tail convention the partial last block is never stored,
					//so it must not become hittable for a later request either.
					const bool is_tail = (i + 1 == n) && tail_partial;
					if (!is_tail) seen_nt.insert(ids[i]);
				}
			}
			with_tail = n_refs ? (double)hits / (double)n_refs : 0.0;
			no_tail = n_refs ? (double)hits_nt / (double)n_refs : 0.0;
			distinct_all = seen.size();
			distinct_stored = seen_nt.size();
			refs = n_refs;
		};
		ceiling(false, st.predicted_hit_ratio, st.predicted_hit_ratio_no_tail,
			st.distinct_blocks, st.distinct_blocks_stored);
		ceiling(true, st.predicted_hit_ratio_chain, st.predicted_hit_ratio_chain_no_tail,
			st.distinct_blocks_chain, st.distinct_blocks_chain_stored);
		for (const TraceRequest& r : reqs) {
			if (r.session_id >= 0) sessions.insert(r.session_id);
		}
		st.block_refs = refs;
		st.sessions = sessions.size();

		applyArrivalModel(reqs, raw_ts, model, seed, time_scale, st);
		st.span_seconds = reqs.empty() ? 0.0
			: (double)(reqs.back().arrival - reqs.front().arrival) / 1e9;

		stats_out = st;
		return reqs;
	}
}
