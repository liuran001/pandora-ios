/*
 * Turnip's wait for any of several timelines (tu_darwin_any.h and tu_knl_darwin.cc in mesa-85fda3b-popsicle.patch), on the host:
 * Mesa's own vk_sync.c and vk_sync_timeline.c and the backend's own code, over a GPU and a kernel of this file. wait-any.sh builds it.
 */
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <random>
#include <thread>
#include <unistd.h>
#include "util/os_time.h"
#include "util/stack_array.h"
#include "vk_alloc.h"
#include "vk_device.h"
#include "vk_log.h"
#include "vk_physical_device.h"
#include "vk_sync.h"
#include "vk_sync_timeline.h"
#include "tu_darwin_any.h"

/* ---- the kernel's side: fences pass in order; a wait sleeps until its fence has passed or its time is over ---- */
typedef int kern_return_t;
#define KERN_SUCCESS 0
#define kIOReturnTimeout ((int)0xe00002d6)
#define kIOReturnError ((int)0xe00002bc)
enum { NativeAdrenoMethodWaitFence = 6 };
struct NativeAdrenoAbiWaitFence { uint64_t fence, timeout_ns; };
static struct { bool open; } dw = {true};
static pthread_mutex_t dw_conn_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned dw_conn_refs = 1;
static void dw_close_connection(void) { pthread_mutex_lock(&dw_conn_lock); dw_conn_refs--; pthread_mutex_unlock(&dw_conn_lock); }

static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gpu_cond = PTHREAD_COND_INITIALIZER;
static uint32_t gpu_passed;
static std::atomic<uint32_t> calls, looks;
static std::atomic<int> refuse;        /* 1: "timeout" at once, whatever the time; 2: an error */

static void gpu_pass(uint32_t fence)
{
   pthread_mutex_lock(&gpu_lock);
   if ((int32_t)(fence - gpu_passed) > 0) gpu_passed = fence;
   pthread_cond_broadcast(&gpu_cond);
   pthread_mutex_unlock(&gpu_lock);
}
static kern_return_t dw_call(uint32_t, const void *in, size_t, void *, size_t)
{
   const NativeAdrenoAbiWaitFence *w = (const NativeAdrenoAbiWaitFence *)in;
   calls++;
   looks += w->timeout_ns == 0;
   if (refuse == 2) return kIOReturnError;
   const uint64_t end = os_time_get_nano() + w->timeout_ns;
   pthread_mutex_lock(&gpu_lock);
   bool done;
   while (!(done = (int32_t)(gpu_passed - (uint32_t)w->fence) >= 0) && !refuse) {
      const uint64_t now = os_time_get_nano();
      if (now >= end) break;
      dw_any_timedwait(&gpu_cond, &gpu_lock, end - now);
   }
   pthread_mutex_unlock(&gpu_lock);
   return done ? KERN_SUCCESS : kIOReturnTimeout;
}

/* ---- the backend's binary sync, as far as the timelines use it ---- */
enum darwin_sync_state { DARWIN_SYNC_UNSIGNALED, DARWIN_SYNC_SIGNALED, DARWIN_SYNC_FENCE };
struct vk_darwin_sync { struct vk_sync vk; enum darwin_sync_state state; uint32_t fence; };
static VkResult s_init(struct vk_device *, struct vk_sync *y, uint64_t v)
{ struct vk_darwin_sync *s = container_of(y, struct vk_darwin_sync, vk); s->state = v ? DARWIN_SYNC_SIGNALED : DARWIN_SYNC_UNSIGNALED; s->fence = 0; return VK_SUCCESS; }
static void s_finish(struct vk_device *, struct vk_sync *) {}
static VkResult s_reset(struct vk_device *d, struct vk_sync *y) { return s_init(d, y, 0); }
static VkResult s_move(struct vk_device *, struct vk_sync *, struct vk_sync *) { abort(); }
static VkResult s_wait(struct vk_device *, struct vk_sync *y, uint64_t, enum vk_sync_wait_flags, uint64_t abs)
{
   struct vk_darwin_sync *s = container_of(y, struct vk_darwin_sync, vk);
   const uint64_t now = os_time_get_nano();
   if (s->state == DARWIN_SYNC_SIGNALED) return VK_SUCCESS;
   if (s->state == DARWIN_SYNC_UNSIGNALED) abort();
   NativeAdrenoAbiWaitFence w = {s->fence, abs > now ? abs - now : 0};
   const kern_return_t kr = dw_call(NativeAdrenoMethodWaitFence, &w, sizeof(w), NULL, 0);
   return kr == KERN_SUCCESS ? VK_SUCCESS : kr == kIOReturnTimeout ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
}
static struct vk_sync_type binary_type;

#include "glue.inc"                    /* (wait-any.sh: cut out of tu_knl_darwin.cc) */

/* what vk_sync*.c take from the rest of Mesa */
extern "C" {
VkResult __vk_errorf(const void *, VkResult e, const char *, int, const char *, ...) { return e; }
VkResult _vk_device_set_lost(struct vk_device *, const char *, int, const char *, ...) { return VK_ERROR_DEVICE_LOST; }
int64_t debug_get_num_option(const char *, int64_t v) { return v; }
}

static struct vk_physical_device physical;
static struct vk_device device;
static struct vk_sync_timeline_type timeline_type;
static const struct vk_sync_type *types[3];
static int failed;
#define CHECK(c, ...) do { if (!(c)) { failed = 1; printf("FAILED %s:%d: %s: ", __func__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)

struct Timeline {
   struct vk_sync_timeline t = {};
   Timeline() { vk_sync_init(&device, &t.sync, &timeline_type.sync, VK_SYNC_IS_TIMELINE, 0); }
   ~Timeline() { vk_sync_finish(&device, &t.sync); }
   void signal(uint64_t v) { if (vk_sync_signal(&device, &t.sync, v) != VK_SUCCESS) abort(); }
   void submit(uint64_t v, uint32_t fence)
   {
      struct vk_sync_timeline_point *p;
      if (vk_sync_timeline_alloc_point(&device, &t, v, &p) != VK_SUCCESS) abort();
      struct vk_darwin_sync *s = container_of(&p->sync, struct vk_darwin_sync, vk);
      s->fence = fence; s->state = DARWIN_SYNC_FENCE;
      if (vk_sync_timeline_point_install(&device, p) != VK_SUCCESS) abort();
   }
};
static uint32_t next_fence = 1;
static uint64_t us(uint64_t since) { return (os_time_get_nano() - since) / 1000; }
static uint64_t cpu_us(clockid_t c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec * 1000000ull + t.tv_nsec / 1000; }
static VkResult any(Timeline &a, uint64_t av, Timeline &b, uint64_t bv, uint64_t abs)
{
   struct vk_sync_wait w[2] = {};
   w[0].sync = &a.t.sync; w[0].wait_value = av; w[1].sync = &b.t.sync; w[1].wait_value = bv;
   return vk_sync_wait_many(&device, 2, w, VK_SYNC_WAIT_ANY, abs);
}
template <class F> static std::thread later(unsigned after_us, F f) { return std::thread([=] { usleep(after_us); f(); }); }

/* the GPU is at work for a second; the host's signal ends the wait at once */
static void host_wakes(void)
{
   Timeline progress, wake; const uint32_t f = next_fence++;
   progress.submit(1, f);
   uint64_t signalled = 0;
   auto t = later(30000, [&] { signalled = os_time_get_nano(); wake.signal(1); });
   const VkResult r = any(progress, 1, wake, 1, UINT64_MAX);
   const uint64_t late = us(signalled);
   t.join();
   CHECK(r == VK_SUCCESS, "%d", r); CHECK(late < 5000, "%llu us after the signal", (unsigned long long)late);
   gpu_pass(f);
}
/* the GPU's fence ends it; 60 ms of waiting cost a handful of calls and next to no CPU time */
static void gpu_wakes(void)
{
   Timeline progress, wake; const uint32_t f = next_fence++;
   progress.submit(1, f);
   uint64_t passed = 0;
   const uint32_t before = calls; const uint64_t cpu = cpu_us(CLOCK_PROCESS_CPUTIME_ID);
   auto t = later(60000, [&] { passed = os_time_get_nano(); gpu_pass(f); });
   const VkResult r = any(progress, 1, wake, 1, UINT64_MAX);
   const uint64_t late = us(passed), took = cpu_us(CLOCK_PROCESS_CPUTIME_ID) - cpu;
   t.join();
   CHECK(r == VK_SUCCESS, "%d", r); CHECK(late < 5000, "%llu us after the fence", (unsigned long long)late);
   CHECK(calls - before < 40, "%u calls", calls - before); CHECK(took < 15000, "%llu us of CPU", (unsigned long long)took);
   printf("gpu_wakes: %u calls into the kernel, %llu us of CPU in 60 ms, awake %llu us after the fence\n", calls - before,
          (unsigned long long)took, (unsigned long long)late);
}
/* nothing is submitted when the wait begins */
static void submitted_later(void)
{
   Timeline progress, wake; const uint32_t f = next_fence++;
   const uint32_t before = calls;
   auto t = later(20000, [&] { progress.submit(1, f); usleep(20000); gpu_pass(f); });
   const uint64_t began = os_time_get_nano();
   const VkResult r = any(progress, 1, wake, 1, UINT64_MAX);
   const uint64_t took = us(began);
   t.join();
   CHECK(r == VK_SUCCESS, "%d", r); CHECK(took >= 39000 && took < 60000, "%llu us", (unsigned long long)took);
   CHECK(calls - before < 30, "%u calls", calls - before);
}
static void time_limits(void)
{
   Timeline progress, wake; const uint32_t f = next_fence++;
   progress.submit(1, f);
   for (uint64_t limit : {0ull, 300ull, 3000ull, 30000ull}) {
      const uint64_t began = os_time_get_nano();
      const VkResult r = any(progress, 1, wake, 1, began + limit * 1000);
      const uint64_t took = us(began);
      CHECK(r == VK_TIMEOUT, "%d", r); CHECK(took >= limit && took < limit + 8000, "%llu us of %llu", (unsigned long long)took, (unsigned long long)limit);
   }
   gpu_pass(f);
   CHECK(any(progress, 1, wake, 1, 0) == VK_SUCCESS, "passed, and no time given");
   CHECK(any(progress, 2, wake, 1, 0) == VK_TIMEOUT, "a value nobody submitted");
   wake.signal(5);
   CHECK(any(progress, 2, wake, 1, 0) == VK_SUCCESS, "signalled past the value");
}
/* a signal below the value waited for, and points before the one waited for, do not end it */
static void not_too_early(void)
{
   Timeline progress, wake; const uint32_t f = next_fence; next_fence += 3;
   for (uint32_t i = 0; i < 3; i++) progress.submit(i + 1, f + i);
   std::atomic<bool> over{false};
   auto t = later(5000, [&] { wake.signal(1); gpu_pass(f); usleep(5000); gpu_pass(f + 1); usleep(20000); over = true; gpu_pass(f + 2); });
   const VkResult r = any(progress, 3, wake, 2, UINT64_MAX);
   CHECK(r == VK_SUCCESS && over, "%d, before the last fence", r);
   t.join();
}
/* two waiters, the second for the earlier fence: neither waits for the other's */
static void two_waiters(void)
{
   Timeline a, b, wake; const uint32_t f = next_fence; next_fence += 2;
   b.submit(1, f); a.submit(1, f + 1);
   std::thread first([&] { CHECK(any(a, 1, wake, 1, UINT64_MAX) == VK_SUCCESS, "the later"); });
   usleep(10000);
   uint64_t passed = 0;
   auto t = later(20000, [&] { passed = os_time_get_nano(); gpu_pass(f); });
   CHECK(any(b, 1, wake, 1, UINT64_MAX) == VK_SUCCESS, "the earlier");
   const uint64_t late = us(passed);
   CHECK(late < 5000, "%llu us after its fence", (unsigned long long)late);
   gpu_pass(f + 1); t.join(); first.join();
}
/* a kernel that has given the GPU up does not wait, or fails: no loop without a pause, and the failure is told */
static void kernel_refuses(void)
{
   Timeline progress, wake; const uint32_t f = next_fence++;
   progress.submit(1, f);
   refuse = 1;
   const uint32_t before = calls;
   CHECK(any(progress, 1, wake, 1, os_time_get_nano() + 100000000) == VK_TIMEOUT, "refused");
   CHECK(calls - before < 200, "%u calls in 100 ms", calls - before);
   refuse = 2;
   CHECK(any(progress, 1, wake, 1, UINT64_MAX) == VK_ERROR_DEVICE_LOST, "an error of the kernel's");
   refuse = 0;
   gpu_pass(f);
   usleep(5000);
}
/*
 * No wake-up lost: fences and signals at random moments around the wait's own steps. wait-any.sh builds the engine for this with ticks
 * of a second (-DDW_ANY_TICK_NS=...): a wake-up lost shows as a wait that much too long.
 */
static void nothing_lost(void)
{
   std::mt19937 rng(1);
   Timeline progress, wake; uint64_t pv = 0, wv = 0, longest = 0;
   std::atomic<uint64_t> job{0}, done{0}; std::atomic<uint64_t> at{0}; std::atomic<uint32_t> fence{0};
   std::atomic<int> kind{0}; std::atomic<unsigned> pause{0}; std::atomic<uint64_t> value{0};
   const uint64_t rounds = 60000;
   std::thread other([&] {
      for (uint64_t n = 1; n <= rounds; n++) {
         while (job.load() < n) {}
         for (unsigned i = 0, m = pause; i < m; i++) __asm__ volatile ("");
         at = os_time_get_nano();
         switch (kind) {
         case 0: gpu_pass(fence); break;
         case 1: wake.signal(value); break;
         default: progress.submit(value, fence); gpu_pass(fence); break;
         }
         done = n;
      }
   });
   for (uint64_t n = 1; n <= rounds; n++) {
      const uint32_t f = next_fence++;
      pv++; fence = f; kind = rng() % 3; pause = rng() % (n % 8 ? 20000 : 200000);
      if (kind != 2) progress.submit(pv, f);
      if (kind == 1) value = wv + 1; else value = pv;
      job = n;
      const VkResult r = any(progress, pv, wake, wv + 1, UINT64_MAX);
      const uint64_t late = us(at);
      while (done.load() < n) {}
      if (r != VK_SUCCESS) { CHECK(false, "round %llu: %d", (unsigned long long)n, r); break; }
      if (late < 100000000 && late > longest) longest = late;
      if (kind == 1) { wv++; gpu_pass(f); }
   }
   other.join();
   CHECK(longest < 500000, "a wait went on for %llu us after what it waited for", (unsigned long long)longest);
   printf("nothing_lost: %llu rounds, the longest %llu us after its event\n", (unsigned long long)rounds, (unsigned long long)longest);
}
/* what it replaces, for comparison: Mesa's loop */
static void as_before(void)
{
   timeline_type.sync.wait_many = NULL;
   {
      Timeline progress, wake; const uint32_t f = next_fence++;
      progress.submit(1, f);
      const uint32_t before = calls;
      auto t = later(60000, [&] { gpu_pass(f); });
      any(progress, 1, wake, 1, UINT64_MAX);
      t.join();
      printf("as_before: %u calls into the kernel in 60 ms\n", calls - before);
      CHECK(calls - before > 1000, "Mesa's loop does not spin here: the test shows nothing");
   }
   timeline_type.sync.wait_many = darwin_timeline_wait_many;
}

int main(void)
{
   setvbuf(stdout, NULL, _IOLBF, 0);
   binary_type.size = sizeof(struct vk_darwin_sync);
   binary_type.features = (enum vk_sync_features)(VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_GPU_WAIT | VK_SYNC_FEATURE_GPU_MULTI_WAIT |
      VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET | VK_SYNC_FEATURE_WAIT_PENDING);
   binary_type.init = s_init; binary_type.finish = s_finish; binary_type.reset = s_reset; binary_type.move = s_move; binary_type.wait = s_wait;
   timeline_type = vk_sync_timeline_get_type(&binary_type);
   timeline_type.sync.wait_many = darwin_timeline_wait_many;
   vk_sync_timeline_changed = darwin_timeline_changed;
   types[0] = &binary_type; types[1] = &timeline_type.sync;
   physical.supported_sync_types = types;
   device.physical = &physical;
   device.alloc = *vk_default_allocator();
   if (DW_ANY_TICK_NS >= 1000000000ull) {      /* (the looks by itself are what helps the others: two waiters, a kernel that refuses) */
      nothing_lost();
      printf(failed ? "wait_any_test: FAILED\n" : "wait_any_test: ok\n");
      return failed;
   }
   host_wakes(); gpu_wakes(); submitted_later(); time_limits(); not_too_early(); two_waiters(); kernel_refuses(); nothing_lost(); as_before();
   usleep(150000);                     /* (the fence thread's last wait ends) */
   printf(failed ? "wait_any_test: FAILED\n" : "wait_any_test: ok\n");
   return failed;
}
