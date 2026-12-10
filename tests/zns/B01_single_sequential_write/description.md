# B01_single_sequential_write

**Implementation phase:** P2

Issue exactly one page-sized write to LBA 0 of zone 0. Zone 0 transitions EMPTY -> IMP_OPEN, write pointer advances by 8 sectors. No GC, no errors.
