// Focused linked test: QueueProbe removal contract.
//
// This is SUPPLEMENTAL coverage of the QueueProbe defensive contract.  It is NOT
// coverage of the TSU queue-ownership fix.  A regression that restored the old
// blind removal from both TSU source queues would leave everything checked here
// intact, so this file cannot stand in for test_tsu_queue_ownership.cpp, which
// drives the production TSUBase::issueCommandToChip path directly.
//
// What is checked here is the primitive that fix relies on: a queue must reject
// a request to remove a transaction it never recorded, instead of silently
// default-inserting a zero arrival timestamp and driving its occupancy counter
// below zero.
//
// Both halves use production behaviour directly: QueueProbe through its own
// public interface, and Flash_Transaction_Queue through push_back and Remove.
//
// OPEN RESIDUAL DEFECT, not approved behaviour: QueueProbe::DequeueRequest
// increments nDepartures and nDeparturesEpoch before it performs any of its
// validation checks, and no throw path undoes those increments.  A rejected
// removal therefore corrupts reported statistics - it inflates the reported
// departure count, which Flash_Transaction_Queue publishes as the
// No_Of_Transactions_Dequeued attribute, and it simultaneously deflates the
// reported average waiting time, because nDepartures is the divisor in
// AvgWaitingTime while a rejected removal contributes nothing to the numerator.
//
// That defect is recorded but deliberately not fixed in this phase, and no
// assertion here requires nDepartures to be unchanged, because asserting the
// corrected behaviour against unfixed production code would simply fail.  What
// this test locks in is therefore only the structural rejection guard: that the
// removal is refused, that probe occupancy and recorded arrivals are unaffected,
// that list membership is unaffected, and that the queue and probe remain
// structurally usable afterwards.

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>

#include "Flash_Transaction_Queue.h"
#include "QueueProbe.h"
#include "NVMTransactionFlashRD.h"

using SSD_Components::Flash_Transaction_Queue;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::QueueProbe;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kNotRecordedMessage = "Removing an object that is not recorded in the queue probe";
const char* const kTriggerMarker = "MQSIM-UNIT-TRIGGER";

int failures = 0;

// Flushed immediately before a production call, so that a differential runtime
// failure can be told apart from a setup or build failure.
void trigger(const char* what)
{
	std::cout << kTriggerMarker << " " << what << std::endl;
	std::cout.flush();
}

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

NVMTransactionFlashRD* makeReadTransaction()
{
	return new NVMTransactionFlashRD(
		Transaction_Source_Type::USERIO, 0, 4096, 0, 0, nullptr, 0, nullptr, 0, 0);
}

bool contains(const Flash_Transaction_Queue& queue, NVMTransactionFlash* transaction)
{
	return std::find(queue.begin(), queue.end(), transaction) != queue.end();
}

// A transaction that was enqueued can be dequeued, and the probe accounts for it.
void caseValidEnqueueAndDequeue()
{
	QueueProbe probe;
	NVMTransactionFlashRD* transaction = makeReadTransaction();

	probe.EnqueueRequest(transaction);
	check(probe.NRequests() == 1, "valid_enqueue_dequeue: one arrival recorded");
	check(probe.QueueLength() == 1, "valid_enqueue_dequeue: occupancy is one after enqueue");

	bool threw = false;
	trigger("QueueProbe::DequeueRequest valid_enqueue_dequeue");
	try {
		probe.DequeueRequest(transaction);
	} catch (const std::logic_error& error) {
		threw = true;
		std::cout << "  unexpected logic_error: " << error.what() << std::endl;
	}

	check(!threw, "valid_enqueue_dequeue: no exception on a valid removal");
	check(probe.QueueLength() == 0, "valid_enqueue_dequeue: occupancy is zero after dequeue");
	check(probe.NDepartures() == 1, "valid_enqueue_dequeue: one departure recorded");

	delete transaction;
}

// Removing a transaction the probe never recorded must be rejected, must leave
// occupancy and recorded arrivals untouched, and must not prevent further use.
void caseRemoveUnrecordedTransaction()
{
	QueueProbe probe;
	NVMTransactionFlashRD* recorded = makeReadTransaction();
	NVMTransactionFlashRD* stranger = makeReadTransaction();

	probe.EnqueueRequest(recorded);
	const unsigned long arrivalsBefore = probe.NRequests();
	const int occupancyBefore = probe.QueueLength();

	bool threw = false;
	std::string message;
	trigger("QueueProbe::DequeueRequest remove_unrecorded");
	try {
		probe.DequeueRequest(stranger);
	} catch (const std::logic_error& error) {
		threw = true;
		message = error.what();
	}

	check(threw, "remove_unrecorded: logic_error is thrown");
	check(message == kNotRecordedMessage, "remove_unrecorded: message identifies the unrecorded object");
	check(probe.QueueLength() == occupancyBefore, "remove_unrecorded: occupancy unchanged");
	check(probe.NRequests() == arrivalsBefore, "remove_unrecorded: recorded arrivals unchanged");

	// The probe must still be usable: the genuinely recorded transaction can
	// still be removed normally.
	bool threwAfter = false;
	trigger("QueueProbe::DequeueRequest remove_unrecorded_recovery");
	try {
		probe.DequeueRequest(recorded);
	} catch (const std::logic_error& error) {
		threwAfter = true;
		std::cout << "  unexpected logic_error after rejection: " << error.what() << std::endl;
	}
	check(!threwAfter, "remove_unrecorded: probe still usable afterwards");
	check(probe.QueueLength() == 0, "remove_unrecorded: occupancy returns to zero");

	delete recorded;
	delete stranger;
}

// The same contract through Flash_Transaction_Queue, which is how the TSU
// reaches it.  The list itself must be untouched by a rejected removal.
void caseQueueRejectsNonMemberRemoval()
{
	Flash_Transaction_Queue queue;
	queue.SetId("contract.queue");
	NVMTransactionFlashRD* member = makeReadTransaction();
	NVMTransactionFlashRD* stranger = makeReadTransaction();

	queue.push_back(member);
	check(queue.size() == 1, "queue_rejects_non_member: queue holds the pushed transaction");

	bool threw = false;
	std::string message;
	trigger("Flash_Transaction_Queue::Remove queue_rejects_non_member");
	try {
		queue.Remove(stranger);
	} catch (const std::logic_error& error) {
		threw = true;
		message = error.what();
	}

	check(threw, "queue_rejects_non_member: logic_error is thrown");
	check(message == kNotRecordedMessage, "queue_rejects_non_member: message identifies the unrecorded object");
	check(queue.size() == 1, "queue_rejects_non_member: queue size unchanged");
	check(contains(queue, member), "queue_rejects_non_member: the member is still queued");
	check(!contains(queue, stranger), "queue_rejects_non_member: the stranger was never queued");

	// The queue must remain usable: the real member can still be removed, and a
	// new transaction can still be queued and removed afterwards.
	bool threwAfter = false;
	trigger("Flash_Transaction_Queue::Remove queue_rejects_non_member_recovery");
	try {
		queue.Remove(member);
	} catch (const std::logic_error& error) {
		threwAfter = true;
		std::cout << "  unexpected logic_error after rejection: " << error.what() << std::endl;
	}
	check(!threwAfter, "queue_rejects_non_member: member removal still succeeds");
	check(queue.size() == 0, "queue_rejects_non_member: queue is empty afterwards");

	NVMTransactionFlashRD* reused = makeReadTransaction();
	bool threwReuse = false;
	try {
		queue.push_back(reused);
		queue.Remove(reused);
	} catch (const std::logic_error& error) {
		threwReuse = true;
		std::cout << "  unexpected logic_error on reuse: " << error.what() << std::endl;
	}
	check(!threwReuse, "queue_rejects_non_member: queue is reusable after a rejected removal");
	check(queue.size() == 0, "queue_rejects_non_member: queue is empty after reuse");

	delete member;
	delete stranger;
	delete reused;
}

} // namespace

int main()
{
	caseValidEnqueueAndDequeue();
	caseRemoveUnrecordedTransaction();
	caseQueueRejectsNonMemberRemoval();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
