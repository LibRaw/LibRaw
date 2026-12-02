/* A row-parallel loop for the Phase One decode and correction passes, which
 * upstream runs single-threaded unless built with OpenMP (Apple clang ships no
 * libomp). Uses GCD on Apple platforms when the compiler supports blocks
 * (Apple clang), and std::thread elsewhere (including GCC on macOS).
 *
 * Contract:
 *  - `workers` > 1 runs that many workers; anything else runs inline on the
 *    calling thread. Workers pull units [0, units) from an atomic counter.
 *  - body(worker, unit) gets a worker index in [0, workers), so callers can
 *    pre-allocate per-worker scratch BEFORE the loop and never allocate inside
 *    it.
 *  - Nothing escapes a worker: the first exception any body throws is captured,
 *    the remaining units are skipped, and it is rethrown on the calling thread
 *    after every worker has returned. An exception therefore never crosses
 *    dispatch_apply or a std::thread boundary.
 *
 * Licensed, like the rest of LibRaw, under LGPL-2.1 or CDDL-1.0.
 */
#ifndef LIBRAW_PARALLEL_ROWS_H
#define LIBRAW_PARALLEL_ROWS_H

#include <atomic>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>
#if defined(__APPLE__) && defined(__BLOCKS__)
#define LIBRAW_PARALLEL_ROWS_GCD 1
#include <dispatch/dispatch.h>
#endif

/* The worker count for a requested thread count: <= 1 means serial. */
static inline int libraw_parallel_workers(int threads, int units)
{
  if (threads <= 1 || units <= 1)
    return 1;
  return threads < units ? threads : units;
}

template <typename Body>
static inline void libraw_parallel_for(int units, int workers, const Body &body)
{
  if (units <= 0)
    return;
  if (workers <= 1)
  {
    for (int u = 0; u < units; u++)
      body(0, u);
    return;
  }
  std::atomic<int> next(0);
  std::atomic<bool> failed(false);
  std::exception_ptr error;
  std::mutex errorLock;
  auto worker = [&](int index) {
    for (;;)
    {
      if (failed.load(std::memory_order_relaxed))
        return;
      const int u = next.fetch_add(1, std::memory_order_relaxed);
      if (u >= units)
        return;
      try
      {
        body(index, u);
      }
      catch (...)
      {
        std::lock_guard<std::mutex> guard(errorLock);
        if (!error)
          error = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
        return;
      }
    }
  };
#ifdef LIBRAW_PARALLEL_ROWS_GCD
  dispatch_apply((size_t)workers, DISPATCH_APPLY_AUTO, ^(size_t i) { worker((int)i); });
#else
  std::vector<std::thread> pool;
  for (int i = 1; i < workers; i++)
  {
    try
    {
      pool.emplace_back(worker, i);
    }
    catch (...)
    {
      break; /* fewer threads; the counter hands their units to the others */
    }
  }
  worker(0);
  for (size_t i = 0; i < pool.size(); i++)
    pool[i].join();
#endif
  if (error)
    std::rethrow_exception(error);
}

#endif
