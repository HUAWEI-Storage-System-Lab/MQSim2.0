/* A5.3 KVGEN-01 / KVGEN-11: the completion contracts, at the engine boundary.
 *
 * These are the cases the simulator cannot produce.  MQSim submits each host write once
 * and its device reports no failures, so duplicate, stale and failed completions have no
 * in-simulator path -- but the engine must still answer for them, because a transport that
 * can produce them must not be silently treated as one that cannot.  Written as a new
 * suite rather than inside test_workload.cpp, which is an imported upstream file.
 *
 * Convention matches the other suites here: a local check() and a trailing
 * "ALL PASS (0 failures)" / "FAILURES (n failures)" line.
 */
#include <cstdio>
#include <string>
#include <vector>
#include "kvgen/workload.h"

using namespace kvgen;

static int failures = 0;
static void check(bool ok, const std::string& what)
{
	std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
	if (!ok) failures++;
}

/* One request, one block, forced into several host writes by a small per-command
 * ceiling: block_tokens * bytes_per_token / (max_sectors_per_io * 512) pieces. */
static KvWorkload::Config cfgMultiWrite()
{
	KvWorkload::Config c;
	c.block_tokens = 8;
	c.kv_bytes_per_token = 512;          // 4096 B per block
	c.max_sectors_per_io = 2;            // 1024 B per command -> 4 writes per block
	c.alloc_granularity = 512;
	c.write_visibility = WriteVisibility::ON_COMPLETION;
	c.write_latency = 0;
	c.svc_bandwidth_mbps = 0.0;
	c.fs_model = FsModel::NONE;
	c.save_unfull_chunk = true;
	return c;
}

static std::vector<IoOp> writeOnce(KvWorkload& w, block_id_t& id_out)
{
	std::vector<IoOp> ops;
	w.NextRequest(0, ops);
	std::vector<IoOp> writes;
	for (const IoOp& o : ops) if (o.type == OpType::WRITE) writes.push_back(o);
	id_out = writes.empty() ? 0 : writes.front().block_id;
	return writes;
}

static void loadOneBlockTrace(KvWorkload& w, const std::string& path)
{
	w.LoadTrace(path, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 1, 1.0);
}

int main(int argc, char** argv)
{
	/* Written into build/, not into the committed traces/ directory: this fixture is
	 * generated per run and must not appear as repository content. */
	(void)argc; (void)argv;
	const std::string trace = "build/a5_one_block.jsonl";
	{
		std::FILE* f = std::fopen(trace.c_str(), "w");
		if (!f) { std::printf("cannot write %s\n", trace.c_str()); return 2; }
		// one request, 8 tokens -> exactly one block
		std::fprintf(f, "{\"timestamp\": 0, \"input_length\": 8, \"output_length\": 0, \"hash_ids\": [1]}\n");
		std::fclose(f);
	}


	// ---- a block spanning several writes is not readable until the LAST one lands ----
	{
		KvWorkload w; w.Configure(cfgMultiWrite(), 0, 1ull << 20);
		loadOneBlockTrace(w, trace);
		block_id_t id = 0;
		std::vector<IoOp> writes = writeOnce(w, id);
		check(writes.size() >= 2, "the fixture really does split one block into several writes ("
			+ std::to_string(writes.size()) + ")");
		for (size_t i = 0; i + 1 < writes.size(); ++i) {
			w.CompleteHostWrite(writes[i].io_id, 1000 + (time_ns_t)i);
		}
		check(w.CompleteWriteFirst() == 0,
			"after every write but the last, the block is still not readable");
		w.CompleteHostWrite(writes.back().io_id, 9000);
		check(w.CompleteWriteFirst() == 1, "the last write makes it readable");
		check(w.CompleteWriteApplied() == writes.size(), "every write was applied exactly once");
	}

	// ---- out of order: readable at the LATEST completion, not the first ----
	{
		KvWorkload w; w.Configure(cfgMultiWrite(), 0, 1ull << 20);
		loadOneBlockTrace(w, trace);
		block_id_t id = 0;
		std::vector<IoOp> writes = writeOnce(w, id);
		// complete back-to-front, with the LARGEST time reported first
		for (size_t i = writes.size(); i-- > 0; ) {
			w.CompleteHostWrite(writes[i].io_id, 1000 + (time_ns_t)i * 10);
		}
		check(w.CompleteWriteFirst() == 1, "out-of-order completions still make it readable once");
		check(w.CompleteWriteApplied() == writes.size(), "and each is applied exactly once");
	}

	// ---- duplicate completions are counted, never applied twice ----
	{
		KvWorkload w; w.Configure(cfgMultiWrite(), 0, 1ull << 20);
		loadOneBlockTrace(w, trace);
		block_id_t id = 0;
		std::vector<IoOp> writes = writeOnce(w, id);
		for (const IoOp& o : writes) w.CompleteHostWrite(o.io_id, 1000);
		const uint64_t applied = w.CompleteWriteApplied();
		for (const IoOp& o : writes) w.CompleteHostWrite(o.io_id, 2000);   // again
		check(w.CompleteWriteApplied() == applied, "a duplicate completion is not applied");
		check(w.CompleteWriteMissed() == writes.size(), "and is counted as missed");
	}

	// ---- a failed write leaves the block unreadable ----
	{
		KvWorkload w; w.Configure(cfgMultiWrite(), 0, 1ull << 20);
		loadOneBlockTrace(w, trace);
		block_id_t id = 0;
		std::vector<IoOp> writes = writeOnce(w, id);
		for (size_t i = 0; i < writes.size(); ++i) {
			w.CompleteHostWrite(writes[i].io_id, 1000, /*success*/ i != 0);
		}
		check(w.CompleteWriteFailed() == 1, "the failure is counted");
		check(w.CompleteWriteFirst() == 0,
			"a block with a failed write never becomes readable, even though the rest landed");
	}

	// ---- a completion naming an unknown write is counted, not absorbed ----
	{
		KvWorkload w; w.Configure(cfgMultiWrite(), 0, 1ull << 20);
		loadOneBlockTrace(w, trace);
		block_id_t id = 0;
		writeOnce(w, id);
		w.CompleteHostWrite(999999999ull, 1000);
		check(w.CompleteWriteMissed() == 1, "a completion for a write never issued is counted");
	}

	/* ---- a superseded write set must not satisfy the one that replaced it ----
	 *
	 * A block re-put after eviction starts a NEW generation while the writes of the old
	 * one are still in flight.  blocks_[key] = b assigns a fresh Block, so the generation
	 * has to be carried forward explicitly or the new set inherits the old set's number
	 * and the abandoned completions satisfy it.  Measured on the frozen kvgen fixture
	 * before the carry-forward existed: one key put four times took 431 "last write"
	 * events for 144 registered writes, and the stale counter stayed at zero. */
	{
		const std::string tr3 = "build/a5_reput.jsonl";
		std::FILE* f = std::fopen(tr3.c_str(), "w");
		if (!f) { std::printf("cannot write %s\n", tr3.c_str()); return 2; }
		// block 1, then others that push it out of the arena, then block 1 again
		for (int i = 0; i < 5; ++i) {
			const int id = (i == 4) ? 1 : (i + 1);
			std::fprintf(f, "{\"timestamp\": %d, \"input_length\": 8, \"output_length\": 0, "
				"\"hash_ids\": [%d]}\n", i, id);
		}
		std::fclose(f);

		KvWorkload::Config c = cfgMultiWrite();
		/* An arena of two blocks: the later writes wrap over the first, so when it is
		 * referenced again it is no longer resident and is genuinely re-put. */
		KvWorkload w; w.Configure(c, 0, 16);
		w.LoadTrace(tr3, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 1, 1.0);

		std::vector<IoOp> gen1, gen2;
		block_id_t first_key = 0;
		for (int pass = 0; pass < 5; ++pass) {
			std::vector<IoOp> ops;
			w.NextRequest((time_ns_t)pass, ops);
			for (const IoOp& o : ops) {
				if (o.type != OpType::WRITE) continue;
				if (pass == 0) { first_key = o.block_id; gen1.push_back(o); }
				else if (pass == 4 && o.block_id == first_key) gen2.push_back(o);
			}
		}
		check(!gen1.empty() && !gen2.empty(),
			"the fixture really does re-put the same block after eviction ("
			+ std::to_string(gen1.size()) + " then " + std::to_string(gen2.size()) + " writes)");

		//The ABANDONED set completes first: it must be recognised as superseded.
		for (const IoOp& o : gen1) w.CompleteHostWrite(o.io_id, 10'000);
		check(w.CompleteWriteStale() == gen1.size(),
			"every write of the superseded generation is counted stale");
		check(w.CompleteWriteFirst() == 0,
			"and a superseded write set does NOT make the re-put block readable");

		//The live set completes: now, and only now, the block is readable.
		for (const IoOp& o : gen2) w.CompleteHostWrite(o.io_id, 20'000);
		check(w.CompleteWriteFirst() == 1,
			"the surviving generation makes it readable, exactly once");
	}

	std::printf("%s (%d failures)\n", failures ? "FAILURES" : "ALL PASS", failures);
	return failures ? 1 : 0;
}
