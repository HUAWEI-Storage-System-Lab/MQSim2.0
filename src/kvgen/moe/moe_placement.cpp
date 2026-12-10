#include "kvgen/moe/placement.h"

#include <algorithm>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>

namespace kvgen { namespace moe
{
	const char* ToString(PlacementPolicy p)
	{
		switch (p) {
		case PlacementPolicy::STORE_ORDER:    return "STORE_ORDER";
		case PlacementPolicy::LAYER_MAJOR:    return "LAYER_MAJOR";
		case PlacementPolicy::EXPERT_MAJOR:   return "EXPERT_MAJOR";
		case PlacementPolicy::RANDOM:         return "RANDOM";
		case PlacementPolicy::HASH_PARTITION: return "HASH_PARTITION";
		default:                              return "HOT_COLD";
		}
	}

	bool ParsePlacementPolicy(const std::string& s, PlacementPolicy& out)
	{
		if (s == "STORE_ORDER")    { out = PlacementPolicy::STORE_ORDER; return true; }
		if (s == "LAYER_MAJOR")    { out = PlacementPolicy::LAYER_MAJOR; return true; }
		if (s == "EXPERT_MAJOR")   { out = PlacementPolicy::EXPERT_MAJOR; return true; }
		if (s == "RANDOM")         { out = PlacementPolicy::RANDOM; return true; }
		if (s == "HASH_PARTITION") { out = PlacementPolicy::HASH_PARTITION; return true; }
		if (s == "HOT_COLD")       { out = PlacementPolicy::HOT_COLD; return true; }
		return false;
	}

	void ExpertPlacement::Build(const Config& cfg, const MoeModelGeometry& geom,
		const std::vector<RoutingStep>& steps, const std::vector<expert_uid_t>& store_order)
	{
		map_.clear();
		extents_.clear();
		st_ = Stats{};

		if (cfg.expert_bytes == 0) throw std::runtime_error("ExpertPlacement: expert_bytes is 0");
		if (cfg.arena_end <= cfg.arena_start) throw std::runtime_error("ExpertPlacement: empty arena");

		const uint64_t footprint = AlignUp(cfg.expert_bytes, cfg.alloc_granularity);
		if (footprint % kSectorBytes) {
			throw std::runtime_error("ExpertPlacement: the allocation granularity is not a multiple "
				"of the 512 B sector, so an expert has no whole-sector footprint");
		}
		st_.sectors_per_expert = (sectors_t)(footprint / kSectorBytes);

		//---- the population, in the layout order this policy asks for ----
		std::vector<expert_uid_t> order;
		const uint32_t E = geom.experts_per_layer;
		std::vector<layer_id_t> moe_layers;
		for (uint32_t l = 0; l < geom.layers; ++l) if (IsMoeLayer(geom, l)) moe_layers.push_back(l);

		switch (cfg.policy) {
		case PlacementPolicy::STORE_ORDER:
			if (store_order.empty()) {
				throw std::runtime_error("ExpertPlacement: STORE_ORDER needs the store's measured "
					"order and was given none -- falling back to layer-major would make this arm a "
					"claim about the reference that no measurement supports");
			}
			order = store_order;
			break;
		case PlacementPolicy::EXPERT_MAJOR:
			for (uint32_t e = 0; e < E; ++e)
				for (layer_id_t l : moe_layers) order.push_back(MakeExpertUid(l, e));
			break;
		case PlacementPolicy::HOT_COLD: {
			if (steps.empty()) {
				throw std::runtime_error("ExpertPlacement: HOT_COLD ranks experts by how the trace "
					"uses them and was given no trace");
			}
			std::unordered_map<expert_uid_t, uint64_t> pop;
			for (const RoutingStep& s : steps)
				for (const LayerDemand& d : s.layers)
					for (expert_id_t e : d.experts) ++pop[MakeExpertUid(d.layer, e)];
			for (layer_id_t l : moe_layers)
				for (uint32_t e = 0; e < E; ++e) order.push_back(MakeExpertUid(l, e));
			/* Hottest first, ties by uid so the order is reproducible across runs -- an
			 * unstable sort here would move addresses between two runs of the same trace. */
			std::stable_sort(order.begin(), order.end(),
				[&pop](expert_uid_t a, expert_uid_t b) {
					const uint64_t pa = pop.count(a) ? pop.at(a) : 0;
					const uint64_t pb = pop.count(b) ? pop.at(b) : 0;
					if (pa != pb) return pa > pb;
					return a < b;
				});
			break;
		}
		default:   //LAYER_MAJOR, RANDOM and HASH_PARTITION all start from layer-major
			for (layer_id_t l : moe_layers)
				for (uint32_t e = 0; e < E; ++e) order.push_back(MakeExpertUid(l, e));
			break;
		}

		if (cfg.policy == PlacementPolicy::RANDOM) {
			std::mt19937_64 rng((uint64_t)cfg.seed);
			std::shuffle(order.begin(), order.end(), rng);
		}

		st_.experts = order.size();
		st_.bytes_used = order.size() * footprint;
		st_.arena_bytes = (uint64_t)(cfg.arena_end - cfg.arena_start) * kSectorBytes;
		if (st_.bytes_used > st_.arena_bytes) {
			std::ostringstream o;
			o << "ExpertPlacement: the store needs " << st_.bytes_used << " B ("
			  << (double)st_.bytes_used / (1024.0 * 1024 * 1024) << " GiB) and the arena holds "
			  << st_.arena_bytes << " B -- an expert store is staged in full before serving, so "
			     "this is a refusal and not something to wrap around";
			throw std::runtime_error(o.str());
		}

		/* Both of these decide an expert's address, and the ext4 branch below returns before
		 * the strided one is reached -- so the refusal has to be here, above both, or it
		 * cannot fire at all. It could not, until a test with a negative control said so. */
		if (cfg.ext4 && cfg.devices > 1) {
			throw std::runtime_error("ExpertPlacement: --fs-model ext4 and --ssd-count > 1 are "
				"different placements of the same expert and cannot both decide it");
		}

		//---- the filesystem places each expert, if asked ----
		if (cfg.ext4) {
			Ext4Params p = cfg.ext4_params;
			if (p.total_blocks == 0) {
				p.total_blocks = (uint64_t)(cfg.arena_end - cfg.arena_start)
					* kSectorBytes / p.block_bytes;
			}
			Ext4Allocator fs;
			fs.Configure(p);
			const uint32_t blocks = (uint32_t)(footprint / p.block_bytes);
			time_ns_t now = 0;
			for (size_t i = 0; i < order.size(); ++i) {
				/* The store is written once, in `order`. Time advances so the journal's
				 * commit hold behaves as it does on the real filesystem; nothing is freed
				 * here, because expert weights are never rewritten. */
				now += 1'000'000;
				auto pieces = fs.AllocateFile(blocks, now);
				std::vector<std::pair<lba_t, sectors_t>> ex;
				ex.reserve(pieces.size());
				for (const auto& pc : pieces) {
					ex.emplace_back(cfg.arena_start + pc.first * (p.block_bytes / kSectorBytes),
						(sectors_t)(pc.second * (p.block_bytes / kSectorBytes)));
				}
				extents_[order[i]] = ex;
				map_[order[i]] = Slot{ ex.empty() ? cfg.arena_start : ex.front().first, 0 };
				st_.extents += ex.size();
				if (ex.size() > 1) ++st_.multi_extent_experts;
			}
			st_.regions_used = 1;
			return;
		}

		//---- N devices: stride each expert so all of its pages share a channel ----
		if (cfg.devices > 1) {
			if (cfg.stride_sectors == 0) {
				throw std::runtime_error("ExpertPlacement: devices > 1 needs stride_sectors -- "
					"the device's page, which is the host's command size. Striding by the "
					"wrong unit puts an expert's pages on the wrong channels and the whole "
					"axis silently measures nothing");
			}
			const uint64_t stride_bytes = (uint64_t)cfg.stride_sectors * kSectorBytes;
			if (footprint % stride_bytes) {
				throw std::runtime_error("ExpertPlacement: the expert footprint is not a whole "
					"number of stride units, so its last page would straddle two channels");
			}
			const uint64_t U = footprint / stride_bytes;          //stride units per expert
			const uint64_t N = cfg.devices;
			for (size_t i = 0; i < order.size(); ++i) {
				const uint64_t d = (uint64_t)i % N;               //device = index mod N
				const uint64_t m = (uint64_t)i / N;               //rank on that device
				std::vector<std::pair<lba_t, sectors_t>> ex;
				ex.reserve(U);
				for (uint64_t j = 0; j < U; ++j) {
					/* Every unit of this expert has page index congruent to d mod N, so every
					 * one lands on the same channel group. That is the whole mechanism. */
					const uint64_t page = d + (m * U + j) * N;
					const lba_t lba = cfg.arena_start + page * cfg.stride_sectors;
					if (lba + cfg.stride_sectors > cfg.arena_end) {
						throw std::runtime_error("ExpertPlacement: the strided layout overflowed "
							"the arena");
					}
					ex.emplace_back(lba, (sectors_t)cfg.stride_sectors);
				}
				extents_[order[i]] = ex;
				map_[order[i]] = Slot{ ex.front().first, (uint16_t)d };
				st_.extents += ex.size();
				if (ex.size() > 1) ++st_.multi_extent_experts;
			}
			st_.regions_used = (uint32_t)cfg.devices;
			return;
		}

		//---- regions ----
		const uint32_t R = std::max<uint32_t>(1, cfg.regions);
		const uint64_t arena_sectors = (uint64_t)(cfg.arena_end - cfg.arena_start);
		const uint64_t region_sectors = arena_sectors / R;
		std::vector<uint64_t> cursor(R, 0);

		uint32_t hot_regions = 0;
		size_t hot_count = 0;
		if (cfg.policy == PlacementPolicy::HOT_COLD) {
			hot_regions = 1;
			hot_count = (size_t)((double)order.size() * cfg.hot_fraction);
			if (R < 2) throw std::runtime_error("ExpertPlacement: HOT_COLD needs at least 2 regions");
		}

		for (size_t i = 0; i < order.size(); ++i) {
			uint32_t region = 0;
			switch (cfg.policy) {
			case PlacementPolicy::HASH_PARTITION: {
				/* splitmix64 on the uid, so the spread does not follow the layer index --
				 * which a plain modulo would, and that is a different policy wearing this
				 * one's name. */
				uint64_t x = order[i] + 0x9e3779b97f4a7c15ull;
				x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
				x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
				region = (uint32_t)((x ^ (x >> 31)) % R);
				break;
			}
			case PlacementPolicy::HOT_COLD:
				region = (i < hot_count) ? 0 : (1 + (uint32_t)((i - hot_count) % (R - hot_regions)));
				break;
			default:
				region = 0;
				break;
			}

			/* Under a single region the layout is a dense pack in `order`, which is the
			 * point of LAYER_MAJOR / EXPERT_MAJOR / STORE_ORDER: the ORDER is the policy. */
			const uint64_t base = (cfg.policy == PlacementPolicy::HASH_PARTITION
			                       || cfg.policy == PlacementPolicy::HOT_COLD)
				? cfg.arena_start + (uint64_t)region * region_sectors
				: cfg.arena_start;
			const uint64_t off = (cfg.policy == PlacementPolicy::HASH_PARTITION
			                      || cfg.policy == PlacementPolicy::HOT_COLD)
				? cursor[region]++ : i;
			const lba_t lba = base + off * st_.sectors_per_expert;
			if (lba + st_.sectors_per_expert > cfg.arena_end) {
				throw std::runtime_error("ExpertPlacement: a region overflowed the arena -- with "
					"this many regions the store does not fit in the span it was given");
			}
			map_[order[i]] = Slot{ lba, (uint16_t)region };
		}

		for (uint32_t r = 0; r < R; ++r) if (cursor[r] || r == 0) ++st_.regions_used;
		if (cfg.policy != PlacementPolicy::HASH_PARTITION && cfg.policy != PlacementPolicy::HOT_COLD) {
			st_.regions_used = 1;
		}
	}

	const std::vector<std::pair<lba_t, sectors_t>>* ExpertPlacement::Extents(
		expert_uid_t uid) const
	{
		auto it = extents_.find(uid);
		return it == extents_.end() ? nullptr : &it->second;
	}

	lba_t ExpertPlacement::Lba(expert_uid_t uid) const
	{
		auto it = map_.find(uid);
		if (it == map_.end()) {
			throw std::runtime_error("ExpertPlacement: no address for expert uid "
				+ std::to_string(uid) + " -- the store was built for a different geometry");
		}
		return it->second.lba;
	}

	uint16_t ExpertPlacement::Hint(expert_uid_t uid) const
	{
		auto it = map_.find(uid);
		return it == map_.end() ? 0 : it->second.hint;
	}

	std::vector<expert_uid_t> ExpertPlacement::InAddressOrder() const
	{
		std::vector<std::pair<lba_t, expert_uid_t>> v;
		v.reserve(map_.size());
		for (const auto& kv : map_) v.emplace_back(kv.second.lba, kv.first);
		std::sort(v.begin(), v.end());
		std::vector<expert_uid_t> out;
		out.reserve(v.size());
		for (auto& p : v) out.push_back(p.second);
		return out;
	}
}}
