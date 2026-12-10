#include "kvgen/allocator.h"
#include <cstdio>
#include <set>
#include <vector>
using namespace kvgen;

static int fails = 0;
static void check(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what); if (!ok) ++fails;
}

int main() {
    std::vector<BlockAllocator::Eviction> ev;

    // ---- 1. LOG_ARENA: no eviction before the arena is full, wrap exactly once ----
    {
        BlockAllocator a; a.Configure(LayoutPolicy::LOG_ARENA, 0, 1000, 1, 0, false);
        ev.clear();
        for (int i = 0; i < 10; ++i) a.Allocate(100, i, 0, ev);   // exactly fills 1000
        check(ev.empty(), "LOG_ARENA: 10x100 into 1000 sectors evicts nothing");
        check(a.Wraps() == 0, "LOG_ARENA: no wrap when it fits exactly");
        ev.clear();
        auto e = a.Allocate(100, 99, 0, ev);
        check(a.Wraps() == 1, "LOG_ARENA: 11th block wraps");
        check(e.start_lba == 0, "LOG_ARENA: wrapped block lands at arena start");
        check(ev.size() == 1 && ev[0].start_lba == 0, "LOG_ARENA: wrap evicts the oldest block");
    }

    // ---- 2. no overlap between live extents ----
    {
        BlockAllocator a; a.Configure(LayoutPolicy::LOG_ARENA, 0, 10000, 1, 0, false);
        std::set<lba_t> occupied; bool overlap = false;
        for (int i = 0; i < 90; ++i) {
            ev.clear();
            auto e = a.Allocate(100, i, 0, ev);
            for (lba_t s = e.start_lba; s < e.start_lba + e.sectors; ++s)
                if (!occupied.insert(s).second) overlap = true;
        }
        check(!overlap, "no two live extents overlap");
    }

    // ---- 3. explicit deallocate is not double-counted as an eviction ----
    {
        BlockAllocator a; a.Configure(LayoutPolicy::LOG_ARENA, 0, 500, 1, 0, false);
        ev.clear();
        std::vector<lba_t> lbas;
        for (int i = 0; i < 5; ++i) lbas.push_back(a.Allocate(100, i, 0, ev).start_lba);
        a.Deallocate(lbas[0], 100);
        a.Deallocate(lbas[1], 100);
        check(a.RequestedDeallocations() == 2, "deallocate requests counted");
        check(a.RequestedDeallocatedSectors() == 200, "deallocated sectors counted");
        ev.clear();
        a.Allocate(100, 50, 0, ev);   // wraps onto lbas[0], already freed
        check(ev.empty(), "overwriting an explicitly freed extent is not an eviction");
        ev.clear();
        a.Allocate(100, 51, 0, ev);   // onto lbas[1], also freed
        check(ev.empty(), "second freed extent likewise");
        ev.clear();
        a.Allocate(100, 52, 0, ev);   // onto lbas[2], still live
        check(ev.size() == 1, "overwriting a LIVE extent still reports an eviction");
    }

    // ---- 4. HASH_PARTITION spreads across regions ----
    {
        BlockAllocator a; a.Configure(LayoutPolicy::HASH_PARTITION, 0, 8000, 8, 0, false);
        std::set<lba_t> regions;
        for (int i = 0; i < 200; ++i) { ev.clear(); regions.insert(a.Allocate(10, i, 0, ev).start_lba / 1000); }
        check(regions.size() == 8, "HASH_PARTITION uses all 8 regions");
    }

    // ---- 5. LAYER_COPLACE keeps one cohort's slices in one region ----
    {
        BlockAllocator a; a.Configure(LayoutPolicy::LAYER_COPLACE, 0, 8000, 8, 0, false);
        std::set<lba_t> r_chunk7;
        for (int layer = 0; layer < 43; ++layer) { ev.clear(); r_chunk7.insert(a.Allocate(10, 1000+layer, /*cohort=chunk*/7, ev).start_lba / 1000); }
        check(r_chunk7.size() == 1, "LAYER_COPLACE: all 43 slices of one chunk share a region");
    }

    // ---- 6. DEPTH_CLUSTER separates shallow from deep ----
    {
        BlockAllocator a; a.Configure(LayoutPolicy::DEPTH_CLUSTER, 0, 4000, 4, 0, false);
        ev.clear(); auto d0 = a.Allocate(10, 1, 0, ev);
        ev.clear(); auto d9 = a.Allocate(10, 2, 9, ev);
        check(d0.start_lba / 1000 == 0, "DEPTH_CLUSTER: depth 0 -> region 0");
        check(d9.start_lba / 1000 == 3, "DEPTH_CLUSTER: deep depth clamps to last region");
    }

    // ---- 7. oversized block is rejected, not silently truncated ----
    {
        BlockAllocator a; a.Configure(LayoutPolicy::LOG_ARENA, 0, 100, 1, 0, false);
        bool threw = false;
        try { ev.clear(); a.Allocate(200, 0, 0, ev); } catch (const std::exception&) { threw = true; }
        check(threw, "block larger than its region throws");
    }

    /* Deallocate must actually RETURN space when the caller owns eviction. Without
     * reuse_freed it is statistics only: the cursor advances and wraps regardless, so
     * eviction is arena-wrap whatever the caller marked dead -- which silently defeats an
     * LRU built on top. That bug survived until a free-list counter read 0 reuses. */
    {
        printf("\nDeallocate returns space only when reuse_freed is set\n");
        std::vector<BlockAllocator::Eviction> ev;

        BlockAllocator noreuse; noreuse.Configure(LayoutPolicy::LOG_ARENA, 0, 1000, 1, 0, false);
        auto e1 = noreuse.Allocate(100, 1, 0, ev);
        noreuse.Deallocate(e1.start_lba, 100);
        auto e2 = noreuse.Allocate(100, 2, 0, ev);
        check(e2.start_lba != e1.start_lba,
            "without reuse_freed the cursor advances past freed space");
        check(noreuse.FreedExtentsReused() == 0, "and nothing is reused");

        BlockAllocator reuse; reuse.Configure(LayoutPolicy::LOG_ARENA, 0, 1000, 1, 0, true);
        auto f1 = reuse.Allocate(100, 1, 0, ev);
        reuse.Deallocate(f1.start_lba, 100);
        auto f2 = reuse.Allocate(100, 2, 0, ev);
        check(f2.start_lba == f1.start_lba, "with reuse_freed the freed extent is reused");
        check(reuse.FreedExtentsReused() == 1, "and the reuse is counted");

        /* A block larger than any single freed extent falls through to the cursor: the
         * same external fragmentation LMCache's own first-fit allocator suffers. */
        BlockAllocator frag; frag.Configure(LayoutPolicy::LOG_ARENA, 0, 1000, 1, 0, true);
        auto g1 = frag.Allocate(50, 1, 0, ev);
        frag.Deallocate(g1.start_lba, 50);
        frag.Allocate(200, 2, 0, ev);
        check(frag.FreeListMisses() == 1,
            "a block larger than every freed extent misses the free list");
    }

    printf("\n%s (%d failures)\n", fails ? "FAILURES" : "ALL PASS", fails);
    return fails ? 1 : 0;
}
