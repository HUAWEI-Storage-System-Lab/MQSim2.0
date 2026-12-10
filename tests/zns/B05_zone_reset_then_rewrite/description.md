# B05_zone_reset_then_rewrite

**Implementation phase:** P4

Fill zone 0, send Zone Reset for zone 0, then write LBA 0 of zone 0 again. Reset CQE returns instantly. Subsequent write succeeds. Erase count of backing blocks >= 1.
