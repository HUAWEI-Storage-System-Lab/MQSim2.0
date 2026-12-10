// A transaction's transfer-time accumulator starts at zero, not at a sentinel.
//
// N-36.  NVMTransaction::statTransferTime is an ACCUMULATOR: the PHY does += on
// it at six sites as a transaction moves through command and data transfers.  It
// was initialized to INVALID_TIME (UINT64_MAX), which is a "not set" sentinel,
// and that broke both paths that touch it:
//
//   WRITE -- NVMPHYONFINVDDR2.cpp's program site adds a double (the NVDDR2
//            data-in transfer time).  The accumulator is promoted to double
//            first, and (double)UINT64_MAX rounds UP to exactly 2^64; adding a
//            legitimate duration then lands above UINT64_MAX, and converting
//            that back to uint64_t is UNDEFINED BEHAVIOUR.  UBSan reported it as
//            "1.84467e+19 is outside the range of representable values of type
//            'unsigned long long'".  On arm64 clang the conversion happened to
//            saturate back to UINT64_MAX, so the sentinel survived and the
//            reported write transfer-time statistic became garbage.
//
//   READ  -- the read sites add an integer, so the arithmetic is defined, but it
//            wraps modulo 2^64: UINT64_MAX + t == t - 1.  Every read understated
//            its transfer time by exactly 1 ns.  No UB, still wrong.
//
// An accumulator's identity element is zero.  That single change fixes both.
//
// WHAT THIS TEST PINS.  The initial value, and that accumulation is now exact --
// including through the double-valued addition that is the shape of the write
// site, which is where the undefined conversion used to happen.
//
// THE BOUNDARY WITH Q-08.  statExecutionTime shares the same sentinel but is
// ASSIGNED (=) rather than accumulated, so it is not this defect and was
// deliberately left alone.  The last case asserts it still starts at
// INVALID_TIME, so that a future change cannot quietly absorb Q-08 into N-36.

#include <iostream>
#include <string>

#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"

using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTriggerMarker = "MQSIM-UNIT-TRIGGER";

int failures = 0;

void trigger(const char* what)
{
	std::cout << kTriggerMarker << " " << what << std::endl;
}

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	if (ok) {
		std::cout << "  PASS  " << what << std::endl;
		return;
	}
	failures++;
	std::cout << "  FAIL  " << what << std::endl;
	if (!detail.empty()) {
		std::cout << "          " << detail << std::endl;
	}
}

NVMTransactionFlashRD* makeRead()
{
	return new NVMTransactionFlashRD(
		Transaction_Source_Type::USERIO, 0, 4096, 0, 0, nullptr, 0, nullptr, 0, 0);
}

NVMTransactionFlashWR* makeWrite()
{
	// The 8-argument overload: source, stream, size, lpa, user request, content,
	// write-sectors bitmap, data timestamp.
	return new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, 0, 4096, 0, nullptr, 0, 0, 0);
}

// The initial value is the whole defect.
void caseStartsAtZero()
{
	trigger("NVMTransaction::NVMTransaction transfer_time_accumulator_starts_at_zero");
	NVMTransactionFlashRD* rd = makeRead();
	NVMTransactionFlashWR* wr = makeWrite();

	check(rd->statTransferTime == 0,
		"a newly constructed read transaction starts with statTransferTime == 0",
		"statTransferTime=" + std::to_string(rd->statTransferTime));
	check(wr->statTransferTime == 0,
		"a newly constructed write transaction starts with statTransferTime == 0",
		"statTransferTime=" + std::to_string(wr->statTransferTime));

	delete rd;
	delete wr;
}

// One accumulation yields exactly the duration accumulated.
void caseSingleAccumulationIsExact()
{
	NVMTransactionFlashRD* rd = makeRead();
	// 290 ns is the ReadCommandTime the read path actually adds first on the
	// reproducer geometry; pre-fix this produced 289 through modulo wraparound.
	rd->statTransferTime += 290;
	check(rd->statTransferTime == 290,
		"accumulating 290 ns onto a fresh read transaction yields exactly 290 -- "
		"the sentinel no longer wraps it to 289",
		"statTransferTime=" + std::to_string(rd->statTransferTime));
	delete rd;
}

// Repeated accumulation is the arithmetic sum.
void caseMultipleAccumulationsSum()
{
	NVMTransactionFlashWR* wr = makeWrite();
	wr->statTransferTime += 361;    // ProgramCommandTime[1]
	wr->statTransferTime += 2560;   // NVDDR2 data-in transfer time
	wr->statTransferTime += 7;
	check(wr->statTransferTime == 361 + 2560 + 7,
		"three accumulations produce their arithmetic sum (361 + 2560 + 7 = 2928)",
		"statTransferTime=" + std::to_string(wr->statTransferTime));
	delete wr;
}

// The write site adds a DOUBLE.  This is the exact shape of the expression that
// was undefined, so it is asserted explicitly rather than assumed to follow.
void caseDoubleValuedAccumulationIsExact()
{
	NVMTransactionFlashWR* wr = makeWrite();
	const double programCommandTime = 361.0;
	const double dataInTransferTime = 4096.0 / 1.0 / 2.0 * 1.25;   // == 2560.0
	wr->statTransferTime += programCommandTime + dataInTransferTime;
	check(wr->statTransferTime == 2921,
		"accumulating a double-valued transfer duration (361 + 2560) yields exactly "
		"2921 -- the conversion that was undefined is now in range",
		"statTransferTime=" + std::to_string(wr->statTransferTime));
	delete wr;
}

// The locked boundary with Q-08.
void caseExecutionTimeSentinelUntouched()
{
	NVMTransactionFlashRD* rd = makeRead();
	NVMTransactionFlashWR* wr = makeWrite();
	check(rd->statExecutionTime == INVALID_TIME,
		"statExecutionTime still starts at the INVALID_TIME sentinel on a read -- it is "
		"assigned, not accumulated, so it is Q-08 and not N-36",
		"statExecutionTime=" + std::to_string(rd->statExecutionTime));
	check(wr->statExecutionTime == INVALID_TIME,
		"statExecutionTime still starts at the INVALID_TIME sentinel on a write",
		"statExecutionTime=" + std::to_string(wr->statExecutionTime));
	delete rd;
	delete wr;
}

} // namespace

int main()
{
	caseStartsAtZero();
	caseSingleAccumulationIsExact();
	caseMultipleAccumulationsSum();
	caseDoubleValuedAccumulationIsExact();
	caseExecutionTimeSentinelUntouched();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
