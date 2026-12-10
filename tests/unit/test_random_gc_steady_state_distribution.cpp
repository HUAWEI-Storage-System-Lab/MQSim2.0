// Mathematical contract of the RANDOM/RANDOM+ steady-state block-status PMF.
//
// WHAT BROKE.  The production formula for the
// RANDOM and RANDOM_P (RANDOM+) GC policies' steady-state distribution --
// B. Van Houdt, "A Mean Field Model for a Class of Garbage Collection
// Algorithms in Flash-Based Solid State Drives," SIGMETRICS 2013, Theorem 2
// (Section 6.1), Equation 15 -- contained two independent errors relative to
// the published equation:
//
//   1. The leading term's denominator used exponentiation, std::pow(1-rho, i),
//      where Equation 15 requires multiplication, (1-rho)*i.
//   2. The result was then put through an adjacent-differencing step, as if
//      it were a CDF that needed differentiating into a PMF -- but Equation
//      15's own proof shows mu already sums to 1 directly; no differencing
//      is warranted.
//
// At zero (or near-zero) occupancy this made the computed "distribution"
// collapse to a near-all-zero vector instead of the point mass at 0 the
// model actually predicts, which is what PerformPrecondition's own
// [0.99,1.001] sum check caught -- loudly, in the direct-attached path. The
// DPU/JBOF enclosure path (FTL::buildSteadyStateBlockStatusDistribution) had
// no equivalent check at all and would have silently fed the broken
// distribution to AllocateAddressPreconditioning.
//
// WHAT THIS TEST ASSERTS.  Unlike test_steady_state_solver.cpp (which only
// asserts solution PROPERTIES because the RGA/GREEDY/FIFO steady state has no
// closed form), Equation 15 for RANDOM/RANDOM_P is exact, so this test
// checks the production implementation, Utils::ComputeRandomGcSteadyState-
// Distribution, against an INDEPENDENT reference: a direct (not
// backward-product-optimized), long-double, O(b^2) transcription of Equation
// 15 written fresh for this test, not a copy of the production algorithm
// (which is an O(b) backward product). It also keeps the ORIGINAL, pre-repair
// buggy formula as a named negative control, to demonstrate this suite would
// have caught the defect -- that control is never used as a correctness
// oracle, only as evidence this test discriminates a broken implementation
// from a correct one.
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <vector>

#include "HelperFunctions.h"

static const char* TRIGGER =
	"MQSIM-UNIT-TRIGGER ComputeRandomGcSteadyStateDistribution equation_15_matches_independent_reference";

static int failures = 0;

static void check(bool ok, const std::string& what, const std::string& detail = "")
{
	if (ok) {
		std::cout << "  PASS   " << what << std::endl;
	} else {
		++failures;
		std::cout << "  FAIL   " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "           " << detail << std::endl;
		}
	}
}

/* Independent reference oracle: a direct, O(b^2), long-double transcription
 * of Equation 15 itself -- evaluating the leading term and the full product
 * from scratch for every i, rather than the production's O(b) backward
 * product that carries one running accumulator across i. A different
 * algorithm, a different precision, and written independently from the
 * paper's own statement of the equation, specifically so it cannot share a
 * transcription mistake with the code under test. */
static std::vector<long double> reference_equation_15(unsigned int b, long double rho)
{
	std::vector<long double> mu(size_t(b) + 1, 0.0L);
	if (rho == 0.0L) {
		mu[0] = 1.0L;
		return mu;
	}
	if (rho == 1.0L) {
		mu[b] = 1.0L;
		return mu;
	}
	for (unsigned int i = 0; i <= b; i++) {
		const long double leading = rho / (rho + (1.0L - rho) * (long double)i);
		long double product = 1.0L;
		for (unsigned int j = i + 1; j <= b; j++) {
			product *= ((1.0L - rho) * (long double)j) / (rho + (1.0L - rho) * (long double)j);
		}
		mu[i] = leading * product;
	}
	return mu;
}

/* NEGATIVE CONTROL ONLY -- the exact original, pre-repair production code
 * (exponentiation + adjacent differencing). Never used as a correctness
 * oracle anywhere in this file; used only to show this suite's checks reject
 * it, which is the "would have caught the original defect" requirement. */
static std::vector<double> original_buggy_formula(unsigned int b, double rho)
{
	std::vector<double> out;
	for (unsigned int i = 0; i <= b; i++) {
		out.push_back(rho / (rho + std::pow(1 - rho, i)));
		for (unsigned int j = i + 1; j <= b; j++) {
			out[i] *= ((1 - rho) * j) / (rho + (1 - rho) * j);
		}
	}
	for (int i = (int)b; i > 0; i--) {
		out[i] = out[i] - out[i - 1];
	}
	return out;
}

static void check_against_reference(unsigned int b, double rho, const std::string& tag)
{
	std::vector<double> mu;
	const Utils::RandomGcPmfStatus status = Utils::ComputeRandomGcSteadyStateDistribution(b, rho, mu);
	const bool accepted = (status == Utils::RandomGcPmfStatus::Ok);
	check(accepted, tag + ": computation accepts a valid input");
	if (!accepted) {
		return;
	}

	check(mu.size() == size_t(b) + 1, tag + ": vector length is b+1",
		"size " + std::to_string(mu.size()));

	bool all_finite = true, all_nonnegative = true;
	double sum = 0, mean = 0;
	for (size_t i = 0; i < mu.size(); i++) {
		if (!std::isfinite(mu[i])) all_finite = false;
		if (mu[i] < 0.0) all_nonnegative = false;
		sum += mu[i];
		mean += double(i) * mu[i];
	}
	check(all_finite, tag + ": every entry is finite");
	check(all_nonnegative, tag + ": no negative probability");
	check(std::fabs(sum - 1.0) <= 1e-6, tag + ": sum(mu) == 1", "sum " + std::to_string(sum));
	const double expected_mean = double(b) * rho;
	const double mean_tol = 1e-6 * std::max(1.0, double(b));
	check(std::fabs(mean - expected_mean) <= mean_tol, tag + ": sum(i*mu[i]) == b*rho",
		"mean " + std::to_string(mean) + " expected " + std::to_string(expected_mean));

	const std::vector<long double> reference = reference_equation_15(b, (long double)rho);
	double max_abs_diff = 0;
	for (size_t i = 0; i < mu.size(); i++) {
		const double diff = std::fabs((double)reference[i] - mu[i]);
		if (diff > max_abs_diff) max_abs_diff = diff;
	}
	check(max_abs_diff <= 1e-9, tag + ": every mu[i] agrees with the independent reference",
		"max |diff| " + std::to_string(max_abs_diff));

	// Validator agrees this distribution is valid.
	const Utils::RandomGcPmfValidationReport validation = Utils::ValidateRandomGcSteadyStateDistribution(mu, b, rho);
	check(validation.Status == Utils::RandomGcPmfValidationStatus::Ok,
		tag + ": the shared validator accepts this distribution",
		std::string("status: ") + Utils::ToCString(validation.Status));
}

int main()
{
	std::cout << TRIGGER << std::endl;
	std::cout << std::fixed << std::setprecision(10);

	std::cout << "\n--- mandatory named cases (section 9) ---" << std::endl;

	// b=1, rho=0.5: [0.5, 0.5]
	{
		std::vector<double> mu;
		Utils::ComputeRandomGcSteadyStateDistribution(1, 0.5, mu);
		check(mu.size() == 2 && std::fabs(mu[0] - 0.5) <= 1e-12 && std::fabs(mu[1] - 0.5) <= 1e-12,
			"b=1 rho=0.5: [0.5, 0.5]",
			"got [" + std::to_string(mu[0]) + ", " + std::to_string(mu[1]) + "]");
		check_against_reference(1, 0.5, "b=1 rho=0.5");
	}

	// b=2, rho=0.5: [1/3, 1/3, 1/3]
	{
		std::vector<double> mu;
		Utils::ComputeRandomGcSteadyStateDistribution(2, 0.5, mu);
		const double third = 1.0 / 3.0;
		check(mu.size() == 3 && std::fabs(mu[0] - third) <= 1e-12 && std::fabs(mu[1] - third) <= 1e-12
			&& std::fabs(mu[2] - third) <= 1e-12,
			"b=2 rho=0.5: [1/3, 1/3, 1/3]");
		check_against_reference(2, 0.5, "b=2 rho=0.5");
	}

	// b=4, rho=0.5: uniform, each 0.2
	{
		std::vector<double> mu;
		Utils::ComputeRandomGcSteadyStateDistribution(4, 0.5, mu);
		bool uniform = mu.size() == 5;
		for (size_t i = 0; i < mu.size() && uniform; i++) {
			if (std::fabs(mu[i] - 0.2) > 1e-12) uniform = false;
		}
		check(uniform, "b=4 rho=0.5: uniform, each probability 0.2");
		check_against_reference(4, 0.5, "b=4 rho=0.5");
	}

	check_against_reference(16, 0.86, "b=16 rho=0.86");

	// b=256, rho=0.1: expected mean 25.6
	{
		std::vector<double> mu;
		Utils::ComputeRandomGcSteadyStateDistribution(256, 0.1, mu);
		double mean = 0;
		for (size_t i = 0; i < mu.size(); i++) mean += double(i) * mu[i];
		check(std::fabs(mean - 25.6) <= 1e-6, "b=256 rho=0.1: mean == 25.6", "mean " + std::to_string(mean));
		check_against_reference(256, 0.1, "b=256 rho=0.1");
	}

	// b=2048, rho=0.001: expected mean 2.048
	{
		std::vector<double> mu;
		Utils::ComputeRandomGcSteadyStateDistribution(2048, 0.001, mu);
		double mean = 0;
		for (size_t i = 0; i < mu.size(); i++) mean += double(i) * mu[i];
		check(std::fabs(mean - 2.048) <= 1e-6, "b=2048 rho=0.001: mean == 2.048", "mean " + std::to_string(mean));
		check_against_reference(2048, 0.001, "b=2048 rho=0.001");
	}

	// b=2048, rho=0: probability one at index zero
	{
		std::vector<double> mu;
		Utils::ComputeRandomGcSteadyStateDistribution(2048, 0.0, mu);
		bool point_mass = mu.size() == 2049 && mu[0] == 1.0;
		for (size_t i = 1; i < mu.size() && point_mass; i++) {
			if (mu[i] != 0.0) point_mass = false;
		}
		check(point_mass, "b=2048 rho=0: point mass at index 0 (mu[0] == 1, all others exactly 0)");
		check_against_reference(2048, 0.0, "b=2048 rho=0");
	}

	// rho == 1: mathematical endpoint, point mass at b
	{
		std::vector<double> mu;
		Utils::ComputeRandomGcSteadyStateDistribution(2048, 1.0, mu);
		bool point_mass = mu.size() == 2049 && mu[2048] == 1.0;
		for (size_t i = 0; i < mu.size() - 1 && point_mass; i++) {
			if (mu[i] != 0.0) point_mass = false;
		}
		check(point_mass, "b=2048 rho=1: point mass at index b (mu[b] == 1, all others exactly 0)");
		check_against_reference(2048, 1.0, "b=2048 rho=1");
	}

	// Representative near-zero and near-one values.
	check_against_reference(2048, 1e-6, "b=2048 rho=1e-6 (near-zero)");
	check_against_reference(2048, 1.0 - 1e-6, "b=2048 rho=1-1e-6 (near-one)");
	check_against_reference(512, 1e-9, "b=512 rho=1e-9 (very near-zero)");

	std::cout << "\n--- invalid inputs are rejected, not clamped ---" << std::endl;
	{
		std::vector<double> mu(5, -1.0);
		const Utils::RandomGcPmfStatus s = Utils::ComputeRandomGcSteadyStateDistribution(0, 0.5, mu);
		check(s == Utils::RandomGcPmfStatus::InvalidInput, "b == 0 is rejected as invalid input");
		check(mu.size() == 5 && mu[0] == -1.0, "a rejected call leaves the caller's vector untouched");
	}
	{
		std::vector<double> mu;
		check(Utils::ComputeRandomGcSteadyStateDistribution(64, -0.0001, mu) == Utils::RandomGcPmfStatus::InvalidInput,
			"a negative rho is rejected as invalid input");
	}
	{
		std::vector<double> mu;
		check(Utils::ComputeRandomGcSteadyStateDistribution(64, 1.0001, mu) == Utils::RandomGcPmfStatus::InvalidInput,
			"a rho greater than 1 is rejected as invalid input");
	}
	{
		std::vector<double> mu;
		const double nan_rho = std::numeric_limits<double>::quiet_NaN();
		check(Utils::ComputeRandomGcSteadyStateDistribution(64, nan_rho, mu) == Utils::RandomGcPmfStatus::InvalidInput,
			"a non-finite rho is rejected as invalid input");
	}
	{
		std::vector<double> mu;
		const double inf_rho = std::numeric_limits<double>::infinity();
		check(Utils::ComputeRandomGcSteadyStateDistribution(64, inf_rho, mu) == Utils::RandomGcPmfStatus::InvalidInput,
			"an infinite rho is rejected as invalid input");
	}

	std::cout << "\n--- bounded geometry/utilization sweep ---" << std::endl;
	{
		const unsigned int widths[] = {8, 64, 256, 1024};
		const double loads[] = {0.0, 0.001, 0.01, 0.1, 0.3, 0.5, 0.7, 0.9, 0.99, 1.0};
		int sweep_failures_before = failures;
		for (unsigned int b : widths) {
			for (double rho : loads) {
				std::vector<double> mu;
				const Utils::RandomGcPmfStatus status = Utils::ComputeRandomGcSteadyStateDistribution(b, rho, mu);
				const std::string tag = "sweep b=" + std::to_string(b) + " rho=" + std::to_string(rho);
				if (status != Utils::RandomGcPmfStatus::Ok) {
					check(false, tag + ": accepted as valid");
					continue;
				}
				bool ok = mu.size() == size_t(b) + 1;
				double sum = 0, mean = 0;
				for (size_t i = 0; i < mu.size() && ok; i++) {
					if (!std::isfinite(mu[i]) || mu[i] < 0.0) ok = false;
					sum += mu[i];
					mean += double(i) * mu[i];
				}
				ok = ok && std::fabs(sum - 1.0) <= 1e-6;
				ok = ok && std::fabs(mean - double(b) * rho) <= 1e-6 * std::max(1.0, double(b));
				const std::vector<long double> reference = reference_equation_15(b, (long double)rho);
				double max_diff = 0;
				for (size_t i = 0; i < mu.size(); i++) {
					max_diff = std::max(max_diff, std::fabs((double)reference[i] - mu[i]));
				}
				ok = ok && max_diff <= 1e-9;
				check(ok, tag + ": size/finite/nonneg/mass/mean/reference-agreement all hold");
			}
		}
		check(failures == sweep_failures_before, "the full geometry/utilization sweep has zero failures");
	}

	std::cout << "\n--- determinism ---" << std::endl;
	{
		std::vector<double> a, c;
		Utils::ComputeRandomGcSteadyStateDistribution(512, 0.0100883839, a);
		Utils::ComputeRandomGcSteadyStateDistribution(512, 0.0100883839, c);
		check(a == c, "the same inputs produce a bit-identical distribution");
	}

	std::cout << "\n--- negative control: this suite detects the ORIGINAL defective formula ---" << std::endl;
	{
		// At rho == 0 the original formula's own leading term is 0/(0+1) == 0
		// for every i >= 1 and the differencing step leaves mu[0] == 0 too
		// (pow(1,0) == 1, so out[0] starts at 0/(0+1) == 0 before differencing
		// even touches it) -- the whole vector is 0, not the point mass at 0
		// that Equation 15 (and this suite's independent reference) predicts.
		const unsigned int b = 512;
		const double rho = 0.0;
		const std::vector<double> buggy = original_buggy_formula(b, rho);
		double buggy_sum = 0;
		for (double v : buggy) buggy_sum += v;
		check(std::fabs(buggy_sum - 1.0) > 1e-6,
			"the original buggy formula's own output does NOT sum to 1 at rho=0 (confirms the defect existed)",
			"buggy sum " + std::to_string(buggy_sum));

		const Utils::RandomGcPmfValidationReport validation =
			Utils::ValidateRandomGcSteadyStateDistribution(buggy, b, rho);
		check(validation.Status != Utils::RandomGcPmfValidationStatus::Ok,
			"the shared validator REJECTS the original buggy formula's output",
			std::string("status: ") + Utils::ToCString(validation.Status));

		// Also at a representative nonzero, non-degenerate rho (the measured
		// JBOF exposure case): the buggy formula's exponentiation
		// term diverges from Equation 15 enough that even where its sum
		// happens to look plausible, the per-i values disagree with the
		// independent reference well outside this test's tolerance.
		const double rho2 = 0.0100883839;
		const std::vector<double> buggy2 = original_buggy_formula(b, rho2);
		const std::vector<long double> reference2 = reference_equation_15(b, (long double)rho2);
		double max_diff = 0;
		for (size_t i = 0; i < buggy2.size(); i++) {
			max_diff = std::max(max_diff, std::fabs((double)reference2[i] - buggy2[i]));
		}
		check(max_diff > 1e-6,
			"the original buggy formula disagrees materially with the independent reference at a representative rho",
			"max |diff| " + std::to_string(max_diff));
	}

	// -------------------------------------------------------------------
	// Generic distribution-validation parity.
	//
	// Utils::ValidateBlockStatusDistribution is the common, policy-agnostic
	// enforcement point every preconditioning path's FINAL distribution now
	// passes through (FTL::PerformPrecondition's single post-switch check,
	// and FTL::buildSteadyStateBlockStatusDistribution's own, newly-added
	// final check covering every strategy/policy, including the
	// previously-unvalidated RANDOM_PP branch and the previously
	// early-returning STREAMING branch). It deliberately checks only length/
	// finite/nonnegative/mass -- never the RANDOM-specific first moment,
	// which is not a universal invariant (the hot/cold warp legitimately
	// changes the mean). These cases were first established with a
	// disposable scratch probe; incorporated here as permanent coverage.
	// -------------------------------------------------------------------
	std::cout << "\n--- generic distribution validation ---" << std::endl;
	{
		const unsigned int b = 8;
		const double rho = 0.3;

		// A genuinely correct distribution is accepted.
		{
			std::vector<double> mu;
			Utils::ComputeRandomGcSteadyStateDistribution(b, rho, mu);
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::Ok,
				"generic validator: a correct distribution is accepted",
				std::string("status: ") + Utils::ToCString(r.Status));
		}
		// Incorrect vector length (b entries, not b+1).
		{
			std::vector<double> mu(b, 1.0 / b);
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::WrongLength,
				"generic validator: incorrect vector length is rejected",
				std::string("status: ") + Utils::ToCString(r.Status));
		}
		// Negative probability.
		{
			std::vector<double> mu(b + 1, 0.0);
			double sum_rest = 0;
			for (unsigned int i = 2; i <= b; i++) { mu[i] = 1.0 / b; sum_rest += mu[i]; }
			mu[0] = 1.0 - sum_rest;
			mu[1] = -0.0001;
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::Negative,
				"generic validator: a negative probability is rejected",
				std::string("status: ") + Utils::ToCString(r.Status) + ", offending_index="
					+ std::to_string(r.OffendingIndex));
			check(r.OffendingIndex == 1,
				"generic validator: the offending index is reported correctly");
		}
		// NaN probability.
		{
			std::vector<double> mu(b + 1, 1.0 / (b + 1));
			mu[2] = std::numeric_limits<double>::quiet_NaN();
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::NonFinite,
				"generic validator: a NaN probability is rejected",
				std::string("status: ") + Utils::ToCString(r.Status));
			check(r.OffendingIndex == 2,
				"generic validator: the NaN's offending index is reported correctly");
		}
		// Infinite probability.
		{
			std::vector<double> mu(b + 1, 1.0 / (b + 1));
			mu[3] = std::numeric_limits<double>::infinity();
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::NonFinite,
				"generic validator: an infinite probability is rejected",
				std::string("status: ") + Utils::ToCString(r.Status));
		}
		// Invalid total probability mass (sums to 0.5).
		{
			std::vector<double> mu(b + 1, 0.5 / (b + 1));
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::WrongMass,
				"generic validator: a wrong total mass (0.5) is rejected",
				std::string("status: ") + Utils::ToCString(r.Status));
		}
		// Boundary: just inside the existing [0.99, 1.001] acceptance window.
		{
			std::vector<double> mu(b + 1, 0.0);
			mu[0] = 0.9905; // remaining b entries share the rest
			for (unsigned int i = 1; i <= b; i++) { mu[i] = (1.0 - mu[0]) / b; }
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::Ok,
				"generic validator: sum=0.9905 (just inside the lower bound) is accepted",
				"sum=" + std::to_string(r.Sum));
		}
		{
			std::vector<double> mu(b + 1, 0.0);
			mu[0] = 1.0005;
			for (unsigned int i = 1; i <= b; i++) { mu[i] = 0.0; }
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::Ok,
				"generic validator: sum=1.0005 (just inside the upper bound) is accepted",
				"sum=" + std::to_string(r.Sum));
		}
		// Boundary: just outside the acceptance window, on both sides.
		{
			std::vector<double> mu(b + 1, 0.0);
			mu[0] = 0.989; // sum = 0.989 < 0.99
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::WrongMass,
				"generic validator: sum=0.989 (just below the lower bound) is rejected",
				"sum=" + std::to_string(r.Sum));
		}
		{
			std::vector<double> mu(b + 1, 0.0);
			mu[0] = 1.002; // sum = 1.002 > 1.001
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::WrongMass,
				"generic validator: sum=1.002 (just above the upper bound) is rejected",
				"sum=" + std::to_string(r.Sum));
		}
		// The generic validator does NOT impose the RANDOM-specific first
		// moment: a distribution with sum==1 exactly but a wildly wrong mean
		// (a point mass at the wrong index) is still accepted generically --
		// that invariant belongs only to ValidateRandomGcSteadyStateDistribution,
		// at the point where it is actually guaranteed true.
		{
			std::vector<double> mu(b + 1, 0.0);
			mu[b] = 1.0; // point mass at i=b: sum=1, but mean=b, not b*rho
			auto r = Utils::ValidateBlockStatusDistribution(mu, b);
			check(r.Status == Utils::GenericDistributionValidationStatus::Ok,
				"generic validator: does NOT reject a valid-sum distribution for having the 'wrong' mean "
				"(that check belongs only to the strict RANDOM/RANDOM_P validator)");
			auto strict = Utils::ValidateRandomGcSteadyStateDistribution(mu, b, rho);
			check(strict.Status == Utils::RandomGcPmfValidationStatus::WrongMean,
				"strict validator: the SAME distribution IS rejected by the RANDOM-specific first-moment check",
				std::string("status: ") + Utils::ToCString(strict.Status));
		}
	}

	std::cout << "\nRESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
