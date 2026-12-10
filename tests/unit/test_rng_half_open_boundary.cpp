// Focused linked test: Utils::ClampToHalfOpenUnitInterval and its use in
// CMRRandomGenerator::NextDouble.
//
// Background: libc++'s std::uniform_real_distribution<double> over
// std::mt19937_64 has no guard against the raw 64-bit engine draws that
// round up to exactly 2^64 when converted to double. Under
// round-to-nearest-even this is not only UINT64_MAX: every raw draw in
// [2^64-1024, 2^64-1] (the top 1024 of 2^64 possible values, confirmed
// by direct computation) rounds to 2^64, producing a return value of
// exactly 1.0 -- outside the distribution's own documented [0, 1)
// contract. libstdc++ was reported to clamp this same class of input via
// nextafter.
//
// This is a 1024-in-2^64 input (probability 2^-54 per draw): reaching it
// through CMRRandomGenerator's own seeded sequence is not something any
// realistic test (or any realistic simulation run) will ever do. So this
// test pins the extracted clamp function directly, against synthetic
// boundary inputs, rather than searching for a natural trigger -- that
// is the only way to actually exercise this corner deterministically.
// The clamp operates on the resulting double (ClampToHalfOpenUnitInterval
// checks `value < 1.0`), not on the raw engine draw, so it corrects every
// one of those 1024 raw inputs identically without needing to enumerate
// them -- this test's case A below pins that via the floating-point
// value 1.0 itself, which is what all 1024 raw inputs collapse to.

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "CMRRandomGenerator.h"

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER ClampToHalfOpenUnitInterval clamps_only_the_invalid_endpoint";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// --- A. the invalid endpoint is clamped, exactly, to the value libstdc++
//        was reported to already produce for this same input -----------
void caseExactlyOneIsClamped()
{
	double clamped = Utils::ClampToHalfOpenUnitInterval(1.0);
	check(clamped < 1.0, "ClampToHalfOpenUnitInterval(1.0) is strictly less than 1.0");
	check(clamped == std::nextafter(1.0, 0.0),
	      "ClampToHalfOpenUnitInterval(1.0) is exactly the largest double below 1.0 "
	      "(matching libstdc++'s own reported behavior for this same input)");
}

// --- B. every value already in [0, 1) passes through completely
//        unchanged -- the clamp must not alter the sequence otherwise ---
void caseValuesBelowOneAreUnchanged()
{
	const std::vector<double> representative = {
		0.0, 1e-300, 0.1, 0.5, 0.999, 0.9999999999,
		std::nextafter(1.0, 0.0),  // the largest double strictly below 1.0
	};
	for (double v : representative) {
		double out = Utils::ClampToHalfOpenUnitInterval(v);
		check(out == v, "ClampToHalfOpenUnitInterval(" + std::to_string(v) +
		      ") returns the identical value, bit-for-bit, when it is already < 1.0");
	}
}

// --- C. a value above 1.0, were one ever produced, is clamped the same
//        way as exactly 1.0 -- not merely checked with == 1.0 -----------
void caseAboveOneIsAlsoClamped()
{
	double clamped = Utils::ClampToHalfOpenUnitInterval(std::nextafter(1.0, 2.0));
	check(clamped == std::nextafter(1.0, 0.0),
	      "a value above 1.0 is clamped identically to exactly 1.0, not left untouched");
}

// --- D. CMRRandomGenerator::NextDouble's own postcondition, over many
//        ordinary draws across several seeds -- every draw is strictly
//        less than 1.0, and (for seeds/draw-counts this small, nowhere
//        near the one-in-2^64 input) numerically identical to what an
//        unclamped dist(engine) would have produced, confirming the
//        clamp changes nothing for ordinary draws -----------------------
void caseOrdinaryDrawsAreUnaffected()
{
	const std::vector<uint64_t> seeds = { 1, 2, 3, 5, 7, 99, 321, 6533, 9001 };
	for (uint64_t seed : seeds) {
		Utils::CMRRandomGenerator clamped(seed);
		std::mt19937_64 rawEngine(seed);
		std::uniform_real_distribution<double> rawDist(0.0, 1.0);
		for (int i = 0; i < 256; i++) {
			double viaClampedApi = clamped.NextDouble();
			double viaRawDist = rawDist(rawEngine);
			check(viaClampedApi < 1.0,
			      "NextDouble() is strictly less than 1.0 for seed " + std::to_string(seed));
			check(viaClampedApi == viaRawDist,
			      "NextDouble() is bit-identical to the unclamped dist(engine) draw "
			      "for seed " + std::to_string(seed) + " draw " + std::to_string(i) +
			      " -- the clamp changes nothing for ordinary draws");
		}
	}
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	caseExactlyOneIsClamped();
	caseValuesBelowOneAreUnchanged();
	caseAboveOneIsAlsoClamped();
	caseOrdinaryDrawsAreUnaffected();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
