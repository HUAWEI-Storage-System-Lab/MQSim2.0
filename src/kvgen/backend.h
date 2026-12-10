#ifndef KVGEN_BACKEND_H
#define KVGEN_BACKEND_H

#include <cstdio>
#include <functional>
#include <map>
#include <queue>
#include <string>
#include <vector>
#include "io_op.h"
#include "types.h"

namespace kvgen
{
	/* WHERE THE OPS GO. The engine (KvWorkload) produces IoOps and knows nothing about
	 * what consumes them; a backend is that consumer. Three exist or are intended:
	 *
	 *   TraceExportBackend   writes MQSim's ASCII trace plus the sidecar. What kvgen_emit
	 *                        has always done, now behind this interface so the reorder
	 *                        buffer, the TRIM accounting and the size histogram live in one
	 *                        place instead of in a tool's main().
	 *   a device backend     issues the ops to a real block device with libaio -- that is
	 *                        tools/kvgen_replay.cpp today, still with its own loop; moving
	 *                        it behind this interface is the remaining step (it needs the
	 *                        completion path: a real device answers, so the backend must
	 *                        call back into the engine's CompleteWrite()).
	 *   a simulator backend  an in-process MQSim flow (the closed loop). Not started.
	 *
	 * The contract is deliberately small: Submit() takes ops in the order the engine
	 * produced them, which is NOT time order once stage 6 staggers writes or decode puts
	 * land; a backend that needs a schedule sorts within the lateness bound the engine
	 * states (KvWorkload::MaxLatenessNs). Release(t) says nothing still to come is
	 * stamped before t, so a reordering backend may let everything up to t go -- called
	 * once per engine step, AFTER that step's ops, so ties within a step keep their
	 * (time, priority, io_id) order. Finish() flushes. */
	class IoBackend
	{
	public:
		virtual ~IoBackend() = default;
		virtual const char* Name() const = 0;
		virtual void Submit(const IoOp& op) = 0;
		virtual void Release(time_ns_t more_before) = 0;
		virtual void Finish() = 0;
	};

	/* MQSim ASCII (arrival device lba sectors type) + sidecar CSV, through a bounded
	 * min-heap so the device file is a valid non-decreasing schedule. Deallocates cannot be
	 * expressed in the ASCII format; they are counted and written to the sidecar only. */
	class TraceExportBackend : public IoBackend
	{
	public:
		struct Stats
		{
			uint64_t emitted{ 0 };            //rows in the device trace
			uint64_t deallocs_dropped{ 0 };   //DEALLOCATEs not expressible in MQSim ASCII
			uint64_t out_of_order{ 0 };       //MUST be 0 for a valid schedule
			uint64_t max_pending{ 0 };        //reorder-buffer high-water mark
			std::map<uint32_t, uint64_t> size_hist;   //sectors -> count
		};
		/* time_unit_div: engine ns per output unit (1 for ns, 1e3 for us, 1e-3 for ps). */
		TraceExportBackend(const std::string& device_path, const std::string& sidecar_path,
			uint16_t device_id, double time_unit_div);
	protected:
		/* A second engine writes the same DEVICE line and a different sidecar, so the
		 * reorder heap, the TRIM accounting and the size histogram are shared and only the
		 * semantic row is overridden. The header cannot come from a virtual call in the
		 * constructor, so it is passed in. Added 2026-09-13 for the MoE engine; the KV
		 * output is byte-identical across the change, which is asserted by the four-trace
		 * sha256 regression. */
		TraceExportBackend(const std::string& device_path, const std::string& sidecar_path,
			uint16_t device_id, double time_unit_div, const char* sidecar_header);
	public:
		~TraceExportBackend() override;
		const char* Name() const override { return "trace-export (MQSim ASCII + sidecar)"; }
		bool Ok() const { return dev_ != nullptr && (sidecar_path_.empty() || side_ != nullptr); }
		void Submit(const IoOp& op) override;
		void Release(time_ns_t more_before) override;
		void Finish() override;
		const Stats& GetStats() const { return st_; }
	protected:
		virtual void writeSidecarRow(const IoOp& o);
		FILE* side_{ nullptr };

	private:
		void writeOne(const IoOp& o);
		struct Later
		{
			bool operator()(const IoOp& x, const IoOp& y) const
			{
				if (x.time != y.time) return x.time > y.time;
				if (x.priority != y.priority) return x.priority > y.priority;
				return x.io_id > y.io_id;
			}
		};
		std::priority_queue<IoOp, std::vector<IoOp>, Later> pending_;
		FILE* dev_{ nullptr };
		std::string sidecar_path_;
		uint16_t device_id_{ 0 };
		double unit_div_{ 1.0 };
		time_ns_t last_written_{ INT64_MIN };
		Stats st_;
	};

	/* The same device trace, with the MoE engine's semantic record beside it: which step and
	 * layer asked, which expert the command carries, which piece of that expert it is, and
	 * by when the layer needed it. An expert is far larger than a device command -- 132 of
	 * them for DeepSeek-V2-Lite at a 128 KiB ceiling -- so a consumer that wants per-object
	 * latency cannot get it without the split columns. */
	class MoeTraceExportBackend : public TraceExportBackend
	{
	public:
		MoeTraceExportBackend(const std::string& device_path, const std::string& sidecar_path,
			uint16_t device_id, double time_unit_div);
		const char* Name() const override { return "trace-export MoE (MQSim ASCII + expert sidecar)"; }
	protected:
		void writeSidecarRow(const IoOp& o) override;
	};

	/* Counts only. For tests and for a caller that wants the engine's statistics without
	 * any output. */
	class NullBackend : public IoBackend
	{
	public:
		const char* Name() const override { return "null"; }
		void Submit(const IoOp&) override { ++n_; }
		void Release(time_ns_t) override {}
		void Finish() override {}
		uint64_t Count() const { return n_; }
	private:
		uint64_t n_{ 0 };
	};
}

#endif // !KVGEN_BACKEND_H
