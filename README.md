# Fractalloc

Fractalloc is Langulus' tunable, reflection-aware memory manager. It pools
allocations for reuse, prioritizing allocation speed over memory usage. The
current project requires C++26.

> [!WARNING]
> **The managed allocator is not thread-safe.** Its pool registries, pools and
> allocation reference counts are shared and unsynchronized. Use it from one
> thread, or externally serialize all access, including allocation,
> deallocation, lookup, reference-count changes and garbage collection.
> Micromanaging threads is intentionally left out of the scope of this project, as Langulus does only macromanagement.
> This is not the job of the allocator.

## Features

- **Reusable pools:** allocation entries are recycled; unused pools can be
  released explicitly with `Allocator::CollectGarbage()`.
- **Small-allocation fast path:** requests up to 256 bytes use size-class
  pools, linear descriptor/data slots and a cached active-pool head. Freed
  slots are recycled, and an empty fixed-size pool resets without generic
  distribution or trimming work. Ordinary cache hits skip packed-entry
  budget checks, and fixed-size pools derive used bytes from their live
  slot count rather than tracking a separate byte total.
- **Type-aware allocation:** reflected metadata supplies alignment, minimum
  allocation and pool policy. Pool chains can be shared, grouped by size or
  dedicated to a type.
- **Allocation tracking:** allocation descriptors track size and references.
  `Find` locates a live allocation containing an address; `CheckAuthority`
  checks whether an address belongs to a managed pool, even if its entry has
  been freed.
- **Packed pointers:** configurable pool, entry and offset bit budgets can
  represent pointers more compactly. This requires managed memory and managed
  reflection; allocations can fail when the configured budget is exhausted.
- **Optional diagnostics:** enable `LANGULUS_OPTION_MEMORY_STATISTICS` for
  allocation and pool statistics, state comparisons and integrity checks.
- **Fallback mode:** with `LANGULUS_OPTION_MANAGED_MEMORY` disabled, the
  unmanaged allocator uses aligned system allocations instead of pools.

## Basic usage

With `LANGULUS_OPTION_MANAGED_MEMORY` enabled:

```cpp
#include <Langulus/Allocator.hpp>

int main() {
   const auto type = Langulus::MetaDataOf<unsigned char>();
   auto* entry = Langulus::Allocator::Allocate(type, Langulus::pot_t{64u});
   if (!entry)
      return 1;

   auto* bytes = entry->GetBlockStart();
   bytes[0] = 42;
   Langulus::Allocator::Deallocate(entry);
}
```

The managed API uses a power-of-two byte count and returns an allocation
descriptor, not a `malloc` pointer. It does not construct or destroy objects.
`Reallocate` does not copy data or release the previous entry when it returns
a different one; the caller must handle both. Pair allocations with the
matching Fractalloc deallocator.

Meta data is entirely optional - you can safely call `Allocator::Allocate` with just `{}` as type.
Pooling by type and size won't work, but pooling will still be utilized by the fallback pool chain.

## Allocator comparison

The following is a narrow, single-threaded microbenchmark, **not a general
allocator ranking**. It compares the allocator against
[mimalloc](https://github.com/microsoft/mimalloc) 3.2.8 and
[fibmalloc](https://github.com/rfgplk/fibmalloc) at `469e8522e92e`.

Measured on 2026-12-17 on an Intel Core i7-8700, Ubuntu 24.04, Clang
21.1.8 and glibc 2.35. Fractalloc used managed memory, reflection, and logging on
and safety checks and memory statistics off. Alignment was 16 bytes. mimalloc was
v3.2.8 (commit `7b7fca4`); fibmalloc used commit `469e852`. All three used
optimized `-O3` builds; neither external allocator replaced the system
allocator.

| Bytes | Workload | Fractalloc | mimalloc | fibmalloc |
|---:|:---|---:|---:|---:|
| 64 | immediate | 11.65 | 5.72 | 16.73 |
| 64 | batch | 12.62 | 8.21 | 23.27 |
| 4096 | immediate | 16.70 | 20.66 | 18.78 |
| 4096 | batch | 29.73 | 172.15 | 79.30 |

Values are **nanoseconds per allocation/free pair**: the median of five
independent process medians, each from seven samples of 262,144 pairs after
8,192 warm-up pairs. Immediate pairs free each block before the next
allocation; batches keep 1,024 blocks live and free them in a fixed
permutation. Each allocation is checked for 16-byte alignment, and its first
and last bytes are written and checked. Timings include these checks and, for
Fractalloc, descriptor-to-data lookup; they exclude initialization and final
garbage collection. Each round ran all 12 cases in randomized order.

The host was not isolated or CPU-pinned. Across the five process medians,
Fractalloc's 64-byte batch results ranged from 12.48 to 13.35 ns/pair; the
64-byte immediate mimalloc results ranged from 5.58 to 5.77 ns/pair. Fibmalloc's
4096-byte batch results ranged from 78.32 to 80.27 ns/pair. These warm
measurements do not capture allocator startup, memory use, or contention.
Fractalloc's lack of thread safety precludes a comparable unsynchronized
multithreaded test.

### Expanded workloads

The harness includes a size sweep and a matched refill experiment.
These compare the same three allocators with a fourth control, `malloc`,
which calls the host's ordinary `malloc`/`free` (glibc 2.35 here). They remain
single-threaded and do not replicate fibmalloc's aligned-allocation or
hardware-counter tests.

- **`pair` / `batch`:** accept any power-of-two request from 16 B through
  16 MiB. A batch keeps up to 1,024 blocks or 32 MiB of requested payload live,
  whichever comes first. Through 64 KiB the sample and warm-up counts are
  unchanged. Above 64 KiB each sample requests 1 GiB cumulatively and warms up
  with one eighth as many pairs. Only the first and last bytes are touched,
  so these timings do not measure writing the full payload.
- **`refill`:** start without a warm-up, fill up to 32 MiB or 32,768 blocks,
  then free alternating blocks and replace every two holes with one
  request of twice the original size. The final live payload is unchanged.
- **`fresh`:** in a separate process, allocate the same final size mix
  directly, with no preceding frees. Both cold modes accept sizes through
  8 MiB so the initial block count is at least four. They write one byte
  on every page intersecting each request.

Cold modes report whole-process RSS (`VmRSS` in KiB) and elapsed wall time
for each phase. RSS includes allocator backing, runtime, and harness
storage, so it is not a direct measure of allocator-internal fragmentation.
For a refill comparison, subtract each process's own baseline RSS before
comparing `refill`'s final mix with `fresh`'s `fill` phase. `release` reports
residency after freeing the blocks but before explicit garbage collection.

#### Size sweep results

Same host, compiler, and allocator revisions as above. Each timing is the
median of three independent process medians, in ns per allocation/free pair.
All four providers ran in randomized order within each round. The executable's
`malloc` and `free` bindings to glibc were verified before timing.

| Bytes | Fractalloc pair | mimalloc pair | fibmalloc pair | malloc pair | Fractalloc batch | mimalloc batch | fibmalloc batch | malloc batch |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 16 | 11.92 | 5.65 | 17.40 | 12.04 | 12.32 | 5.32 | 23.49 | 15.37 |
| 32 | 12.09 | 5.69 | 17.45 | 12.11 | 12.52 | 5.72 | 22.93 | 15.56 |
| 64 | 11.87 | 5.83 | 17.39 | 12.07 | 12.68 | 8.48 | 23.24 | 15.81 |
| 128 | 11.94 | 6.17 | 17.38 | 12.02 | 12.60 | 11.12 | 23.87 | 26.94 |
| 256 | 11.94 | 6.97 | 17.58 | 12.02 | 13.01 | 18.19 | 26.31 | 28.21 |
| 512 | 16.44 | 7.55 | 17.38 | 12.10 | 25.39 | 32.73 | 34.32 | 31.12 |
| 1024 | 16.40 | 9.39 | 17.39 | 11.99 | 24.76 | 59.36 | 30.86 | 77.08 |
| 2048 | 16.54 | 21.21 | 17.38 | 22.83 | 27.55 | 100.18 | 35.77 | 1951.05 |
| 4096 | 16.79 | 21.31 | 19.06 | 21.87 | 29.82 | 167.30 | 84.04 | 3928.63 |
| 8192 | 16.54 | 21.36 | 19.10 | 21.90 | 44.84 | 322.41 | 104.22 | 4226.23 |
| 16384 | 16.55 | 21.32 | 19.14 | 22.17 | 45.57 | 126.63 | 119.93 | 4707.03 |
| 32768 | 16.50 | 21.16 | 19.00 | 22.31 | 46.89 | 194.21 | 5915.71 | 5425.24 |
| 65536 | 16.48 | 21.19 | 19.14 | 24.63 | 31.74 | 311.33 | 42566.14 | 6518.39 |
| 131072 | 16.66 | 21.20 | 19.06 | 22.66 | 32.41 | 103.93 | 30626.70 | 8044.74 |
| 262144 | 16.70 | 21.14 | 19.14 | 22.75 | 31.81 | 159.38 | 185693.80 | 11886.65 |
| 524288 | 16.89 | 21.34 | 26.27 | 23.19 | 31.59 | 302.59 | 22550.39 | 14408.50 |
| 1048576 | 17.29 | 1764.75 | 26.46 | 23.83 | 28.22 | 1782.81 | 22262.60 | 19723.73 |
| 2097152 | 18.16 | 1774.22 | 27.34 | 24.02 | 33.01 | 1796.09 | 21952.34 | 28854.30 |
| 4194304 | 19.53 | 1818.75 | 29.30 | 25.39 | 34.77 | 1833.98 | 28811.33 | 31651.56 |
| 8388608 | 22.66 | 1844.53 | 32.03 | 28.91 | 30.47 | 1876.56 | 29621.09 | 32696.09 |
| 16777216 | 28.12 | 1909.38 | 37.50 | 34.38 | 31.25 | 1968.75 | 20295.31 | 32373.44 |

#### Cold fill and refill results

Example: 4 KiB base requests and 32 MiB of live payload at each fill
endpoint. Times and baseline-subtracted RSS growth are medians of three
independent processes per workload.

| Allocator | Initial fill (ms) | Initial RSS growth (MiB) | Refilled mix RSS growth (MiB) | Fresh mix RSS growth (MiB) |
|:---|---:|---:|---:|---:|
| Fractalloc | 57.05 | 63.16 | 86.18 | 86.16 |
| mimalloc | 31.48 | 34.41 | 51.58 | 34.50 |
| fibmalloc | 34.98 | 37.98 | 59.60 | 38.26 |
| malloc (glibc) | 30.16 | 32.17 | 48.19 | 32.14 |

Fractalloc and the `malloc` control are close on immediate 64 B requests.
The control's 4 KiB batch is much slower on this host, while its 4 KiB cold
fill is faster and uses less resident memory. These timings are specific to
the workload and WSL 1 environment. The large-size warm timings measure reuse
with only two bytes touched per block, not page-touch throughput or the cost
of bringing fresh memory into use.

<details>
<summary>Reproducing</summary>

On Linux, obtain mimalloc 3.2.8 and prepare fibmalloc's standalone headers at
the revision above, including its pinned micron dependency, as described in
their repositories. The comparison source is
[`benchmark/AllocatorComparison.cpp`](benchmark/AllocatorComparison.cpp).
The benchmark requires `LANGULUS_SAFE() == 0`. Leave `LANGULUS_OPTION_SAFE_MODE`
and `LANGULUS_ASSERTION_LEVEL` undefined for every translation unit, including
the allocator sources. `-DNDEBUG` alone does not disable Langulus safe mode.
Run without allocator interposition (for example, do not preload an allocator
via `LD_PRELOAD`) so the `malloc` control measures the host allocator.
From the Langulus SDK root, with the existing `external/fmt-src` checkout:

```sh
set -o pipefail
export MIMALLOC_ROOT=/path/to/mimalloc
export FIBMALLOC_INCLUDE=/path/to/fibmalloc/.build/standalone/include
export WORK=/path/to/benchmark-work
mkdir -p "$WORK"

clang-21 -std=c17 -O3 -DNDEBUG -DMI_STATIC_LIB -DMI_DEBUG=0 \
  -I"$MIMALLOC_ROOT/include" -c "$MIMALLOC_ROOT/src/static.c" -o "$WORK/mimalloc.o"

clang++-21 -std=c++26 -O3 -DNDEBUG -include bit \
  -DABCMALLOC_DISABLE -DFMT_HEADER_ONLY -DLANGULUS_STATIC \
  -DLANGULUS_OPTION_MANAGED_MEMORY -DLANGULUS_OPTION_MANAGED_REFLECTION \
  -DLANGULUS_OPTION_LOGGING -DLANGULUS_ALIGNMENT=16 \
  -DLANGULUS_FPU=32 -DLANGULUS_HASHSIZE=32 \
  -Iframework/Fractalloc/include -Iframework/RTTI/include \
  -Iframework/CT/include -Iframework/Core/include -Iframework/Logger/include \
  -Iexternal/fmt-src/include -I"$FIBMALLOC_INCLUDE" -I"$MIMALLOC_ROOT/include" \
  framework/Fractalloc/source/Allocator.cpp framework/Fractalloc/source/Pool.cpp \
  framework/RTTI/source/DefinitionData.cpp framework/RTTI/source/Registry.cpp \
  framework/RTTI/source/Boundary.cpp framework/Logger/source/Logger.cpp \
  framework/Logger/source/HTML.cpp framework/Logger/source/TXT.cpp \
  framework/Fractalloc/benchmark/AllocatorComparison.cpp "$WORK/mimalloc.o" \
  -pthread -ldl -o "$WORK/allocator-comparison"

# Run all warm cases in randomized order, in separate processes.
for round in 1 2 3; do
  for ((size=16; size<=16777216; size*=2)); do
    for workload in pair batch; do
      for allocator in fractalloc mimalloc fibmalloc malloc; do
        printf '%s %s %s\n' "$allocator" "$size" "$workload"
      done
    done
  done | shuf | while read -r allocator size workload; do
    "$WORK/allocator-comparison" "$allocator" "$size" "$workload" || exit 1
  done || exit 1
done > "$WORK/warm.csv"

# Gather independent cold histories at representative sizes.
for round in 1 2 3; do
  for size in 64 4096 65536; do
    for allocator in fractalloc mimalloc fibmalloc malloc; do
      for workload in refill fresh; do
        printf '%s %s %s\n' "$allocator" "$size" "$workload"
      done
    done
  done | shuf | while read -r allocator size workload; do
    "$WORK/allocator-comparison" "$allocator" "$size" "$workload" || exit 1
  done || exit 1
done > "$WORK/cold.csv"
```

Warm CSV rows are `allocator,bytes,workload,sample_1,...,sample_7,median`, in
ns per allocation/free pair. Cold rows are
`allocator,bytes,workload,phase,live_bytes,rss_kib,elapsed_ms`. These are Linux
measurements; the comparison above was not run natively on Windows.

</details>
