/* Returns free memory to the operating system.

   The allocator of glibc has a pool of memory (an arena) for nearly every
   thread, and keeps the memory that is freed in the middle of a pool.  The
   threads of WARP allocate and free the columns and the bitmaps of thousands
   of partitions: after the bitmaps of a large table were made, the server had
   more than twice the memory that it used.

   A thread looks at the private memory of the process that is not in the
   FastBit cache.  When it has grown by more than a quarter of the cache (and
   more than 1 GB) since the last time, the allocator is told to return what is
   free.  Memory that is really used is part of what the growth is measured
   from the next time, so that nothing is done again and again in vain. */
#ifndef WARP_MEMORY_H
#define WARP_MEMORY_H

#include <unistd.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

static std::atomic<unsigned long long> warp_memory_releases{0};
static std::atomic<unsigned long long> warp_memory_release_microseconds{0};
static std::atomic<unsigned long long> warp_memory_released_bytes{0};

#if defined(__GLIBC__) && defined(__linux__)
static std::mutex warp_memory_mtx;
static std::condition_variable warp_memory_cv;
static std::thread warp_memory_thread;
static bool warp_memory_stopping = false;

/* the private memory of the process that is in RAM, 0 if it is not known */
static int64_t warp_private_memory() {
  FILE *f = fopen("/proc/self/statm", "r");
  if(f == nullptr) return 0;
  long long size = 0, resident = 0, shared = 0;
  const int n = fscanf(f, "%lld %lld %lld", &size, &resident, &shared);
  fclose(f);
  return n == 3 && resident > shared ? (resident - shared) * (int64_t)sysconf(_SC_PAGESIZE) : 0;
}

static void warp_memory_thread_main() {
  my_thread_init();
  bool known = false;
  int64_t base = 0;   // private memory outside of the cache, after the last time
  std::unique_lock<std::mutex> lock(warp_memory_mtx);
  while(!warp_memory_stopping) {
    warp_memory_cv.wait_for(lock, std::chrono::seconds(5));
    if(warp_memory_stopping) break;
    lock.unlock();
    const int64_t memory = warp_private_memory();
    if(memory > 0) {
      /* mapped files are in the cache but are not private memory: the
         difference can be negative, only its growth is used */
      const int64_t outside = memory - (int64_t)ibis::fileManager::bytesInUse();
      const int64_t limit = std::max<int64_t>((int64_t)1 << 30, ibis::fileManager::currentCacheSize() / 4);
      if(!known || outside < base) {
        base = outside;
        known = true;
      } else if(outside - base > limit) {
        const auto start = std::chrono::steady_clock::now();
        malloc_trim(0);
        const auto used = std::chrono::steady_clock::now() - start;
        const int64_t after = warp_private_memory();
        base = after - (int64_t)ibis::fileManager::bytesInUse();
        ++warp_memory_releases;
        warp_memory_release_microseconds +=
            std::chrono::duration_cast<std::chrono::microseconds>(used).count();
        if(memory > after) warp_memory_released_bytes += memory - after;
      }
    }
    lock.lock();
  }
  lock.unlock();
  my_thread_end();
}

static void warp_memory_start() {
  warp_memory_stopping = false;
  warp_memory_thread = std::thread(warp_memory_thread_main);
}

static void warp_memory_stop() {
  {
    std::lock_guard<std::mutex> guard(warp_memory_mtx);
    warp_memory_stopping = true;
  }
  warp_memory_cv.notify_all();
  if(warp_memory_thread.joinable()) warp_memory_thread.join();
}
#else
static void warp_memory_start() {}
static void warp_memory_stop() {}
#endif

#endif /* WARP_MEMORY_H */
