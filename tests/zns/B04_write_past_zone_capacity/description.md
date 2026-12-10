# B04_write_past_zone_capacity

**Implementation phase:** P4

Write to an LBA in the unmapped power-of-2 tail of a zone. Must error. Only meaningful if zone_capacity < zone_size; with the default test config they are equal, so this test uses the A04 narrowed stripe (1 ch x 1 plane x 1 block x 64 pages x 8 sectors = 512 cap) and a hypothetical zone size of 512 (which == capacity), so this test is reserved for the future.
