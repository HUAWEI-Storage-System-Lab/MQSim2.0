#include "kvgen/moe/expert_cache.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <stdexcept>

namespace kvgen { namespace moe
{
	const char* ToString(CachePolicy p)
	{
		switch (p) {
		case CachePolicy::LRU:     return "LRU";
		case CachePolicy::FIFO:    return "FIFO";
		case CachePolicy::LFU:     return "LFU";
		default:                   return "OPTIMAL";
		}
	}

	bool ParseCachePolicy(const std::string& s, CachePolicy& out)
	{
		if (s == "LRU") { out = CachePolicy::LRU; return true; }
		if (s == "FIFO") { out = CachePolicy::FIFO; return true; }
		if (s == "LFU") { out = CachePolicy::LFU; return true; }
		if (s == "OPTIMAL") { out = CachePolicy::OPTIMAL; return true; }
		return false;
	}

	void ExpertCache::Configure(uint64_t capacity, CachePolicy policy)
	{
		Clear();
		capacity_ = capacity;
		policy_ = policy;
	}

	void ExpertCache::Clear()
	{
		seq_ = 0;
		ref_index_ = 0;
		order_.clear();
		where_.clear();
		freq_.clear();
		st_ = Stats{};
	}

	void ExpertCache::SetFutureReferences(const std::vector<expert_uid_t>& refs)
	{
		if (policy_ != CachePolicy::OPTIMAL) {
			throw std::runtime_error("ExpertCache: SetFutureReferences on a non-OPTIMAL tier "
				"-- it would be ignored, and an 'OPTIMAL' arm that is really "
				+ std::string(ToString(policy_)) + " is not a ceiling");
		}
		occurrences_.clear();
		future_ = refs;
		for (uint64_t i = 0; i < refs.size(); ++i) occurrences_[refs[i]].push_back(i);
		have_future_ = true;
	}

	uint64_t ExpertCache::nextUseAfter(expert_uid_t uid, uint64_t now) const
	{
		auto it = occurrences_.find(uid);
		if (it == occurrences_.end()) return std::numeric_limits<uint64_t>::max();
		const std::vector<uint64_t>& v = it->second;
		auto p = std::upper_bound(v.begin(), v.end(), now);
		return p == v.end() ? std::numeric_limits<uint64_t>::max() : *p;
	}

	uint64_t ExpertCache::rankOf(expert_uid_t uid, uint64_t freq) const
	{
		switch (policy_) {
		case CachePolicy::LRU:
			return seq_;                       //most recently touched ranks highest
		case CachePolicy::FIFO:
			return where_.count(uid) ? where_.at(uid).primary : seq_;   //never moves
		case CachePolicy::LFU:
			return freq;
		default: {
			/* Belady: evict the resident whose next use is FURTHEST away, and one with no
			 * next use at all before any of them. Ranking ascending, that is
			 * UINT64_MAX - next_use, which sends "never again" to 0. */
			const uint64_t n = nextUseAfter(uid, ref_index_);
			return n == std::numeric_limits<uint64_t>::max()
				? 0 : std::numeric_limits<uint64_t>::max() - n;
		}
		}
	}

	void ExpertCache::reinsert(expert_uid_t uid, uint64_t freq)
	{
		auto it = where_.find(uid);
		if (it == where_.end()) return;
		order_.erase(it->second);
		it->second.primary = rankOf(uid, freq);
		order_.insert(it->second);
	}

	bool ExpertCache::Access(expert_uid_t uid, bool admit, std::vector<expert_uid_t>* evicted)
	{
		if (have_future_) {
			if (ref_index_ >= future_.size() || future_[(size_t)ref_index_] != uid) {
				throw std::runtime_error("ExpertCache: an OPTIMAL tier was given a reference "
					"the future string does not have at this position -- a tier that does not see "
					"every reference cannot compute a Belady ceiling");
			}
		}
		++st_.references;
		++seq_;
		const uint64_t my_index = ref_index_++;
		(void)my_index;

		auto it = where_.find(uid);
		if (it != where_.end()) {
			++st_.hits;
			const uint64_t f = ++freq_[uid];
			/* FIFO ranks by ADMISSION order, so a hit must not move it -- that is exactly
			 * the difference from LRU, and making it a no-op here is what keeps FIFO a
			 * usable control rather than a second LRU. */
			if (policy_ != CachePolicy::FIFO) reinsert(uid, f);
			return true;
		}

		++st_.misses;
		if (admit) Insert(uid, evicted);
		return false;
	}

	void ExpertCache::Insert(expert_uid_t uid, std::vector<expert_uid_t>* evicted)
	{
		if (capacity_ == 0) return;              //the tier is OFF, not a one-slot tier
		if (where_.count(uid)) return;

		while ((uint64_t)where_.size() >= capacity_ && !order_.empty()) {
			const Key victim = *order_.begin();
			order_.erase(order_.begin());
			where_.erase(victim.uid);
			freq_.erase(victim.uid);
			++st_.evictions;
			if (evicted) evicted->push_back(victim.uid);
		}

		++seq_;
		const uint64_t f = ++freq_[uid];
		Key k{ rankOf(uid, f), seq_, uid };
		/* FIFO's rank is its admission seq, and rankOf cannot know that for an object it
		 * has not seen yet -- so it is set here, where the admission happens. */
		if (policy_ == CachePolicy::FIFO) k.primary = seq_;
		where_[uid] = k;
		order_.insert(k);
		++st_.admissions;
	}

	bool ExpertCache::Remove(expert_uid_t uid)
	{
		auto it = where_.find(uid);
		if (it == where_.end()) return false;
		order_.erase(it->second);
		where_.erase(it);
		freq_.erase(uid);
		return true;
	}

	std::vector<expert_uid_t> ExpertCache::ResidentsInEvictionOrder() const
	{
		std::vector<expert_uid_t> out;
		out.reserve(order_.size());
		for (const Key& k : order_) out.push_back(k.uid);
		return out;
	}
}}
