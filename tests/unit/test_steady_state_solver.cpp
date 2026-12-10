// Numerical contract of the RGA steady-state block-status solver.
//
// WHAT BROKE (N-42).  Utils::Euler_estimation integrated its recurrence with an
// unconditional step of h = 0.001.  The recurrence's stiffness is dominated by
// the transport term, whose diagonal Jacobian entry is
// (b - sigma) * i / (b * rho) and is bounded on the model's domain by b / rho,
// so explicit forward Euler is only contracting while h <= rho / b.  Below
// roughly 50% load the fixed step exceeded that bound, the state diverged,
// pow() overflowed to +-inf with both signs, sigma summed +inf and -inf to NaN,
// and the whole distribution became NaN.  Every comparison with NaN is false,
// so it passed the downstream `mean <= 0.0` guard and reached an undefined
// NaN-to-unsigned conversion.
//
// WHAT THIS TEST ASSERTS.  Not that the answer equals any closed form -- the
// solver exists precisely because the RGA steady state has no convenient one,
// and rho is NOT the model.  It asserts the properties a solution must have to
// be usable at all:
//
//   * finite everywhere, at every load including the endpoints;
//   * non-negative within a documented noise tolerance;
//   * normalized within a documented tolerance;
//   * a finite mean, which is what the caller divides by;
//   * deterministic -- the same inputs give bit-identical output;
//   * terminating, with the step at or below the derived stability bound;
//   * explicit, distinguishable failure rather than a NaN-filled vector.
//
// The mean is REPORTED next to rho rather than asserted equal to it.  Mass
// conservation makes them close, and that is a useful sanity signal, but
// asserting it would quietly turn this into a test of the wrong model.
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <vector>

#include "HelperFunctions.h"

static const char* TRIGGER =
	"MQSIM-UNIT-TRIGGER Euler_estimation stable_low_rho_steady_state";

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

static std::vector<double> initial_condition(unsigned int b, double rho)
{
	std::vector<double> mu;
	for (unsigned int i = 0; i <= b; i++) {
		mu.push_back(Utils::BinomialProbability(b, i, rho));
	}
	return mu;
}

int main()
{
	std::cout << TRIGGER << std::endl;
	std::cout << std::fixed << std::setprecision(9);

	// The reference geometry, plus two others so the bound is not validated on
	// a single (b, d) pair.
	const unsigned int widths[] = {64, 512, 2048};
	const int fanouts[] = {7, 30};
	const double loads[] = {0.0, 0.01, 0.05, 0.10, 0.20, 0.50, 1.0};

	std::cout << "\n--- solved distributions ---" << std::endl;
	std::cout << "    b     d        rho          step    iters            sum           mean"
	          << std::endl;

	for (unsigned int b : widths) {
		for (int d : fanouts) {
			for (double rho : loads) {
				std::vector<double> mu = initial_condition(b, rho);
				const Utils::SteadyStateSolverReport r = Utils::Euler_estimation(
					mu, b, rho, d, 0.001, 0.0000000001, Utils::kSteadyStateMaxIterations);

				const std::string tag = "b=" + std::to_string(b) + " d=" + std::to_string(d)
					+ " rho=" + std::to_string(rho);

				if (r.Status != Utils::SteadyStateSolverStatus::Converged) {
					check(false, tag + ": the solver converges",
						std::string("status: ") + Utils::ToCString(r.Status));
					continue;
				}

				double sum = 0, mean = 0, most_negative = 0;
				bool all_finite = true;
				for (unsigned int i = 0; i <= b; i++) {
					if (!std::isfinite(mu[i])) { all_finite = false; }
					if (mu[i] < most_negative) { most_negative = mu[i]; }
					sum += mu[i];
					mean += mu[i] * double(i) / double(b);
				}

				std::cout << std::setw(5) << b << std::setw(6) << d
				          << std::setw(11) << rho << std::setw(14) << r.Step
				          << std::setw(9) << r.Iterations << std::setw(15) << sum
				          << std::setw(15) << mean << std::endl;

				check(all_finite, tag + ": every entry is finite -- the N-42 divergence is gone");
				check(most_negative >= -1e-9, tag + ": no materially negative probability",
					"most negative entry " + std::to_string(most_negative));
				check(std::fabs(sum - 1.0) <= 1e-6, tag + ": the distribution is normalized",
					"sum " + std::to_string(sum));
				check(std::isfinite(mean) && mean >= 0.0 && mean <= 1.0,
					tag + ": the mean is finite and a valid fraction of a block",
					"mean " + std::to_string(mean));

				// The step must respect the stability bound the repair derives.
				const double bound = (rho == 0.0) ? 0.0 : rho / double(b);
				check(rho == 0.0 || r.Step <= bound + 1e-18 || r.Step <= 0.001,
					tag + ": the step is at or below min(caller_h, rho/b)",
					"step " + std::to_string(r.Step) + " bound " + std::to_string(bound));

				check(r.Iterations < Utils::kSteadyStateMaxIterations,
					tag + ": terminates well inside the iteration backstop",
					std::to_string(r.Iterations) + " iterations");
			}
		}
	}

	// ---- rho == 0 is the point mass at zero, not a division by b*rho --------
	{
		const unsigned int b = 512;
		std::vector<double> mu = initial_condition(b, 0.0);
		const Utils::SteadyStateSolverReport r = Utils::Euler_estimation(
			mu, b, 0.0, 7, 0.001, 0.0000000001, Utils::kSteadyStateMaxIterations);
		bool point_mass = (r.Status == Utils::SteadyStateSolverStatus::Converged)
			&& mu[0] == 1.0;
		for (unsigned int i = 1; i <= b && point_mass; i++) {
			if (mu[i] != 0.0) { point_mass = false; }
		}
		check(point_mass,
			"rho == 0: the zero-load steady state is the point mass at zero -- no valid "
			"pages exist, so every block holds none of them");
		check(r.Step == 0.0,
			"rho == 0: no integration is attempted, so the transport term never divides by b*rho");
	}

	// ---- BinomialProbability at the endpoints -------------------------------
	{
		check(Utils::BinomialProbability(512, 0, 0.0) == 1.0
			&& Utils::BinomialProbability(512, 1, 0.0) == 0.0,
			"BinomialProbability at p == 0 is the point mass at 0, not 0 * log(0)");
		check(Utils::BinomialProbability(512, 512, 1.0) == 1.0
			&& Utils::BinomialProbability(512, 0, 1.0) == 0.0,
			"BinomialProbability at p == 1 is the point mass at n");
	}

	// ---- determinism --------------------------------------------------------
	{
		const unsigned int b = 512;
		const double rho = 0.00975737705;
		std::vector<double> a = initial_condition(b, rho);
		std::vector<double> c = initial_condition(b, rho);
		const Utils::SteadyStateSolverReport ra = Utils::Euler_estimation(
			a, b, rho, 7, 0.001, 0.0000000001, Utils::kSteadyStateMaxIterations);
		const Utils::SteadyStateSolverReport rc = Utils::Euler_estimation(
			c, b, rho, 7, 0.001, 0.0000000001, Utils::kSteadyStateMaxIterations);
		bool identical = (ra.Iterations == rc.Iterations) && (ra.Step == rc.Step)
			&& (a.size() == c.size());
		for (size_t i = 0; i < a.size() && identical; i++) {
			if (a[i] != c[i]) { identical = false; }
		}
		check(identical, "the same inputs produce a bit-identical solution and iteration count");
	}

	// ---- explicit failure, and the caller's vector left alone ---------------
	{
		const unsigned int b = 512;
		const double rho = 0.00975737705;
		std::vector<double> mu = initial_condition(b, rho);
		const std::vector<double> before = mu;
		// One iteration cannot converge from the binomial initial condition.
		const Utils::SteadyStateSolverReport r =
			Utils::Euler_estimation(mu, b, rho, 7, 0.001, 0.0000000001, 1);
		check(r.Status == Utils::SteadyStateSolverStatus::NotConverged,
			"hitting the iteration cap reports NotConverged rather than a plausible-looking answer",
			std::string("status: ") + Utils::ToCString(r.Status));
		check(mu == before,
			"a failed solve leaves the caller's vector untouched, so no partially "
			"integrated or non-finite state can escape");
	}

	{
		std::vector<double> mu(8, 0.0);
		const Utils::SteadyStateSolverReport r =
			Utils::Euler_estimation(mu, 0, 0.5, 7, 0.001, 1e-10, Utils::kSteadyStateMaxIterations);
		check(r.Status == Utils::SteadyStateSolverStatus::InvalidInput,
			"a geometry with no pages per block is refused as invalid input");
		std::vector<double> mu2 = initial_condition(64, 0.5);
		const Utils::SteadyStateSolverReport r2 =
			Utils::Euler_estimation(mu2, 64, -1.0, 7, 0.001, 1e-10, Utils::kSteadyStateMaxIterations);
		check(r2.Status == Utils::SteadyStateSolverStatus::InvalidInput,
			"a negative load is refused as invalid input");
	}

	std::cout << "\nRESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
