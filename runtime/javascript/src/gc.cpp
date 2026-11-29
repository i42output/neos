/*
  gc.cpp

  Copyright (c) 2026 Leigh Johnston.  All Rights Reserved.

  Redistribution and use in source and binary forms, with or without
  modification, are permitted provided that the following conditions are
  met:

     * Redistributions of source code must retain the above copyright
       notice, this list of conditions and the following disclaimer.

     * Redistributions in binary form must reproduce the above copyright
       notice, this list of conditions and the following disclaimer in the
       documentation and/or other materials provided with the distribution.

     * Neither the name of the copyright holder nor the names of its
       contributors may be used to endorse or promote products derived from
       this software without specific prior written permission.

  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
  IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
  THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
  PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
  CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
  EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
  PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
  PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
  LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
  NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
  SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

// The garbage collector: the heap's memory (pages of cells), marking (from the roots: see gc.hpp), sweeping, and the traces of the
// cells that js.hpp defines

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <map>
#include <mutex>
#if defined(_MSC_VER)
#include <xmmintrin.h>
#endif
#include <neos/language/javascript.hpp>
#include "js.hpp"
#include "gc.hpp"
#include "api.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <pthread.h>
#endif

namespace neos::javascript_runtime
{
    std::byte* gRegionBase = nullptr;

    // --- cells' types' operations (by kind)

    namespace
    {
        constexpr cell_ops sNoCell{ "none", [](cell&) noexcept {}, [](cell&, tracer&) {} };
        constexpr cell_ops sObjectOps = cell_ops_of<object>::make("object");
        constexpr cell_ops sArrayOps = cell_ops_of<array_object>::make("array_object");
        constexpr cell_ops sFunctionOps = cell_ops_of<function_object>::make("function_object");
        constexpr cell_ops sStringOps = cell_ops_of<string>::make("string");
        constexpr cell_ops sSymbolOps = cell_ops_of<symbol>::make("symbol");
        constexpr cell_ops sBigIntOps = cell_ops_of<bigint>::make("bigint");
        constexpr cell_ops sAccessorPairOps = cell_ops_of<accessor_pair>::make("accessor_pair");
        constexpr cell_ops sEnvironmentOps = cell_ops_of<environment>::make("environment");
        std::mutex sKindsMutex;
        std::uint8_t sNextKind = KindFirstNumbered;
    }

    // (the fixed kinds' operations (constant: there before any cell is made))
    cell_ops const* gCellOps[256] = { &sNoCell, &sObjectOps, &sArrayOps, &sFunctionOps, &sStringOps, &sSymbolOps, &sBigIntOps, &sAccessorPairOps,
        &sEnvironmentOps };
    static_assert(KindObject == 1u && KindArray == 2u && KindFunction == 3u && KindString == 4u && KindSymbol == 5u && KindBigInt == 6u &&
        KindAccessorPair == 7u && KindEnvironment == 8u);

    std::uint8_t number_kind(cell_ops const& aOps, std::uint8_t aKind)
    {
        std::lock_guard<std::mutex> lock{ sKindsMutex };
        if (aKind == KindNone)
        {
            if (sNextKind == 0u)
                std::abort();   // (more than 240 types)
            aKind = sNextKind++;
        }
        gCellOps[aKind] = &aOps;
        return aKind;
    }
    thread_local heap* tHeap = nullptr;
    sole_isolate gSoleIsolate;

    namespace
    {
        // --- the cells' memory: pages (of one size of slot each, or a large cell's) of one reserved region of address space, so that
        // whether a word points into a cell is known from the page it points into

        constexpr std::size_t PageShift = 16u;
        constexpr std::size_t PageSize = std::size_t{ 1u } << PageShift;
        constexpr std::size_t RegionSize = std::size_t{ 32u } << 30u;      // (address space only: pages are committed when used)
        constexpr std::size_t PageCount = RegionSize / PageSize;
        // (address space after the region, never committed: compiled code's accesses of a cell (a handle's offset and a field's) are 
        // within the region and this, so that an optimizing tier can prove them within the memory (and not check them))
        constexpr std::size_t GuardSize = std::size_t{ 1u } << 20u;
        // (new pages are committed this much at a time (a multiple of the pages' size), aligned: the size of an x86-64 huge page (see
        // region::region))
        constexpr std::size_t CommitChunk = std::size_t{ 2u } << 20u;
        constexpr std::size_t MaxSmall = 4096u;
        static_assert(RegionSize >> heap::HandleShift <= std::size_t{ 1u } << 32u);     // (a handle is 32 bits)
        static_assert(neos::language::javascript::layout::HandleShift == heap::HandleShift);
        static_assert(neos::language::javascript::layout::RegionSize == RegionSize);

        constexpr std::uint32_t SizeClasses[] =
        {
            16u, 24u, 32u, 40u, 48u, 56u, 64u, 72u, 80u, 88u, 96u, 104u, 112u, 120u, 128u, 144u, 160u, 176u, 192u, 208u, 224u, 240u, 256u,
            320u, 384u, 448u, 512u, 640u, 768u, 896u, 1024u, 1280u, 1536u, 1792u, 2048u, 2560u, 3072u, 4096u
        };
        constexpr std::size_t ClassCount = std::size(SizeClasses);

        struct page_info
        {
            std::uint32_t slotSize = 0u;    ///< (0: not in use)
            std::uint32_t first = 0u;       ///< (a large cell's: its first page)
            std::size_t largeSize = 0u;     ///< (a large cell's: its size (0: the page has slots))
            std::uint32_t owner = 0u;       ///< (the isolate whose page it is (see cell_memory::owner): 0: none)
            bool raw = false;               ///< (storage that is not cells (see region_vector))
            bool empty = false;             ///< (a page of small cells that has none (its slots are not in a free list): see cell_memory::empty)
        };

        // (the region (all of it: its address and size never change; compiled code reads only the pages that are committed) is the
        // external memory that compiled code reads (see neos::language::javascript::layout))
        void publish_region(std::byte* aBase, std::size_t aSize)
        {
            auto const* h = host();
            if (h != nullptr && h->version >= 14u && h->external_memory_at != nullptr)
                h->external_memory_at(neos::language::javascript::layout::Memory, aBase, aSize, NEOS_RT_EXTERNAL_MEMORY_FIXED);
        }

        void commit(void* aAddress, std::size_t aSize)
        {
#if defined(_WIN32)
            if (::VirtualAlloc(aAddress, aSize, MEM_COMMIT, PAGE_READWRITE) == nullptr)
                throw std::bad_alloc{};
#else
            if (::mprotect(aAddress, aSize, PROT_READ | PROT_WRITE) != 0)
                throw std::bad_alloc{};
#endif
        }
        void decommit(void* aAddress, std::size_t aSize) noexcept
        {
#if defined(_WIN32)
            ::VirtualFree(aAddress, aSize, MEM_DECOMMIT);
#else
            ::madvise(aAddress, aSize, MADV_DONTNEED);
#endif
        }
        std::byte* reserve(std::size_t aSize, std::size_t aAlignment)
        {
            std::byte* result = nullptr;
#if defined(_WIN32)
            (void)aAlignment;   // (VirtualAlloc's are aligned to 64 KB)
            result = static_cast<std::byte*>(::VirtualAlloc(nullptr, aSize, MEM_RESERVE, PAGE_NOACCESS));
#else
            auto const address = ::mmap(nullptr, aSize + aAlignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (address != MAP_FAILED)
                result = reinterpret_cast<std::byte*>((reinterpret_cast<std::uintptr_t>(address) + aAlignment - 1u) & ~(aAlignment - 1u));
#endif
            if (result == nullptr)
            {
                std::fputs("JavaScript runtime: cannot reserve the heap's address space\n", stderr);
                std::abort();
            }
            return result;
        }

        // (the region: reserved once, for the process (its address and size never change); its pages are the isolates' (each page's
        // information says whose it is: an isolate's collector uses only its own); pages are taken from it (the ones that were given
        // back first) and given back (an isolate's large cell that is freed, an isolate's pages when it ends))
        class region
        {
        public:
            static region& instance()
            {
                static region sRegion;
                return sRegion;
            }
            region()
            {
                iBase = reserve(RegionSize + GuardSize, CommitChunk);
                gRegionBase = iBase;
#if !defined(_WIN32)
                // (new pages: committed CommitChunk at a time, as huge pages (NEOS_JS_HUGE_PAGES=1, the default: one page fault for each
                // instead of one for each 4 KB, which the first runs of a program that allocates much (its heap growing to its size)
                // otherwise take tens of thousands of; and fewer TLB misses), or filled in at once (2: 4 KB pages, without a fault for
                // each); 0: committed as they are used, faulted in as they are first touched)
                // (not while pages are quarantined (collector stress, see collector::collector): a page given back is not used again,
                // and one in a huge page does not go back to the system)
                std::uint64_t huge = 1u;
                if (auto const text = std::getenv("NEOS_JS_HUGE_PAGES"); text != nullptr && *text != '\0')
                    huge = std::strtoull(text, nullptr, 10);
                else if (auto const stress = std::getenv("NEOS_JS_GC_STRESS"); stress != nullptr && std::strtoull(stress, nullptr, 10) != 0u)
                    huge = 0u;
                else if (auto const quarantine = std::getenv("NEOS_JS_GC_QUARANTINE"); quarantine != nullptr && std::strtoull(quarantine, nullptr, 10) != 0u)
                    huge = 0u;
                if (huge == 1u)
                    ::madvise(iBase, RegionSize, MADV_HUGEPAGE);
                iChunks = huge != 0u;
                iPopulate = huge == 2u;
#endif
                iPages = reinterpret_cast<page_info*>(reserve(PageCount * sizeof(page_info), PageSize));
                commit_information(1u);
                // (the first page is reserved (offset 0 (handle 0) is no cell))
                iPages[0].raw = true;
            }
        public:
            std::byte* base() const { return iBase; }
            page_info* pages() const { return iPages; }
            std::size_t high() const { return iHigh.load(std::memory_order_acquire); }  ///< (the pages that have been used: [0, high))
            std::size_t take(std::size_t aCount)
            {
                std::lock_guard<std::mutex> lock{ iMutex };
                for (auto r = iFree.begin(); r != iFree.end(); ++r)
                    if (r->second >= aCount)
                    {
                        auto const page = r->first;
                        auto const rest = r->second - aCount;
                        iFree.erase(r);
                        if (rest != 0u)
                            iFree.emplace(page + aCount, rest);
                        commit(iBase + page * PageSize, aCount * PageSize);
                        return page;
                    }
                auto const page = iHigh.load(std::memory_order_relaxed);
                if ((page + aCount) * PageSize > RegionSize)
                    throw std::bad_alloc{};
                if (!iChunks)
                    commit(iBase + page * PageSize, aCount * PageSize);
                else if (page + aCount > iCommitted)
                {
                    constexpr std::size_t chunk = CommitChunk / PageSize;
                    auto const committed = std::min<std::size_t>(PageCount, (page + aCount + chunk - 1u) / chunk * chunk);
                    commit(iBase + iCommitted * PageSize, (committed - iCommitted) * PageSize);
#if !defined(_WIN32) && defined(MADV_POPULATE_WRITE)
                    if (iPopulate)
                        ::madvise(iBase + iCommitted * PageSize, (committed - iCommitted) * PageSize, MADV_POPULATE_WRITE);
#endif
                    iCommitted = committed;
                }
                commit_information(page + aCount);
                iHigh.store(page + aCount, std::memory_order_release);
                return page;
            }
            void give_back(std::size_t aPage, std::size_t aCount) noexcept
            {
                for (auto p = aPage; p < aPage + aCount; ++p)
                    iPages[p] = page_info{};
                decommit(iBase + aPage * PageSize, aCount * PageSize);
                std::lock_guard<std::mutex> lock{ iMutex };
                try
                {
                    // (merged with the runs next to it)
                    auto page = aPage;
                    auto count = aCount;
                    if (auto const next = iFree.find(page + count); next != iFree.end())
                    {
                        count += next->second;
                        iFree.erase(next);
                    }
                    if (auto previous = iFree.lower_bound(page); previous != iFree.begin())
                    {
                        --previous;
                        if (previous->first + previous->second == page)
                        {
                            page = previous->first;
                            count += previous->second;
                            iFree.erase(previous);
                        }
                    }
                    iFree.emplace(page, count);
                }
                catch (...)
                {
                    // (not reused)
                }
            }
            void publish() const { publish_region(iBase, RegionSize + GuardSize); }
        private:
            void commit_information(std::size_t aPages)
            {
                // (the pages' information (its address space is reserved for all of them): committed as pages are used)
                constexpr std::size_t chunk = 32768u;   // (pages' information committed at a time: a multiple of the pages' size, in bytes)
                static_assert(chunk * sizeof(page_info) % PageSize == 0u && PageCount % chunk == 0u);
                auto const wanted = (aPages + chunk - 1u) / chunk * chunk;
                if (wanted <= iInformation)
                    return;
                commit(reinterpret_cast<std::byte*>(iPages + iInformation), (wanted - iInformation) * sizeof(page_info));
                iInformation = wanted;
            }
        private:
            std::byte* iBase = nullptr;
            page_info* iPages = nullptr;
            std::size_t iInformation = 0u;
            std::atomic<std::size_t> iHigh = 1u;
            bool iChunks = false;               ///< (new pages committed CommitChunk at a time)
            bool iPopulate = false;             ///< (... and filled in at once)
            std::size_t iCommitted = 0u;        ///< (with iChunks: the pages committed: [0, iCommitted))
            std::mutex iMutex;
            std::map<std::size_t, std::size_t> iFree;   ///< (pages given back: first, count)
        };

        std::uint32_t new_owner()
        {
            static std::atomic<std::uint32_t> sOwners = 0u;
            for (;;)
                if (auto const owner = ++sOwners; owner != 0u)
                    return owner;
        }

        class cell_memory
        {
        public:
            cell_memory() : iRegion{ region::instance() }, iBase{ iRegion.base() }, iPages{ iRegion.pages() }, iOwner{ new_owner() }
            {
                static_assert(ClassCount <= allocation_state::Classes);
                for (auto size : SizeClasses)
                    iReciprocal[size / 8u] = ((std::uint64_t{ 1u } << 32u) + size - 1u) / size;
                for (std::size_t c = 0u, size = 0u; size <= MaxSmall; size += 8u)
                {
                    while (SizeClasses[c] < size)
                        ++c;
                    iClassOf[size / 8u] = static_cast<std::uint8_t>(c);
                }
                // (the allocation state (that compiled code uses): in the region)
                iState = ::new (allocate(sizeof(allocation_state), true)) allocation_state{};
                iState->plainArrays[0] = ~std::uint64_t{};
                for (std::size_t n = 2u; n < std::size(iState->smallStrings); ++n)
                {
                    auto const ci = iClassOf[(string::small_size(n) + 7u) / 8u];
                    iState->smallStrings[n] = static_cast<std::uint32_t>(ci) | static_cast<std::uint32_t>(SizeClasses[ci] << 8u);
                }
                {
                    cell header{ cell_type::String };
                    header.cellKind = cell_kind<string>();
                    std::memcpy(&iState->stringHeader, &header, sizeof(header));
                }
                auto* const table = allocate(MegamorphicEntries * sizeof(megamorphic_entry), true);
                std::memset(table, 0, MegamorphicEntries * sizeof(megamorphic_entry));
                iState->megamorphic = static_cast<std::uint64_t>(static_cast<std::byte*>(table) - iBase);
            }
            ~cell_memory()
            {
                for (auto* b : iBits)
                    delete b;
                // (the isolate has ended: its pages are given back)
                for (std::size_t page = 1u, high = iRegion.high(); page < high;)
                {
                    if (iPages[page].owner != iOwner)
                    {
                        ++page;
                        continue;
                    }
                    auto const first = page;
                    while (page < high && iPages[page].owner == iOwner)
                        ++page;
                    iRegion.give_back(first, page - first);
                }
            }
            cell_memory(cell_memory const&) = delete;
            cell_memory& operator=(cell_memory const&) = delete;
        public:
            // (a cell's memory, or (aRaw) storage that is not a cell)
            void* allocate(std::size_t aSize, bool aRaw = false)
            {
                if (aSize > MaxSmall)
                    return allocate_large(aSize, aRaw);
                auto const ci = iClassOf[(aSize + 7u) / 8u];
                if (!aRaw)
                {
                    // (cells: a slot that was freed (the free list's first: see allocation_state); else the next of the size class's run 
                    // of free slots (bump: compiled code allocates from it too); else the next run: of a page that the last collection 
                    // swept, else one that it has not swept yet (swept now: its runs), else a page that has no cells (its size class's, 
                    // else a new one: its slots are a run))
                    auto& head = iState->freeLists[ci];
                    if (head != 0u)
                    {
                        auto* const result = iBase + head;
                        head = *reinterpret_cast<std::uint64_t const*>(result);
                        set_bit(&page_bits::allocated, result);
                        return result;
                    }
                    auto const slotSize = SizeClasses[ci];
                    auto& bump = iState->bump[ci];
                    if (bump != 0u && bump + slotSize <= iLimit[ci])
                    {
                        // (a run's slot: the run's bytes were counted when it was taken (see allocate_cell), so not the caller's)
                        auto* const result = iBase + bump;
                        bump += slotSize;
                        iState->allocatedBytes -= aSize;
                        return result;
                    }
                    return allocate_cell(ci, aSize);
                }
                return allocate_raw(ci);
            }
        private:
            // (a cell's memory when the size class has no free slot and its run has no room: the next run (see allocate))
#if defined(_MSC_VER)
            __declspec(noinline)
#else
            [[gnu::noinline]]
#endif
            void* allocate_cell(std::size_t ci, std::size_t aSize)
            {
                {
                    auto const slotSize = SizeClasses[ci];
                    for (;;)
                    {
                        auto& bump = iState->bump[ci];
                        if (bump != 0u && bump + slotSize <= iLimit[ci])
                        {
                            auto* const result = iBase + bump;
                            bump += slotSize;
                            iState->allocatedBytes -= aSize;
                            return result;
                        }
                        // (the run's slots (allocated): in its page's bits)
                        fold_run(ci);
                        if (!iRuns[ci].empty())
                        {
                            auto const run = iRuns[ci].back();
                            iRuns[ci].pop_back();
                            iState->bump[ci] = run.first;
                            take_run(ci, run.first, run.second);
                            iRunStart[ci] = run.first;
                            continue;
                        }
                        if (!iUnswept[ci].empty())
                        {
                            auto const page = iUnswept[ci].back();
                            iUnswept[ci].pop_back();
                            iSweeper(iSweeperData, page);
                            continue;
                        }
                        std::size_t page;
                        if (!iEmpty[ci].empty())
                        {
                            page = iEmpty[ci].back();
                            iEmpty[ci].pop_back();
                            iPages[page].empty = false;
                        }
                        else
                        {
                            page = iRegion.take(1u);
                            iPages[page] = page_info{ slotSize, 0u, 0u, iOwner, false };
                        }
                        auto const start = static_cast<std::uint64_t>(page_address(page) - iBase);
                        iState->bump[ci] = start;
                        take_run(ci, start, start + (PageSize / slotSize) * slotSize);
                        iRunStart[ci] = start;
                    }
                }
            }
            // (a size class's next run of free slots [aStart, aLimit): its bytes counted as allocated now (compiled code allocates from
            // it without counting), its limit compiled code's too (unless compiled code's allocations are each the runtime's: see
            // compiled_runs))
            void take_run(std::size_t ci, std::uint64_t aStart, std::uint64_t aLimit)
            {
                iLimit[ci] = aLimit;
                iState->bumpLimit[ci] = iCompiledRuns ? aLimit : 0u;
                iState->allocatedBytes += aLimit - aStart;
            }
        public:
            // (whether compiled code allocates from the runs (else each of its allocations is the runtime's: e.g. collections by count))
            void compiled_runs(bool aCompiled) { iCompiledRuns = aCompiled; }
        private:
            // (storage that is not a cell's (see allocate))
            void* allocate_raw(std::size_t ci)
            {
                auto* const classes = iRawClasses;
                auto& c = classes[ci];
                if (c.freeList != nullptr)
                {
                    // (the next one is fetched now: it is the next allocation's (a free slot is usually not in the cache))
                    auto* const result = c.freeList;
                    c.freeList = *static_cast<void**>(result);
#if defined(__GNUC__) || defined(__clang__)
                    __builtin_prefetch(c.freeList, 1);
#endif
                    return result;
                }
                auto const slotSize = SizeClasses[&c - classes];
                if (c.bump == c.bumpEnd)
                {
                    auto const page = iRegion.take(1u);
                    iPages[page] = page_info{ slotSize, 0u, 0u, iOwner, true };
                    c.bump = page_address(page);
                    c.bumpEnd = c.bump + (PageSize / slotSize) * slotSize;
                }
                auto* const result = c.bump;
                c.bump += slotSize;
                return result;
            }
        public:
            void release(void* aMemory, bool aReuse) noexcept
            {
                auto const page = page_of(aMemory);
                auto& info = iPages[page];
                if (info.largeSize != 0u)
                {
                    auto const count = (info.largeSize + PageSize - 1u) / PageSize;
                    if (aReuse)
                        iRegion.give_back(page, count);
                    else
                    {
                        for (std::size_t p = page; p < page + count; ++p)
                            iPages[p] = page_info{};
                        decommit(page_address(page), count * PageSize);
                    }
                    return;
                }
                if (!aReuse)
                    return;
                if (!info.raw)
                {
                    free_slot(aMemory);
                    return;
                }
                auto& c = iRawClasses[iClassOf[info.slotSize / 8u]];
                *static_cast<void**>(aMemory) = c.freeList;
                c.freeList = aMemory;
            }
            // (lazy sweeping: a collection's pages of small cells, swept later (aSweeper(page)) as their size classes' cells are
            // allocated (or all of them by finish_sweeping))
            void set_sweeper(void (*aSweeper)(void*, std::size_t), void* aData)
            {
                iSweeper = aSweeper;
                iSweeperData = aData;
            }
            void begin_sweeping()
            {
                fold_runs();
                for (std::size_t ci = 0u; ci < ClassCount; ++ci)
                {
                    // (the runs' slots (free) are found again when their pages are swept)
                    iState->freeLists[ci] = 0u;
                    iState->bump[ci] = 0u;
                    iState->bumpLimit[ci] = 0u;
                    iLimit[ci] = 0u;
                    iRuns[ci].clear();
                    iUnswept[ci].clear();
                }
                for (auto page = iRegion.high(); page-- > 0u;)
                {
                    auto const& info = iPages[page];
                    if (info.owner == iOwner && info.slotSize != 0u && !info.raw && info.largeSize == 0u && !info.empty)
                        iUnswept[iClassOf[info.slotSize / 8u]].push_back(page);
                }
            }
            void finish_sweeping()
            {
                for (std::size_t ci = 0u; ci < ClassCount; ++ci)
                    while (!iUnswept[ci].empty())
                    {
                        auto const page = iUnswept[ci].back();
                        iUnswept[ci].pop_back();
                        iSweeper(iSweeperData, page);
                    }
            }
            // (a page's slots (of cells (live, free or not used yet)), in descending address order (aVisit(slot)))
            template <typename Visit>
            void for_each_slot_of(std::size_t aPage, Visit aVisit)
            {
                auto const& info = iPages[aPage];
                auto* const start = page_address(aPage);
                for (auto i = PageSize / info.slotSize; i-- > 0u;)
                    aVisit(start + i * info.slotSize);
            }
            // (a page of small cells: its first slot and its slots' size)
            void page_slots(std::size_t aPage, std::byte*& aStart, std::uint32_t& aSlotSize)
            {
                auto const& info = iPages[aPage];
                aStart = page_address(aPage);
                aSlotSize = info.slotSize;
            }
            // (a swept page's runs of free slots (their region offsets: [first, end)), in ascending order: they are allocated from
            // (the first first))
            void add_runs(std::uint32_t aSlotSize, std::span<std::pair<std::uint64_t, std::uint64_t> const> aRuns)
            {
                auto& runs = iRuns[iClassOf[aSlotSize / 8u]];
                for (auto r = aRuns.rbegin(); r != aRuns.rend(); ++r)
                    runs.push_back(*r);
            }
            // (a free slot of a cells' page: its size class's)
            void free_slot(void* aSlot)
            {
                clear_bit(&page_bits::allocated, aSlot);
                clear_bit(&page_bits::finalized, aSlot);
                auto& head = iState->freeLists[iClassOf[iPages[page_of(aSlot)].slotSize / 8u]];
                *static_cast<std::uint64_t*>(aSlot) = head;
                head = static_cast<std::uint64_t>(static_cast<std::byte*>(aSlot) - iBase);
            }
            // --- the slots' bits (each page of small cells': see page_bits)
            static constexpr std::size_t BitWords = PageSize / 16u / 64u;
            struct page_bits
            {
                std::uint64_t allocated[BitWords];  ///< (its cells (as the last sweep left them, and those allocated since: see fold_runs))
                std::uint64_t marked[BitWords];     ///< (the collection's marks)
                std::uint64_t finalized[BitWords];  ///< (cells whose destruction does something (see note_owner): destroyed when they die)
            };
            page_bits& bits(std::size_t aPage)
            {
                if (aPage < iBits.size()) [[likely]]
                    if (auto* const b = iBits[aPage]; b != nullptr) [[likely]]
                        return *b;
                return new_bits(aPage);
            }
#if defined(_MSC_VER)
            __declspec(noinline)
#else
            [[gnu::noinline]]
#endif
            page_bits& new_bits(std::size_t aPage)
            {
                if (aPage >= iBits.size())
                    iBits.resize(std::max<std::size_t>(aPage + 1u, iBits.size() * 2u), nullptr);
                if (iBits[aPage] == nullptr)
                    iBits[aPage] = new page_bits{};
                return *iBits[aPage];
            }
            // (a slot's page and its index in it (aSlot: in a page of small cells): its offset in the page divided by its slots' size (as a
            // multiplication by its reciprocal: exact for multiples of it in a page))
            void slot_index(void const* aSlot, std::size_t& aPage, std::size_t& aIndex) const
            {
                auto const offset = static_cast<std::size_t>(static_cast<std::byte const*>(aSlot) - iBase);
                aPage = offset >> PageShift;
                aIndex = static_cast<std::size_t>((static_cast<std::uint64_t>(offset & (PageSize - 1u)) * iReciprocal[iPages[aPage].slotSize / 8u]) >> 32u);
            }
            bool small_cell(void const* aSlot) const
            {
                auto const& info = iPages[page_of(aSlot)];
                return info.slotSize != 0u && info.largeSize == 0u && !info.raw;
            }
            void set_bit(std::uint64_t (page_bits::*aBits)[BitWords], void const* aSlot)
            {
                if (!small_cell(aSlot))
                    return;
                std::size_t page, index;
                slot_index(aSlot, page, index);
                (bits(page).*aBits)[index / 64u] |= std::uint64_t{ 1u } << (index % 64u);
            }
            void clear_bit(std::uint64_t (page_bits::*aBits)[BitWords], void const* aSlot)
            {
                if (!small_cell(aSlot))
                    return;
                std::size_t page, index;
                slot_index(aSlot, page, index);
                (bits(page).*aBits)[index / 64u] &= ~(std::uint64_t{ 1u } << (index % 64u));
            }
            bool test_bit(std::uint64_t const (page_bits::*aBits)[BitWords], void const* aSlot) const
            {
                std::size_t page, index;
                slot_index(aSlot, page, index);
                if (page >= iBits.size() || iBits[page] == nullptr)
                    return false;
                return ((iBits[page]->*aBits)[index / 64u] >> (index % 64u) & 1u) != 0u;
            }
            // (one page lookup: its information, then its bits)
            void set_small_bit(std::uint64_t (page_bits::*aBits)[BitWords], void const* aSlot)
            {
                auto const offset = static_cast<std::size_t>(static_cast<std::byte const*>(aSlot) - iBase);
                auto const page = offset >> PageShift;
                auto const& info = iPages[page];
                if (info.largeSize != 0u || info.raw || info.slotSize == 0u)
                    return;
                auto const index = static_cast<std::size_t>((static_cast<std::uint64_t>(offset & (PageSize - 1u)) * iReciprocal[info.slotSize / 8u]) >> 32u);
                (bits(page).*aBits)[index / 64u] |= std::uint64_t{ 1u } << (index % 64u);
            }
            void mark(void const* aSlot) { set_small_bit(&page_bits::marked, aSlot); }
            void finalize(void const* aSlot) { set_small_bit(&page_bits::finalized, aSlot); }
            // (a small cell's slot that holds a cell (the runs' slots allocated since the last sweep: in its bits (see fold_runs)))
            bool allocated(void const* aSlot) const { return !small_cell(aSlot) || test_bit(&page_bits::allocated, aSlot); }
            // (... or (between collections: its bits do not have the slots of its size class's run allocated since it was folded) in its
            // size class's run before its bump)
            bool allocated_now(void const* aSlot) const
            {
                if (allocated(aSlot))
                    return true;
                auto const offset = static_cast<std::uint64_t>(static_cast<std::byte const*>(aSlot) - iBase);
                auto const ci = iClassOf[iPages[page_of(aSlot)].slotSize / 8u];
                return iRunStart[ci] != 0u && offset >= iRunStart[ci] && offset < iState->bump[ci];
            }
            // (the size classes' runs' slots allocated so far (by the runtime and by compiled code: those before their bumps): in their 
            // pages' bits)
            void fold_runs()
            {
                for (std::size_t ci = 0u; ci < ClassCount; ++ci)
                    fold_run(ci);
            }
            void fold_run(std::size_t ci)
            {
                auto const bump = iState->bump[ci];
                auto const start = iRunStart[ci];
                if (bump == 0u || start == 0u || bump <= start)
                {
                    iRunStart[ci] = bump;
                    return;
                }
                auto const page = static_cast<std::size_t>(start >> PageShift);
                auto const slotSize = iPages[page].slotSize;
                auto const pageStart = static_cast<std::uint64_t>(page) << PageShift;
                auto first = static_cast<std::size_t>((start - pageStart) / slotSize);
                auto const last = static_cast<std::size_t>((bump - pageStart) / slotSize);     // (the first not allocated)
                auto& b = bits(page);
                while (first < last)
                {
                    auto const w = first / 64u;
                    auto const end = std::min<std::size_t>(last, (w + 1u) * 64u);
                    auto const n = end - first;
                    auto const mask = (n == 64u ? ~std::uint64_t{ 0u } : ((std::uint64_t{ 1u } << n) - 1u)) << (first % 64u);
                    b.allocated[w] |= mask;
                    first = end;
                }
                iRunStart[ci] = bump;
            }
            allocation_state& state() const { return *iState; }
            // (a page of small cells that its sweep found has none: not swept again (until it has cells: see allocate))
            void empty(std::size_t aPage)
            {
                auto& info = iPages[aPage];
                info.empty = true;
                iEmpty[iClassOf[info.slotSize / 8u]].push_back(aPage);
            }
            std::uint32_t size_class(std::size_t aSize) const { return iClassOf[(aSize + 7u) / 8u]; }
            static std::uint32_t class_size(std::uint32_t aClass) { return SizeClasses[aClass]; }
            // (large cells' pages (their first), in descending address order (aVisit(cell)))
            template <typename Visit>
            void for_each_large_descending(Visit aVisit)
            {
                for (auto page = iRegion.high(); page-- > 0u;)
                {
                    auto const& info = iPages[page];
                    if (info.owner == iOwner && info.slotSize != 0u && !info.raw && info.largeSize != 0u && info.first == page)
                        aVisit(page_address(page));
                }
            }
            // (the slot that begins at an offset in the region (null if none: it is not the start of a slot of a page of cells))
            std::byte* slot_starting_at(std::size_t aOffset) const
            {
                auto const page = aOffset >> PageShift;
                if (page >= iRegion.high())
                    return nullptr;
                auto const& info = iPages[page];
                if (info.owner != iOwner || info.slotSize == 0u || info.raw)
                    return nullptr;
                auto const offset = aOffset & (PageSize - 1u);
                if (info.largeSize != 0u)
                    return info.first == page && offset == 0u ? iBase + aOffset : nullptr;
                return offset % info.slotSize == 0u && offset + info.slotSize <= PageSize ? iBase + aOffset : nullptr;
            }
            bool raw(void const* aMemory) const { return iPages[page_of(aMemory)].raw; }   ///< (storage that is not cells')
            std::size_t size_of(void const* aMemory) const
            {
                auto const& info = iPages[page_of(aMemory)];
                return info.largeSize != 0u ? info.largeSize : info.slotSize;
            }
            // (the slot that an address is in (null if it is not in a page of cells))
            std::byte const* slot_at(std::uintptr_t aAddress) const
            {
                auto const base = reinterpret_cast<std::uintptr_t>(iBase);
                if (aAddress < base)
                    return nullptr;
                auto const page = (aAddress - base) >> PageShift;
                if (page >= iRegion.high())
                    return nullptr;
                auto const& info = iPages[page];
                if (info.owner != iOwner || info.slotSize == 0u || info.raw)
                    return nullptr;
                if (info.largeSize != 0u)
                {
                    auto const* const start = page_address(info.first);
                    return aAddress < reinterpret_cast<std::uintptr_t>(start) + info.largeSize ? start : nullptr;
                }
                auto const offset = (aAddress - base) & (PageSize - 1u);
                auto const index = offset / info.slotSize;
                if ((index + 1u) * info.slotSize > PageSize)
                    return nullptr;
                return page_address(page) + index * info.slotSize;
            }
            std::uintptr_t begin() const { return reinterpret_cast<std::uintptr_t>(iBase); }
            std::uintptr_t end() const { return reinterpret_cast<std::uintptr_t>(iBase) + iRegion.high() * PageSize; }
        private:
            std::byte* page_address(std::size_t aPage) const { return iBase + aPage * PageSize; }
            std::size_t page_of(void const* aMemory) const
            {
                return static_cast<std::size_t>((static_cast<std::byte const*>(aMemory) - iBase) >> PageShift);
            }
            void* allocate_large(std::size_t aSize, bool aRaw)
            {
                auto const count = (aSize + PageSize - 1u) / PageSize;
                auto const page = iRegion.take(count);
                for (std::size_t p = page; p < page + count; ++p)
                    iPages[p] = page_info{ static_cast<std::uint32_t>(PageSize), static_cast<std::uint32_t>(page), aSize, iOwner, aRaw };
                return page_address(page);
            }
        private:
            struct raw_class
            {
                void* freeList = nullptr;
                std::byte* bump = nullptr;
                std::byte* bumpEnd = nullptr;
            };
            region& iRegion;
            std::byte* iBase;
            page_info* iPages;
            std::uint32_t iOwner;           ///< (its isolate's number: its pages are those whose owner it is)
            raw_class iRawClasses[ClassCount];
            allocation_state* iState = nullptr;   ///< (cells' free lists: see allocation_state)
            std::vector<std::pair<std::uint64_t, std::uint64_t>> iRuns[ClassCount];   ///< (swept pages' runs of free slots (the last first))
            std::vector<std::size_t> iUnswept[ClassCount];     ///< (pages of small cells that are not swept yet (the last first))
            std::vector<std::size_t> iEmpty[ClassCount];       ///< (pages of small cells that have none (see empty))
            void (*iSweeper)(void*, std::size_t) = nullptr;
            void* iSweeperData = nullptr;
            std::uint8_t iClassOf[MaxSmall / 8u + 1u] = {};
            std::vector<page_bits*> iBits;                      ///< (each page's (of small cells), made when used)
            std::uint64_t iRunStart[ClassCount] = {};           ///< (each size class's run's first slot (region offset): see fold_run)
            std::uint64_t iLimit[ClassCount] = {};              ///< (each size class's run's end (region offset): see take_run)
            bool iCompiledRuns = true;
            std::uint64_t iReciprocal[MaxSmall / 8u + 1u] = {};  ///< (by slot size / 8: 2^32 / the size, rounded up (see slot_index))
        };

        // --- rooted memory (root_allocate): a list of blocks

        struct root_block
        {
            root_block* previous;
            root_block* next;
            std::size_t size;
            std::size_t padding;    // (the memory that follows is 16 byte aligned)
        };
        static_assert(sizeof(root_block) % 16u == 0u);

        // (rooted memory (root_allocate): the thread's (the isolate that it runs scans it; a thread_local container's outlives the
        // isolates that the thread runs, one after another))
        root_block& root_blocks()
        {
            thread_local root_block tBlocks{ &tBlocks, &tBlocks, 0u, 0u };
            return tBlocks;
        }

        // (the runtime's own roots (see root_tracer): the same for every isolate (each marks its isolate's state))
        std::vector<std::pair<root_tracer::function, root_tracer::function>>& root_list()
        {
            static std::vector<std::pair<root_tracer::function, root_tracer::function>> sRoots;
            return sRoots;
        }

        // --- the calling thread's stacks

        thread_local stack_segment* tSegments = nullptr;
#if !defined(_WIN32)
        thread_local void const* tStackBase = nullptr;
#endif

        bool environment_flag(char const* aName, std::uint64_t& aValue)
        {
            if (auto const text = std::getenv(aName); text != nullptr && *text != '\0')
            {
                aValue = std::strtoull(text, nullptr, 10);
                return true;
            }
            return false;
        }
    }

    // --- the collector

    class collector
    {
    public:
        static constexpr std::uint64_t MinimumTrigger = 8u * 1024u * 1024u;   ///< (bytes allocated (as estimated) between collections)
    public:
        collector(heap& aHeap) : iHeap{ aHeap }
        {
            environment_flag("NEOS_JS_GC_STRESS", iStress);
            std::uint64_t flag = 0u;
            if (environment_flag("NEOS_JS_GC_QUARANTINE", flag))
                iQuarantine = flag != 0u;
            else
                iQuarantine = iStress != 0u;
            if (environment_flag("NEOS_JS_GC", flag) && flag == 0u)
                iPauses = 1;
            environment_flag("NEOS_JS_GC_VERBOSE", iVerbose);
            if (environment_flag("NEOS_JS_GC_CHECK", flag))
                iCheck = flag != 0u;
            // (collections by count (stress): compiled code's allocations are each the runtime's, so that they are counted)
            iMemory.compiled_runs(iStress == 0u);
            iMemory.set_sweeper([](void* aCollector, std::size_t aPage) { static_cast<collector*>(aCollector)->sweep_page(aPage); }, this);
            iHeap.iState = &iMemory.state();
            triggers();
        }
    public:
        cell_memory& memory() { return iMemory; }
        std::uint64_t epoch() const { return iCollections + 1u; }   ///< (the collection's number (shapes' epochs start at 0: none))
        bool quarantine() const { return iQuarantine; }
        bool collecting() const { return iCollecting; }
        void pause() { ++iPauses; }
        void resume() { --iPauses; }
        void triggers()
        {
            iHeap.iAllocations = 0u;
            iHeap.iAllocationTrigger = iStress != 0u ? iStress : ~std::uint64_t{};
            iHeap.iState->allocatedBytes = 0u;
            iHeap.iByteTrigger = iStress != 0u ? ~std::uint64_t{} : std::max<std::uint64_t>(MinimumTrigger, iLiveBytes * 2u);
            limit();
        }
        // (compiled code's allocations: the runtime's once the bytes allocated reach the trigger (always, if collections are by count))
        void limit()
        {
            iHeap.iState->compiledLimit = iStress != 0u ? 0u : iHeap.iByteTrigger;
        }
        void allocating()
        {
            if (!ready())
            {
                // (later)
                iHeap.iAllocations = 0u;
                iHeap.iAllocationTrigger = iStress != 0u ? iStress : 4096u;
                iHeap.iState->allocatedBytes = 0u;
                iHeap.iByteTrigger = iStress != 0u ? ~std::uint64_t{} : MinimumTrigger;
                limit();
                return;
            }
            collect();
        }
        bool ready() const
        {
            if (iCollecting || iPauses != 0 || !realm_initialized())
                return false;
            auto const* h = host();
            return h != nullptr && h->version >= 8u && h->values != nullptr && stack_base() != nullptr;
        }
        // (the live cell whose handle it is (its slot is allocated, and its cell made: its kind is set (see heap::make_with)), else null;
        // while it collects: a slot of a dead cell is allocated until its page is swept, but not marked)
        cell* live_cell(std::uint32_t aHandle) const
        {
            if (aHandle == 0u)
                return nullptr;
            auto* const slot = iMemory.slot_starting_at(static_cast<std::size_t>(aHandle) << heap::HandleShift);
            if (slot == nullptr || !(iCollecting ? iMemory.allocated(slot) : iMemory.allocated_now(slot)) || reinterpret_cast<cell*>(slot)->cellKind == 0u)
                return nullptr;
            return reinterpret_cast<cell*>(slot);
        }
        void free_cell(cell* aCell, std::uint32_t aHandle);
        void added(cell& aCell);
        void collect();
        // marking
        void push(cell& aCell)
        {
            aCell.marked = 1u;
            iMemory.mark(&aCell);
            iWork.push_back(&aCell);
            // (the values of the ephemerons whose key it is: marked now)
            if (!iPendingEphemerons.empty())
                if (auto const pending = iPendingEphemerons.find(&aCell); pending != iPendingEphemerons.end())
                {
                    iEphemeronValues.insert(iEphemeronValues.end(), pending->second.begin(), pending->second.end());
                    iPendingEphemerons.erase(pending);
                }
        }
        void mark_value(value aValue)
        {
            if (aValue >= TagString && aValue < (TagInternal | 0xFFFFFFFFFFFFull))
                mark_handle(handle_of(aValue));
        }
        // (a WeakMap's or WeakSet's entries: a value is marked if its key is (now, or when the key is marked))
        void ephemerons(std::unordered_map<value, value> const& aTable)
        {
            for (auto const& [key, v] : aTable)
            {
                if (marked(key))
                    mark_value(v);
                else if (auto* const k = iHeap.find(handle_of(key)); k != nullptr && marked(v) == false)
                    iPendingEphemerons[k].push_back(v);
            }
        }
        void mark_handle(std::uint32_t aHandle)
        {
            // (a value's handle (a value that a cell, or a root, has refers to a cell that lives: it is not checked (a word that may 
            // be a value is: see mark_word)))
            if (aHandle == 0u)
                return;
            auto& c = iHeap.at(aHandle);
            if (c.marked == 0u)
                push(c);
        }
        void mark_word(std::uint64_t aWord)
        {
            auto const tag = aWord & TagMask;
            if (tag >= TagString && tag <= TagInternal)
            {
                if ((aWord & 0x0000FFFF00000000ull) != 0u)
                    return;
                auto* const c = iHeap.find(handle_of(aWord));
                if (c == nullptr || c->marked != 0u || value_of(*c) != aWord)
                    return;
                push(*c);
                return;
            }
            if (aWord >= iMemory.begin() && aWord < iMemory.end())
                if (auto const* const slot = iMemory.slot_at(static_cast<std::uintptr_t>(aWord)))
                {
                    if (auto* const c = live_cell(static_cast<std::uint32_t>(region_offset(slot) >> heap::HandleShift)); c != nullptr && c->marked == 0u)
                        push(*c);
                }
        }
        // (the words of a stack are read whatever they are (with AddressSanitizer: its redzones too))
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((no_sanitize("address")))
#endif
        void conservative(void const* aBegin, void const* aEnd)
        {
            auto begin = (reinterpret_cast<std::uintptr_t>(aBegin) + 7u) & ~std::uintptr_t{ 7u };
            auto const end = reinterpret_cast<std::uintptr_t>(aEnd) & ~std::uintptr_t{ 7u };
            for (; begin < end; begin += 8u)
                mark_word(*reinterpret_cast<std::uint64_t const*>(begin));
        }
        bool alive_at(void const* aAddress) const
        {
            auto const address = reinterpret_cast<std::uintptr_t>(aAddress);
            if (address < iMemory.begin() || address >= iMemory.end())
                return true;
            auto const* const slot = iMemory.slot_at(address);
            if (slot == nullptr)
                return true;
            auto const* const c = live_cell(static_cast<std::uint32_t>(region_offset(slot) >> heap::HandleShift));
            return c == nullptr || c->marked != 0u;
        }
        bool marked(value aValue) const
        {
            if (aValue < TagString || aValue >= (TagInternal | 0xFFFFFFFFFFFFull))
                return true;
            auto const* const c = iHeap.find(handle_of(aValue));
            return c != nullptr && c->marked != 0u;
        }
        void drain(tracer& aTracer)
        {
            for (;;)
            {
                if (!iWork.empty())
                {
                    auto* const c = iWork.back();
                    iWork.pop_back();
                    ++iMarked;
                    iMarkedBytes += iMemory.size_of(c);
                    if (c->type == cell_type::String)
                        if (static_cast<string*>(c)->owned)
                            iMarkedBytes += static_cast<string*>(c)->length * sizeof(char16_t);
                    c->trace(aTracer);
                }
                else if (!iEphemeronValues.empty())
                {
                    auto const v = iEphemeronValues.back();
                    iEphemeronValues.pop_back();
                    mark_value(v);
                }
                else
                    break;
            }
        }
        std::unordered_map<cell*, std::vector<value>> iPendingEphemerons;    ///< (unmarked keys -> their ephemerons' values)
        std::vector<value> iEphemeronValues;                                ///< (the values of ephemerons whose keys have been marked)
        std::vector<std::pair<cell*, void (*)(cell&, tracer&)>> iAfterMarking;
        std::vector<std::pair<root_tracer::function, root_tracer::function>>& roots() { return root_list(); }
        // (the isolate has ended: its cells are destroyed (the objects that they own are freed))
        void destroy_cells() noexcept
        {
            ++iPauses;
            iMemory.finish_sweeping();
            // (no cell is marked: all are freed)
            sweep();
            iMemory.finish_sweeping();
        }
    private:
        void mark_and_sweep();
        void scan_stacks();
        void sweep();
        void sweep_page(std::size_t aPage);
    private:
        heap& iHeap;
        cell_memory iMemory;
        std::vector<cell*> iWork;
        std::uint64_t iStress = 0u;
        bool iQuarantine = false;
        bool iCheck = false;                ///< (testing: a dead cell that is not destroyed is checked to own nothing (see sweep_page))
        std::vector<std::pair<std::uint64_t, std::uint64_t>> iSweptRuns;     ///< (a page's free runs, as sweep_page finds them)
        std::uint64_t iVerbose = 0u;
        int iPauses = 0;
        bool iCollecting = false;
        std::uint64_t iLiveBytes = 0u;
        std::uint64_t iMarkedBytes = 0u;    ///< (the collection's marked cells' bytes (and their count))
        std::size_t iMarked = 0u;
        std::uint64_t iCollections = 0u;
    };

    namespace
    {
        collector& the_collector()
        {
            return the_heap().the_collector();
        }
    }

    // --- the heap (an isolate's)

    heap::heap()
    {
    }

    heap::~heap()
    {
    }

    namespace
    {
        std::mutex sIsolatesMutex;
        std::size_t sIsolates = 0u;     ///< (alive)
    }

    heap& new_isolate()
    {
        auto* const h = new heap{};
        tHeap = h;
        h->iCollector = new collector{ *h };
        h->iRootShape = new shape{};    // (in the region: the collector's)
        std::lock_guard<std::mutex> lock{ sIsolatesMutex };
        if (++sIsolates == 1u)
        {
#if !defined(_WIN32)
            gSoleIsolate.thread = ::pthread_self();
#endif
            gSoleIsolate.threadPointer = thread_pointer();
            gSoleIsolate.isolate.store(h, std::memory_order_release);
        }
        else
            gSoleIsolate.isolate.store(nullptr, std::memory_order_release);
        return *h;
    }

    void end_isolate()
    {
        auto* const h = tHeap;
        if (h == nullptr)
            return;
        {
            std::lock_guard<std::mutex> lock{ sIsolatesMutex };
            --sIsolates;
            if (gSoleIsolate.isolate.load(std::memory_order_relaxed) == h)
                gSoleIsolate.isolate.store(nullptr, std::memory_order_release);
        }
        auto* const c = h->iCollector;
        // (its cells (their destructors use the isolate's state), then its state, then its memory)
        c->destroy_cells();
        h->destroy_locals();
        delete h->iRootShape;
        for (auto* s : h->iTypeRootShapes)
            delete s;
        for (auto* s : h->watchedRootShapes)
            delete s;
        delete h->commonNames;
        delete c;
        tHeap = nullptr;
        delete h;
    }

    std::size_t new_isolate_local()
    {
        static std::atomic<std::size_t> sLocals = 0u;
        return sLocals++;
    }

    void* heap::new_local(std::size_t aIndex, void* (*aMake)(), void (*aDestroy)(void*))
    {
        auto* const object = aMake();   // (it may use others, which are made first)
        if (aIndex >= iLocals.size())
            iLocals.resize(aIndex + 1u);
        if (iLocals[aIndex].object != nullptr)
        {
            aDestroy(object);
            return iLocals[aIndex].object;
        }
        iLocalOrder.reserve(iLocalOrder.size() + 1u);
        iLocals[aIndex] = local_object{ object, aDestroy };
        iLocalOrder.push_back(aIndex);
        return object;
    }

    void heap::destroy_locals() noexcept
    {
        // (the last made first (one that is used again while others are destroyed is made again, and destroyed later))
        while (!iLocalOrder.empty())
        {
            auto const index = iLocalOrder.back();
            iLocalOrder.pop_back();
            auto const l = iLocals[index];
            iLocals[index] = local_object{};
            l.destroy(l.object);
        }
    }

    std::size_t new_shape_type()
    {
        static std::atomic<std::size_t> sTypes = 0u;
        return sTypes++;
    }

    shape* heap::new_type_root_shape(std::size_t aType)
    {
        if (aType >= iTypeRootShapes.size())
            iTypeRootShapes.resize(aType + 1u, nullptr);
        return iTypeRootShapes[aType] = new shape{};
    }

    std::uint32_t heap::size_class(std::size_t aSize) const
    {
        return iCollector->memory().size_class(aSize);
    }

    std::uint32_t heap::class_size(std::uint32_t aClass) const
    {
        return cell_memory::class_size(aClass);
    }

    std::uint64_t heap::object_template(std::uint32_t aClass, std::size_t aRoom)
    {
        // (an ordinary object (no prototype, no properties) with room for aRoom values (its values' offset is its copies'): storage that 
        // is not a cell's, never destroyed (it owns nothing))
        if (iTemplates[aClass] == 0u)
        {
            constexpr std::size_t base = (sizeof(object) + 7u) & ~std::size_t{ 7u };
            auto* const memory = static_cast<std::byte*>(iCollector->memory().allocate(base + sizeof(value), true));
            auto* const o = ::new (memory) object{ Null };
            o->cellKind = cell_kind<object>();
            o->properties.use_storage(reinterpret_cast<value*>(memory + base), aRoom);
            iTemplates[aClass] = region_offset(memory);
        }
        return iTemplates[aClass];
    }

    std::uint64_t heap::array_template(std::uint32_t aClass, std::size_t aRoom)
    {
        // (an array (no prototype, no elements) with room for aRoom elements in its cell (their offset is its copies'), as make_with makes 
        // arrays (its own type's shapes; its [[Get]] not the ordinary one))
        if (iArrayTemplates[aClass] == 0u)
        {
            constexpr std::size_t base = (sizeof(array_object) + 7u) & ~std::size_t{ 7u };
            auto* const memory = static_cast<std::byte*>(iCollector->memory().allocate(base + sizeof(value), true));
            auto* const a = ::new (memory) array_object{ Null };
            a->cellKind = cell_kind<array_object>();
            a->ordinaryGet = false;
            a->properties.set_root(type_root_shape<array_object>());
            a->elements.use_storage(reinterpret_cast<value*>(memory + base), aRoom);
            iArrayTemplates[aClass] = region_offset(memory);
        }
        return iArrayTemplates[aClass];
    }

    void* heap::allocate(std::size_t aSize)
    {
        return iCollector->memory().allocate(aSize);
    }

    std::size_t heap::slot_size(void const* aMemory)
    {
        return iCollector->memory().size_of(aMemory);
    }

    void heap::deallocate(void* aMemory) noexcept
    {
        iCollector->memory().release(aMemory, true);
    }

    void heap::allocating()
    {
        iCollector->allocating();
    }

    void heap::add(cell& aCell, void* aMemory)
    {
        // (a cell is the start of its memory (its type has single inheritance))
        if (static_cast<void*>(&aCell) != aMemory)
            std::abort();
        auto& c = *iCollector;
        if (c.collecting())
        {
            aCell.marked = 1u;     // (a cell made while dead cells are freed (e.g. by a weak reference's clearing) lives)
            c.memory().mark(&aCell);
            c.memory().set_bit(&cell_memory::page_bits::allocated, &aCell);
        }
        c.added(aCell);
        // (its handle: its offset in the region (its slot's: a multiple of 8) >> HandleShift)
        if ((region_offset(&aCell) & ((std::uint64_t{ 1u } << HandleShift) - 1u)) != 0u)
            std::abort();
    }

    cell* heap::find(std::uint32_t aHandle) const
    {
        return iCollector->live_cell(aHandle);
    }

    void* region_allocate(std::size_t aSize)
    {
        // (no collection: the cell whose storage it is may be changing)
        return the_collector().memory().allocate(aSize, true);
    }

    bool region_raw(void const* aMemory)
    {
        return the_collector().memory().raw(aMemory);
    }

    namespace
    {
#if defined(_MSC_VER)
        __declspec(noinline)
#else
        [[gnu::noinline]]
#endif
        void release_raw(cell_memory& aMemory, void* aStorage) noexcept
        {
            aMemory.release(aStorage, true);
        }
    }

    void region_release(void* aMemory) noexcept
    {
        // (storage in a cell (e.g. a table's values in its object's) is the cell's; raw storage released (out of line: the check, the
        // usual case, needs no frame))
        auto& memory = the_collector().memory();
        if (memory.raw(aMemory))
            release_raw(memory, aMemory);
    }

    void publish_heap()
    {
        region::instance().publish();
    }

    void heap::collect()
    {
        iCollector->collect();
    }

    void collect_garbage()
    {
        the_heap().collect();
    }

    gc_pause::gc_pause()
    {
        the_collector().pause();
    }

    gc_pause::~gc_pause()
    {
        the_collector().resume();
    }

    root_tracer::root_tracer(function aFunction, function aAfterMarking)
    {
        root_list().emplace_back(aFunction, aAfterMarking);
    }

    // --- marking

    void tracer::mark_handle(std::uint32_t aHandle)
    {
        iCollector.mark_handle(aHandle);
    }

    void tracer::push(cell& aCell)
    {
        iCollector.push(aCell);
    }

    void tracer::conservative(void const* aBegin, void const* aEnd)
    {
        iCollector.conservative(aBegin, aEnd);
    }

    void tracer::suspended_stack(stack_segment const* aTop, stack_segment const* aBottom, neos_rt_coroutine* aCoroutine)
    {
        for (auto const* s = aTop; s != nullptr && s != aBottom; s = s->previous)
            if (s->high != nullptr)
                conservative(s->low, s->high);
        if (aCoroutine != nullptr)
            if (auto const* h = host(); h != nullptr && h->version >= 8u && h->values != nullptr)
                h->values(aCoroutine, [](void* aData, unsigned long long const* aValues, size_t aCount)
                {
                    static_cast<tracer*>(aData)->conservative(aValues, aValues + aCount);
                }, this);
    }

    std::uint64_t tracer::epoch() const
    {
        return iCollector.epoch();
    }

    bool tracer::alive(value aValue) const
    {
        return iCollector.marked(aValue);
    }

    bool tracer::alive(void const* aAddress) const
    {
        return iCollector.alive_at(aAddress);
    }

    bool tracer::marked(value aValue) const
    {
        return iCollector.marked(aValue);
    }

    void tracer::ephemerons(std::unordered_map<value, value> const& aTable)
    {
        iCollector.ephemerons(aTable);
    }

    void tracer::after_marking(cell& aCell, void (*aFunction)(cell& aCell, tracer& aTracer))
    {
        iCollector.iAfterMarking.emplace_back(&aCell, aFunction);
    }

    // --- collection

    void collector::collect()
    {
        if (!ready())
            return;
        try
        {
            mark_and_sweep();
        }
        catch (...)
        {
            // (the cells' marks are inconsistent: the program cannot go on)
            std::fputs("JavaScript runtime: out of memory while collecting garbage\n", stderr);
            std::abort();
        }
    }

    void collector::mark_and_sweep()
    {
        // (the last collection's pages that are not swept yet: swept (the cells' marks are clear); the cells allocated since: in their
        // pages' bits)
        iMemory.finish_sweeping();
        iMemory.fold_runs();
        iCollecting = true;
        iMarked = 0u;
        iMarkedBytes = 0u;
        // (the registers' values (the callers' values that are in registers) are in this frame: scan_stacks scans from below it)
        NEOS_JS_SPILL_REGISTERS();
        tracer t{ *this };
        scan_stacks();
        // (the interpreter's values: the running code's)
        if (auto const* h = host(); h != nullptr)
            h->values(nullptr, [](void* aData, unsigned long long const* aValues, size_t aCount)
            {
                static_cast<collector*>(aData)->conservative(aValues, aValues + aCount);
            }, this);
        // (rooted memory)
        auto& blocks = root_blocks();
        for (auto* b = blocks.next; b != &blocks; b = b->next)
            conservative(b + 1, reinterpret_cast<std::byte const*>(b + 1) + b->size);
        // (the runtime's own)
        for (auto const& r : roots())
            r.first(t);
        // (marking (ephemerons' values are marked when their keys are: see push))
        drain(t);
        // (weak references to the dead are cleared)
        for (std::size_t i = 0u; i < iAfterMarking.size(); ++i)
            iAfterMarking[i].second(*iAfterMarking[i].first, t);
        for (auto const& r : roots())
            if (r.second != nullptr)
                r.second(t);
        drain(t);
        iPendingEphemerons.clear();
        iAfterMarking.clear();
        sweep();
        ++iCollections;
        triggers();
        iCollecting = false;
    }

    void collector::scan_stacks()
    {
        // (the running stack's live part, and the segments of the stacks that the running code was resumed (or called) from: a stack's
        // live part (from its innermost segment) is scanned once)
        struct range
        {
            void const* low;
            void const* high;
        };
        std::vector<range> ranges;
        ranges.push_back(range{ stack_pointer(), stack_base() });
        for (auto const* s = tSegments; s != nullptr; s = s->previous)
            if (s->high != nullptr)
            {
                auto existing = std::find_if(ranges.begin(), ranges.end(), [&](range const& r) { return r.high == s->high; });
                if (existing == ranges.end())
                    ranges.push_back(range{ s->low, s->high });
                else if (s->low < existing->low)
                    existing->low = s->low;
            }
        for (auto const& r : ranges)
            if (r.low < r.high)
                conservative(r.low, r.high);
    }

    void collector::free_cell(cell* aCell, std::uint32_t aHandle)
    {
        (void)aHandle;
        auto const size = iMemory.size_of(aCell);
        // (a plain object that owns nothing outside its cell (its properties' values in it): nothing to destroy)
        if (!(aCell->cellKind == KindObject && static_cast<object*>(aCell)->properties.owns_nothing() &&
            static_cast<object*>(aCell)->extra_if() == nullptr))
            aCell->destroy();
        auto* const memory = reinterpret_cast<std::byte*>(aCell);
        if (iQuarantine)
            std::memset(memory, 0xDB, size);
        aCell->cellKind = KindNone;
        iMemory.release(memory, !iQuarantine);
    }

    void collector::sweep()
    {
        // (large cells now; the pages of small cells as their cells are allocated (see cell_memory::begin_sweeping))
        std::size_t freed = 0u;
        iMemory.for_each_large_descending([&](std::byte* aCell)
        {
            auto* const c = reinterpret_cast<cell*>(aCell);
            if (c->cellKind == KindNone)
                return;     // (not made yet)
            if (c->marked != 0u)
                c->marked = 0u;
            else
            {
                free_cell(c, c->handle());
                ++freed;
            }
        });
        iMemory.begin_sweeping();
        iLiveBytes = iMarkedBytes;
        if (iVerbose != 0u)
            std::fprintf(stderr, "[gc %llu: %zu live (%llu KB), %zu large freed]\n", static_cast<unsigned long long>(iCollections), iMarked,
                static_cast<unsigned long long>(iMarkedBytes / 1024u), freed);
    }

    namespace
    {
        // (a cell whose destruction does nothing (it owns no storage outside its cell): a plain object's, or an array's, whose 
        // properties' (and elements') storage is in its cell (or none))
        template <typename Raw>
        bool owns_nothing(cell& aCell, Raw const& aRaw)
        {
            bool const isObject = aCell.cellKind == KindObject;
            bool const isArray = aCell.cellKind == KindArray;
            if (isObject)
                return static_cast<object&>(aCell).properties.owns_nothing(aRaw) && static_cast<object&>(aCell).extra_if() == nullptr;
            // (a string whose code units are in its cell (or not its own: a slice's, a rope's))
            if (aCell.type == cell_type::String)
                return !static_cast<string&>(aCell).owned;
            if (isArray)
            {
                auto& a = static_cast<array_object&>(aCell);
                return a.properties.owns_nothing(aRaw) && a.extra_if() == nullptr && (a.elements.capacity() == 0u || !aRaw(a.elements.data()));
            }
            return false;
        }
    }

    void collector::added(cell& aCell)
    {
        // (a cell whose destruction does something (it owns storage outside its cell): destroyed when it dies (see sweep_page); a plain
        // object or an array that comes to own such storage later: see note_owner)
        auto const raw = [this](void const* aMemory) { return iMemory.raw(aMemory); };
        bool owns = true;
        if (aCell.type == cell_type::String)
            owns = static_cast<string&>(aCell).owned;
        else if (aCell.type == cell_type::Object)
            owns = !owns_nothing(aCell, raw);
        if (owns)
            iMemory.finalize(&aCell);
    }

    void note_owner(void const* aMember) noexcept
    {
        // (a cell's member that has storage outside its cell (e.g. a property table's values): the cell is destroyed when it dies)
        heap* h = nullptr;
#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__) && !defined(_WIN32)
        if (auto* const sole = gSoleIsolate.isolate.load(std::memory_order_acquire); sole != nullptr && gSoleIsolate.threadPointer == __builtin_thread_pointer())
            h = sole;
#endif
        if (h == nullptr)
            h = tHeap;
        if (h == nullptr || !h->has_collector())
            return;
        auto& memory = h->the_collector().memory();
        auto const address = reinterpret_cast<std::uintptr_t>(aMember);
        if (address < memory.begin() || address >= memory.end())
            return;
        if (auto const* const slot = memory.slot_at(address); slot != nullptr)
            memory.finalize(slot);
    }

    void collector::sweep_page(std::size_t aPage)
    {
        // (its dead cells freed (from its bits: only those whose destruction does something are destroyed, and their handles cleared); 
        // its live cells unmarked; its free slots (free, or not used yet) in runs, from which cells are allocated (see 
        // cell_memory::allocate))
        std::byte* start;
        std::uint32_t slotSize;
        iMemory.page_slots(aPage, start, slotSize);
        auto const startOffset = static_cast<std::uint64_t>(region_offset(start));
        auto const count = PageSize / slotSize;
        auto const words = (count + 63u) / 64u;
        auto& b = iMemory.bits(aPage);
        auto& tRuns = iSweptRuns;   // (the collector's: a thread_local's access is not cheap (the runtime is a module loaded at run time))
        tRuns.clear();
        bool live = false;
        auto const raw = [this](void const* aMemory) { return iMemory.raw(aMemory); };  // (region_raw: without finding the collector)
        auto const destroy = [&](std::size_t aIndex)
        {
            auto* const slot = start + aIndex * slotSize;
            auto* const c = reinterpret_cast<cell*>(slot);
            // (storage within its own slot is not raw: not looked up)
            auto const rawOutside = [&](void const* aMemory)
            {
                auto const* const m = static_cast<std::byte const*>(aMemory);
                return !(m >= slot && m < slot + slotSize) && raw(aMemory);
            };
            if (iQuarantine)
            {
                free_cell(c, c->handle());
                return;
            }
            if (!owns_nothing(*c, rawOutside))
                c->destroy();
            c->cellKind = KindNone;
        };
        for (std::size_t w = 0u; w < words; ++w)
        {
            auto const marked = b.marked[w];
            auto const dead = b.allocated[w] & ~marked;
            // (dead: destroyed if their destruction does something (all of them, while testing))
            for (auto f = iQuarantine || iCheck ? dead : dead & b.finalized[w]; f != 0u; f &= f - 1u)
            {
                auto const i = w * 64u + static_cast<std::size_t>(std::countr_zero(f));
                if (iCheck && !iQuarantine && (b.finalized[w] >> (i % 64u) & 1u) == 0u)
                {
                    // (testing: a dead cell that is not destroyed must own nothing)
                    auto* const slot = start + i * slotSize;
                    auto const rawOutside = [&](void const* aMemory)
                    {
                        auto const* const m = static_cast<std::byte const*>(aMemory);
                        return !(m >= slot && m < slot + slotSize) && raw(aMemory);
                    };
                    if (!owns_nothing(*reinterpret_cast<cell*>(slot), rawOutside))
                    {
                        std::fprintf(stderr, "JavaScript runtime: a dead cell (%s) owns storage, but is not to be destroyed\n", reinterpret_cast<cell*>(slot)->ops().name);
                        std::abort();
                    }
                    continue;
                }
                destroy(i);
            }
            b.finalized[w] &= ~dead;
            // (live: unmarked)
            for (auto m = marked; m != 0u; m &= m - 1u)
            {
                auto const i = w * 64u + static_cast<std::size_t>(std::countr_zero(m));
                reinterpret_cast<cell*>(start + i * slotSize)->marked = 0u;
            }
            live = live || marked != 0u;
            // (while testing (quarantine) the dead are not slots to allocate from: no runs (see below))
            b.allocated[w] = marked;
            b.marked[w] = 0u;
        }
        // (its runs: its slots that are not allocated)
        if (!iQuarantine)
        {
            std::size_t i = 0u;
            while (i < count)
            {
                // (the next free slot)
                auto const w = i / 64u;
                auto const freeBits = ~b.allocated[w] & (~std::uint64_t{ 0u } << (i % 64u));
                if (freeBits == 0u)
                {
                    i = (w + 1u) * 64u;
                    continue;
                }
                auto const first = w * 64u + static_cast<std::size_t>(std::countr_zero(freeBits));
                if (first >= count)
                    break;
                // (the next allocated slot after it)
                auto j = first;
                for (;;)
                {
                    auto const v = j / 64u;
                    if (v >= words)
                    {
                        j = count;
                        break;
                    }
                    auto const usedBits = b.allocated[v] & (~std::uint64_t{ 0u } << (j % 64u));
                    if (usedBits != 0u)
                    {
                        j = v * 64u + static_cast<std::size_t>(std::countr_zero(usedBits));
                        break;
                    }
                    j = (v + 1u) * 64u;
                }
                j = std::min<std::size_t>(j, count);
                tRuns.emplace_back(startOffset + first * slotSize, startOffset + j * slotSize);
                i = j;
            }
        }
        // (a page that has no live cells: not swept again until it has cells (its slots are not runs: it is an empty page))
        if (!live && !iQuarantine)
        {
            iMemory.empty(aPage);
            return;
        }
        iMemory.add_runs(slotSize, tRuns);
    }

    // --- rooted memory

    void* root_allocate(std::size_t aBytes)
    {
        auto& blocks = root_blocks();
        auto* const b = static_cast<root_block*>(std::malloc(sizeof(root_block) + aBytes));
        if (b == nullptr)
            throw std::bad_alloc{};
        b->size = aBytes;
        b->previous = &blocks;
        b->next = blocks.next;
        blocks.next->previous = b;
        blocks.next = b;
        return b + 1;
    }

    void root_deallocate(void* aMemory) noexcept
    {
        if (aMemory == nullptr)
            return;
        auto* const b = static_cast<root_block*>(aMemory) - 1;
        b->previous->next = b->next;
        b->next->previous = b->previous;
        std::free(b);
    }

    // --- stacks

    stack_segment*& stack_segments()
    {
        return tSegments;
    }

    void const* stack_base()
    {
#if defined(_WIN32)
        return reinterpret_cast<NT_TIB const*>(::NtCurrentTeb())->StackBase;
#elif defined(__linux__)
        if (tStackBase == nullptr)
        {
            pthread_attr_t attributes;
            if (::pthread_getattr_np(::pthread_self(), &attributes) == 0)
            {
                void* address = nullptr;
                std::size_t size = 0u;
                if (::pthread_attr_getstack(&attributes, &address, &size) == 0)
                    tStackBase = static_cast<std::byte const*>(address) + size;
                ::pthread_attr_destroy(&attributes);
            }
        }
        return tStackBase;
#else
        return tStackBase;  // (unknown: no collection)
#endif
    }

    void set_stack_base(void const* aBase)
    {
#if defined(_WIN32)
        (void)aBase;
#else
        tStackBase = aBase;
#endif
    }

#if defined(_MSC_VER)
    __declspec(noinline)
#else
    [[gnu::noinline]]
#endif
    void const* stack_pointer()
    {
        char volatile marker = 0;
        void const* volatile here = const_cast<char const*>(&marker);
        return here;
    }

    // --- the JavaScript exceptions that exist (their values are roots)

    namespace
    {
        thread_local js_exception* sExceptions = nullptr;     // (the thread's: its isolate's)

        root_tracer const sExceptionRoots{ [](tracer& aTracer)
        {
            for (auto const* e = sExceptions; e != nullptr; e = e->next)
                aTracer.mark(e->thrown);
        } };
    }

    js_exception::js_exception(value aThrown) : thrown{ aThrown }, previous{ nullptr }, next{ sExceptions }
    {
        if (sExceptions != nullptr)
            sExceptions->previous = this;
        sExceptions = this;
    }

    js_exception::js_exception(js_exception const& aOther) : js_exception{ aOther.thrown }
    {
    }

    js_exception& js_exception::operator=(js_exception const& aOther)
    {
        thrown = aOther.thrown;
        return *this;
    }

    js_exception::~js_exception()
    {
        if (previous != nullptr)
            previous->next = next;
        else
            sExceptions = next;
        if (next != nullptr)
            next->previous = previous;
    }

    // --- WeakRef's kept objects

    namespace
    {
        value_list& kept_objects()
        {
            static isolate_local<value_list> sKept;
            return *sKept;
        }
    }

    void keep_during_job(value aValue)
    {
        kept_objects().push_back(aValue);
    }

    void clear_kept_objects()
    {
        // (its memory is freed: a rooted block's words are roots, beyond the vector's size too)
        if (!kept_objects().empty())
            value_list{}.swap(kept_objects());
    }

    // --- the traces of the cells of js.hpp

    void string::do_trace(tracer& aTracer)
    {
        aTracer.mark(left);
        aTracer.mark(right);
    }

    void symbol::do_trace(tracer& aTracer)
    {
        aTracer.mark(description);
    }

    void object::do_trace(tracer& aTracer)
    {
        aTracer.mark(properties.proto());
        properties.trace(aTracer);
        auto const* const extra = extra_if();
        if (extra == nullptr)
            return;
        if (cls == object_class::WeakRef)
        {
            // (a WeakRef: its target is weak (cleared when it dies))
            if (extra->internal != Undefined)
                aTracer.after_marking(*this, [](cell& aCell, tracer& aTracer)
                {
                    auto& o = static_cast<object&>(aCell);
                    if (!aTracer.alive(o.internal()))
                        o.internal() = Undefined;
                });
        }
        else
            aTracer.mark(extra->internal);
        for (auto const& [name, element] : extra->privateElements)
        {
            aTracer.mark(name);
            aTracer.mark(element);
        }
    }

    void array_object::do_trace(tracer& aTracer)
    {
        object::do_trace(aTracer);
        aTracer.mark(elements);
    }

    void function_object::do_trace(tracer& aTracer)
    {
        object::do_trace(aTracer);
        aTracer.mark(realmGlobal);
        aTracer.mark(slots);
        aTracer.mark(environment);
        aTracer.mark(homeObject);
        aTracer.mark(fields);
        aTracer.mark(sourceText);
        aTracer.mark(lexicalThis);
        aTracer.mark(lexicalNewTarget);
        aTracer.mark(lexicalHome);
        aTracer.mark(lexicalCallee);
        aTracer.mark(lastConstructed);
        aTracer.mark(boundTarget);
        aTracer.mark(boundThis);
        aTracer.mark(boundArguments);
    }

    void environment::do_trace(tracer& aTracer)
    {
        aTracer.mark(parent);
        aTracer.mark(slots);
        aTracer.mark(withObject);
        aTracer.mark(names);
    }

    // --- the roots of api.cpp (the pending exception and the extra arguments stack)

    namespace
    {
        root_tracer const sApiRoots{ [](tracer& aTracer)
        {
            aTracer.mark(pending_exception());
            auto& extra = extra_arguments();
            aTracer.mark(std::span<value const>{ extra.data(), extra.size() });
        } };
    }
}
