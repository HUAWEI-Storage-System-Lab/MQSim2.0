#ifndef HELPERFUNCTIONS_H
#define HELPERFUNCTIONS_H
#include <vector>

namespace Utils
{
	double Combination_count(double n, double k);
	double Combination_count(unsigned int n, unsigned int k);
	/* Outcome of the steady-state block-status solver.  Anything other than
	 * Converged means the caller must NOT use the distribution: it is left
	 * untouched rather than filled with a diverged or half-integrated state. */
	enum class SteadyStateSolverStatus
	{
		Converged,        // residual fell below the tolerance
		InvalidInput,     // rho or the geometry is outside the model's domain
		Diverged,         // the state left the finite domain
		NotConverged,     // the iteration cap was reached with the residual too large
		InvalidResult     // converged arithmetically but the distribution is not a distribution
	};

	const char* ToCString(SteadyStateSolverStatus s);

	/* Diagnostics the caller needs to make a failure actionable. */
	struct SteadyStateSolverReport
	{
		SteadyStateSolverStatus Status = SteadyStateSolverStatus::Converged;
		double Step = 0;            // the step actually used
		long   Iterations = 0;      // iterations actually performed
		double Residual = 0;        // final max|dw/dt|
		double Sum = 0;             // final distribution mass
	};

	/* An order of magnitude above the worst convergence observed across
	 * rho in (0,1] on the reference geometry (101,814 iterations at rho -> 1).
	 * A backstop against a non-terminating solve, not a working limit. */
	const long kSteadyStateMaxIterations = 1000000;

	/* `h` is now the MAXIMUM step: the solver reduces it where the recurrence
	 * demands (see the derivation in HelperFunctions.cpp).  `max_diff` keeps its
	 * original meaning of a per-step increment tolerance and is converted
	 * internally to a step-invariant tolerance on the time derivative. */
	SteadyStateSolverReport Euler_estimation(std::vector<double>& mu, unsigned int b, double rho, int d, double h, double max_diff, long itr_max);
    double BinomialProbability(unsigned int n, unsigned int i, double p);

	/* The RANDOM and RANDOM+ (RANDOM_P) GC-policy steady-state
	 * block-status PMF: B. Van Houdt, "A Mean Field Model for a Class of
	 * Garbage Collection Algorithms in Flash-Based Solid State Drives,"
	 * SIGMETRICS 2013, Theorem 2 (Section 6.1), Equation 15. Section 6.1
	 * states the RANDOM and RANDOM+ policies share this same distribution
	 * (their write-amplification analyses differ, not this PMF), which is
	 * why one helper serves both GC_Block_Selection_Policy_Type::RANDOM and
	 * ::RANDOM_P call sites. */
	enum class RandomGcPmfStatus
	{
		Ok,
		InvalidInput  // b == 0, or rho is non-finite or outside [0, 1]
	};

	const char* ToCString(RandomGcPmfStatus s);

	/* Computes mu[i] for i = 0..b, where
	 *
	 *   mu[i] = [rho / (rho + (1-rho)*i)] * prod_{j=i+1}^{b} [(1-rho)*j / (rho+(1-rho)*j)]
	 *
	 * exactly as Equation 15 defines it -- (1-rho) multiplied by the index,
	 * not raised to it, and with no post-hoc differencing: Equation 15's own
	 * proof shows sum(mu) = 1 already, so mu is the PMF directly.
	 *
	 * Evaluated as a single O(b) backward product, not the O(b^2) repeated
	 * product a direct transcription of the product term would need: starting
	 * from the empty product at i=b (value 1) and dividing out one factor per
	 * step down to i=0. Every denominator (rho + (1-rho)*i) for i in [1,b] and
	 * rho in [0,1] is strictly positive whenever rho > 0, and reduces to
	 * exactly i (nonzero, since i >= 1) when rho == 0 -- so this single
	 * recurrence is already exact and division-safe at both rho == 0 (out
	 * becomes [1, 0, ..., 0]: an unoccupied device has no valid pages) and
	 * rho == 1 (out becomes [0, ..., 0, 1]: a fully-occupied device's every
	 * block is full), with no separate branch needed for either endpoint.
	 *
	 * `out` is resized to b+1 and filled only when the return value is Ok; on
	 * InvalidInput it is left untouched, never partially filled. Rejects
	 * (never clamps) b == 0 or a non-finite or out-of-[0,1] rho. */
	RandomGcPmfStatus ComputeRandomGcSteadyStateDistribution(unsigned int b, double rho, std::vector<double>& out);

	enum class RandomGcPmfValidationStatus
	{
		Ok,
		WrongLength,  // out.size() != b + 1
		NonFinite,    // a non-finite probability
		Negative,     // a negative probability
		WrongMass,    // sum(mu) is not close enough to 1
		WrongMean     // sum(i*mu[i]) is not close enough to b*rho
	};

	const char* ToCString(RandomGcPmfValidationStatus s);

	struct RandomGcPmfValidationReport
	{
		RandomGcPmfValidationStatus Status = RandomGcPmfValidationStatus::Ok;
		double Mass = 0;          // actual sum(mu)
		double Mean = 0;          // actual sum(i*mu[i])
		double ExpectedMean = 0;  // b*rho
	};

	/* Equation 15's own proof gives sum(mu) == 1 exactly (not merely as an
	 * iterative solver's convergence target), and i's own mean under this PMF
	 * is b*rho by construction (rho is defined as the expected valid-page
	 * FRACTION per block). Both are therefore checked here at a tolerance
	 * appropriate to an O(b) closed-form double-precision evaluation (a few
	 * hundred to a few thousand multiplications' worth of rounding error),
	 * which is far tighter than the 1% tolerance the iterative Euler solver
	 * uses for GREEDY/FIFO/RGA elsewhere in FTL.cpp -- that looser tolerance
	 * is for those policies' own convergence slack and is deliberately left
	 * untouched; it is not reused here. */
	RandomGcPmfValidationReport ValidateRandomGcSteadyStateDistribution(const std::vector<double>& mu, unsigned int b, double rho);

	/* A generic, policy-agnostic validity check for any final
	 * block-status PMF about to be handed to AllocateAddressPreconditioning --
	 * the common enforcement point every preconditioning distribution
	 * (GREEDY/FIFO/RGA after Euler_estimation, RANDOM/RANDOM_P after
	 * ComputeRandomGcSteadyStateDistribution and any subsequent hot/cold
	 * warp, RANDOM_PP's closed-form solve, and STREAMING's direct
	 * construction) must satisfy regardless of which model produced it.
	 *
	 * Deliberately does NOT check the first moment: unlike the RANDOM/
	 * RANDOM_P PMF (whose mean is exactly b*rho by construction, checked
	 * separately by ValidateRandomGcSteadyStateDistribution at the point
	 * where that invariant is actually true), no such universal expected
	 * mean exists here -- the hot/cold warp in particular legitimately
	 * produces a different mean than the base distribution it warps. */
	enum class GenericDistributionValidationStatus
	{
		Ok,
		WrongLength,  // out.size() != b + 1
		NonFinite,    // a non-finite probability
		Negative,     // a negative probability
		WrongMass     // sum is not within the existing generic [0.99, 1.001] tolerance
	};

	const char* ToCString(GenericDistributionValidationStatus s);

	struct GenericDistributionValidationReport
	{
		GenericDistributionValidationStatus Status = GenericDistributionValidationStatus::Ok;
		double Sum = 0;            // actual sum(mu)
		int OffendingIndex = -1;   // the first index that failed NonFinite/Negative; -1 if not applicable
	};

	/* Same [0.99, 1.001] tolerance FTL.cpp's own pre-existing inline sum
	 * check used (preserved verbatim, not tightened and not loosened) --
	 * this function only gives that existing check a name, a length/
	 * finite/nonnegative check ahead of it, and a structured report, so
	 * every preconditioning path can share one implementation instead of
	 * each inlining its own copy. */
	GenericDistributionValidationReport ValidateBlockStatusDistribution(const std::vector<double>& mu, unsigned int b);

	class HelperFunctions
	{
	public:
	};
}

#endif // !HELPERFUNCTIONS_H
