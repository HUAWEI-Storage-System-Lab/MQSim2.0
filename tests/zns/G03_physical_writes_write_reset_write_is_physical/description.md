# G03_physical_writes_write_reset_write_is_physical

`Zone_Mgmt_Script_Physical_Writes=true` originally submitted only the
script's leading contiguous run of `WRITE` ops as real NAND activity;
every `WRITE` after the first non-`WRITE` op (here, a `ZONE_MGMT_SEND
RESET`) silently fell back to `ZoneManager::OnUserWrite` bookkeeping
only, regardless of the flag. That restriction was confirmed to be an
incomplete implementation, not an intentional scope limit:
`IOFlowZNS::CheckAndRelease`'s own pre-existing ordering comment ("the
remainder of the script may itself reach a point (a later WRITE run)
that re-registers this same observer") was already written to be
correct for exactly this case, before the code actually supported it.

`IOFlowZNS::submitPhysicalWriteRunFrom` now generalizes physical
submission to every maximal contiguous `WRITE` run in the script,
wherever it occurs — not only the first. A `RESET` between two `WRITE`
runs is still only ever processed once the first run's physical writes
have fully drained (the physical-quiescence barrier is unchanged), so a
reset can never race a write still in flight to the same zone.

Script: `WRITE` 8 sectors at LBA 0 (reaches real NAND), `ZONE_MGMT_SEND
RESET` zone 0 (reaches the real zone-manager/block-manager reset path,
confirmed separately by G02, only once the first write's physical
quiescence is confirmed), `WRITE` 8 sectors at LBA 0 again (now **also**
reaches real NAND, as a second physical run, only after the reset has
been processed).

Asserts: exactly 2 real NAND program transactions (one per physical
`WRITE` run), exactly 1 real zone reset, exactly 2 serviced host
requests (both `WRITE`s are now real, physical requests), and zero
sequential-write violations (confirming the second write, issued after
the reset reopened the zone at write-pointer 0, is legally sequential
within the zone's own post-reset state, not racing or reordered
relative to the reset).
