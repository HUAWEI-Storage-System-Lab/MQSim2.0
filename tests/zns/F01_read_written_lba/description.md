# F01_read_written_lba

**Implementation phase:** P8

Write 16 pages (128 sectors) sequentially in zone 0, then read the same range,
using Zone_Mgmt_Script_Physical_Writes=true (P2-R3.4d.4): the script's 16
WRITE ops are submitted as real HostIORequests through the ordinary
host-to-flash path (not ZoneManager bookkeeping alone), and the 16 READ ops
are held behind a physical-quiescence barrier until every one of those writes
has actually completed in NAND -- so a read here genuinely reads back a page
this same run physically programmed, not merely one the zone's logical write
pointer claims was written.

Asserts: all 32 logical requests (16 writes + 16 reads) generated and
serviced (`total requests generated: 0 total requests serviced:32` --
"generated: 0" is expected and correct for a Zone_Mgmt_Script-driven flow,
whose requests never go through the ordinary random generator counted
separately); exactly 16 real NAND program transactions and exactly 16 real
NAND read transactions (neither more, from a duplicate or phantom
allocation, nor fewer); zero sequential-write or zone-boundary violations;
WAF exactly 1.000 (no GC, confirmed separately via Total_GC_Executions<=0 --
this device never reaches a GC threshold here, so a WAF above 1.000 would
indicate unexpected extra physical activity, e.g. a stale or duplicated
write). This is accounting/timing-level evidence, consistent with every
other fixture in this suite -- MQSim does not model payload bytes, so no
assertion here claims byte-for-byte read-back verification.

Previously, this fixture's 16 "writes" were
ZoneManager bookkeeping only and never reached NAND; its 16 reads only
"passed" because of a since-fixed defect that let an unwritten read silently
allocate the physical block it expected to find.
