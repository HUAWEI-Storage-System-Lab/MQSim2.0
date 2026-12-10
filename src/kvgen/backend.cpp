#include "kvgen/backend.h"

#include <cinttypes>

namespace kvgen
{
	TraceExportBackend::TraceExportBackend(const std::string& device_path,
		const std::string& sidecar_path, uint16_t device_id, double time_unit_div,
		const char* sidecar_header)
		: sidecar_path_(sidecar_path), device_id_(device_id), unit_div_(time_unit_div)
	{
		dev_ = std::fopen(device_path.c_str(), "w");
		if (!sidecar_path.empty()) {
			side_ = std::fopen(sidecar_path.c_str(), "w");
			if (side_) std::fprintf(side_, "%s", sidecar_header);
		}
	}

	TraceExportBackend::TraceExportBackend(const std::string& device_path,
		const std::string& sidecar_path, uint16_t device_id, double time_unit_div)
		: TraceExportBackend(device_path, sidecar_path, device_id, time_unit_div,
			"io_id,time_ns,op,kind,request_id,session_id,turn,block_id,"
			"block_depth,layer,tokens_in_block,bytes,deadline_ns,lba,sectors,placement_hint\n")
	{
	}

	MoeTraceExportBackend::MoeTraceExportBackend(const std::string& device_path,
		const std::string& sidecar_path, uint16_t device_id, double time_unit_div)
		: TraceExportBackend(device_path, sidecar_path, device_id, time_unit_div,
			"io_id,time_ns,op,kind,step_id,layer,expert,split_index,split_count,"
			"bytes,required_by_ns,lba,sectors,placement_hint\n")
	{
	}

	void MoeTraceExportBackend::writeSidecarRow(const IoOp& o)
	{
		if (!side_) return;
		std::fprintf(side_,
			"%" PRIu64 ",%" PRId64 ",%s,%s,%" PRIu64 ",%u,%u,%u,%u,%" PRIu64
			",%" PRId64 ",%" PRIu64 ",%u,%u\n",
			o.io_id, (int64_t)o.time, ToString(o.type), ToString(o.kind),
			o.step_id, (unsigned)o.layer, (unsigned)UidExpert((expert_uid_t)o.block_id),
			o.split_index, o.split_count,
			(uint64_t)o.sectors * kSectorBytes, (int64_t)o.deadline,
			(uint64_t)o.lba, (unsigned)o.sectors, (unsigned)o.placement_hint);
	}

	TraceExportBackend::~TraceExportBackend()
	{
		if (dev_) std::fclose(dev_);
		if (side_) std::fclose(side_);
	}

	void TraceExportBackend::Submit(const IoOp& op)
	{
		pending_.push(op);
		if (pending_.size() > st_.max_pending) st_.max_pending = pending_.size();
	}

	void TraceExportBackend::Release(time_ns_t more_before)
	{
		//Release everything nothing still to come can precede.
		while (!pending_.empty() && pending_.top().time <= more_before) {
			writeOne(pending_.top());
			pending_.pop();
		}
	}

	void TraceExportBackend::Finish()
	{
		while (!pending_.empty()) { writeOne(pending_.top()); pending_.pop(); }
		if (dev_) std::fflush(dev_);
		if (side_) std::fflush(side_);
	}

	void TraceExportBackend::writeOne(const IoOp& o)
	{
		/* The heap is meant to make this impossible. Count rather than assume: a silently
		 * unsorted trace is replayed as a different workload. */
		if (o.time < last_written_) ++st_.out_of_order;
		last_written_ = o.time;
		if (o.type == OpType::DEALLOCATE) {
			++st_.deallocs_dropped;          //no TRIM code in MQSim's ASCII format
		} else if (dev_) {
			//MQSim ASCII: arrival_time device_id start_lba size_in_sectors type(0=write,1=read)
			std::fprintf(dev_, "%" PRId64 " %u %" PRIu64 " %u %d\n",
				(int64_t)((double)o.time / unit_div_), (unsigned)device_id_,
				(uint64_t)o.lba, (unsigned)o.sectors, o.type == OpType::READ ? 1 : 0);
			st_.size_hist[o.sectors]++;
			++st_.emitted;
		}
		writeSidecarRow(o);
	}

	void TraceExportBackend::writeSidecarRow(const IoOp& o)
	{
		if (!side_) return;
		std::fprintf(side_,
			"%" PRIu64 ",%" PRId64 ",%s,%s,%" PRIu64 ",%" PRId64 ",%u,%" PRIu64
			",%u,%u,%u,%" PRIu64 ",%" PRId64 ",%" PRIu64 ",%u,%u\n",
			o.io_id, (int64_t)o.time, ToString(o.type), ToString(o.kind),
			o.request_id, (int64_t)o.session_id, o.turn, (uint64_t)o.block_id,
			o.block_depth, (unsigned)o.layer, o.tokens_in_block,
			(uint64_t)o.sectors * kSectorBytes, (int64_t)o.deadline,
			(uint64_t)o.lba, (unsigned)o.sectors, (unsigned)o.placement_hint);
	}
}
