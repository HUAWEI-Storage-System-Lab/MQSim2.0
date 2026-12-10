#include "kvgen/trace.h"

#include <algorithm>

namespace kvgen
{
	const char* ToString(TraceFormat f)
	{
		switch (f) {
		case TraceFormat::MOONCAKE: return "MOONCAKE";
		case TraceFormat::QWEN_BAILIAN: return "QWEN_BAILIAN";
		default: return "AUTO";
		}
	}

	const char* ToString(ArrivalModel m)
	{
		switch (m) {
		case ArrivalModel::AS_RECORDED: return "AS_RECORDED";
		case ArrivalModel::BIN_BURST: return "BIN_BURST";
		case ArrivalModel::BIN_UNIFORM: return "BIN_UNIFORM";
		default: return "BIN_POISSON";
		}
	}

	namespace
	{
		std::string upper(const std::string& s)
		{
			std::string v = s;
			std::transform(v.begin(), v.end(), v.begin(), ::toupper);
			return v;
		}
	}

	bool ParseTraceFormat(const std::string& s, TraceFormat& out)
	{
		const std::string v = upper(s);
		if (v == "AUTO") { out = TraceFormat::AUTO; return true; }
		if (v == "MOONCAKE") { out = TraceFormat::MOONCAKE; return true; }
		if (v == "QWEN_BAILIAN" || v == "QWEN") { out = TraceFormat::QWEN_BAILIAN; return true; }
		return false;
	}

	bool ParseArrivalModel(const std::string& s, ArrivalModel& out)
	{
		const std::string v = upper(s);
		if (v == "AS_RECORDED") { out = ArrivalModel::AS_RECORDED; return true; }
		if (v == "BIN_BURST") { out = ArrivalModel::BIN_BURST; return true; }
		if (v == "BIN_UNIFORM") { out = ArrivalModel::BIN_UNIFORM; return true; }
		if (v == "BIN_POISSON") { out = ArrivalModel::BIN_POISSON; return true; }
		return false;
	}
}
