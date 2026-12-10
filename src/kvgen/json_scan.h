#ifndef KVGEN_JSON_SCAN_H
#define KVGEN_JSON_SCAN_H

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

/* MINIMAL SCANNERS OVER A KNOWN SCHEMA.
 *
 * Hand-rolled rather than pulling in a JSON dependency: the schemas this repo reads are
 * fixed and known, and the trace files reach 132 MB. Moved here verbatim from
 * src/trace_loader.cpp on 2026-09-13 so the MoE routing loader uses the same code rather
 * than a second copy of it; the KV loader's output is asserted byte-identical across that
 * move (the four-trace sha256 regression).
 *
 * Everything below reads a [begin, end) range of one line. Nothing allocates except the
 * array and string scanners, and nothing validates JSON in general -- these find a known
 * key and read the value that must follow it. */
namespace kvgen { namespace json
{
	inline const char* findKey(const char* p, const char* end, const char* key)
	{
		const size_t n = std::strlen(key);
		for (; p + n < end; ++p) {
			if (*p == '"' && std::strncmp(p + 1, key, n) == 0 && p[1 + n] == '"') {
				p += n + 2;
				while (p < end && (*p == ':' || *p == ' ' || *p == '\t')) ++p;
				return p;
			}
		}
		return nullptr;
	}

	inline bool scanDouble(const char* p, const char* end, double& out)
	{
		if (!p || p >= end) return false;
		char* stop = nullptr;
		out = std::strtod(p, &stop);
		return stop != p;
	}

	inline bool scanU64(const char* p, const char* end, uint64_t& out)
	{
		if (!p || p >= end) return false;
		char* stop = nullptr;
		out = std::strtoull(p, &stop, 10);
		return stop != p;
	}

	inline bool scanI64(const char* p, const char* end, int64_t& out)
	{
		if (!p || p >= end) return false;
		char* stop = nullptr;
		out = std::strtoll(p, &stop, 10);
		return stop != p;
	}

	//Reads "[a, b, c]" into `out`.
	inline bool scanU64Array(const char* p, const char* end, std::vector<uint64_t>& out)
	{
		if (!p || p >= end || *p != '[') return false;
		++p;
		out.clear();
		while (p < end && *p != ']') {
			while (p < end && (*p == ' ' || *p == ',' || *p == '\t')) ++p;
			if (p < end && *p == ']') break;
			char* stop = nullptr;
			const uint64_t v = std::strtoull(p, &stop, 10);
			if (stop == p) return false;
			out.push_back(v);
			p = stop;
		}
		return p < end && *p == ']';
	}

	//---- added 2026-09-13 for the MoE routing schema, which nests --------------------

	//Reads "value" (no escape handling: the only strings read here are enum-like tags).
	inline bool scanString(const char* p, const char* end, std::string& out)
	{
		if (!p || p >= end || *p != '"') return false;
		const char* s = ++p;
		while (p < end && *p != '"') ++p;
		if (p >= end) return false;
		out.assign(s, (size_t)(p - s));
		return true;
	}

	/* Splits "[ {...}, {...} ]" into one [begin, end) range per element object, counting
	 * braces so a nested object does not end the element early. Returns false if the
	 * brackets do not balance, which is a malformed line rather than an absent key. */
	inline bool scanObjectArray(const char* p, const char* end,
		std::vector<std::pair<const char*, const char*>>& out)
	{
		if (!p || p >= end || *p != '[') return false;
		++p;
		out.clear();
		while (p < end) {
			while (p < end && (*p == ' ' || *p == ',' || *p == '\t')) ++p;
			if (p < end && *p == ']') return true;
			if (p >= end || *p != '{') return false;
			const char* s = p;
			int depth = 0;
			for (; p < end; ++p) {
				if (*p == '{') ++depth;
				else if (*p == '}' && --depth == 0) { ++p; break; }
			}
			if (depth != 0) return false;
			out.emplace_back(s, p);
		}
		return false;
	}
}}

#endif // !KVGEN_JSON_SCAN_H
