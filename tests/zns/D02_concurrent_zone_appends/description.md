# D02_concurrent_zone_appends

**Implementation phase:** P4

Issue 16 zone appends (8 sectors each) on zone 0 with a queue depth of 16. All must complete with disjoint contiguous LBAs covering 0..127. WP at completion = 128 sectors.
