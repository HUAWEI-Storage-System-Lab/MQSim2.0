#ifndef KVGEN_MOE_PLACEMENT_H
#define KVGEN_MOE_PLACEMENT_H

#include <string>
#include <unordered_map>
#include <vector>
#include "kvgen/fs_model.h"
#include "kvgen/moe/geometry.h"
#include "kvgen/moe/trace.h"
#include "kvgen/types.h"

namespace kvgen { namespace moe
{
	/* WHERE EACH EXPERT LIVES. A FIXED MAP, built once before the run.
	 *
	 * This is the deepest structural difference from the KV side. A KV chunk is written,
	 * read, evicted and rewritten, so its address is decided by an allocator over an arena
	 * that churns -- free lists, hole reuse, a journal-commit hold, the whole of
	 * kvgen/allocator.h and fs_model.h. Expert weights are IMMUTABLE: the store is written
	 * once at staging time and read for the rest of the deployment's life. So placement is
	 * a map, not an allocator, and eviction from a cache tier does not move anything on the
	 * device.
	 *
	 * That is also what makes placement a DESIGN QUESTION here rather than a thing to
	 * reproduce. Because the map is free, it is the one thing a storage designer actually
	 * controls, and the ladder below is what this generator exists to compare:
	 *
	 *   STORE_ORDER      the reference's own order, replayed from a measurement of it.
	 *                    The only rung that is a claim about a real system.
	 *   LAYER_MAJOR      layer 0's experts, then layer 1's. What an append-only store
	 *                    produces IF it registers tensors in layer order -- which is an
	 *                    assumption about the writer, not a measurement, and is why
	 *                    STORE_ORDER exists beside it.
	 *   EXPERT_MAJOR     expert index outer, layer inner: the transpose, and the control
	 *                    for "does layer-sequential reading matter".
	 *   RANDOM           the null. Any policy that cannot beat this is doing nothing.
	 *   HASH_PARTITION   spread over `regions` independent spans.
	 *   HOT_COLD         the `hot_fraction` most-referenced experts into their own region.
	 *                    Needs the trace, and is refused without it.
	 *
	 * Addresses are LOGICAL throughout. Which erase block or die a read lands on is the
	 * device's decision and an output of the simulation; the host expresses intent only
	 * through `placement_hint`. */
	enum class PlacementPolicy { STORE_ORDER, LAYER_MAJOR, EXPERT_MAJOR, RANDOM, HASH_PARTITION, HOT_COLD };

	const char* ToString(PlacementPolicy p);
	bool ParsePlacementPolicy(const std::string& s, PlacementPolicy& out);

	class ExpertPlacement
	{
	public:
		struct Config
		{
			lba_t arena_start{ 0 };
			lba_t arena_end{ 0 };            //exclusive
			uint64_t expert_bytes{ 0 };
			uint32_t alloc_granularity{ 4096 };
			PlacementPolicy policy{ PlacementPolicy::LAYER_MAJOR };
			uint32_t regions{ 1 };
			double hot_fraction{ 0.1 };
			int seed{ 7 };
			/* PLACE EACH EXPERT AS A FILE THROUGH THE ext4 REPLICA instead of packing them
			 * densely. The policy above then decides the ORDER the files are created in and
			 * the filesystem decides where each one lands -- which is the real division of
			 * labour, and the only way the model can produce a file in more than one extent.
			 *
			 * The rules are the kernel's and carry over from the KV side; the NUMBERS in
			 * Ext4Params were probed on 24 MiB LMCache chunks on a loop image, and an expert
			 * here is 16.50 MiB on a real partition. `goal_group` and `total_blocks` are set
			 * from the volume; the rest are defaults until re-probed. */
			bool ext4{ false };
			Ext4Params ext4_params{};

			/* ---- N DEVICES, and the trick is here rather than in the simulator ----
			 *
			 * `devices` > 1 lays each expert out STRIDED by `devices` stride-units instead of
			 * packing it contiguously. That is not a cosmetic change: MQSim picks a channel
			 * with `ChannelID = lpn % Channel_no` (AddressMappingUnitPageLevel.cpp:1139), so
			 * a contiguous expert is spread over EVERY channel, while one whose pages all
			 * share a residue mod N lands entirely on the channels congruent to that residue.
			 * With the page set to the host's command size, striding therefore CONFINES an
			 * expert to one channel group -- verified, not assumed:
			 *
			 *     contiguous  lpns [0,1,2,3]   -> channels [0,1,2,3]
			 *     strided     lpns [0,8,16,24] -> channels [0,0,0,0]
			 *
			 * So N channel groups stand in for N SSDs behind one host. They share the host
			 * interface, the PCIe link, the FTL and GC -- which is right for that topology and
			 * is NOT N independent controllers. Say so wherever it is used.
			 *
			 * Which group an expert lands on is `index in `order` mod devices`, so the ORDER
			 * policy above chooses the assignment: layer-major gives round-robin by layer,
			 * HOT_COLD gives a hotness-balanced spread, and so on. One mechanism, and the
			 * placement ladder already in this file supplies the policies.
			 *
			 * `stride_sectors` is the unit -- the device's page, which is the host's command
			 * size. It has to come from the caller because placement does not know the device.
			 * Zero with devices > 1 is a refusal, not a default. */
			uint32_t devices{ 1 };
			uint32_t stride_sectors{ 0 };
		};

		struct Stats
		{
			uint64_t experts{ 0 };
			sectors_t sectors_per_expert{ 0 };
			uint64_t bytes_used{ 0 };
			uint64_t arena_bytes{ 0 };
			uint32_t regions_used{ 0 };
			//---- only under --fs-model ext4 ----
			uint64_t extents{ 0 };            //pieces the filesystem handed out in total
			uint64_t multi_extent_experts{ 0 };
		};

		/* `steps` is needed only by policies that rank experts by how the trace uses them;
		 * pass an empty vector for the others. A policy that needs it and is not given it
		 * THROWS -- silently falling back to layer-major would produce a "HOT_COLD" arm
		 * that is not one. `store_order` is likewise required by, and only by,
		 * STORE_ORDER. */
		void Build(const Config& cfg, const MoeModelGeometry& geom,
			const std::vector<RoutingStep>& steps,
			const std::vector<expert_uid_t>& store_order);

		lba_t Lba(expert_uid_t uid) const;
		sectors_t SectorsPerExpert() const { return st_.sectors_per_expert; }
		uint16_t Hint(expert_uid_t uid) const;
		bool Has(expert_uid_t uid) const { return map_.count(uid) != 0; }
		const Stats& GetStats() const { return st_; }

		/* Every extent of one expert, in the order the filesystem handed them out. One entry
		 * under the packed map; more only under --fs-model ext4, which is the whole reason
		 * the placement CDF has a shape to compare. */
		const std::vector<std::pair<lba_t, sectors_t>>* Extents(expert_uid_t uid) const;

		/* Every placed expert, in ADDRESS order. This is what PREFIX.placement.csv records
		 * and what a FIEMAP of the real store is compared against. */
		std::vector<expert_uid_t> InAddressOrder() const;

	private:
		struct Slot { lba_t lba; uint16_t hint; };
		std::unordered_map<expert_uid_t, Slot> map_;
		std::unordered_map<expert_uid_t, std::vector<std::pair<lba_t, sectors_t>>> extents_;
		Stats st_;
	};
}}

#endif // !KVGEN_MOE_PLACEMENT_H
