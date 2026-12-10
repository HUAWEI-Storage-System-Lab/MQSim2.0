# B03_out_of_order_write_error

**Implementation phase:** P4

Submit two writes: LBA 0 (OK) then LBA 16 (which skips LBA 8). The second must complete with NVMe status ZONE_INVALID_WRITE. The Sequential_Write_Violations counter must increment.
