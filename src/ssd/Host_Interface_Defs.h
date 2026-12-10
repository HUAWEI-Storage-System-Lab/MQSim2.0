#ifndef NVME_DEFINITIONS_H
#define NVME_DEFINITIONS_H

#include <cstdint>
#include <string>
#include "../communication/CommunicationDefinitions.h"
#include "Host_Interface_NVMe_Priorities.h"

enum class HostInterface_Types { SATA, NVME };

#define NVME_FLUSH_OPCODE 0x0000
#define NVME_WRITE_OPCODE 0x0001
#define NVME_READ_OPCODE 0x0002
/* Dataset Management. This build models ONLY the deallocate (TRIM) attribute, and only for a
 * SINGLE contiguous range carried in the command dwords -- not the spec's PRP-addressed range
 * list, not the NR/attribute fields, not integral-read/write hints. */
#define NVME_DSM_OPCODE 0x0009

#define SATA_WRITE_OPCODE 0x0001
#define SATA_READ_OPCODE 0x0002

/* SATA's native command queue uses the same two register addresses MQSim's
 * queue 0 would occupy.  SATA has its own host interface and its own dispatch,
 * so the two never meet; the names are kept because HostInterfaceSATA and
 * SATAHBA are not part of this transition. */
const uint64_t NCQ_SUBMISSION_REGISTER = 0x1000;
const uint64_t NCQ_COMPLETION_REGISTER = 0x1003;

/* NVMe DOORBELL REGISTERS, computed rather than tabulated.
 *
 * This is MQSim's own register layout, NOT the NVMe specification's.  The
 * specification places queue y's doorbells at 0x1000 + (2y)*(4<<DSTRD) and
 * 0x1000 + (2y+1)*(4<<DSTRD); MQSim has always used a 16-byte stride per QUEUE
 * with the completion doorbell three bytes above its submission doorbell, which
 * no value of DSTRD can produce.  The nine tabulated pairs this replaces are
 * reproduced exactly by the two functions below, and the layout is deliberately
 * unchanged: this transition removes the table, not the convention.  There is no
 * DSTRD here and none is implied.
 *
 *     SQ(y) = 0x1000 + 0x10 * y
 *     CQ(y) = SQ(y) + 3
 *
 * Queue 0 is the admin queue.  Its addresses are computable, as they always
 * were, but no I/O flow may use it and the NVMe dispatch rejects it. */
constexpr uint64_t NVME_DOORBELL_REGISTER_BASE = 0x1000;
constexpr uint64_t NVME_DOORBELL_QUEUE_STRIDE = 0x10;
constexpr uint64_t NVME_COMPLETION_DOORBELL_DISPLACEMENT = 0x3;

inline uint64_t NVMeSubmissionTailRegister(uint16_t queue_id)
{
	return NVME_DOORBELL_REGISTER_BASE + NVME_DOORBELL_QUEUE_STRIDE * static_cast<uint64_t>(queue_id);
}

inline uint64_t NVMeCompletionHeadRegister(uint16_t queue_id)
{
	return NVMeSubmissionTailRegister(queue_id) + NVME_COMPLETION_DOORBELL_DISPLACEMENT;
}

/* Recovers the queue a doorbell write belongs to, and which of its two doorbells
 * was written.  Returns false for anything that is not one of them, so the
 * caller rejects an unknown register loudly instead of attributing it to a
 * queue.  Rejected: below the base; a displacement within the queue's 16 bytes
 * that is neither 0 nor 3, which is every address between two valid doorbells
 * and every misaligned one; and a queue id above the operable maximum.  The
 * arithmetic cannot overflow -- `offset` is bounded by the subtraction, and the
 * accepted quotient is bounded by NVME_MAX_IO_QUEUE_ID before it is narrowed. */
inline bool TryDecodeNVMeDoorbell(uint64_t address, uint16_t& queue_id, bool& is_submission)
{
	if (address < NVME_DOORBELL_REGISTER_BASE) {
		return false;
	}
	const uint64_t offset = address - NVME_DOORBELL_REGISTER_BASE;
	const uint64_t candidate = offset / NVME_DOORBELL_QUEUE_STRIDE;
	const uint64_t within = offset % NVME_DOORBELL_QUEUE_STRIDE;
	if (within != 0 && within != NVME_COMPLETION_DOORBELL_DISPLACEMENT) {
		return false;
	}
	if (candidate > NVME_MAX_IO_QUEUE_ID) {
		return false;
	}
	queue_id = static_cast<uint16_t>(candidate);
	is_submission = (within == 0);
	return true;
}

/* The identity of a command that the host has outstanding against a device.
 *
 * It is what the host's software request queues are keyed by, and it is the
 * value the device echoes back in Command_Identifier to say which command it
 * finished.  It is an identity, not an instant: nothing about it is a time, it
 * is never compared against the simulation clock, and no arithmetic is ever
 * performed on it.
 *
 * Named because those queues used to be declared with `sim_time_type` keys
 * (N-07).  That was numerically harmless -- sim_time_type is uint64_t and every
 * identifier round-trips through it exactly -- but it tied the identity
 * dimension of the host queues to the simulator's time scalar, in files where
 * real time arithmetic happens a few lines away, and it would have silently
 * followed any future change to how time is represented. */
typedef uint16_t host_command_identifier_type;

struct CompletionQueueEntry
{
	uint32_t Command_specific;
	uint32_t Reserved;
	uint16_t SQ_Head; //SQ Head Pointer, Indicates the current Submission Queue Head pointer for the Submission Queue indicated in the SQ Identifier field
	uint16_t SQ_ID;//SQ Identifier, Indicates the Submission Queue to which the associated command was issued to.
	uint16_t Command_Identifier;//Command Identifier, Indicates the identifier of the command that is being completed
	uint16_t SF_P; //Status Field (SF)+ Phase Tag(P)
				   //SF: Indicates status for the command that is being completed
				   //P:Identifies whether a Completion Queue entry is new
};

struct SubmissionQueueEntry
{
	uint8_t Opcode;//Is it a read or write request
	uint8_t PRP_FUSE;
	uint16_t Command_Identifier;//The id of the command in the I/O submission queue
	uint64_t Namespace_identifier;
	uint64_t Reserved;
	uint64_t Metadata_pointer_1;
	uint64_t PRP_entry_1;
	uint64_t PRP_entry_2;
	uint32_t Command_specific[6];
};

#endif // !NVME_DEFINISIONS_H
