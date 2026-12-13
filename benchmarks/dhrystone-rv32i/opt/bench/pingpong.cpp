// Cross-core handoff cost on this host: one-way latency of a release/acquire
// flag, with and without an N-line payload, and the TSC frequency.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <pthread.h>
#include <thread>
#include <x86intrin.h>

struct alignas(128) Line { std::atomic<std::uint64_t> v{0}; char pad[120]; };
static Line ping, pong;
alignas(128) static char payload[64 * 64];

static void pin(int cpu) {
  cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s);
  pthread_setaffinity_np(pthread_self(), sizeof(s), &s);
}

int main(int argc, char **argv) {
  const int a = argc > 1 ? std::atoi(argv[1]) : 2, b = argc > 2 ? std::atoi(argv[2]) : 3;
  const int lines = argc > 3 ? std::atoi(argv[3]) : 0;
  const int iters = 200000;
  std::thread t([&] {
    pin(b);
    char sink[64 * 64];
    for (int i = 1; i <= iters; ++i) {
      while (ping.v.load(std::memory_order_acquire) != (std::uint64_t)i) _mm_pause();
      if (lines) std::memcpy(sink, payload, 64 * lines);
      asm volatile("" ::"r"(sink) : "memory");
      pong.v.store(i, std::memory_order_release);
    }
  });
  pin(a);
  const auto w0 = std::chrono::steady_clock::now();
  const std::uint64_t t0 = __rdtsc();
  for (int i = 1; i <= iters; ++i) {
    if (lines) std::memset(payload, i, 64 * lines);
    ping.v.store(i, std::memory_order_release);
    while (pong.v.load(std::memory_order_acquire) != (std::uint64_t)i) _mm_pause();
  }
  const std::uint64_t t1 = __rdtsc();
  const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - w0).count();
  t.join();
  std::printf("cores %d<->%d payload=%d lines: round_trip=%.0f TSC (%.0f ns), tsc_ghz=%.3f\n", a, b, lines,
              double(t1 - t0) / iters, ns / iters, double(t1 - t0) / ns);
}
