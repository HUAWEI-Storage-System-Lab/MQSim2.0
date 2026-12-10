#ifndef KVGEN_MOE_GEOMETRY_H
#define KVGEN_MOE_GEOMETRY_H

#include <cstddef>
#include <cstdint>
#include <string>
#include "kvgen/types.h"

namespace kvgen { namespace moe
{
	/* EXPERT BYTES FROM THE ARCHITECTURE, not a pre-multiplied number.
	 *
	 * One expert of a gated MoE MLP is three projections -- gate, up, down -- each
	 * d_model x d_ff_expert elements:
	 *
	 *     projections x d_model x (d_ff_expert / tp) x dtype_bytes
	 *
	 * with each projection rounded up to the store's allocation granularity, because the
	 * store writes one tensor at a time and a filesystem allocates whole blocks.
	 *
	 * `d_ff_expert` IS THE EXPERT'S OWN WIDTH -- `moe_intermediate_size` where a config
	 * distinguishes it from the dense `intermediate_size`. Reading the dense width instead
	 * overstates a DeepSeek-V2-Lite expert by 7.8x (10,944 against 1,408), and the error is
	 * invisible in every count-level check because the counts are right and only the sizes
	 * are wrong.
	 *
	 * THE TABLE HOLDS ONLY MODELS WHOSE config.json WAS READ ON THIS MACHINE. That is the
	 * same rule the KV side's model table follows, and it is why there is no Mixtral row
	 * here: the weights are not on this box, so its numbers would be recalled rather than
	 * read. Anything absent from the table is expressed with the geometry flags, which
	 * carry the identical arithmetic.
	 *
	 * Cross-checked against the stores actually on disk (docs/MOE-DESIGN.md §6): the
	 * routed-expert arithmetic plus the non-expert parameters accounts for 29.3 GiB and
	 * 56.9 GiB of /mnt/moearena to within the dense residue. The residue is not a rounding
	 * error -- it is the attention, the shared experts, the embedding and the lm_head, and
	 * it competes for the same GPU and host budgets, so it is carried separately rather
	 * than folded in. */
	struct MoeModelGeometry
	{
		const char* name;
		const char* label;
		uint32_t layers;            //total transformer layers
		/* Leading layers with a DENSE MLP and no router at all: DeepSeek's
		 * `first_k_dense_replace`. A demand naming one of these is a malformed trace, not
		 * a load, and the loader refuses it. */
		uint32_t dense_layers;
		/* `decoder_sparse_step`: 1 when every layer past the dense prefix is MoE. */
		uint32_t moe_layer_step;
		uint32_t experts_per_layer; //E, routed experts only
		/* Always resident, never routed, so they are never a demand -- but they DO occupy
		 * the tiers, which is why they are counted and not dropped. */
		uint32_t shared_experts;
		uint32_t top_k;
		uint32_t d_model;
		uint32_t d_ff_expert;       //moe_intermediate_size
		uint32_t projections;       //3 for a gated MLP (gate, up, down)
		uint32_t dtype_bytes;
		uint32_t tp_degree;
		const char* source;
	};

	inline uint64_t AlignUp(uint64_t v, uint64_t g)
	{
		return g ? ((v + g - 1) / g) * g : v;
	}

	/* Bytes one expert occupies in the store. `granularity` 0 gives the raw tensor bytes;
	 * pass the filesystem's block size for the footprint the device actually sees. */
	inline uint64_t ExpertBytes(const MoeModelGeometry& g, uint32_t granularity = 4096)
	{
		const uint32_t tp = g.tp_degree ? g.tp_degree : 1;
		const uint64_t one = (uint64_t)g.d_model * (g.d_ff_expert / tp) * g.dtype_bytes;
		return (uint64_t)g.projections * AlignUp(one, granularity);
	}

	/* How many of the model's layers carry a router. */
	inline uint32_t MoeLayerCount(const MoeModelGeometry& g)
	{
		if (g.layers <= g.dense_layers) return 0;
		const uint32_t step = g.moe_layer_step ? g.moe_layer_step : 1;
		return (g.layers - g.dense_layers + step - 1) / step;
	}

	inline bool IsMoeLayer(const MoeModelGeometry& g, uint32_t layer)
	{
		if (layer >= g.layers || layer < g.dense_layers) return false;
		const uint32_t step = g.moe_layer_step ? g.moe_layer_step : 1;
		return ((layer - g.dense_layers) % step) == 0;
	}

	/* The whole routed population: what a fully resident cache would have to hold. */
	inline uint64_t ExpertPopulation(const MoeModelGeometry& g)
	{
		return (uint64_t)MoeLayerCount(g) * g.experts_per_layer;
	}

	/* THE WORKING SET OF ONE FORWARD PASS, in experts: every MoE layer needs top_k of them
	 * before it can run, so a cache below this figure is the cyclic worst case and hits
	 * nothing at all. It is the first number to check against a proposed capacity, and it
	 * is a property of the model rather than of any trace. At batch b a layer's unique set
	 * grows toward min(E, top_k x b), so this is the batch-1 floor. */
	inline uint64_t StepWorkingSetExperts(const MoeModelGeometry& g)
	{
		return (uint64_t)MoeLayerCount(g) * g.top_k;
	}

	inline const MoeModelGeometry* MoeModelTable(size_t& n)
	{
		static const MoeModelGeometry table[] = {
			{ "dsv2-lite", "DeepSeek-V2-Lite-Chat", 27, 1, 1, 64, 2, 6, 2048, 1408, 3, 2, 1,
			  "config.json: num_hidden_layers 27, first_k_dense_replace 1, moe_layer_freq 1, "
			  "n_routed_experts 64, n_shared_experts 2, num_experts_per_tok 6, hidden_size 2048, "
			  "moe_intermediate_size 1408, torch_dtype bfloat16 -- read on this box 2026-09-13" },
			{ "qwen3-30b-a3b", "Qwen3-30B-A3B", 48, 0, 1, 128, 0, 8, 2048, 768, 3, 2, 1,
			  "config.json: num_hidden_layers 48, decoder_sparse_step 1, num_experts 128, "
			  "num_experts_per_tok 8, hidden_size 2048, moe_intermediate_size 768, "
			  "torch_dtype bfloat16 -- read on this box 2026-09-13" },
		};
		n = sizeof(table) / sizeof(table[0]);
		return table;
	}

	inline const MoeModelGeometry* FindMoeModel(const std::string& name)
	{
		size_t n = 0;
		const MoeModelGeometry* t = MoeModelTable(n);
		for (size_t i = 0; i < n; ++i) if (name == t[i].name) return &t[i];
		return nullptr;
	}
}}

#endif // !KVGEN_MOE_GEOMETRY_H
