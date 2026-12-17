#include <bit>
#include <Langulus/Allocator.hpp>

static_assert(LANGULUS_SAFE() == 0, "Disable Langulus safe mode for allocator comparisons");

#ifndef ABCMALLOC_DISABLE
   #error "Compile with ABCMALLOC_DISABLE to avoid overriding the system allocator"
#endif

#include <fibmalloc.hpp>
#include <mimalloc.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>
#include <unistd.h>

namespace {
   using Clock = std::chrono::steady_clock;
   constexpr size_t BatchSize = 1024;
   constexpr size_t LiveBudget = 32 * 1024 * 1024;
   constexpr size_t MaxSize = 16 * 1024 * 1024;
   constexpr size_t MaxColdBlocks = 32768;
   constexpr size_t Pairs = 262144;
   constexpr size_t LargeSampleBytes = 1024 * 1024 * 1024;
   constexpr size_t Samples = 7;

   struct Block {
      void* handle;
      volatile unsigned char* data;
   };

   [[noreturn]] void Fail(const char* message) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(EXIT_FAILURE);
   }

   void CheckBlock(Block block) {
      if (!block.data)
         Fail("Allocation failed");
      if (reinterpret_cast<std::uintptr_t>(block.data) % 16)
         Fail("Allocation is not 16-byte aligned");
   }

   struct Fractalloc {
      inline static Langulus::RTTI::DMeta type;

      static void Init() { type = Langulus::MetaDataOf<unsigned char>(); }
      static Block Allocate(size_t size) {
         auto* entry = Langulus::Allocator::Allocate(type, Langulus::pot_t{size});
         if (!entry)
            Fail("Fractalloc allocation failed");
         return {entry, entry->GetBlockStart()};
      }
      static void Free(Block block) {
         Langulus::Allocator::Deallocate(static_cast<Langulus::Allocation*>(block.handle));
      }
      static void Finish() {
         if (Langulus::Allocator::CollectGarbage())
            Fail("Fractalloc still has live allocations");
      }
   };

   struct Mimalloc {
      static void Init() {}
      static Block Allocate(size_t size) {
         auto* memory = static_cast<unsigned char*>(mi_malloc(size));
         return {memory, memory};
      }
      static void Free(Block block) { mi_free(block.handle); }
      static void Finish() {}
   };

   struct Fibmalloc {
      static void Init() {}
      static Block Allocate(size_t size) {
         auto* memory = abc::alloc(size);
         return {memory, memory};
      }
      static void Free(Block block) { abc::dealloc(block.handle); }
      static void Finish() {}
   };

   struct SystemMalloc {
      static void Init() {}
      static Block Allocate(size_t size) {
         auto* memory = static_cast<unsigned char*>(std::malloc(size));
         return {memory, memory};
      }
      static void Free(Block block) { std::free(block.handle); }
      static void Finish() {}
   };

   template<class Allocator>
   void Exercise(size_t size, size_t pairs, bool batch) {
      std::array<Block, BatchSize> blocks;
      const size_t count = batch ? std::min(BatchSize, LiveBudget / size) : 1;
      for (size_t completed = 0; completed < pairs; completed += count) {
         for (size_t i = 0; i < count; ++i) {
            blocks[i] = Allocator::Allocate(size);
            CheckBlock(blocks[i]);
            blocks[i].data[0] = static_cast<unsigned char>(i ^ 0x5a);
            blocks[i].data[size - 1] = static_cast<unsigned char>((i >> 8) ^ 0xa5);
         }
         for (size_t i = 0; i < count; ++i) {
            const size_t index = (i * 397) & (count - 1);
            auto block = blocks[index];
            if (block.data[0] != static_cast<unsigned char>(index ^ 0x5a) ||
                block.data[size - 1] != static_cast<unsigned char>((index >> 8) ^ 0xa5))
               Fail("Allocation contents were corrupted");
            Allocator::Free(block);
         }
      }
   }

   template<class Allocator>
   void Run(const char* name, size_t size, bool batch) {
      Allocator::Init();
      const bool large = size > 65536;
      const size_t pairs = large ? LargeSampleBytes / size : Pairs;
      Exercise<Allocator>(size, large ? pairs / 8 : 8192, batch);
      std::array<double, Samples> timings;
      for (auto& timing : timings) {
         const auto start = Clock::now();
         Exercise<Allocator>(size, pairs, batch);
         timing = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / pairs;
      }
      Allocator::Finish();
      std::printf("%s,%zu,%s", name, size, batch ? "batch" : "pair");
      for (double timing : timings)
         std::printf(",%.2f", timing);
      std::sort(timings.begin(), timings.end());
      std::printf(",%.2f\n", timings[Samples / 2]);
   }

   size_t ResidentKiB() {
      auto* status = std::fopen("/proc/self/status", "r");
      if (!status)
         Fail("Cannot open /proc/self/status");

      char line[256];
      size_t rss;
      while (std::fgets(line, sizeof(line), status)) {
         if (std::sscanf(line, "VmRSS: %zu kB", &rss) == 1) {
            std::fclose(status);
            return rss;
         }
      }

      std::fclose(status);
      Fail("VmRSS is missing from /proc/self/status");
   }

   void TouchPages(Block block, size_t size, size_t pageSize) {
      block.data[0] = 0x5a;
      const auto address = reinterpret_cast<std::uintptr_t>(block.data);
      for (size_t offset = pageSize - address % pageSize; offset < size; offset += pageSize)
         block.data[offset] = 0x5a;
   }

   template<class Allocator>
   void RunCold(const char* name, size_t size, bool fresh) {
      const auto count = std::min(MaxColdBlocks, LiveBudget / size);
      const auto liveBytes = count * size;
      const auto systemPageSize = ::sysconf(_SC_PAGESIZE);
      if (systemPageSize <= 0)
         Fail("Cannot determine page size");
      const auto pageSize = static_cast<size_t>(systemPageSize);

      Allocator::Init();
      std::vector<Block> blocks(count);
      const auto fill = [&](size_t index, size_t bytes) {
         blocks[index] = Allocator::Allocate(bytes);
         CheckBlock(blocks[index]);
         TouchPages(blocks[index], bytes, pageSize);
      };

      struct Phase {
         const char* name;
         size_t bytes;
         size_t rss;
         double milliseconds;
      };
      std::array<Phase, 5> phases;
      size_t phaseCount = 0;
      const auto sample = [&](const char* phase, size_t bytes, Clock::time_point start) {
         const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
         phases[phaseCount++] = {phase, bytes, ResidentKiB(), elapsed};
      };
      sample("baseline", 0, Clock::now());

      auto start = Clock::now();
      if (fresh) {
         for (size_t i = 0; i < count; i += 4) {
            fill(i, size);
            fill(i + 1, 2 * size);
            fill(i + 2, size);
         }
         sample("fill", liveBytes, start);
      }
      else {
         for (size_t i = 0; i < count; ++i)
            fill(i, size);
         sample("fill", liveBytes, start);

         start = Clock::now();
         for (size_t i = 1; i < count; i += 2) {
            Allocator::Free(blocks[i]);
            blocks[i] = {};
         }
         sample("holes", liveBytes / 2, start);

         start = Clock::now();
         for (size_t i = 1; i < count; i += 4)
            fill(i, 2 * size);
         sample("refill", liveBytes, start);
      }

      start = Clock::now();
      for (auto block : blocks) {
         if (block.data)
            Allocator::Free(block);
      }
      sample("release", 0, start);
      Allocator::Finish();

      for (size_t i = 0; i < phaseCount; ++i) {
         const auto& phase = phases[i];
         std::printf("%s,%zu,%s,%s,%zu,%zu,%.3f\n",
            name, size, fresh ? "fresh" : "refill", phase.name, phase.bytes, phase.rss, phase.milliseconds);
      }
   }

   template<class Allocator>
   void Dispatch(const char* name, size_t size, std::string_view workload) {
      if (workload == "fresh" || workload == "refill")
         RunCold<Allocator>(name, size, workload == "fresh");
      else
         Run<Allocator>(name, size, workload == "batch");
   }
}

int main(int argc, char** argv) {
   if (argc != 4)
      Fail("Usage: allocator-comparison fractalloc|mimalloc|fibmalloc|malloc BYTES pair|batch|refill|fresh");

   const std::string_view bytes = argv[2];
   size_t size = 0;
   const auto [end, error] = std::from_chars(bytes.data(), bytes.data() + bytes.size(), size);
   if (error != std::errc{} || end != bytes.data() + bytes.size() ||
       !std::has_single_bit(size) || size < 16 || size > MaxSize)
      Fail("BYTES must be a power of two from 16 to 16777216");

   const std::string_view workload = argv[3];
   if (workload == "fresh" || workload == "refill") {
      if (LiveBudget / size < 4)
         Fail("refill and fresh require BYTES at most 8388608");
   }
   else if (workload != "pair" && workload != "batch")
      Fail("Unknown workload; use pair, batch, refill, or fresh");

   if (std::strcmp(argv[1], "fractalloc") == 0)
      Dispatch<Fractalloc>(argv[1], size, workload);
   else if (std::strcmp(argv[1], "mimalloc") == 0)
      Dispatch<Mimalloc>(argv[1], size, workload);
   else if (std::strcmp(argv[1], "fibmalloc") == 0)
      Dispatch<Fibmalloc>(argv[1], size, workload);
   else if (std::strcmp(argv[1], "malloc") == 0)
      Dispatch<SystemMalloc>(argv[1], size, workload);
   else
      Fail("Unknown allocator");
}
