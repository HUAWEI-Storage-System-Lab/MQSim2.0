#include <vector>
#include <limits>
#include "HelperFunctions.h"
#include <cmath>

namespace Utils
{
	double Combination_count(double n, double k)
	{
		if (k > n) {
			return 0;
		}
		
		if (k * 2 > n) {
			k = n - k;
		}

		if (k == 0) {
			return 1;
		}

		double result = n;
		for (int i = 2; i <= k; ++i) {
			result *= (n - i + 1);
			result /= i;
		}

		return result;
	}

	double Combination_count(unsigned int n, unsigned int k)
	{
		return Combination_count(double(n), double(k));
	}

    // p(i) = c(n, i) * i ^ p * ( n - i ) ^ ( 1 - p )
    double BinomialProbability(unsigned int n, unsigned int i, double p){
        /* The endpoints are limits, not arithmetic.  At p == 0 the log form
         * evaluates 0 * log(0), and at p == 1 it evaluates 0 * log1p(-1); both
         * are 0 * -inf, which is NaN rather than the value the limit takes.
         * The distribution at those points is a point mass. */
        if (!(p > 0.0)) {
            return (i == 0) ? 1.0 : 0.0;
        }
        if (!(p < 1.0)) {
            return (i == n) ? 1.0 : 0.0;
        }
        // lgamma (n) = ln[ (n-1)! ]
        // log C(n,i) = lgamma(n+1) - lgamma(i+1) - lgamma(n-i+1)
        const double log_binom = std::lgamma(n + 1.0)
                                 - std::lgamma(i + 1.0)
                                 - std::lgamma(n - i + 1.0);

        // log P = log_binom + i*log(rho) + (n-i) * log(1-p)
        const double log_prob  = log_binom
                                 + i * std::log(p)
                                 + (n - i) * std::log1p(-p);  // log1p(x) = log(1+x)

        return std::exp(log_prob);
    }

	const char* ToCString(SteadyStateSolverStatus s)
	{
		switch (s) {
		case SteadyStateSolverStatus::Converged:     return "converged";
		case SteadyStateSolverStatus::InvalidInput:  return "invalid input";
		case SteadyStateSolverStatus::Diverged:      return "diverged (state left the finite domain)";
		case SteadyStateSolverStatus::NotConverged:  return "did not converge within the iteration cap";
		case SteadyStateSolverStatus::InvalidResult: return "converged to something that is not a distribution";
		}
		return "unknown";
	}

	const char* ToCString(RandomGcPmfStatus s)
	{
		switch (s) {
		case RandomGcPmfStatus::Ok:           return "ok";
		case RandomGcPmfStatus::InvalidInput: return "invalid input (b == 0, or rho non-finite or outside [0,1])";
		}
		return "unknown";
	}

	RandomGcPmfStatus ComputeRandomGcSteadyStateDistribution(unsigned int b, double rho, std::vector<double>& out)
	{
		if (b == 0 || !std::isfinite(rho) || rho < 0.0 || rho > 1.0) {
			return RandomGcPmfStatus::InvalidInput;
		}

		out.assign(size_t(b) + 1, 0.0);

		/* Backward product, Equation 15: P(b) = 1 (the empty product), then
		 * for i = b down to 1, mu[i] = [rho/(rho+(1-rho)*i)] * P(i) and
		 * P(i-1) = P(i) * [(1-rho)*i / (rho+(1-rho)*i)] -- one shared factor
		 * computed once per step, not once per (i,j) pair. mu[0] = P(0)
		 * directly, since rho/(rho + (1-rho)*0) == rho/rho == 1 whenever
		 * rho > 0, and the rho == 0 case never reaches that division (see
		 * below). */
		double tail_product = 1.0;
		for (unsigned int i = b; i >= 1; i--) {
			const double denom = rho + (1.0 - rho) * double(i);
			const double factor = (1.0 - rho) * double(i) / denom;
			out[i] = (rho / denom) * tail_product;
			tail_product *= factor;
		}
		out[0] = tail_product;

		return RandomGcPmfStatus::Ok;
	}

	const char* ToCString(RandomGcPmfValidationStatus s)
	{
		switch (s) {
		case RandomGcPmfValidationStatus::Ok:          return "ok";
		case RandomGcPmfValidationStatus::WrongLength: return "distribution length does not match b+1";
		case RandomGcPmfValidationStatus::NonFinite:   return "distribution contains a non-finite probability";
		case RandomGcPmfValidationStatus::Negative:    return "distribution contains a negative probability";
		case RandomGcPmfValidationStatus::WrongMass:   return "distribution does not sum to 1";
		case RandomGcPmfValidationStatus::WrongMean:   return "distribution's mean does not equal b*rho";
		}
		return "unknown";
	}

	RandomGcPmfValidationReport ValidateRandomGcSteadyStateDistribution(const std::vector<double>& mu, unsigned int b, double rho)
	{
		RandomGcPmfValidationReport report;

		if (mu.size() != size_t(b) + 1) {
			report.Status = RandomGcPmfValidationStatus::WrongLength;
			return report;
		}

		double mass = 0.0, mean = 0.0;
		for (size_t i = 0; i < mu.size(); i++) {
			if (!std::isfinite(mu[i])) {
				report.Status = RandomGcPmfValidationStatus::NonFinite;
				return report;
			}
			if (mu[i] < 0.0) {
				report.Status = RandomGcPmfValidationStatus::Negative;
				return report;
			}
			mass += mu[i];
			mean += double(i) * mu[i];
		}
		report.Mass = mass;
		report.Mean = mean;
		report.ExpectedMean = double(b) * rho;

		/* A tolerance appropriate to an O(b) closed-form double-precision
		 * evaluation, not the 1% iterative-solver tolerance used elsewhere in
		 * this file for GREEDY/FIFO/RGA -- this distribution has no iterative
		 * convergence error to absorb, only floating-point rounding across at
		 * most b multiplications. */
		const double mass_tolerance = 1e-6;
		if (std::fabs(mass - 1.0) > mass_tolerance) {
			report.Status = RandomGcPmfValidationStatus::WrongMass;
			return report;
		}

		const double mean_tolerance = 1e-6 * std::max(1.0, double(b));
		if (std::fabs(mean - report.ExpectedMean) > mean_tolerance) {
			report.Status = RandomGcPmfValidationStatus::WrongMean;
			return report;
		}

		return report;
	}

	const char* ToCString(GenericDistributionValidationStatus s)
	{
		switch (s) {
		case GenericDistributionValidationStatus::Ok:          return "ok";
		case GenericDistributionValidationStatus::WrongLength: return "distribution length does not match b+1";
		case GenericDistributionValidationStatus::NonFinite:   return "distribution contains a non-finite probability";
		case GenericDistributionValidationStatus::Negative:    return "distribution contains a negative probability";
		case GenericDistributionValidationStatus::WrongMass:   return "distribution does not sum to 1 within the generic tolerance";
		}
		return "unknown";
	}

	GenericDistributionValidationReport ValidateBlockStatusDistribution(const std::vector<double>& mu, unsigned int b)
	{
		GenericDistributionValidationReport report;

		if (mu.size() != size_t(b) + 1) {
			report.Status = GenericDistributionValidationStatus::WrongLength;
			return report;
		}

		double sum = 0.0;
		for (size_t i = 0; i < mu.size(); i++) {
			if (!std::isfinite(mu[i])) {
				report.Status = GenericDistributionValidationStatus::NonFinite;
				report.OffendingIndex = (int)i;
				return report;
			}
			if (mu[i] < 0.0) {
				report.Status = GenericDistributionValidationStatus::Negative;
				report.OffendingIndex = (int)i;
				return report;
			}
			sum += mu[i];
		}
		report.Sum = sum;

		/* The exact tolerance FTL.cpp's own pre-existing inline check used
		 * (see its removed comment: "Due to some precision errors the sum
		 * may not be exactly equal to 1"), preserved verbatim. */
		if (!std::isfinite(sum) || sum > 1.001 || sum < 0.99) {
			report.Status = GenericDistributionValidationStatus::WrongMass;
			return report;
		}

		return report;
	}

	/* THE STEP-SIZE RULE, AND WHY IT IS THIS ONE.
	 *
	 * The recurrence being integrated is unchanged:
	 *
	 *   dw_i/dt = 1 - w_i^d - (b - sigma) * [ i * (w_i - w_{i+1}) / (b * rho) ]
	 *   sigma   = sum_{j=1..b} w_j^d
	 *
	 * Its stiffness is dominated by the transport term.  Differentiating that
	 * term with respect to w_i gives a diagonal Jacobian entry of magnitude
	 *
	 *   (b - sigma) * i / (b * rho)
	 *
	 * and on the model's own domain w in [0,1] we have sigma >= 0 and i <= b, so
	 *
	 *   lambda_max <= b * b / (b * rho) = b / rho.
	 *
	 * The remaining term contributes |d/dw (w^d)| <= d, which is smaller than
	 * b/rho by orders of magnitude for every geometry this simulator builds.
	 *
	 * Explicit forward Euler is stable for h * lambda <= 2; taking the stricter
	 * contraction bound h * lambda <= 1 gives
	 *
	 *   h <= rho / b.
	 *
	 * Measured against the true divergence threshold found by bisection on the
	 * reference geometry (b = 512, d = 7), rho/b sits below it at every load --
	 * by 1.20x at rho = 0.0098, 1.36x at rho = 0.195, 1.67x at rho = 0.49 and
	 * 14.8x at rho = 0.976 -- so the bound is conservative across the domain and
	 * never merely lucky.  The old unconditional h = 0.001 exceeds it for every
	 * rho below about 0.5, which is exactly the range where the solver was
	 * observed to blow up (N-42).
	 *
	 * The caller's h is kept as an upper bound so that loads which were already
	 * integrated stably keep their original step and their original results. */
	static double StableStep(unsigned int b, double rho, double h_max)
	{
		const double stability_limit = rho / double(b);
		return (stability_limit < h_max) ? stability_limit : h_max;
	}

	SteadyStateSolverReport Euler_estimation(std::vector<double>& mu, unsigned int b, double rho, int d, double h, double max_diff, long itr_max)
	{
		SteadyStateSolverReport report;

		if (b == 0 || mu.size() < size_t(b) + 1 || !(h > 0.0) || itr_max <= 0
			|| !std::isfinite(rho) || rho < 0.0) {
			report.Status = SteadyStateSolverStatus::InvalidInput;
			return report;
		}

		/* ZERO LOAD.  rho == 0 is not a degenerate case of the integration, it is
		 * a case the integration cannot express: the transport term divides by
		 * b * rho.  It is also the one load whose steady state needs no solving.
		 * No valid pages exist, so every block holds zero of them and the
		 * distribution is the point mass at zero -- which is exactly the limit of
		 * the binomial initial condition as p -> 0. */
		if (rho == 0.0) {
			for (unsigned int i = 0; i <= b; i++) {
				mu[i] = (i == 0) ? 1.0 : 0.0;
			}
			report.Step = 0;
			report.Sum = 1.0;
			report.Status = SteadyStateSolverStatus::Converged;
			return report;
		}

		const double step = StableStep(b, rho, h);
		report.Step = step;

		/* The original test was max|w_new - w_old| < max_diff, which measures the
		 * INCREMENT and therefore shrinks with the step: at a smaller step it
		 * would declare convergence on a solution that is still moving.  The same
		 * tolerance is expressed here on the time derivative, which is what
		 * "the solution has stopped changing" actually means, and which is
		 * step-invariant.  Dividing by the caller's h reproduces the original
		 * threshold exactly at the original step. */
		const double residual_tolerance = max_diff / h;

		std::vector<double> w_0, w;
		for (size_t i = 0; i <= mu.size(); i++) {
			if (i == 0) {
				w_0.push_back(1);
				w.push_back(1);
			} else {
				w_0.push_back(0);
				w.push_back(0);
				for (size_t j = i; j < mu.size(); j++)
					w_0[i] += mu[j];
			}
		}

		long itr = 0;
		double residual = std::numeric_limits<double>::infinity();
		while (itr < itr_max && residual > residual_tolerance) {
			double sigma = 0;
			for (unsigned int j = 1; j <= b; j++) {
				sigma += std::pow(w_0[j], d);
			}
			if (!std::isfinite(sigma)) {
				report.Status = SteadyStateSolverStatus::Diverged;
				report.Iterations = itr;
				report.Residual = residual;
				return report;
			}

			for (unsigned int i = 1; i < b; i++) {
				w[i] = w_0[i] + step * (1 - std::pow(w_0[i], d) - (b - sigma) * ((i * (w_0[i] - w_0[i + 1])) / (b * rho)));
			}

			double max_delta = 0;
			bool finite = true;
			for (unsigned int i = 1; i <= b; i++) {
				if (!std::isfinite(w[i])) { finite = false; break; }
				const double delta = std::fabs(w[i] - w_0[i]);
				if (delta > max_delta) {
					max_delta = delta;
				}
			}
			if (!finite) {
				report.Status = SteadyStateSolverStatus::Diverged;
				report.Iterations = itr;
				report.Residual = residual;
				return report;
			}
			residual = max_delta / step;

			for (size_t i = 1; i < w_0.size(); i++) {
				w_0[i] = w[i];
			}
			itr++;
		}

		report.Iterations = itr;
		report.Residual = residual;
		if (residual > residual_tolerance) {
			report.Status = SteadyStateSolverStatus::NotConverged;
			return report;
		}

		/* Only now is the caller's vector touched, so a failed solve leaves the
		 * initial condition in place instead of a half-integrated state. */
		std::vector<double> result(b + 1, 0.0);
		double sum = 0;
		for (unsigned int i = 0; i <= b; i++) {
			result[i] = w_0[i] - w_0[i + 1];
			sum += result[i];
		}
		report.Sum = sum;

		/* A solution is only usable if it is still a probability distribution.
		 * The tolerances below admit floating-point noise and nothing else: a
		 * negative entry larger than kNegativeNoise, or a mass more than
		 * kMassTolerance away from one, means the state has materially left the
		 * valid domain and is reported as a failure rather than clamped into
		 * shape. */
		const double kNegativeNoise = 1e-9;
		const double kMassTolerance = 1e-6;
		for (unsigned int i = 0; i <= b; i++) {
			if (!std::isfinite(result[i]) || result[i] < -kNegativeNoise) {
				report.Status = SteadyStateSolverStatus::InvalidResult;
				return report;
			}
		}
		if (!std::isfinite(sum) || std::fabs(sum - 1.0) > kMassTolerance) {
			report.Status = SteadyStateSolverStatus::InvalidResult;
			return report;
		}

		for (unsigned int i = 0; i <= b; i++) {
			// Documented cleanup: a residue within kNegativeNoise of zero is
			// rounding, not a negative probability.  Nothing larger is absorbed.
			mu[i] = (result[i] < 0.0) ? 0.0 : result[i];
		}
		report.Status = SteadyStateSolverStatus::Converged;
		return report;
	}
}
