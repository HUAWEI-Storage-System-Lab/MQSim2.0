#ifndef KVGEN_MODEL_GEOMETRY_H
#define KVGEN_MODEL_GEOMETRY_H

#include <cstdint>
#include <cstring>
#include <string>

namespace kvgen
{
	/* KV BYTES PER TOKEN FROM THE ARCHITECTURE, not a pre-multiplied number.
	 *
	 * Two shapes exist:
	 *   GQA / MHA   2 (K and V) x layers x kv_heads x head_dim x dtype_bytes
	 *   MLA         layers x (kv_lora_rank + qk_rope_head_dim) x dtype_bytes
	 *               -- one compressed latent per token per layer, no separate K and V.
	 *
	 * The table holds PUBLISHED architectures, each value read off the model's own
	 * config.json (num_hidden_layers, num_key_value_heads, head_dim or hidden/heads,
	 * kv_lora_rank, qk_rope_head_dim). ServeGen carries no model geometry (checked: its
	 * data are lengths, rates and arrival shapes), so nothing here can come from it.
	 * dtype is what the serving stack stores the cache in, bf16/fp16 unless FP8 KV is on.
	 *
	 * The generator's default has always been DeepSeek-V4 at 49,536 B/token; that row is
	 * unchanged and every validated figure was taken with it. */
	struct ModelGeometry
	{
		const char* name;
		const char* label;
		uint32_t layers;
		uint32_t kv_heads;      //0 for MLA
		uint32_t head_dim;      //0 for MLA
		uint32_t mla_latent;    //kv_lora_rank + qk_rope_head_dim; 0 for GQA/MHA
		uint32_t dtype_bytes;
		const char* source;
	};

	inline uint64_t KvBytesPerToken(const ModelGeometry& g)
	{
		if (g.mla_latent) return (uint64_t)g.layers * g.mla_latent * g.dtype_bytes;
		return 2ull * g.layers * g.kv_heads * g.head_dim * g.dtype_bytes;
	}

	inline const ModelGeometry* ModelTable(size_t& n)
	{
		static const ModelGeometry table[] = {
			//name           label                          L    kvh  hd   latent  dt  source
			{ "dsv4",        "DeepSeek-V4 (Flash) MLA",      43,  0,   0,   512+64, 2, "config.json: num_hidden_layers 43, kv_lora_rank 512, qk_rope_head_dim 64" },
			{ "dsv3",        "DeepSeek-V3 / R1 MLA",         61,  0,   0,   512+64, 2, "config.json: 61 layers, kv_lora_rank 512, qk_rope_head_dim 64" },
			{ "dsv2-lite",   "DeepSeek-V2-Lite MLA",         27,  0,   0,   512+64, 2, "config.json: 27 layers, kv_lora_rank 512, qk_rope_head_dim 64" },
			{ "qwen3-8b",    "Qwen3-8B GQA",                 36,  8,   128, 0,      2, "config.json: 36 layers, 8 kv heads, head_dim 128" },
			{ "qwen3-32b",   "Qwen3-32B GQA",                64,  8,   128, 0,      2, "config.json: 64 layers, 8 kv heads, head_dim 128" },
			{ "llama3-8b",   "Llama-3.1-8B GQA",             32,  8,   128, 0,      2, "config.json: 32 layers, 8 kv heads, 4096/32 = 128" },
			{ "llama3-70b",  "Llama-3.1-70B GQA",            80,  8,   128, 0,      2, "config.json: 80 layers, 8 kv heads, 8192/64 = 128" },
		};
		n = sizeof(table) / sizeof(table[0]);
		return table;
	}

	inline const ModelGeometry* FindModel(const std::string& name)
	{
		size_t n = 0;
		const ModelGeometry* t = ModelTable(n);
		for (size_t i = 0; i < n; ++i) if (name == t[i].name) return &t[i];
		return nullptr;
	}
}

#endif // !KVGEN_MODEL_GEOMETRY_H
