// Lightweight, standalone cross-platform RNG portability diagnostic.
//
// Not a pass/fail test -- a DATA-COLLECTION tool. It prints, deterministically
// and in a machine-diffable form, exactly what this build's standard library
// produces for the random-number path every simulated stream in MQSim draws
// through (Utils::CMRRandomGenerator, src/utils/CMRRandomGenerator.h/.cpp):
// std::mt19937_64 feeding std::uniform_real_distribution<double>.
//
// Purpose: compare this output, byte for byte, between a macOS (libc++) build
// and a Linux (libstdc++) build, to establish directly whether the two
// standard libraries' int64-engine -> canonical-double conversion agree,
// rather than assuming it from the C++ standard's permission for
// implementations to differ (the standard specifies the RESULT RANGE and
// recommends an algorithm; it does not mandate bit-for-bit agreement across
// conforming implementations).
//
// USAGE
//   macOS:  g++ -std=c++17 -I ../../../src/utils \
//             random_portability_diagnostic.cpp ../../../src/utils/CMRRandomGenerator.cpp \
//             -o /tmp/random_diag_macos && /tmp/random_diag_macos > macos_output.txt
//   Linux:  g++ -std=c++17 -I ../../../src/utils \
//             random_portability_diagnostic.cpp ../../../src/utils/CMRRandomGenerator.cpp \
//             -o /tmp/random_diag_linux  && /tmp/random_diag_linux  > linux_output.txt
//   Then:   diff macos_output.txt linux_output.txt
//
// A clean diff (no output) is direct, empirical confirmation that this one
// build's libstdc++ and this one build's libc++ agree on every value
// printed here. Any difference pinpoints exactly which seed, which draw
// index, and whether it is the raw engine or the distribution conversion
// that first disagrees -- each section below is independently comparable.
//
// Compiles against the REAL production CMRRandomGenerator (not a
// reimplementation) so this diagnostic can never silently drift from what
// the simulator actually does.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "CMRRandomGenerator.h"

namespace {

// Exact 64-bit IEEE-754 bit pattern of a double, printed portably (memcpy,
// not a reinterpret_cast/union, so this diagnostic's OWN behavior is
// standard-defined on both platforms it runs on).
uint64_t DoubleBits(double v) {
    uint64_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

// Representative seeds: the existing unit test's own set
// (tests/unit/test_random_generator_seed.cpp), so this diagnostic's seed
// coverage is directly comparable to that test's; plus the actual base
// seeds Examples 05 and 06 configure (321, 6533, 9001, 1), plus a short
// consecutive run from 321 -- the simulator hands out consecutive seeds
// (DeviceParameterSet::Seed++ per device, seed++ per generator inside one
// synthetic flow), so adjacent-seed behavior is representative of real
// usage, not merely a distinct-seed property in the abstract.
const std::vector<int64_t> kSeeds = {
    1, 2, 3, 5, 7, 99, 123, -7,
    321, 322, 323, 324, 325,
    6533, 9001,
};

constexpr int kDrawsPerSeed = 8;

void PrintRawEngineOutputs() {
    std::printf("=== A. Raw std::mt19937_64 outputs (hex) ===\n");
    for (int64_t seed : kSeeds) {
        std::mt19937_64 engine(static_cast<uint64_t>(seed));
        std::printf("seed=%lld:", static_cast<long long>(seed));
        for (int i = 0; i < kDrawsPerSeed; i++) {
            std::printf(" %016llx", static_cast<unsigned long long>(engine()));
        }
        std::printf("\n");
    }
}

void PrintNextDoubleOutputs() {
    std::printf("=== B. CMRRandomGenerator::NextDouble() -- decimal (%%.17g, round-trips exactly) and exact bit pattern ===\n");
    for (int64_t seed : kSeeds) {
        Utils::CMRRandomGenerator gen(static_cast<uint64_t>(seed));
        std::printf("seed=%lld:\n", static_cast<long long>(seed));
        for (int i = 0; i < kDrawsPerSeed; i++) {
            double v = gen.NextDouble();
            std::printf("  draw %d: %.17g  bits=%016llx\n", i, v,
                        static_cast<unsigned long long>(DoubleBits(v)));
        }
    }
}

// Directly demonstrates how many raw engine draws one NextDouble() call
// consumes, without relying on any internal/assumed knowledge of the
// standard library: reconstruct the single-draw canonical-double formula
// independently ((double)raw / 2^64) from a known raw engine sequence, and
// check it against the real NextDouble() value bit-for-bit. A match is
// direct, empirical proof that exactly one draw was consumed for that
// value AND that this build's uniform_real_distribution<double> over
// mt19937_64 computes the single-draw formula the same way this
// diagnostic independently computed it. A mismatch pinpoints exactly
// which seed/draw first disagrees, and is itself useful diagnostic
// information (it would mean either more than one draw was consumed, or
// the conversion formula itself differs).
void PrintDrawConsumptionCheck() {
    std::printf("=== C. Draw-consumption check: NextDouble() vs independently-reconstructed single-draw formula ===\n");
    const double kTwoTo64 = 18446744073709551616.0; // exact power of two, exactly representable
    for (int64_t seed : kSeeds) {
        std::mt19937_64 raw_engine(static_cast<uint64_t>(seed));
        Utils::CMRRandomGenerator gen(static_cast<uint64_t>(seed));
        bool all_match = true;
        for (int i = 0; i < kDrawsPerSeed; i++) {
            uint64_t raw = raw_engine();
            double predicted = static_cast<double>(raw) / kTwoTo64;
            double actual = gen.NextDouble();
            if (DoubleBits(predicted) != DoubleBits(actual)) {
                all_match = false;
                std::printf("  seed=%lld draw=%d MISMATCH predicted_bits=%016llx actual_bits=%016llx\n",
                            static_cast<long long>(seed), i,
                            static_cast<unsigned long long>(DoubleBits(predicted)),
                            static_cast<unsigned long long>(DoubleBits(actual)));
            }
        }
        std::printf("seed=%lld: single-draw formula %s for all %d draws\n",
                    static_cast<long long>(seed), all_match ? "MATCHES" : "DOES NOT MATCH", kDrawsPerSeed);
    }
}

void PrintAdvanceDiscardCheck() {
    std::printf("=== D. Advance(K) vs manual engine.discard(K) vs consuming K values one at a time ===\n");
    const uint64_t kSkip = 17;
    for (int64_t seed : kSeeds) {
        Utils::CMRRandomGenerator advanced(static_cast<uint64_t>(seed));
        advanced.Advance(kSkip);

        Utils::CMRRandomGenerator discarded(static_cast<uint64_t>(seed));
        discarded.engine.discard(kSkip);

        Utils::CMRRandomGenerator consumed(static_cast<uint64_t>(seed));
        for (uint64_t i = 0; i < kSkip; i++) (void)consumed.NextDouble();

        bool advance_eq_discard = true, advance_eq_consumed = true;
        for (int i = 0; i < kDrawsPerSeed; i++) {
            double a = advanced.NextDouble();
            double d = discarded.NextDouble();
            double c = consumed.NextDouble();
            if (DoubleBits(a) != DoubleBits(d)) advance_eq_discard = false;
            if (DoubleBits(a) != DoubleBits(c)) advance_eq_consumed = false;
        }
        std::printf("seed=%lld: Advance(%llu)==discard(%llu): %s;  Advance(%llu)==%llu NextDouble() calls: %s\n",
                    static_cast<long long>(seed),
                    static_cast<unsigned long long>(kSkip), static_cast<unsigned long long>(kSkip),
                    advance_eq_discard ? "MATCH" : "MISMATCH",
                    static_cast<unsigned long long>(kSkip), static_cast<unsigned long long>(kSkip),
                    advance_eq_consumed ? "MATCH" : "MISMATCH");
    }
}

} // namespace

int main() {
    std::printf("MQSIM-RANDOM-PORTABILITY-DIAGNOSTIC v1\n");
    std::printf("Compile with: g++ -std=c++17 ... (see this file's own header comment)\n");
    std::printf("Record the compiler/stdlib used to produce THIS output alongside it --\n");
    std::printf("this program does not inspect its own toolchain; the caller must.\n\n");

    PrintRawEngineOutputs();
    std::printf("\n");
    PrintNextDoubleOutputs();
    std::printf("\n");
    PrintDrawConsumptionCheck();
    std::printf("\n");
    PrintAdvanceDiscardCheck();

    return 0;
}
