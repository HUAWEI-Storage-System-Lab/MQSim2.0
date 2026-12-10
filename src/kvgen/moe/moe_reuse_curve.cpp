#include "kvgen/moe/reuse_curve.h"

#include <algorithm>
#include <cstddef>
#include <unordered_map>

namespace kvgen { namespace moe
{
	namespace
	{
		/* Fenwick tree over TIME. Each object carries a single mark, at the position of
		 * its most recent reference, so the number of distinct objects referenced in
		 * (last, now) is exactly the number of marks in that window -- which is the stack
		 * distance. Marks move rather than accumulate, so the tree holds at most one per
		 * distinct object however long the trace is. */
		class Fenwick
		{
		public:
			explicit Fenwick(size_t n) : t_(n + 1, 0) {}
			void add(size_t i, int32_t v)
			{
				for (++i; i < t_.size(); i += i & (~i + 1)) t_[i] += v;
			}
			//sum of [0, i]
			uint64_t sum(size_t i) const
			{
				int64_t s = 0;
				for (++i; i > 0; i -= i & (~i + 1)) s += t_[i];
				return (uint64_t)s;
			}
		private:
			std::vector<int32_t> t_;
		};
	}

	std::vector<expert_uid_t> ReuseCurve::ReferenceString(const std::vector<RoutingStep>& steps)
	{
		std::vector<expert_uid_t> refs;
		size_t n = 0;
		for (const RoutingStep& s : steps) for (const LayerDemand& d : s.layers) n += d.experts.size();
		refs.reserve(n);
		for (const RoutingStep& s : steps) {
			for (const LayerDemand& d : s.layers) {
				for (expert_id_t e : d.experts) refs.push_back(MakeExpertUid(d.layer, e));
			}
		}
		return refs;
	}

	std::vector<expert_uid_t> ReuseCurve::ReferenceStringForLayer(
		const std::vector<RoutingStep>& steps, layer_id_t layer)
	{
		std::vector<expert_uid_t> refs;
		for (const RoutingStep& s : steps) {
			for (const LayerDemand& d : s.layers) {
				if (d.layer != layer) continue;
				for (expert_id_t e : d.experts) refs.push_back(MakeExpertUid(d.layer, e));
			}
		}
		return refs;
	}

	std::map<layer_id_t, ReuseCurve> ReuseCurve::PerLayer(const std::vector<RoutingStep>& steps)
	{
		std::map<layer_id_t, std::vector<expert_uid_t>> by_layer;
		for (const RoutingStep& s : steps) {
			for (const LayerDemand& d : s.layers) {
				std::vector<expert_uid_t>& v = by_layer[d.layer];
				for (expert_id_t e : d.experts) v.push_back(MakeExpertUid(d.layer, e));
			}
		}
		std::map<layer_id_t, ReuseCurve> out;
		for (auto& kv : by_layer) out[kv.first].Build(kv.second);
		return out;
	}

	uint64_t ReuseCurve::SumMissesAt(const std::map<layer_id_t, ReuseCurve>& per_layer,
		uint64_t capacity_per_layer)
	{
		uint64_t n = 0;
		for (const auto& kv : per_layer) n += kv.second.MissesAt(capacity_per_layer);
		return n;
	}

	void ReuseCurve::Build(const std::vector<expert_uid_t>& refs)
	{
		hist_.clear();
		st_ = Stats{};
		st_.references = refs.size();
		if (refs.empty()) return;

		Fenwick bit(refs.size());
		std::unordered_map<expert_uid_t, size_t> last;
		last.reserve(refs.size() / 4 + 16);

		for (size_t i = 0; i < refs.size(); ++i) {
			auto it = last.find(refs[i]);
			if (it == last.end()) {
				++st_.compulsory;          //cold: no finite stack distance
			} else {
				/* Marks strictly after the previous reference and before this one. Each
				 * is one distinct object touched in between, so the count IS the object's
				 * position in the LRU stack, 0-based. */
				const size_t prev = it->second;
				const uint64_t d = bit.sum(i - 1) - bit.sum(prev);
				if (d + 1 > hist_.size()) hist_.resize(d + 1, 0);
				++hist_[d];
				st_.max_stack_distance = std::max(st_.max_stack_distance, d);
				bit.add(prev, -1);
			}
			bit.add(i, +1);
			last[refs[i]] = i;
		}
	}

	uint64_t ReuseCurve::HitsAt(uint64_t capacity) const
	{
		/* Stack distance d means d distinct objects are more recently used, so the object
		 * sits at LRU position d and survives a cache of capacity C exactly when d < C. */
		const uint64_t n = std::min<uint64_t>(capacity, (uint64_t)hist_.size());
		uint64_t h = 0;
		for (uint64_t d = 0; d < n; ++d) h += hist_[(size_t)d];
		return h;
	}

	uint64_t ReuseCurve::MissesAt(uint64_t capacity) const
	{
		return st_.references - HitsAt(capacity);
	}

	double ReuseCurve::HitRatioAt(uint64_t capacity) const
	{
		return st_.references ? (double)HitsAt(capacity) / (double)st_.references : 0.0;
	}
}}
